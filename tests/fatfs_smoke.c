/* Host-side media and FatFs tests against a real MBR/FAT32 image. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ff.h"
#include "diskio.h"
#include "media.h"
#include "media_meta.h"
#include "pico/time.h"
#include "scsi.h"
#include "sd_spi.h"
#include "storage.h"
#include "util.h"

static FILE *g_img;
static uint64_t g_now_us;

uint64_t time_us_64(void)
{
    return g_now_us;
}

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
    case CTRL_SYNC: fflush(g_img); return RES_OK;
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

static void write_packet(uint32_t packet_lba)
{
    uint8_t write[SCSI_CDB_MAX] = {0x2A}; /* WRITE(10) */
    util_put_be32(write + 2, packet_lba);
    util_put_be16(write + 7, PACKET);
    uint32_t lba, blocks, sector_size;
    bool discard;
    assert(scsi_write_params(write, sizeof(packet), &lba, &blocks, &sector_size, &discard));
    assert(!discard && lba == packet_lba && blocks == PACKET && sector_size == SECTOR);
    assert(media_write_raw_blocks(lba, packet, blocks, sector_size));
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
    g_now_us = 4294967000ull; /* 296 us before the 32-bit microsecond wrap */
    check_blank();
    assert(scsi_in_command(tur, NULL, 0) == 0);
    assert(scsi_out_command(format, descriptor, sizeof(descriptor)) == 0);
    check_formatted(0);
    assert(media_is_formatting() && !media_is_erasing());
    g_now_us += 599999000;
    assert(media_is_formatting());
    assert(scsi_in_command(tur, NULL, 0) < 0 && scsi_get_sense()->ascq == 0x04);
    g_now_us += 1000;
    assert(!media_is_formatting());
    assert(scsi_in_command(tur, NULL, 0) == 0);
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

    g_now_us = 8589934000ull; /* next 32-bit microsecond wrap */
    assert(scsi_in_command(blank, NULL, 0) == 0);
    check_blank();
    assert(media_is_erasing() && !media_is_formatting());
    g_now_us += 30999000;
    assert(media_is_erasing());
    assert(scsi_in_command(tur, NULL, 0) < 0 && scsi_get_sense()->ascq == 0x07);
    g_now_us += 1000;
    assert(!media_is_erasing());
    assert(scsi_in_command(tur, NULL, 0) == 0);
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
    assert(media_format());
    assert(media_is_formatting());
    assert(media_load(disc_path));
    check_blank();
    assert(!media_is_formatting());
    assert(media_blank() && media_is_erasing());
    assert(media_eject() && !media_is_erasing());
    assert(media_reload() && !media_is_erasing());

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
    puts("media: formatted packet write, sync, reload, blank and busy timers passed");
}

int main(int argc, char **argv)
{
    if (argc == 1) {
        /* Keep the media regression runnable without external FAT utilities. */
        g_img = tmpfile();
        assert(g_img && fseek(g_img, 64 * 1024 * 1024 - 1, SEEK_SET) == 0);
        assert(fputc(0, g_img) != EOF);
        const MKFS_PARM options = {.fmt = FM_FAT32, .au_size = 512};
        BYTE work[4096];
        assert(f_mkfs("", &options, work, sizeof(work)) == FR_OK);
        test_packet_media();
        fclose(g_img);
        return 0;
    }
    if (argc != 2) {
        fprintf(stderr, "usage: %s [image]\n", argv[0]);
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
    fclose(g_img);
    return 0;
}
