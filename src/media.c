#include "media.h"

#include <stdio.h>
#include <string.h>

#include "debug_log.h"
#include "ff.h"
#include "media_meta.h"
#include "storage.h"
#include "util.h"

#define MEDIA_SECTOR_SIZE 2048u
#define DEFAULT_CAPACITY_LBA 358400u /* 700 MiB (80 minute CD) */
#define MAX_REASONABLE_LBA 4000000u
#define DECODE_BATCH 16u

static media_status_t s_status;
static FIL s_file;
static bool s_file_open;
static char s_reload_path[MEDIA_PATH_MAX];
static bool s_meta_dirty;
static uint8_t s_scratch[MEDIA_SECTOR_SIZE];
static uint8_t s_decode[DECODE_BATCH * MEDIA_SECTOR_SIZE];
static media_operation_t s_operation;
static uint32_t s_operation_capacity;
static uint32_t s_cleared_bytes;
static uint32_t s_operation_started_ms;

media_operation_t media_operation(void)
{
    return s_operation;
}

static bool operation_active(void)
{
    return s_operation == MEDIA_FORMATTING || s_operation == MEDIA_ERASING;
}

uint16_t media_operation_progress(void)
{
    if (!operation_active()) return 0;
    uint32_t total = storage_edge_bytes((uint64_t)s_operation_capacity * MEDIA_SECTOR_SIZE);
    return (uint16_t)((uint64_t)s_cleared_bytes * UINT16_MAX / total);
}

static bool seek_file(FSIZE_t offset)
{
    return s_file_open && (f_tell(&s_file) == offset || f_lseek(&s_file, offset) == FR_OK);
}

static void set_name_from_path(const char *path)
{
    char base[MEDIA_NAME_MAX];
    util_basename(path, base, sizeof(base));
    char *dot = strrchr(base, '.');
    if (dot) {
        *dot = '\0';
    }
    util_safe_copy(s_status.name, sizeof(s_status.name), base);
    util_safe_copy(s_status.label, sizeof(s_status.label), base);
}

static void meta_path_for(const char *image, char *out, size_t out_size)
{
    snprintf(out, out_size, "%s.meta", image);
}

static bool read_iso_label(uint32_t at_lba, char out[MEDIA_LABEL_MAX])
{
    if (!seek_file((FSIZE_t)at_lba * MEDIA_SECTOR_SIZE)) {
        return false;
    }
    UINT br = 0;
    if (f_read(&s_file, s_scratch, MEDIA_SECTOR_SIZE, &br) != FR_OK || br < 96) {
        return false;
    }
    char label[33];
    memcpy(label, s_scratch + 40, 32);
    label[32] = '\0';
    for (int i = 31; i >= 0; i--) {
        if (label[i] == ' ' || label[i] == '\0') {
            label[i] = '\0';
        } else {
            break;
        }
    }
    if (label[0]) {
        util_safe_copy(out, MEDIA_LABEL_MAX, label);
    }
    return true;
}

#define META_PREFIX_SIZE offsetof(cdrw_meta_t, crc)
#define META_MAX_SIZE (sizeof(cdrw_meta_t) + MEDIA_MAX_SESSIONS * sizeof(uint32_t))
_Static_assert(sizeof(cdrw_meta_t) == CDRW_META_SIZE, "legacy sidecar size");
_Static_assert(META_MAX_SIZE <= 512, "sidecar must fit in one FAT sector");

static bool decode_meta(size_t size)
{
    cdrw_meta_t meta;
    memcpy(&meta, s_scratch, META_PREFIX_SIZE);
    memcpy(&meta.crc, s_scratch + size - sizeof(meta.crc), sizeof(meta.crc));
    if (memcmp(meta.magic, CDRW_META_MAGIC, 8) != 0 ||
        meta.crc != util_crc32(s_scratch, size - sizeof(meta.crc)) ||
        !meta.capacity_lba || meta.capacity_lba > MAX_REASONABLE_LBA ||
        meta.capacity_lba > s_status.nominal_lba) {
        return false;
    }

    bool xa_table = meta.version == CDRW_META_VERSION_XA;
    bool has_table = xa_table || meta.version == CDRW_META_VERSION_SESSIONS;
    if (has_table) {
        uint32_t count = meta.reserved[0];
        if (count < (xa_table ? 1u : 2u) || count > MEDIA_MAX_SESSIONS ||
            size != sizeof(meta) + count * sizeof(uint32_t) ||
            (meta.flags & (CDRW_META_FLAG_BLANK | CDRW_META_FLAG_FORMATTED)) ||
            ((meta.flags & CDRW_META_FLAG_COMPLETE) && (meta.flags & CDRW_META_FLAG_SESSION_OPEN)) ||
            meta.data_lba > meta.capacity_lba || meta.nwa != meta.data_lba ||
            meta.track_start >= meta.capacity_lba || meta.track_start > meta.data_lba ||
            (meta.track_start == meta.data_lba && !(meta.flags & CDRW_META_FLAG_SESSION_OPEN))) {
            return false;
        }
        memcpy(s_status.session_starts, s_scratch + META_PREFIX_SIZE, count * sizeof(uint32_t));
        for (uint32_t i = 0; i < count; ++i) {
            if (xa_table) {
                s_status.session_xa[i] = (s_status.session_starts[i] & CDRW_META_XA_BIT) != 0;
                s_status.session_starts[i] &= ~CDRW_META_XA_BIT;
            }
            if (i && s_status.session_starts[i] <= s_status.session_starts[i - 1]) return false;
        }
        if (s_status.session_starts[count - 1] != meta.track_start) return false;
        s_status.session_count = (uint8_t)count;
    } else if ((meta.version != 1u && meta.version != CDRW_META_VERSION) || size != sizeof(meta)) {
        return false;
    }

    if (meta.flags & CDRW_META_FLAG_REINITIALIZE) s_operation = MEDIA_FORMAT_ERROR;
    s_status.capacity_lba = meta.capacity_lba;
    s_status.blank = (meta.flags & CDRW_META_FLAG_BLANK) != 0;
    s_status.formatted = (meta.flags & CDRW_META_FLAG_FORMATTED) != 0;
    s_status.complete = (meta.flags & CDRW_META_FLAG_COMPLETE) != 0 && !s_status.blank;
    s_status.session_open = (meta.flags & CDRW_META_FLAG_SESSION_OPEN) != 0 &&
                            !s_status.blank && !s_status.complete;
    s_status.write_protected = (meta.flags & CDRW_META_FLAG_WRITE_PROTECTED) != 0;
    s_status.data_lba = meta.data_lba < meta.capacity_lba ? meta.data_lba : meta.capacity_lba;
    s_status.track_start = meta.track_start;
    if (s_status.blank) {
        s_status.data_lba = 0;
        s_status.track_start = 0;
    }
    if (s_status.complete && !s_status.formatted && !s_status.data_lba) {
        /* Older finalized sidecars could omit the recorded extent. */
        s_status.data_lba = s_status.capacity_lba;
    }
    if (s_status.formatted || (!has_table && s_status.track_start >= s_status.data_lba)) {
        s_status.track_start = 0;
    }
    /* Sequential images have no physical inter-session gaps. In particular,
       an old NWA of zero on a recorded disc must never reopen sector zero. */
    s_status.nwa = s_status.data_lba;
    /* Older firmware opened a sequential session on the first packet write. */
    if (s_status.formatted && (s_status.blank || !s_status.complete || s_status.session_open)) {
        s_status.blank = false;
        s_status.complete = true;
        s_status.session_open = false;
        s_meta_dirty = true;
    }
    if (!s_status.formatted && !s_status.data_lba && !s_status.session_open) {
        s_status.blank = true; /* Includes a legacy disc closed before its first WRITE. */
        s_status.complete = false;
    }
    if (s_status.blank && s_status.capacity_lba != s_status.nominal_lba) {
        s_status.capacity_lba = s_status.nominal_lba;
        s_meta_dirty = true;
    }
    return true;
}

static FRESULT load_meta(void)
{
    char path[MEDIA_PATH_MAX + 8];
    meta_path_for(s_status.path, path, sizeof(path));
    FIL f;
    FRESULT fr = f_open(&f, path, FA_READ);
    if (fr != FR_OK) return fr;
    FSIZE_t size = f_size(&f);
    UINT br = 0;
    if (size < sizeof(cdrw_meta_t) || size > META_MAX_SIZE) {
        fr = FR_INVALID_OBJECT;
    } else {
        fr = f_read(&f, s_scratch, (UINT)size, &br);
        if (fr == FR_OK && (br != size || !decode_meta(size))) fr = FR_INVALID_OBJECT;
    }
    FRESULT close_result = f_close(&f);
    return fr == FR_OK ? close_result : fr;
}

static bool infer_cdrw_state(void)
{
    /* A fresh image is full of zeros and has no sidecar. */
    s_status.blank = true;
    s_status.formatted = false;
    s_status.complete = false;
    s_status.session_open = false;
    s_status.data_lba = 0;
    s_status.nwa = 0;
    s_status.track_start = 0;

    /* ISO9660 PVD at sector 16. */
    if (seek_file(16ull * MEDIA_SECTOR_SIZE)) {
        UINT br = 0;
        if (f_read(&s_file, s_scratch, MEDIA_SECTOR_SIZE, &br) == FR_OK && br >= 88 &&
            memcmp(s_scratch + 1, "CD001", 5) == 0) {
            uint32_t vol_blocks = (uint32_t)s_scratch[80] |
                                  ((uint32_t)s_scratch[81] << 8) |
                                  ((uint32_t)s_scratch[82] << 16) |
                                  ((uint32_t)s_scratch[83] << 24);
            s_status.blank = false;
            s_status.complete = true;
            s_status.data_lba = vol_blocks ? vol_blocks : s_status.capacity_lba;
            if (s_status.data_lba > s_status.capacity_lba) {
                s_status.data_lba = s_status.capacity_lba;
            }
            s_status.nwa = s_status.data_lba;
            read_iso_label(16, s_status.label);
            return true;
        }
        /* UDF volume recognition sequence. */
        if (br >= 6 && memcmp(s_scratch + 1, "BEA01", 5) == 0) {
            s_status.blank = false;
            s_status.complete = true;
            s_status.data_lba = s_status.capacity_lba;
            s_status.nwa = s_status.capacity_lba;
            util_safe_copy(s_status.label, sizeof(s_status.label), "UDF DATA");
            return true;
        }
    }

    /* Any non-zero first sector is treated as pre-recorded raw media.  This
       covers audio discs or other non-ISO payloads imported by the host tool. */
    if (seek_file(0)) {
        UINT br = 0;
        if (f_read(&s_file, s_scratch, MEDIA_SECTOR_SIZE, &br) == FR_OK) {
            bool nonzero = false;
            for (UINT i = 0; i < br; i++) {
                if (s_scratch[i]) {
                    nonzero = true;
                    break;
                }
            }
            if (nonzero) {
                s_status.blank = false;
                s_status.complete = true;
                s_status.data_lba = s_status.capacity_lba;
                s_status.nwa = s_status.data_lba;
                util_safe_copy(s_status.label, sizeof(s_status.label), "RAW DATA");
                return true;
            }
        }
    }
    return false;
}

static void close_file(void)
{
    if (s_file_open) {
        f_close(&s_file);
        s_file_open = false;
    }
    s_operation = MEDIA_IDLE;
}

bool media_init(void)
{
    close_file();
    memset(&s_status, 0, sizeof(s_status));
    s_reload_path[0] = '\0';
    s_meta_dirty = false;
    return true;
}

void media_shutdown(void)
{
    if (s_status.present) {
        media_sync();
    }
    close_file();
    s_status.present = false;
}

const media_status_t *media_get(void)
{
    return &s_status;
}

bool media_is_present(void)
{
    return s_status.present;
}

static bool load_image(const char *path, bool new_blank)
{
    if (!path || !path[0]) {
        return false;
    }
    bool is_iso = util_has_suffix_ci(path, ".iso");
    bool is_cdrw = util_has_suffix_ci(path, ".cdr");
    if (!is_iso && !is_cdrw) {
        return false;
    }

    if (s_file_open && s_operation != MEDIA_FORMAT_ERROR && !media_sync()) {
        return false;
    }
    close_file();
    s_meta_dirty = false;

    uint32_t generation = s_status.generation + 1;
    memset(&s_status, 0, sizeof(s_status));
    util_safe_copy(s_status.path, sizeof(s_status.path), path);
    set_name_from_path(path);
    s_status.generation = generation;
    s_status.kind = is_iso ? MEDIA_KIND_ISO : MEDIA_KIND_CDRW;
    s_status.writable = is_cdrw;
    s_status.write_protected = false;

    FRESULT fr = f_open(&s_file, path, is_iso ? FA_READ : (FA_READ | FA_WRITE));
    if (fr != FR_OK) {
        LOGF("media: open %s failed FRESULT=%d", path, (int)fr);
        memset(&s_status, 0, sizeof(s_status));
        return false;
    }
    LOGF("media: opened %s (%lu bytes)", path, (unsigned long)f_size(&s_file));
    util_safe_copy(s_reload_path, sizeof(s_reload_path), s_status.path);
    s_file_open = true;
    uint64_t bytes = f_size(&s_file);
    uint32_t sectors = (uint32_t)(bytes / MEDIA_SECTOR_SIZE);
    s_status.capacity_lba = sectors;
    s_status.nominal_lba = sectors;
    s_status.data_lba = sectors;

    if (is_iso) {
        s_status.present = true;
        s_status.complete = true;
        s_status.blank = false;
        s_status.nwa = sectors;
        s_status.write_protected = true;
        s_status.session_count = 1;
        if (!read_iso_label(16, s_status.label)) {
            util_safe_copy(s_status.label, sizeof(s_status.label), s_status.name);
        }
        s_status.session_open = false;
        s_meta_dirty = false;
        LOGF("media: ISO ready cap=%lu sectors", (unsigned long)s_status.capacity_lba);
        return true;
    }

    fr = new_blank ? FR_NO_FILE : load_meta();
    if (!sectors || (fr != FR_OK && fr != FR_NO_FILE)) {
        LOGF("media: unusable image or sidecar %s FR=%d", path, (int)fr);
        close_file();
        memset(&s_status, 0, sizeof(s_status));
        return false;
    }
    if (new_blank) {
        s_status.blank = true;
        s_status.data_lba = 0;
        s_meta_dirty = true;
    } else if (fr == FR_NO_FILE) {
        infer_cdrw_state();
        s_meta_dirty = true;
    }
    if (!s_status.blank && !s_status.session_count) {
        s_status.session_count = 1;
        s_status.session_starts[0] = s_status.track_start;
    }
    s_status.present = true;

    if (s_meta_dirty && !media_save_meta()) {
        close_file();
        memset(&s_status, 0, sizeof(s_status));
        return false;
    }
    LOGF("media: CD-RW %s cap=%lu data=%lu nwa=%lu meta=%s",
         s_status.blank ? "BLANK" : (s_status.complete ? "READY" : "INCOMPLETE"),
         (unsigned long)s_status.capacity_lba, (unsigned long)s_status.data_lba,
         (unsigned long)s_status.nwa, fr == FR_OK ? "yes" : "new");
    return true;
}

bool media_load(const char *path)
{
    return load_image(path, false);
}

bool media_reload(void)
{
    if (s_reload_path[0] == '\0') {
        return false;
    }
    return media_load(s_reload_path);
}

bool media_eject(void)
{
    if (!s_status.present || (s_operation != MEDIA_FORMAT_ERROR && !media_sync())) {
        return false;
    }
    close_file();
    s_status.present = false;
    s_status.ejected_by_host = true;
    s_status.generation++;
    s_status.kind = MEDIA_KIND_NONE;
    return true;
}

static bool meta_write_for_current(void)
{
    char path[MEDIA_PATH_MAX + 8];
    if (s_status.path[0] == '\0') {
        return false;
    }
    meta_path_for(s_status.path, path, sizeof(path));

    cdrw_meta_t meta;
    memset(&meta, 0, sizeof(meta));
    memcpy(meta.magic, CDRW_META_MAGIC, 8);
    meta.version = CDRW_META_VERSION;
    meta.flags = s_operation == MEDIA_IDLE ? 0 : CDRW_META_FLAG_REINITIALIZE;
    if (s_status.blank) meta.flags |= CDRW_META_FLAG_BLANK;
    if (s_status.formatted) meta.flags |= CDRW_META_FLAG_FORMATTED;
    if (s_status.complete) meta.flags |= CDRW_META_FLAG_COMPLETE;
    if (s_status.session_open) meta.flags |= CDRW_META_FLAG_SESSION_OPEN;
    if (s_status.write_protected) meta.flags |= CDRW_META_FLAG_WRITE_PROTECTED;
    meta.capacity_lba = s_status.capacity_lba;
    meta.data_lba = s_status.data_lba;
    meta.nwa = s_status.nwa;
    meta.track_start = s_status.track_start;
    size_t table_size = 0;
    if (s_status.session_count > 1 || (s_status.session_count && s_status.session_xa[0])) {
        meta.version = CDRW_META_VERSION_SESSIONS;
        meta.reserved[0] = s_status.session_count;
        table_size = s_status.session_count * sizeof(uint32_t);
        for (uint32_t i = 0; i < s_status.session_count; i++) {
            uint32_t entry = s_status.session_starts[i];
            if (s_status.session_xa[i]) {
                entry |= CDRW_META_XA_BIT;
                meta.version = CDRW_META_VERSION_XA;
            }
            memcpy(s_scratch + META_PREFIX_SIZE + i * sizeof(entry), &entry, sizeof(entry));
        }
    }
    memcpy(s_scratch, &meta, META_PREFIX_SIZE);
    size_t crc_offset = META_PREFIX_SIZE + table_size;
    meta.crc = util_crc32(s_scratch, crc_offset);
    memcpy(s_scratch + crc_offset, &meta.crc, sizeof(meta.crc));
    UINT size = (UINT)(crc_offset + sizeof(meta.crc));

    /* Update in place within one FAT sector. Truncating before the write
       could discard the only copy of the session boundaries on an I/O error. */
    FIL f;
    if (f_open(&f, path, FA_OPEN_ALWAYS | FA_WRITE) != FR_OK) return false;
    UINT bw = 0;
    FRESULT fr = f_write(&f, s_scratch, size, &bw);
    if (fr == FR_OK && bw == size && f_size(&f) > size) fr = f_truncate(&f);
    FRESULT close_result = f_close(&f); /* flush both payload and FAT directory entry */
    if (fr == FR_OK && close_result == FR_OK && bw == size) {
        s_meta_dirty = false;
        return true;
    }
    LOGF("media: meta save failed FR=%d bw=%u", (int)fr, (unsigned)bw);
    return false;
}

bool media_save_meta(void)
{
    if (!s_status.present || s_status.kind != MEDIA_KIND_CDRW) {
        return false;
    }
    return meta_write_for_current();
}

bool media_sync(void)
{
    if (!s_file_open || s_operation != MEDIA_IDLE || f_sync(&s_file) != FR_OK) {
        return false;
    }
    return s_status.kind != MEDIA_KIND_CDRW || !s_meta_dirty || media_save_meta();
}

uint32_t media_default_capacity_lba(void)
{
    return DEFAULT_CAPACITY_LBA;
}

bool media_create_blank(const char *path, uint32_t sectors)
{
    if (!path || !sectors) {
        return false;
    }
    if (s_status.present && !media_eject()) {
        return false;
    }
    return storage_create_blank_image(path, sectors) && load_image(path, true);
}

bool media_new_blank(char *out_path, size_t out_path_size)
{
    char path[STORAGE_PATH_MAX];
    if (!storage_new_disc_path(path, sizeof(path))) {
        return false;
    }
    if (!media_create_blank(path, DEFAULT_CAPACITY_LBA)) {
        return false;
    }
    if (out_path && out_path_size) {
        util_safe_copy(out_path, out_path_size, path);
    }
    return true;
}

bool media_can_write(uint32_t lba, uint32_t blocks)
{
    if (s_operation != MEDIA_IDLE || !s_status.present || !s_status.writable || s_status.write_protected) {
        return false;
    }
    if (!blocks || (uint64_t)lba + blocks > s_status.capacity_lba) return false;
    if (s_status.formatted) return true;
    if (s_status.complete) return false;
    if (s_status.session_open) {
        /* Retries may rewrite the current track; no write may touch a closed
           track. Keep the original first-track addressing used by burners. */
        return lba >= s_status.track_start && (s_status.session_count == 1 || lba <= s_status.nwa);
    }
    return s_status.session_count < MEDIA_MAX_SESSIONS && (s_status.blank || lba == s_status.nwa);
}

bool media_read_blocks(uint32_t lba, void *dst, uint32_t blocks)
{
    if (s_operation != MEDIA_IDLE || !s_status.present || !dst || blocks == 0) {
        return false;
    }
    if ((uint64_t)lba + blocks > s_status.capacity_lba) {
        return false;
    }
    uint8_t *out = (uint8_t *)dst;
    uint64_t bytes = (uint64_t)blocks * MEDIA_SECTOR_SIZE;
    uint32_t recorded = blocks;
    if (s_status.kind == MEDIA_KIND_CDRW) {
        if (s_status.blank || lba >= s_status.data_lba) {
            recorded = 0;
        } else if (recorded > s_status.data_lba - lba) {
            recorded = s_status.data_lba - lba;
        }
    }
    UINT br = 0;
    if (recorded && (!seek_file((FSIZE_t)lba * MEDIA_SECTOR_SIZE) ||
                     f_read(&s_file, out, recorded * MEDIA_SECTOR_SIZE, &br) != FR_OK)) {
        return false;
    }
    if (br < bytes) {
        memset(out + br, 0, (size_t)(bytes - br));
    }
    s_status.read_count++;
    return true;
}

static void open_session(bool xa)
{
    s_status.track_start = s_status.nwa;
    s_status.session_xa[s_status.session_count] = xa;
    s_status.session_starts[s_status.session_count++] = s_status.track_start;
    s_status.blank = false;
    s_status.session_open = true;
}

static bool write_payload(uint32_t lba, const void *src, uint32_t blocks, bool xa)
{
    if (!seek_file((FSIZE_t)lba * MEDIA_SECTOR_SIZE)) {
        LOGF("media: write seek failed lba=%lu", (unsigned long)lba);
        return false;
    }
    UINT bw = 0;
    UINT bytes = blocks * MEDIA_SECTOR_SIZE;
    FRESULT fr = f_write(&s_file, src, bytes, &bw);
    if (fr != FR_OK || bw != bytes) {
        LOGF("media: f_write failed lba=%lu blocks=%lu FR=%d bw=%u/%u",
             (unsigned long)lba, (unsigned long)blocks, (int)fr,
             (unsigned)bw, (unsigned)bytes);
        return false;
    }

    if (!s_status.formatted) {
        if (!s_status.session_open) open_session(xa);
        else if (s_status.track_start == s_status.data_lba) {
            /* A reservation acquires its definitive type with its first payload. */
            s_status.session_xa[s_status.session_count - 1] = xa;
        }
    }
    uint32_t end = lba + blocks;
    if (end > s_status.data_lba) {
        s_status.data_lba = end;
    }
    s_status.nwa = s_status.data_lba;
    s_status.write_count++;
    s_meta_dirty = true;
    return true;
}

/* These envelopes carry a complete data frame, a Mode 2 body without its
 * sync/header, or just the XA subheader and data. Only user data is stored. */
static int payload_offset(const uint8_t *src, uint32_t source_size)
{
    static const uint8_t sync[12] = {0, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 0};
    unsigned header = 0;
    switch (source_size) {
    case 2352:
    case 2368:
    case 2448:
        if (memcmp(src, sync, sizeof(sync)) != 0) return -1;
        if (src[15] == 1) return 16;
        if (src[15] != 2) return -1;
        header = 16;
        break;
    case 2056:
    case 2332:
    case 2336:
        break;
    default:
        return -1;
    }
    const uint8_t *sub = src + header;
    if (memcmp(sub, sub + 4, 4) || (sub[2] & 0x20)) return -1;
    return (int)header + 8;
}

media_write_result_t media_write_sectors(uint32_t lba, const void *src, uint32_t blocks,
                                        uint32_t source_size, media_sector_mode_t mode)
{
    if (!src || !media_can_write(lba, blocks)) return MEDIA_WRITE_ERROR;
    bool recorded = s_status.session_open && s_status.data_lba > s_status.track_start;
    bool previous_xa = s_status.session_open && s_status.session_xa[s_status.session_count - 1];
    bool xa = mode == MEDIA_XA_FORM1 || (mode == MEDIA_MODE_AUTO && previous_xa);
    const uint8_t *in = src;
    int offset = 0;
    if (source_size != MEDIA_SECTOR_SIZE) {
        offset = payload_offset(in, source_size);
        if (offset < 0) return MEDIA_WRITE_BAD_FORMAT;
        xa = offset != 16;
        if (mode != MEDIA_MODE_AUTO && xa != (mode == MEDIA_XA_FORM1)) return MEDIA_WRITE_BAD_FORMAT;
        /* Validate the entire supplied chunk before its first FatFs write. */
        for (uint32_t i = 1; i < blocks; ++i) {
            if (payload_offset(in + (size_t)i * source_size, source_size) != offset)
                return MEDIA_WRITE_BAD_FORMAT;
        }
    }
    if ((s_status.formatted && xa) || (recorded && previous_xa != xa)) return MEDIA_WRITE_BAD_FORMAT;
    if (!offset) return write_payload(lba, src, blocks, xa) ? MEDIA_WRITE_OK : MEDIA_WRITE_ERROR;
    while (blocks) {
        uint32_t batch = blocks < DECODE_BATCH ? blocks : DECODE_BATCH;
        for (uint32_t i = 0; i < batch; ++i, in += source_size) {
            memcpy(s_decode + i * MEDIA_SECTOR_SIZE, in + offset, MEDIA_SECTOR_SIZE);
        }
        if (!write_payload(lba, s_decode, batch, xa)) return MEDIA_WRITE_ERROR;
        lba += batch;
        blocks -= batch;
    }
    return MEDIA_WRITE_OK;
}

bool media_start_operation(media_operation_t op, uint32_t blocks)
{
    if ((op != MEDIA_FORMATTING && op != MEDIA_ERASING) || operation_active() ||
        !s_file_open || !s_status.present || !s_status.writable || s_status.write_protected) return false;
    uint32_t target = op == MEDIA_ERASING ? s_status.nominal_lba : blocks;
    if (!target) target = s_status.capacity_lba;
    if (!target || target > s_status.nominal_lba) return false;
    /* Keep an interrupted image identifiable even after the board loses power. */
    s_operation_started_ms = util_millis();
    s_operation = op;
    if (!media_save_meta()) {
        s_operation = MEDIA_FORMAT_ERROR;
        return false;
    }
    s_operation_capacity = target;
    s_cleared_bytes = 0;
    return true;
}

void media_step_operation(void)
{
    if (!operation_active()) return;
    storage_clear_result_t result = storage_clear_edges_step(&s_file,
        (uint64_t)s_operation_capacity * MEDIA_SECTOR_SIZE, &s_cleared_bytes);
    if (result == STORAGE_CLEAR_MORE) return;
    if (result == STORAGE_CLEAR_ERROR) {
        s_operation = MEDIA_FORMAT_ERROR;
        LOGF("media: failed to clear/sync image edges");
        return;
    }

    bool formatted = s_operation == MEDIA_FORMATTING;
    s_status.capacity_lba = s_operation_capacity;
    s_status.blank = !formatted;
    s_status.formatted = formatted;
    s_status.complete = formatted;
    s_status.session_open = false;
    s_status.data_lba = 0;
    s_status.nwa = 0;
    s_status.track_start = 0;
    s_status.session_count = formatted ? 1 : 0;
    memset(s_status.session_starts, 0, sizeof(s_status.session_starts));
    memset(s_status.session_xa, 0, sizeof(s_status.session_xa));
    s_meta_dirty = true;
    s_operation = MEDIA_IDLE;
    if (!media_save_meta()) s_operation = MEDIA_FORMAT_ERROR;
    LOGF("media: %s cap=%lu status=%d elapsed_ms=%lu", formatted ? "format" : "blank",
         (unsigned long)s_operation_capacity, (int)s_operation,
         (unsigned long)(util_millis() - s_operation_started_ms));
}

static bool run_operation(media_operation_t op, uint32_t blocks)
{
    if (!media_start_operation(op, blocks)) return false;
    while (operation_active()) media_step_operation();
    return s_operation == MEDIA_IDLE;
}

bool media_blank(void)
{
    return run_operation(MEDIA_ERASING, 0);
}

bool media_format_capacity(uint32_t blocks)
{
    return run_operation(MEDIA_FORMATTING, blocks);
}

bool media_format(void)
{
    return media_format_capacity(0);
}

bool media_is_formatted(void)
{
    return s_status.present && s_status.formatted;
}

bool media_close_session(bool finalize)
{
    if (s_operation != MEDIA_IDLE || !s_status.present || !s_status.writable || s_status.write_protected) return false;
    if (s_status.session_open) {
        if (s_status.track_start == s_status.data_lba) {
            /* A reservation closed before its first WRITE created no recorded track. */
            s_status.session_starts[--s_status.session_count] = 0;
            s_status.track_start = s_status.session_count ? s_status.session_starts[s_status.session_count - 1] : 0;
            s_status.blank = s_status.session_count == 0;
        }
        s_status.session_open = false;
        s_meta_dirty = true;
    }
    if (finalize && !s_status.blank && !s_status.complete) {
        s_status.complete = true;
        s_meta_dirty = true;
    }
    LOGF("media: close session finalize=%d data=%lu", finalize ? 1 : 0,
         (unsigned long)s_status.data_lba);
    return media_sync();
}

bool media_reserve_track(uint32_t lba, uint32_t blocks, bool xa)
{
    if (s_operation != MEDIA_IDLE || !s_status.present || !s_status.writable || s_status.write_protected ||
        (uint64_t)lba + blocks > s_status.capacity_lba) return false;
    /* A formatted disc already has its fixed-packet track. */
    if (s_status.formatted) return true;
    if (s_status.complete) return false;
    if (s_status.session_open) return lba == s_status.nwa || lba == s_status.track_start;
    if (lba != s_status.nwa || lba >= s_status.capacity_lba ||
        s_status.session_count == MEDIA_MAX_SESSIONS) return false;
    open_session(xa);
    s_meta_dirty = true;
    LOGF("media: reserve track lba=%lu blocks=%lu", (unsigned long)lba,
         (unsigned long)blocks);
    return true;
}
