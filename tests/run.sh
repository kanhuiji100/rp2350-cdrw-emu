#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
mkdir -p build-host
cc -std=gnu11 -O2 -g -Wall -Wextra -Wno-unused-parameter -DCDRW_HOST_TEST \
    -Isrc \
    tests/test_scsi.c src/scsi.c src/util.c \
    -o build-host/test_scsi
./build-host/test_scsi

cc -std=gnu11 -O2 -g -Wall -Wextra -Wno-unused-parameter -DCDRW_HOST_TEST \
    -DCFG_TUSB_MCU=OPT_MCU_RP2040 -DCFG_TUSB_OS=OPT_OS_NONE -DCFG_TUSB_DEBUG=0 \
    -Isrc -Ithird_party/pico-sdk/lib/tinyusb/src \
    tests/test_usb_bot.c src/usb_cdrom.c src/scsi.c src/util.c \
    -o build-host/test_usb_bot
./build-host/test_usb_bot
python3 tests/test_tool.py

cc -std=gnu11 -O2 -g -Wall -Wextra -Wno-unused-parameter -DCDRW_HOST_TEST \
    -Isrc -Ithird_party/fatfs \
    tests/fatfs_smoke.c src/scsi.c src/media.c src/storage.c src/util.c \
    third_party/fatfs/ff.c third_party/fatfs/ffunicode.c \
    -o build-host/fatfs_smoke

tmp=$(mktemp -d)
trap 'rm -rf -- "${tmp:?}"' EXIT

# Exercise the real media stack with an external MBR/FAT32 fixture when available.
if command -v mkfs.vfat >/dev/null && command -v mcopy >/dev/null; then
    dd if=/dev/zero of="$tmp/sd.img" bs=1M count=64 status=none
    python3 - "$tmp/sd.img" <<'PY'
import struct, sys
path = sys.argv[1]
with open(path, 'r+b') as f:
    mbr = bytearray(512)
    mbr[510:512] = b'\x55\xaa'
    ent = bytearray(16)
    ent[4] = 0x0c
    ent[5:8] = b'\xfe\xff\xff'
    struct.pack_into('<I', ent, 8, 2048)
    struct.pack_into('<I', ent, 12, 64 * 1024 * 1024 // 512 - 2048)
    mbr[446:462] = ent
    f.write(mbr)
PY
    mkfs.vfat -F 32 --offset 2048 -n RPCDRW "$tmp/sd.img" >/dev/null
    printf 'hello world\n' >"$tmp/hello.txt"
    mcopy -i "$tmp/sd.img@@1M" "$tmp/hello.txt" ::HELLO.TXT
    ./build-host/fatfs_smoke "$tmp/sd.img" | tee "$tmp/fatfs.out"
    grep -q "hello.txt (12): hello world" "$tmp/fatfs.out"
    grep -q "f_expand 4MiB: 0" "$tmp/fatfs.out"
    # Read the actual 99-track firmware sidecar with the offline image tool.
    mcopy -i "$tmp/sd.img@@1M" ::/discs/XA.CDR.meta "$tmp/XA.CDR.meta"
    PYTHONPATH=tools python3 - "$tmp/XA.CDR" <<'PYMETA'
from pathlib import Path
import sys
import cdrw
image = Path(sys.argv[1])
meta = cdrw.read_meta(image, strict=True)
assert meta.session_starts == tuple(range(99))
assert meta.track_modes == (1, 2) * 49 + (1,)
assert cdrw.meta_path(image).read_bytes() == meta.to_bytes()
PYMETA
    echo "fatfs smoke: all passed"
else
    ./build-host/fatfs_smoke
fi

# Import the first directory into the second ISO, keeping its file at its original LBA.
# The test follows the persisted format-1 TOC and reads both files through READ(10).
mkdir "$tmp/old" "$tmp/new"
printf 'Contents of the original session.\n' >"$tmp/old/OLD.TXT"
printf 'A new file from the appended session.\n' >"$tmp/new/NEW.TXT"
for tool in genisoimage xorriso; do
    command -v "$tool" >/dev/null || continue
    author=("$tool")
    if [[ $tool == xorriso ]]; then author+=(-as mkisofs); fi
    first="$tmp/$tool-1.iso"
    second="$tmp/$tool-2.iso"
    "${author[@]}" -quiet -R -o "$first" "$tmp/old"
    next=$(( $(wc -c <"$first") / 2048 ))
    "${author[@]}" -quiet -R -C "0,$next" -M "$first" -o "$second" "$tmp/new"
    ./build-host/fatfs_smoke --iso "$first" "$second" "$tmp/old/OLD.TXT" "$tmp/new/NEW.TXT"
done

echo "all host tests passed"
