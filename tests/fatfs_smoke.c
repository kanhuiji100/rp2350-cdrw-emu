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

static bool write_blocks(uint32_t start, const uint8_t *data, uint16_t count)
{
    uint8_t write[SCSI_CDB_MAX] = {0x2A}; /* WRITE(10) */
    util_put_be32(write + 2, start);
    util_put_be16(write + 7, count);
    uint32_t lba, blocks, sector_size;
    bool discard;
    if (!scsi_write_params(write, count * SECTOR, &lba, &blocks, &sector_size, &discard))
        return false;
    assert(!discard && lba == start && blocks == count && sector_size == SECTOR);
    return media_write_raw_blocks(lba, data, blocks, sector_size);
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
    assert(media_write_blocks(1024 + PACKET, packet, PACKET));
    assert(scsi_in_command(blank, NULL, 0) == 0);
    check_blank();
    assert(scsi_in_command(tur, NULL, 0) == 0); /* non-IMMED blank already finished */
    assert(scsi_out_command(format, descriptor, sizeof(descriptor)) == 0);
    assert(media_operation() == MEDIA_FORMATTING && !media_can_write(0, 1));
    assert(scsi_in_command(tur, NULL, 0) < 0 && scsi_get_sense()->ascq == 0x04);
    assert(!media_eject() && !media_reload());
    scsi_task(); /* one real SD chunk, USB can service the next poll */
    assert(media_operation() == MEDIA_FORMATTING && !media_get()->formatted);
    assert(!write_blocks(32, packet, PACKET) && scsi_get_sense()->key == 2);
    assert(scsi_in_command(blank, NULL, 0) < 0 && scsi_get_sense()->ascq == 0x04);
    for (int i = 0; i < 1024 && media_operation() == MEDIA_FORMATTING; i++) scsi_task();
    assert(media_operation() == MEDIA_IDLE && scsi_in_command(tur, NULL, 0) == 0);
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
    assert(!media_write_blocks(first_end - 1, packet, 2)); /* straddles the closed boundary */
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
