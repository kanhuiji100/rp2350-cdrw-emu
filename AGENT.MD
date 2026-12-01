# AGENT.MD — RP2350 USB CD-RW emulator

Developer entry point. Read this, then `TODO.MD`, `README.md`, and the docs in `docs/`.

## Project identity

- **Positioning:** plug-and-play, low-cost, USB 1.1 CD-RW emulator.
- **Hardware:** Raspberry Pi Pico 2 / RP2350A, microSD over SPI, optional SSD1306 OLED and EC11 encoder. No host daemon.
- **Host view:** SCSI MMC optical drive (`PDT=5`); CD-ROM for `.ISO`, CD-RW for `.CDR`.
- **Current release:** `v1.2.1-explorer.3`.
- **Sibling project:** `pi3b-cdrw-emu` — USB 2.0 HS CD/DVD/BD emulator. This project intentionally does not implement DVD/BD, USB 2.0, or FunctionFS.

## Build and test

```bash
bash tests/run.sh           # host regression: SCSI, BOT, tool, FatFs + real ISO sessions
./tools/build.sh            # cross-compile; updates dist/<version>.uf2 and dist/SHA256SUMS
./tools/flash.sh [uf2]      # picotool, or copy to a mounted RPI-RP2 volume
```

Debian dependencies:

```bash
sudo apt install build-essential cmake ninja-build git \
  gcc-arm-none-eabi libnewlib-arm-none-eabi \
  libstdc++-arm-none-eabi-newlib python3 xorriso dosfstools mtools
```

Pico SDK 2.1.1 and TinyUSB are vendored under `third_party/`.

## Architecture

```
host -> TinyUSB BOT -> src/usb_cdrom.c
     -> src/scsi.c  (MMC subset, sense, capabilities)
     -> src/media.c (media state, sessions, format/erase, 2048-byte sectors)
     -> src/storage.c / third_party/fatfs -> src/sd_spi.c
     -> src/oled.c / encoder.c / ui.c
```

`main.c` runs `tud_task(); scsi_task(); ui_task();`. `scsi_task()` advances an IMMED format/erase one 4 KiB chunk at a time.

| File | Responsibility |
|---|---|
| `src/usb_cdrom.c` | BOT/SCSI glue: CBW, IN/OUT phases, CSW, ZLP, failed-IN stall, reset recovery, read prefetch, write pipeline |
| `src/scsi.c` | MMC commands, sense, capabilities, TOC, track info, write page, cue sheet |
| `src/media.c` | image open/infer, session table, format/erase state machine, sector read/write |
| `src/media_meta.h` | sidecar layout v1–v4 and flags |
| `src/storage.c` | FatFs helpers, image creation, edge clearing in chunks |
| `src/ui.c` | OLED status/menu/confirm/SCSI debug |
| `tests/` | host SCSI, BOT, Python tool, FatFs/S ISO regressions |
| `docs/verification.md` | what has been verified, and what has not |

## Invariants and hard-won knowledge

1. **CD-RW only.** No DVD/BD profiles; USB 1.1 + SD cannot support them.
2. **INQUIRY `PDT=5`.** `A4h REPORT KEY` returns `00 06 00 00 25 ff 01 00`; a CHECK CONDITION here makes Windows reset the device.
3. **GET CONFIGURATION** answers RT=0 (all supported), RT=1 (current only), RT=2 (exactly one feature). Honor the CDB allocation length but declare the full response length in the header. Windows probes individual features, including absent ones (return an 8-byte header).
4. **GET EVENT STATUS** advertises class mask `0x5E`. During format/erase return Device Busy once, then No-Change (Windows re-polls immediately on nonzero events). After completion return Operational Change / Feature Change so `cdrom.sys` refreshes capability cache.
5. **FORMAT UNIT / BLANK are real background work.** With IMMED: return GOOD, then `scsi_task()` clears the image edges. TUR returns `2/04/04` (format) or `2/04/07` (erase); REQUEST SENSE carries progress (SKSV + 16-bit). No artificial delays. A failed/interrupted operation sets `REINITIALIZE` in the sidecar and requires a new format/erase.
6. **Disc Information:** blank 36 bytes; a closed appendable session shows `Disc Status=1`, `State of Last Session=0`, sessions including the empty next session; finalized shows `2/3`. Complete last session with incomplete disc (`1Dh`) is invalid MMC.
7. **TOC:** recorded sequential tracks use control `14h`; fixed-packet uses `15h`. Format 1 points at the last closed session. Format 2 Full TOC contains A0/A1/A2 per recorded session, plus B0 (next program) and C0 (first lead-in) while appendable.
8. **Track Info:** closed tracks report `LRA_V=1`, `NWA_V=0`, no free blocks and no NWA. The invisible/next track (`track 00FFh` or next session) reports NWA and free blocks. Fixed-packet track: 36 bytes, `B1/02`, 32 sectors/packet.
9. **CLOSE TRACK/SESSION:** function 2 defaults to appendable close. With an explicit TAO/SAO write page, multi-session bits `11b` keep the disc appendable, `00b/01b` finalize. Function 3 finalizes.
10. **Write page 05h** value/changeable masks must round-trip. Supported data block types: `08h` Mode 1/2048, `0Ah` XA Form 1/2048, `0Bh` XA Form 1/2056. Audio, Form 2, RAW write type, and mismatched session format are rejected. SAO accepts cdrecord/wodim's placeholder page followed by SEND CUE SHEET.
11. **Raw sector offsets:** 2352/2368/2448 validate sync + mode byte and take user data at offset 16 (Mode 1) or 24 (Mode 2/XA). 2056/2332/2336 validate the duplicated XA subheader and form bit. Never infer XA from `mode & 0x20`.
12. **Metadata** v1/v2 = 48-byte single-track; v3 = track start table; v4 = starts with high bit marking XA Form 1. Older layouts default to Mode 1. Keep track type, READ HEADER and Full TOC A0 consistent after reload.
13. **Speed:** one CLV value, 4× = 704 kB/s, consistent across mode page 2Ah, GET PERFORMANCE types 00h/03h, and ATIP. Do not advertise CAV or speeds the SD path cannot sustain.
14. **Capacity:** 358400 blocks nominal (700 MiB) for blank sequential media; 295264 blocks/32-sector packets for formatted fixed-packet media. READ FORMAT CAPACITIES: type 1 blank, type 3 no media/open-only, type 2 last closed lead-out; add `00h` before `10h` when formattable.
15. Do not commit `build/`, `build-host/`, `discs/`, captures, or signing secrets. Release UF2s may be force-added to `dist/`; `dist/SHA256SUMS` lists only the current release.

## Release procedure

1. Bump `CDRW_VERSION` in `src/version.h` (and `project(... VERSION ...)` in `CMakeLists.txt` when the numeric version changes).
2. `bash tests/run.sh` and `./tools/build.sh`.
3. Verify `sha256sum -c dist/SHA256SUMS` and `picotool info dist/<release>.uf2`.
4. Keep only the current release in `dist/`; older UF2s live in git history.
5. Update `README.md`, `docs/verification.md`, `docs/roadmap.md`, `TODO.MD`, and this file.
6. Commit; tag the release (e.g. `v1.2.1-explorer.3`); push branch and tag.

## Hardware testing

Windows procedure is in `README.md#windows`. Capture with USBPcap from before plug-in through the failing or successful step. `docs/verification.md` records which paths are hardware-verified and which are host-only. Prefer real captures over speculative protocol changes.

## Sibling sync

The Orange Pi project is the reference for shared CD-RW semantics. When changing shared behavior, update both and run both test suites. DVD/BD and FunctionFS stay in the Orange Pi project.

## Working style

- Run `bash tests/run.sh` after every SCSI/media change.
- Run `./tools/build.sh` before claiming firmware works.
- Prefer captures and real-device evidence over guessing.
- Keep the firmware small and USB-1.1-friendly; do not block the main loop.
- Never store Wi-Fi/GitHub tokens in the repo.
