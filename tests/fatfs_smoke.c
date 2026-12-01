/* Host-side media and FatFs tests against a real MBR/FAT32 image. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ff.h"
#include "diskio.h"
#include "media.h"
#include "media_meta.h"
#include "scsi.h"
#include "sd_spi.h"
#include "storage.h"
#include "util.h"

static FILE *g_img;
static bool g_fail_sync;

bool sd_init(void)
{
    return g_img != NULL;
}

PARTITION VolToPart[FF_VOLUMES] = {{0, 0}};

DSTATUS disk_status(BYTE pdrv)
{
    return pdrv == 0 && g_img ? 0 : STA_NOINIT;
}

DSTATUS disk_initialize(BYTE pdrv)
{
    (void)pdrv;
    return g_img ? 0 : STA_NOINIT;
}

DRESULT disk_read(BYTE pdrv, BYTE *buff, LBA_t sector, UINT count)
{
    if (pdrv || !g_img) return RES_ERROR;
    if (fseek(g_img, (long)sector * 512, SEEK_SET) != 0) return RES_ERROR;
    if (fread(buff, 512, count, g_img) != count) return RES_ERROR;
    return RES_OK;
}

DRESULT disk_write(BYTE pdrv, const BYTE *buff, LBA_t sector, UINT count)
{
    if (pdrv || !g_img) return RES_ERROR;
    if (fseek(g_img, (long)sector * 512, SEEK_SET) != 0) return RES_ERROR;
    if (fwrite(buff, 512, count, g_img) != count) return RES_ERROR;
    fflush(g_img);
    return RES_OK;
}

DRESULT disk_ioctl(BYTE pdrv, BYTE cmd, void *buff)
{
    (void)pdrv;
    switch (cmd) {
    case CTRL_SYNC: return g_fail_sync || fflush(g_img) != 0 ? RES_ERROR : RES_OK;
    case GET_SECTOR_COUNT:
        *(LBA_t *)buff = 64 * 1024 * 1024 / 512;
        return RES_OK;
    case GET_SECTOR_SIZE:
        *(WORD *)buff = 512;
        return RES_OK;
    case GET_BLOCK_SIZE:
        *(DWORD *)buff = 1;
        return RES_OK;
    default:
        return RES_PARERR;
    }
}

enum { SECTOR = 2048, PACKET = 32, NOMINAL = 4096, FORMATTED = 3072 };
static const char disc_path[] = "/discs/PACKET.CDR";
static const char sidecar_path[] = "/discs/PACKET.CDR.meta";
static uint8_t packet[PACKET * SECTOR], actual[PACKET * SECTOR];
static const uint8_t zeros[PACKET * SECTOR];

static void check_formatted(uint32_t data_lba)
{
    const media_status_t *m = media_get();
    assert(media_is_formatted() && m->complete && !m->session_open && !m->blank);
    assert(m->capacity_lba == FORMATTED && m->nominal_lba == NOMINAL);
    assert(m->data_lba == data_lba && m->nwa == data_lba);
}

static void check_blank(void)
{
    const media_status_t *m = media_get();
    assert(m->present && m->blank && !m->formatted && !m->complete && !m->session_open);
    assert(m->capacity_lba == NOMINAL && m->nominal_lba == NOMINAL);
    assert(m->data_lba == 0 && m->nwa == 0 && m->track_start == 0);
    assert(media_can_write(NOMINAL - 1, 1));
}

static cdrw_meta_t read_sidecar(void)
{
    FIL file;
    UINT count;
    cdrw_meta_t meta;
    assert(f_open(&file, sidecar_path, FA_READ) == FR_OK);
    assert(f_read(&file, &meta, sizeof(meta), &count) == FR_OK && count == sizeof(meta));
    assert(f_close(&file) == FR_OK);
    assert(meta.crc == util_crc32(&meta, offsetof(cdrw_meta_t, crc)));
    return meta;
}

static void write_legacy_sidecar(cdrw_meta_t meta)
{
    FIL file;
    UINT count;
    meta.crc = util_crc32(&meta, offsetof(cdrw_meta_t, crc));
    assert(f_open(&file, sidecar_path, FA_WRITE) == FR_OK);
    assert(f_write(&file, &meta, sizeof(meta), &count) == FR_OK && count == sizeof(meta));
    assert(f_close(&file) == FR_OK);
}

static bool write_sectors(uint32_t start, const uint8_t *data, uint16_t count, uint32_t size)
{
    uint8_t write[SCSI_CDB_MAX] = {0x2A}; /* WRITE(10) */
    util_put_be32(write + 2, start);
    util_put_be16(write + 7, count);
    uint32_t lba, blocks, sector_size;
    bool discard;
    if (!scsi_write_params(write, count * size, &lba, &blocks, &sector_size, &discard))
        return false;
    assert(!discard && lba == start && blocks == count && sector_size == size);
    return scsi_write_data(lba, data, blocks, sector_size);
}

static bool write_blocks(uint32_t start, const uint8_t *data, uint16_t count)
{
    return write_sectors(start, data, count, SECTOR);
}

static void read_blocks(uint32_t start, uint8_t *data, uint16_t count)
{
    uint8_t read[SCSI_CDB_MAX] = {0x28}; /* READ(10) */
    util_put_be32(read + 2, start);
    util_put_be16(read + 7, count);
    uint32_t lba, blocks;
    assert(scsi_read_params(read, &lba, &blocks));
    assert(lba == start && blocks == count && media_read_blocks(lba, data, blocks));
}

static void write_packet(uint32_t packet_lba)
{
    assert(write_blocks(packet_lba, packet, PACKET));
}

static void test_packet_media(void)
{
    const uint8_t tur[SCSI_CDB_MAX] = {0};
    const uint8_t blank[SCSI_CDB_MAX] = {0xA1, 1};
    const uint8_t format[SCSI_CDB_MAX] = {0x04, 0x11};
    uint8_t descriptor[12] = {0, 2, 0, 8, 0, 0, 0, 0, 0x40, 0, 0, PACKET};
    util_put_be32(descriptor + 4, FORMATTED);
    const uint8_t reserve[SCSI_CDB_MAX] = {0x53, [8] = PACKET};
    const uint8_t sync[SCSI_CDB_MAX] = {0x35};
    const uint8_t close_session[SCSI_CDB_MAX] = {0x5B, 0, 2};
    const uint8_t finalize[SCSI_CDB_MAX] = {0x5B, 0, 3};

    assert(storage_init() && media_init());
    scsi_init();
    assert(media_create_blank(disc_path, NOMINAL));
    check_blank();

    /* Quick format clears only the edges. Seed old interior data immediately
       after the packet we will write, to exercise reads across data_lba. */
    memset(packet, 0xDE, sizeof(packet));
    assert(write_blocks(1024 + PACKET, packet, PACKET));
    assert(scsi_in_command(blank, NULL, 0) == 0);
    check_blank();
    assert(scsi_in_command(tur, NULL, 0) == 0); /* non-IMMED blank already finished */
    assert(scsi_out_command(format, descriptor, sizeof(descriptor)) == 0);
    assert(media_operation() == MEDIA_FORMATTING && !media_can_write(0, 1));
    assert(scsi_in_command(tur, NULL, 0) < 0 && scsi_get_sense()->ascq == 0x04);
    assert(!media_eject() && !media_reload());
    uint8_t sense[18];
    const uint8_t request_sense[SCSI_CDB_MAX] = {0x03, [4] = 18};
    assert(scsi_in_command(request_sense, sense, sizeof(sense)) == 18);
    assert(sense[2] == 2 && sense[13] == 4 && sense[15] == 0x80 && util_be16(sense + 16) == 0);
    scsi_task(); /* one real SD chunk, USB can service the next poll */
    assert(scsi_in_command(request_sense, sense, sizeof(sense)) == 18);
    assert(sense[2] == 2 && sense[13] == 4 && sense[15] == 0x80 && util_be16(sense + 16) > 0);
    assert(media_operation() == MEDIA_FORMATTING && !media_get()->formatted);
    assert(!write_blocks(32, packet, PACKET) && scsi_get_sense()->key == 2);
    assert(scsi_in_command(blank, NULL, 0) < 0 && scsi_get_sense()->ascq == 0x04);
    for (int i = 0; i < 1024 && media_operation() == MEDIA_FORMATTING; i++) scsi_task();
    assert(media_operation() == MEDIA_IDLE && scsi_in_command(tur, NULL, 0) == 0);
    assert(scsi_in_command(request_sense, sense, sizeof(sense)) == 18 && !sense[2] && !sense[15]);
    check_formatted(0);
    assert(media_reload());
    check_formatted(0);
    memset(actual, 0xAD, sizeof(actual));
    assert(media_read_blocks(1024 + PACKET, actual, PACKET));
    assert(memcmp(actual, zeros, sizeof(actual)) == 0);
    assert(!media_can_write(FORMATTED, 1) && !media_can_write(FORMATTED - 1, 2));
    assert(!media_read_blocks(FORMATTED, actual, 1));
    assert(scsi_in_command(reserve, NULL, 0) == 0);
    check_formatted(0);

    memset(packet, 0x11, sizeof(packet));
    write_packet(1024);
    write_packet(32);
    memset(packet, 0xA5, sizeof(packet));
    write_packet(1024);
    check_formatted(1024 + PACKET);
    assert(media_read_blocks(1024 + PACKET - 1, actual, 2));
    assert(memcmp(actual, packet, SECTOR) == 0);
    assert(memcmp(actual + SECTOR, zeros, SECTOR) == 0);
    assert(scsi_in_command(sync, NULL, 0) == 0);
    cdrw_meta_t meta = read_sidecar();
    assert(meta.flags == (CDRW_META_FLAG_FORMATTED | CDRW_META_FLAG_COMPLETE));
    assert(meta.capacity_lba == FORMATTED && meta.data_lba == 1024 + PACKET);
    assert(scsi_in_command(close_session, NULL, 0) == 0);

    media_shutdown();
    storage_deinit();
    assert(storage_init() && media_init() && media_load(disc_path));
    check_formatted(1024 + PACKET);
    assert(media_read_blocks(1024, actual, PACKET));
    assert(memcmp(actual, packet, sizeof(packet)) == 0);
    memset(packet, 0x11, sizeof(packet));
    assert(media_read_blocks(32, actual, PACKET));
    assert(memcmp(actual, packet, sizeof(packet)) == 0);

    assert(media_eject());
    meta.flags = CDRW_META_FLAG_FORMATTED | CDRW_META_FLAG_SESSION_OPEN;
    write_legacy_sidecar(meta);
    assert(media_reload());
    check_formatted(1024 + PACKET);
    assert(read_sidecar().flags == (CDRW_META_FLAG_FORMATTED | CDRW_META_FLAG_COMPLETE));

    const uint8_t blank_immed[SCSI_CDB_MAX] = {0xA1, 0x11};
    assert(scsi_in_command(blank_immed, NULL, 0) == 0 && media_operation() == MEDIA_ERASING);
    assert(scsi_in_command(tur, NULL, 0) < 0 && scsi_get_sense()->ascq == 0x07);
    for (int i = 0; i < 1024 && media_operation() == MEDIA_ERASING; i++) scsi_task();
    assert(media_operation() == MEDIA_IDLE && scsi_in_command(tur, NULL, 0) == 0);
    check_blank();
    assert(media_reload());
    check_blank();
    assert(media_read_blocks(1024, actual, PACKET));
    assert(memcmp(actual, zeros, sizeof(actual)) == 0);

    /* Old BLANK sidecars kept the reduced formatted capacity. */
    assert(media_eject());
    meta = read_sidecar();
    meta.capacity_lba = FORMATTED;
    write_legacy_sidecar(meta);
    assert(media_reload());
    check_blank();
    assert(read_sidecar().capacity_lba == NOMINAL);

    assert(media_create_blank("/discs/OTHER.CDR", NOMINAL));
    assert(media_format() && media_operation() == MEDIA_IDLE);
    assert(media_load(disc_path));
    check_blank();

    /* An IMMED acknowledgment precedes disk I/O. A failed final sync must
       remain observable to TUR and must not deliver a successful change. */
    assert(scsi_out_command(format, descriptor, sizeof(descriptor)) == 0);
    g_fail_sync = true;
    for (int i = 0; i < 1024 && media_operation() == MEDIA_FORMATTING; i++) scsi_task();
    assert(media_operation() == MEDIA_FORMAT_ERROR);
    assert(scsi_in_command(tur, NULL, 0) < 0 && scsi_get_sense()->key == 3 && scsi_get_sense()->asc == 0x31);
    const uint8_t event[SCSI_CDB_MAX] = {0x4A, 1, 0, 0, 0x5A, 0, 0, 0, 8};
    uint8_t response[8];
    assert(scsi_in_command(event, response, sizeof(response)) == 8 && response[4] == 0);
    g_fail_sync = false;
    assert((read_sidecar().flags & CDRW_META_FLAG_REINITIALIZE) != 0);
    media_shutdown();
    storage_deinit();
    assert(storage_init() && media_init() && media_load(disc_path));
    assert(media_operation() == MEDIA_FORMAT_ERROR && !media_can_write(0, 1));
    assert(scsi_in_command(blank, NULL, 0) == 0 && media_operation() == MEDIA_IDLE);
    assert(scsi_in_command(tur, NULL, 0) == 0);
    check_blank();
    assert(media_eject() && media_reload());

    /* A blank disc still enters the ordinary sequential recording path. */
    assert(scsi_in_command(reserve, NULL, 0) == 0 && media_reload());
    assert(media_get()->session_open && media_get()->data_lba == 0);
    write_packet(0);
    assert(!media_get()->formatted && !media_get()->complete && media_get()->session_open);
    assert(scsi_in_command(sync, NULL, 0) == 0);
    assert(scsi_in_command(finalize, NULL, 0) == 0 && media_reload());
    assert(media_get()->complete && !media_get()->session_open && media_get()->data_lba == PACKET);
    media_shutdown();
    storage_deinit();
    puts("media: formatted packet write, sync, reload, blank and work-based ready/busy passed");
}

static void track_info(uint32_t track, uint8_t info[48])
{
    uint8_t cdb[SCSI_CDB_MAX] = {0x52, 1, [8] = 48}; /* address by track number */
    util_put_be32(cdb + 2, track);
    assert(scsi_in_command(cdb, info, 48) >= 32);
}

static void check_closed_track(uint8_t track, uint32_t start, uint32_t end)
{
    uint8_t info[48];
    track_info(track, info);
    assert(info[2] == track && info[3] == track);
    assert((info[7] & 3) == 2); /* LRA valid, NWA invalid */
    assert(util_be32(info + 8) == start && util_be32(info + 16) == 0);
    assert(util_be32(info + 24) == end - start && util_be32(info + 28) == end - 1);
}

static uint32_t check_next_track(uint8_t track, uint32_t end)
{
    uint8_t info[48];
    for (unsigned i = 0; i < 2; i++) {
        track_info(i ? 0xFF : track, info);
        assert(info[2] == track && info[3] == track && (info[7] & 1));
        assert(util_be32(info + 8) == end && util_be32(info + 12) == end);
        assert(util_be32(info + 16) == NOMINAL - end);
    }
    return util_be32(info + 12);
}

static uint32_t latest_session(uint8_t session)
{
    const uint8_t toc[SCSI_CDB_MAX] = {0x43, 0, 1, [8] = 12};
    uint8_t info[12];
    assert(scsi_in_command(toc, info, sizeof(info)) == sizeof(info));
    assert(util_be16(info) == 10 && info[2] == 1 && info[3] == session && info[6] == session);
    return util_be32(info + 8);
}

/* Read or write each source sector through the same SCSI/media entry points as USB. */
static uint32_t transfer_session(FILE *source, uint32_t start, bool verify)
{
    uint32_t lba = start;
    rewind(source);
    size_t bytes;
    while ((bytes = fread(packet, 1, sizeof(packet), source)) != 0) {
        assert(bytes % SECTOR == 0);
        uint16_t blocks = (uint16_t)(bytes / SECTOR);
        assert(lba + blocks <= NOMINAL);
        if (verify) {
            read_blocks(lba, actual, blocks);
            assert(memcmp(packet, actual, bytes) == 0);
        } else {
            assert(write_blocks(lba, packet, blocks));
        }
        lba += blocks;
    }
    assert(!ferror(source) && lba > start);
    return lba;
}

/* Both generated files fit in one sector and share a single-sector root directory. */
static void check_iso_file(const uint8_t *dir, size_t dir_size, const char *name,
                           const char *source_path, uint32_t start, uint32_t end)
{
    for (size_t offset = 0; offset < dir_size && dir[offset]; offset += dir[offset]) {
        const uint8_t *record = dir + offset;
        assert(record[0] >= 34 && record[0] <= dir_size - offset);
        assert(33u + record[32] <= record[0]);
        if (record[32] != strlen(name) || memcmp(record + 33, name, record[32]) != 0) continue;
        uint32_t extent = util_be32(record + 6);
        uint32_t size = util_be32(record + 14);
        assert(extent >= start && extent < end && size > 0 && size <= SECTOR);
        read_blocks(extent, actual, 1);
        FILE *expected = fopen(source_path, "rb");
        assert(expected && fread(packet, 1, size, expected) == size);
        assert(fgetc(expected) == EOF && !ferror(expected));
        assert(fclose(expected) == 0 && memcmp(packet, actual, size) == 0);
        return;
    }
    fprintf(stderr, "missing ISO file %s\n", name);
    abort();
}

static void check_iso_session(uint32_t session, uint32_t end, const char *old_file,
                              const char *new_file)
{
    read_blocks(session + 16, actual, 1);
    assert(actual[0] == 1 && memcmp(actual + 1, "CD001", 5) == 0);
    const uint8_t *root_record = actual + 156;
    uint32_t root = util_be32(root_record + 6);
    uint32_t size = util_be32(root_record + 14);
    assert(root >= session && root < end && size > 0 && size <= SECTOR);
    uint8_t dir[SECTOR];
    read_blocks(root, dir, 1);
    check_iso_file(dir, size, "OLD.TXT;1", old_file, 0, session);
    check_iso_file(dir, size, "NEW.TXT;1", new_file, session, end);
}

static void test_mastered(FILE *first, FILE *second, const char *old_file, const char *new_file)
{
    const char *path = "/discs/MASTERED.CDR";
    const uint8_t close_session[SCSI_CDB_MAX] = {0x5B, 0, 2};
    const uint8_t finalize[SCSI_CDB_MAX] = {0x5B, 0, 3};
    const uint8_t disc_info[SCSI_CDB_MAX] = {0x51, [8] = 48};
    const uint8_t format[SCSI_CDB_MAX] = {0x04};
    uint8_t info[48];
    assert(storage_init() && media_init());
    scsi_init();
    assert(media_create_blank(path, NOMINAL));
    const media_status_t *m = media_get();
    assert(m->blank && m->session_count == 0);
    if (old_file) {
        /* An ISO mastering host explicitly enables TAO multisession before writing. */
        const uint8_t sense[SCSI_CDB_MAX] = {0x5A, 0, 5, [8] = 60};
        const uint8_t select[SCSI_CDB_MAX] = {0x55, 0x10, [8] = 60};
        uint8_t page[60];
        assert(scsi_in_command(sense, page, sizeof(page)) == sizeof(page));
        memset(page, 0, 8); /* MODE SELECT parameter header */
        page[10] = 0x41;
        page[11] = 0xC4;
        assert(scsi_out_command(select, page, sizeof(page)) == 0);
    }

    uint32_t first_end = transfer_session(first, 0, false);
    assert(scsi_in_command(close_session, NULL, 0) == 0 && media_reload());
    assert(!m->blank && !m->complete && !m->session_open && m->session_count == 1);
    assert(m->session_starts[0] == 0 && m->data_lba == first_end && m->nwa == first_end);
    assert(scsi_in_command(disc_info, info, sizeof(info)) >= 7);
    assert((info[2] & 0x0F) == 1); /* incomplete disc, next session empty */
    assert(info[4] == 2 && info[5] == 2 && info[6] == 2);
    assert(scsi_in_command(close_session, NULL, 0) == 0 && m->session_count == 1);
    check_closed_track(1, 0, first_end);
    uint32_t next = check_next_track(2, first_end);
    assert(latest_session(1) == 0);

    memset(packet, 0xAD, sizeof(packet));
    assert(!write_blocks(0, packet, 1));
    assert(!write_blocks(first_end - 1, packet, 2)); /* straddles the closed boundary */
    if (old_file) {
        uint8_t reserve[SCSI_CDB_MAX] = {0x53}; /* reserve the second ISO track at the NWA */
        assert(fseek(second, 0, SEEK_END) == 0);
        long bytes = ftell(second);
        assert(bytes > 0 && bytes % SECTOR == 0 && bytes / SECTOR <= NOMINAL - next);
        util_put_be32(reserve + 5, (uint32_t)(bytes / SECTOR));
        assert(scsi_in_command(reserve, NULL, 0) == 0 && media_reload());
        assert(m->session_open && m->session_count == 2 && m->nwa == next);
        assert(latest_session(1) == 0); /* an empty reservation has no TOC entry */
    }
    uint32_t end = transfer_session(second, next, false);
    assert(m->session_open && latest_session(1) == 0);
    assert(!write_blocks(first_end - 1, packet, 2));
    assert(scsi_in_command(close_session, NULL, 0) == 0);
    assert(scsi_in_command(close_session, NULL, 0) == 0);

    media_shutdown();
    storage_deinit();
    assert(storage_init() && media_init() && media_load(path));
    scsi_init();
    assert(!m->complete && !m->session_open && m->session_count == 2);
    assert(m->session_starts[0] == 0 && m->session_starts[1] == next);
    assert(m->data_lba == end && m->nwa == end);
    check_closed_track(1, 0, next);
    check_closed_track(2, next, end);
    check_next_track(3, end);
    uint32_t latest = latest_session(2);
    assert(latest == next);
    assert(transfer_session(first, 0, true) == next);
    assert(transfer_session(second, latest, true) == end);
    if (old_file) {
        check_iso_session(latest, end, old_file, new_file);
        printf("ISO: TOC session 2 at LBA %u, OLD.TXT and NEW.TXT match source files\n", latest);
    }

    assert(scsi_in_command(finalize, NULL, 0) == 0);
    assert(scsi_in_command(finalize, NULL, 0) == 0 && media_reload());
    assert(m->complete && !m->session_open && m->session_count == 2);
    assert(latest_session(2) == latest && !write_blocks(end, packet, 1));

    assert(scsi_in_command(format, NULL, 0) == 0 && media_reload());
    assert(m->formatted && m->session_count == 1 && m->session_starts[0] == 0);
    assert(m->data_lba == 0 && m->nwa == 0);
    track_info(1, info);
    assert((info[6] & 0x30) == 0x30 && util_be32(info + 20) == PACKET);
    read_blocks(latest, actual, 1);
    assert(memcmp(actual, zeros, SECTOR) == 0);
    write_packet(0); /* the previous first track is writable again */
    assert(scsi_in_command(close_session, NULL, 0) == 0 && m->session_count == 1);
    media_shutdown();
    storage_deinit();
    puts("media: Mastered append, reload, TOC, finalize and format reset passed");
}

static int32_t select_write_page(uint8_t type, uint8_t track, uint8_t block, uint8_t format)
{
    const uint8_t cdb[SCSI_CDB_MAX] = {0x55, 0x10, [8] = 60};
    uint8_t page[60] = {[8] = 5, 50, type, track, block, [16] = format, [21] = 32, [23] = 150};
    return scsi_out_command(cdb, page, sizeof(page));
}

static bool read_cd(uint32_t start, uint8_t count, uint8_t expected)
{
    uint8_t cdb[SCSI_CDB_MAX] = {0xBE, expected << 2, [8] = count, 0x10};
    uint32_t lba, blocks;
    util_put_be32(cdb + 2, start);
    return scsi_read_params(cdb, &lba, &blocks);
}

static void check_track_mode(uint8_t track, uint32_t start, bool xa)
{
    uint8_t header[SCSI_CDB_MAX] = {0x44, [8] = 8};
    util_put_be32(header + 2, start);
    uint8_t info[64];
    track_info(track, info);
    assert((info[6] & 15) == (xa ? 2 : 1));
    assert(scsi_in_command(header, info, sizeof(info)) == 8);
    assert(info[0] == (xa ? 2 : 1) && util_be32(info + 4) == start);
    assert(read_cd(start, 1, xa ? 4 : 2) && !read_cd(start, 1, xa ? 2 : 4));
    assert(scsi_get_sense()->key == 5 && scsi_get_sense()->asc == 0x64);
    uint8_t toc[SCSI_CDB_MAX] = {0x43, 0, 2, [6] = track, [8] = sizeof(info)};
    assert(scsi_in_command(toc, info, sizeof(info)) >= 48);
    assert(info[4] == track && info[7] == 0xA0 && info[13] == (xa ? 0x20 : 0));
    assert(info[18] == 0xA1 && info[24] == 0);
}

static void test_xa_sessions(void)
{
    const uint8_t close[SCSI_CDB_MAX] = {0x5B, 0, 2};
    const uint8_t reserve[SCSI_CDB_MAX] = {0x53, [8] = 1};
    assert(storage_init() && media_init());
    scsi_init();
    assert(media_create_blank("/discs/XA.CDR", 128));
    FATFS *fs;
    DWORD free_clusters;
    assert(f_getfree("", &free_clusters, &fs) == FR_OK);
    uint8_t fat[SECTOR];
    assert(disk_read(0, fat, fs->volbase, sizeof(fat) / 512) == RES_OK);
    assert(fat[510] == 0x55 && fat[511] == 0xAA);

    /* One XA track alone must already use v4. Switch back to Mode 1 while
     * it is still open, then close and reload with default drive settings. */
    assert(select_write_page(0x41, 0xC4, 10, 0x20) == 0);
    assert(scsi_in_command(reserve, NULL, 0) == 0 && media_reload());
    assert(write_blocks(0, fat, 1));
    assert(select_write_page(0x41, 0xC4, 8, 0) == 0);
    assert(!write_blocks(1, fat, 1) && media_get()->nwa == 1);
    assert(scsi_in_command(close, NULL, 0) == 0 && media_eject() && media_reload());
    scsi_init();
    check_track_mode(1, 0, true);
    read_blocks(0, actual, 1);
    assert(!memcmp(actual, fat, SECTOR));
    assert(media_blank());

    /* Reproduce the Windows append sequence, then fill the entire sidecar. */
    for (unsigned i = 0; i < MEDIA_MAX_SESSIONS; ++i) {
        bool xa = i % 2 != 0;
        assert(select_write_page(0x41, 0xC4, xa ? 10 : 8, xa ? 0x20 : 0) == 0);
        if (i == 1) assert(scsi_in_command(reserve, NULL, 0) == 0);
        assert(write_blocks(i, xa ? fat : zeros, 1));
        assert(scsi_in_command(close, NULL, 0) == 0);
    }
    assert(!write_blocks(99, fat, 1) && media_reload());
    scsi_init();
    for (unsigned i = 0; i < MEDIA_MAX_SESSIONS; ++i) {
        bool xa = i % 2 != 0;
        check_track_mode(i + 1, i, xa);
        read_blocks(i, actual, 1);
        assert(!memcmp(actual, xa ? fat : zeros, SECTOR));
    }
    assert(read_cd(0, 2, 0) && !read_cd(0, 2, 2) && !read_cd(1, 2, 4));
    media_shutdown();
    storage_deinit();
    puts("media: single XA and 99 alternating tracks retain FAT payload, header and TOC after reload");
}

static void test_legacy_modes(void)
{
    const char *path = "/discs/LEGACY.CDR";
    assert(storage_init() && media_init() && media_create_blank(path, 128));
    scsi_init();
    assert(select_write_page(0x41, 0xC4, 10, 0x20) == 0);
    assert(write_blocks(0, packet, 2) && media_eject());
    for (unsigned version = 1; version <= 3; ++version) {
        cdrw_meta_t meta = {0};
        memcpy(meta.magic, CDRW_META_MAGIC, 8);
        meta.version = version;
        meta.flags = CDRW_META_FLAG_COMPLETE;
        meta.capacity_lba = 128;
        meta.data_lba = meta.nwa = 2;
        meta.track_start = version == 3 ? 1 : 0;
        meta.reserved[0] = version == 3 ? 2 : 0;
        uint32_t entries[2] = {0, 1};
        uint8_t raw[sizeof(meta) + sizeof(entries)];
        size_t len = offsetof(cdrw_meta_t, crc);
        memcpy(raw, &meta, len);
        if (version == 3) {
            memcpy(raw + len, entries, sizeof(entries));
            len += sizeof(entries);
        }
        uint32_t crc = util_crc32(raw, len);
        memcpy(raw + len, &crc, sizeof(crc));
        FIL f;
        UINT bw;
        assert(f_open(&f, "/discs/LEGACY.CDR.meta", FA_CREATE_ALWAYS | FA_WRITE) == FR_OK);
        assert(f_write(&f, raw, len + 4, &bw) == FR_OK && bw == len + 4 && f_close(&f) == FR_OK);
        assert(media_reload()); /* selected XA page and existing user bytes cannot identify an old XA track */
        check_track_mode(1, 0, false);
        if (version == 3) check_track_mode(2, 1, false);
        assert(media_eject());
    }
    media_shutdown();
    storage_deinit();
}

static void test_raw_frames(void)
{
    const uint8_t close[SCSI_CDB_MAX] = {0x5B, 0, 2};
    const uint16_t sizes[] = {2352, 2368, 2448, 2056, 2332, 2336};
    assert(storage_init() && media_init());
    assert(media_create_blank("/discs/RAW.CDR", 128));
    uint32_t lba = 0;
    for (unsigned i = 0; i < sizeof(sizes) / sizeof(*sizes); ++i) {
        uint32_t size = sizes[i];
        bool full = size >= 2352;
        for (unsigned mode = full ? 1 : 2; mode <= 2; ++mode) {
            bool xa = mode == 2;
            scsi_init(); /* import a self-describing frame without a selected write page */
            memset(packet, 0, size);
            uint8_t *body = packet;
            if (full) {
                memset(packet + 1, 0xFF, 10);
                packet[15] = mode;
                body += 16;
            }
            if (xa) {
                const uint8_t sub[] = {1, 2, 8, 0, 1, 2, 8, 0};
                memcpy(body, sub, sizeof(sub));
                body += 8;
            }
            for (size_t k = 0; k < SECTOR; ++k) body[k] = (uint8_t)(k + mode + i);
            memcpy(packet + size, packet, size);
            if (full) {
                assert(select_write_page(0x41, 0xC4, xa ? 8 : 10, xa ? 0 : 0x20) == 0);
                assert(!write_sectors(lba, packet, 1, size)); /* good frame, wrong selected track type */
                scsi_init();
                packet[size + 1] = 0; /* second block has no sync */
                assert(!write_sectors(lba, packet, 2, size));
                packet[size + 1] = 0xFF;
                packet[size + 15] = 0x22; /* invalid header mode, not an XA flag */
                assert(!write_sectors(lba, packet, 2, size));
            }
            if (xa) {
                memcpy(packet + size, packet, size);
                uint8_t *sub = packet + size + (full ? 16 : 0);
                sub[6] ^= 1;
                assert(!write_sectors(lba, packet, 2, size));
                sub[2] = sub[6] = 0x28; /* genuine Form 2 submode */
                assert(!write_sectors(lba, packet, 2, size));
            }
            assert(scsi_get_sense()->key == 5 && scsi_get_sense()->asc == 0x64);
            assert(!media_get()->session_open && media_get()->nwa == lba);
            if (size == 2056) {
                assert(select_write_page(0x41, 0xC4, 11, 0x20) == 0);
                assert(!write_sectors(lba, packet, 1, 2048));
            }
            assert(write_sectors(lba, packet, 1, size));
            assert(scsi_in_command(close, NULL, 0) == 0 && media_reload());
            check_track_mode(lba + 1, lba, xa);
            read_blocks(lba, actual, 1);
            assert(!memcmp(actual, body, SECTOR));
            ++lba;
        }
    }
    assert(!write_sectors(lba, packet, 1, 2324));
    assert(media_format());
    assert(select_write_page(0x41, 0xC4, 10, 0x20) == 0);
    assert(!write_blocks(0, packet, 1) && media_get()->data_lba == 0);
    assert(scsi_get_sense()->key == 5 && scsi_get_sense()->asc == 0x64);
    media_shutdown();
    storage_deinit();
    puts("media: validated Mode 1 and XA frame imports, offsets and malformed second-sector failures passed");
}

static FILE *pattern_session(unsigned blocks, uint8_t seed)
{
    FILE *source = tmpfile();
    assert(source);
    for (unsigned i = 0; i < blocks; i++) {
        memset(packet, seed + i, SECTOR);
        assert(fwrite(packet, 1, SECTOR, source) == SECTOR);
    }
    return source;
}

static void test_pattern_sessions(void)
{
    FILE *first = pattern_session(PACKET + 3, 0x25);
    FILE *second = pattern_session(PACKET - 1, 0x80);
    test_mastered(first, second, NULL, NULL);
    fclose(first);
    fclose(second);
    test_xa_sessions();
    test_raw_frames();
    test_legacy_modes();
}

int main(int argc, char **argv)
{
    bool iso_fixture = argc == 6 && strcmp(argv[1], "--iso") == 0;
    if (argc == 1 || iso_fixture) {
        /* Keep the media regression runnable without external FAT utilities. */
        g_img = tmpfile();
        assert(g_img && fseek(g_img, 64 * 1024 * 1024 - 1, SEEK_SET) == 0);
        assert(fputc(0, g_img) != EOF);
        const MKFS_PARM options = {.fmt = FM_FAT32, .au_size = 512};
        BYTE work[4096];
        assert(f_mkfs("", &options, work, sizeof(work)) == FR_OK);
        if (iso_fixture) {
            FILE *first = fopen(argv[2], "rb");
            FILE *second = fopen(argv[3], "rb");
            assert(first && second);
            test_mastered(first, second, argv[4], argv[5]);
            fclose(first);
            fclose(second);
        } else {
            test_packet_media();
            test_pattern_sessions();
        }
        fclose(g_img);
        return 0;
    }
    if (argc != 2) {
        fprintf(stderr, "usage: %s [fat-image | --iso first.iso second.iso OLD.TXT NEW.TXT]\n", argv[0]);
        return 2;
    }
    g_img = fopen(argv[1], "r+b");
    if (!g_img) {
        perror("open");
        return 2;
    }
    FATFS fs;
    FRESULT fr = f_mount(&fs, "", 1);
    if (fr != FR_OK) {
        fprintf(stderr, "f_mount failed: %d\n", fr);
        return 1;
    }
    printf("mounted, fat type %d, %lu free clusters\n", fs.fs_type,
           (unsigned long)fs.free_clst);

    DIR d;
    FILINFO fi;
    fr = f_opendir(&d, "/");
    if (fr != FR_OK) {
        fprintf(stderr, "opendir failed: %d\n", fr);
        return 1;
    }
    while (f_readdir(&d, &fi) == FR_OK && fi.fname[0]) {
        printf("  %c %8lu %s\n", (fi.fattrib & AM_DIR) ? 'd' : '-',
               (unsigned long)fi.fsize, fi.fname);
    }
    f_closedir(&d);

    FIL f;
    UINT br = 0;
    char buf[64] = {0};
    fr = f_open(&f, "/HELLO.TXT", FA_READ);
    if (fr == FR_OK) {
        f_read(&f, buf, sizeof(buf) - 1, &br);
        f_close(&f);
        printf("hello.txt (%u): %s", br, buf);
    } else {
        printf("hello.txt not found (%d)\n", fr);
    }

    fr = f_open(&f, "/PREALLOC.BIN", FA_CREATE_ALWAYS | FA_READ | FA_WRITE);
    if (fr == FR_OK) {
        fr = f_expand(&f, 4 * 1024 * 1024, 0);
        f_close(&f);
        printf("f_expand 4MiB: %d size=%lu\n", fr,
               (unsigned long)fi.fsize);
    } else {
        printf("create prealloc failed: %d\n", fr);
    }
    f_unmount("");
    test_packet_media();
    test_pattern_sessions();
    fclose(g_img);
    return 0;
}
