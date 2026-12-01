# AGENT.MD — RP2350 USB CD-RW emulator

This is the entry point for a new developer or an AI coding agent. Read
this, then `TODO.MD`, then `README.md` and `docs/`.

## Project identity

- **Positioning:** plug-and-play, low-cost, USB 1.1 CD-RW emulator.
- **Hardware:** Raspberry Pi Pico 2 / RP2350A, microSD over SPI, optional
  SSD1306 OLED and EC11 encoder. No host PC daemon needed.
- **Host view:** SCSI MMC optical drive (`PDT=5`), CD-ROM or CD-RW.
- **Sibling project:** `pi3b-cdrw-emu` — high-capacity, high-performance
  USB 2.0 CD/DVD/BD emulator. This project intentionally does **not**
  implement DVD/BD, USB 2.0 or FunctionFS.

## Build and test

```bash
# Host-side unit tests (no Pico required)
bash tests/run.sh

# Firmware (Pico SDK vendored in third_party/pico-sdk)
./tools/build.sh
# -> build/cdrw_emulator.uf2
# -> dist/cdrw_emulator_v1.2.1-explorer.3.uf2
```

The host tests cover MMC responses, the TinyUSB BOT driver with simulated
endpoints, the Python image tool and SCSI writes to a FatFs-backed test disc.

Dependencies on Debian:

```bash
sudo apt install build-essential cmake ninja-build git \
  gcc-arm-none-eabi libnewlib-arm-none-eabi \
  libstdc++-arm-none-eabi-newlib python3 xorriso dosfstools mtools
```

## Architecture

```
host -> TinyUSB MSC/BOT -> src/usb_cdrom.c
     -> src/scsi.c (MMC subset, shared behavior with pi3b)
     -> src/media.c (CD-RW image state, .meta)
     -> src/sd_spi.c / third_party/fatfs
     -> src/oled.c / encoder.c / ui.c
```

Important files:

| File | Responsibility |
|---|---|
| `src/scsi.c` | MMC commands, sense, CD-RW profiles/state |
| `src/media.c` | image state, session boundaries and sidecar persistence |
| `src/media_meta.h` | little-endian sidecar layout, including v4 per-track XA flags |
| `src/usb_cdrom.c` | TinyUSB BOT, write/read pipeline |
| `src/storage.c` | SD/FatFs image and `.meta` storage |
| `src/ui.c` | OLED/encoder menus |
| `tests/` | host SCSI/BOT/tool tests |

## Invariants and hard-won knowledge

1. CD-RW only. Do not add DVD/BD profiles without a separate design;
   the USB 1.1 link and SD card cannot provide high-capacity performance.
2. **A4 REPORT KEY** returns `00 06 00 00 25 ff 01 00`; a CHECK CONDITION
   makes Windows reset the device.
3. **GET EVENT** advertises class mask `0x5E`. A `0x5A` poll can return
   Device Busy during FORMAT and Operational Change / Feature Change when
   READY. A media-only poll (`0x10`) returns class 4. Consume a pending
   event only when its class was requested and the full descriptor fits.
4. **FORMAT UNIT/BLANK:** IMMED requests start a real background SD operation.
   TUR reports `2/04/04` or `2/04/07` while the image edges are cleared. READY
   and the Feature Change event follow image and sidecar sync. A failed or
   interrupted operation requires a new format or erase. Non-IMMED waits for I/O.
5. **Disc Information:** blank 36 bytes; complete 34 bytes, `0x1E`,
   bytes 12–15 `00 02 99 00`.
6. **TOC:** recorded sequential Mode-1 tracks use `0x14`. Format 1 indexes
   the last closed session. Fixed-packet tracks retain `0x15` and their
   established lead-outs after data has been written.
7. **Track:** blank 48 bytes, flags `4F/01`, NWA at offset 12 and free
   blocks at 16. A formatted fixed-packet track returns 36 bytes, flags
   `B1/02` and 32 sectors per packet, including after a write or reload.
8. **CLOSE TRACK/SESSION** function 2 defaults to an appendable close. An
   explicit TAO/SAO write page selects the multisession policy. Function 3 finalizes.
9. Metadata v1/v2 represents a single-track layout. V3 records track starts.
   V4 records XA Form 1 alongside track starts. Older layouts default to
   Mode 1. Keep track information and Full TOC A0 consistent after reload.
10. Do not commit `build/`, `build-host/`, `discs/`, captures or firmware
    signing secrets. Release UF2 artifacts may be force-added intentionally.

## Current known issue (P0)

Windows Explorer has appended a second Mastered session and read its new file
back after reinsertion on explorer.2. Live File System still needs hardware validation. The `README.md` Windows section has
acceptance steps. `tests/run.sh` exercises the transport, MMC responses and
image state transitions. Earlier hardware results and the outstanding capture
requests are recorded in `docs/verification.md` and `TODO.MD`.

## Sibling sync

The Orange Pi `pi3b-cdrw-emu` is the reference for CD-RW protocol
behavior. When changing shared CD-RW semantics, update both projects and
run both test suites. DVD/BD and FunctionFS code stay in the Orange Pi
project.

## Working style

- Run `bash tests/run.sh` after every SCSI/media change.
- Run `./tools/build.sh` before claiming firmware works.
- Prefer captures/real-device evidence over speculative changes.
- Keep the firmware small and USB-1.1-friendly; avoid blocking loops.
- Never store Wi-Fi/GitHub tokens in the repo.
