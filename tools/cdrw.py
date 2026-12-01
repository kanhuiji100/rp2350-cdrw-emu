#!/usr/bin/env python3
"""
Create, import, inspect and blank virtual CD-RW images for the RP2350 CD-RW
emulator.

A .CDR image is a raw sequence of 2048-byte Mode 1 or XA Form 1 user sectors.  Its sidecar
.CDR.meta file stores the tiny MMC state block that the firmware also uses.
The image itself can be written by any optical burning application; this tool
is for preparing discs and moving ISO images onto the SD card offline.
"""
from __future__ import annotations

import argparse
import os
import shutil
import struct
import subprocess
import sys
import zlib
from dataclasses import dataclass
from pathlib import Path

SECTOR = 2048
META_MAGIC = b"RPCDRW01"
META_VERSION = 2
META_VERSION_SESSIONS = 3
META_VERSION_XA = 4
META_XA_BIT = 1 << 31
MAX_SESSIONS = 99
META_STRUCT = struct.Struct("<8sHHIIII16sI")
assert META_STRUCT.size == 48

FLAG_BLANK = 1 << 0
FLAG_COMPLETE = 1 << 1
FLAG_SESSION_OPEN = 1 << 2
FLAG_WRITE_PROTECTED = 1 << 3
FLAG_FORMATTED = 1 << 4
FLAG_REINITIALIZE = 1 << 5

DEFAULT_MB = 700


@dataclass
class Meta:
    capacity_lba: int
    data_lba: int = 0
    nwa: int = 0
    track_start: int = 0
    flags: int = FLAG_BLANK
    session_starts: tuple[int, ...] = ()
    track_modes: tuple[int, ...] = ()  # 1 = Mode 1, 2 = XA Form 1

    def __post_init__(self) -> None:
        if self.session_starts:
            self.track_start = self.session_starts[-1]
        elif not self.blank and (self.data_lba or self.session_open or self.formatted):
            self.session_starts = (self.track_start,)
        if not self.track_modes:
            self.track_modes = (1,) * len(self.session_starts)
        if len(self.track_modes) != len(self.session_starts) or any(m not in (1, 2) for m in self.track_modes):
            raise ValueError("invalid track modes")

    @property
    def session_count(self) -> int:
        return len(self.session_starts)

    @property
    def blank(self) -> bool:
        return bool(self.flags & FLAG_BLANK)

    @property
    def complete(self) -> bool:
        return bool(self.flags & FLAG_COMPLETE)

    @property
    def session_open(self) -> bool:
        return bool(self.flags & FLAG_SESSION_OPEN)

    @property
    def write_protected(self) -> bool:
        return bool(self.flags & FLAG_WRITE_PROTECTED)

    @property
    def formatted(self) -> bool:
        return bool(self.flags & FLAG_FORMATTED)

    def _validate_sessions(self, min_count: int) -> None:
        starts = self.session_starts
        if not min_count <= len(starts) <= MAX_SESSIONS or self.blank or self.formatted:
            raise ValueError("invalid multisession disc state")
        if self.complete and self.session_open:
            raise ValueError("finalized disc contains an open session")
        if starts[0] < 0 or any(a >= b for a, b in zip(starts, starts[1:])):
            raise ValueError("invalid session start order")
        if self.nwa != self.data_lba or not starts[-1] <= self.data_lba <= self.capacity_lba:
            raise ValueError("session extends beyond recorded data or capacity")
        if starts[-1] >= self.capacity_lba:
            raise ValueError("session starts beyond the last sector")
        if starts[-1] == self.data_lba and not self.session_open:
            raise ValueError("empty closed session")

    def to_bytes(self) -> bytes:
        version = META_VERSION
        count = 0
        table = b""
        has_xa = 2 in self.track_modes
        if self.session_count > 1 or has_xa:
            self._validate_sessions(1 if has_xa else 2)
            version = META_VERSION_XA if has_xa else META_VERSION_SESSIONS
            count = self.session_count
            entries = [start | (META_XA_BIT if mode == 2 else 0)
                       for start, mode in zip(self.session_starts, self.track_modes)]
            table = struct.pack(f"<{count}I", *entries)
        head = META_STRUCT.pack(
            META_MAGIC, version, self.flags, self.capacity_lba, self.data_lba,
            self.nwa, self.track_start, struct.pack("<4I", count, 0, 0, 0), 0,
        )
        payload = head[:-4] + table
        return payload + struct.pack("<I", zlib.crc32(payload))

    @classmethod
    def from_bytes(cls, raw: bytes) -> "Meta":
        if len(raw) < META_STRUCT.size:
            raise ValueError("metadata too short")
        magic, version, flags, cap, data, nwa, start, reserved, _ = META_STRUCT.unpack_from(raw)
        if magic != META_MAGIC:
            raise ValueError("bad metadata magic")
        if version not in (1, META_VERSION, META_VERSION_SESSIONS, META_VERSION_XA):
            raise ValueError(f"unsupported metadata version {version}")
        if zlib.crc32(raw[:-4]) != struct.unpack_from("<I", raw, len(raw) - 4)[0]:
            raise ValueError("metadata CRC mismatch")
        if not 0 < cap <= 4_000_000:
            raise ValueError("invalid capacity")
        if version in (META_VERSION_SESSIONS, META_VERSION_XA):
            min_count = 1 if version == META_VERSION_XA else 2
            count = struct.unpack_from("<I", reserved)[0]
            if not min_count <= count <= MAX_SESSIONS or len(raw) != META_STRUCT.size + 4 * count:
                raise ValueError("invalid session table length")
            starts = struct.unpack_from(f"<{count}I", raw, META_STRUCT.size - 4)
            modes = (1,) * count
            if version == META_VERSION_XA:
                modes = tuple(2 if entry & META_XA_BIT else 1 for entry in starts)
                starts = tuple(entry & ~META_XA_BIT for entry in starts)
            if starts[-1] != start:
                raise ValueError("last track start disagrees with session table")
            meta = cls(cap, data, nwa, start, flags, starts, modes)
            meta._validate_sessions(min_count)
            return meta
        if len(raw) != META_STRUCT.size:
            raise ValueError("invalid legacy metadata length")
        # Older packet writers could leave the disc open; a closed, unformatted
        # reservation with no recorded data is an empty disc.
        if flags & FLAG_BLANK:
            data = 0
            flags &= ~(FLAG_COMPLETE | FLAG_SESSION_OPEN)
        data = min(data, cap)
        if flags & FLAG_FORMATTED:
            flags = (flags | FLAG_COMPLETE) & ~(FLAG_BLANK | FLAG_SESSION_OPEN)
            start = 0
        elif flags & FLAG_COMPLETE:
            flags &= ~FLAG_SESSION_OPEN
            data = data or cap  # Legacy finalized media could omit the extent.
        if not data and not flags & (FLAG_FORMATTED | FLAG_SESSION_OPEN):
            flags = (flags | FLAG_BLANK) & ~FLAG_COMPLETE
        return cls(cap, data, data, start if start < data else 0, flags)


def sidesector_bytes(mb: int) -> int:
    return mb * 1024 * 1024


def meta_path(image: Path) -> Path:
    return image.with_suffix(image.suffix + ".meta")


def write_meta(image: Path, meta: Meta) -> None:
    path = meta_path(image)
    tmp = path.with_suffix(path.suffix + ".tmp")
    tmp.write_bytes(meta.to_bytes())
    os.replace(tmp, path)


def read_meta(image: Path, *, strict: bool = False) -> Meta | None:
    """Return None for missing metadata. Strict callers also surface corrupt files and I/O errors."""
    try:
        with meta_path(image).open("rb") as f:
            raw = f.read(META_STRUCT.size + 4 * MAX_SESSIONS + 1)
        return Meta.from_bytes(raw)
    except FileNotFoundError:
        return None
    except (OSError, ValueError):
        if strict:
            raise
        return None


def preallocate(path: Path, size: int) -> None:
    """Allocate the full image so later random writes cannot run out of space."""
    path.parent.mkdir(parents=True, exist_ok=True)
    with open(path, "wb") as f:
        try:
            os.posix_fallocate(f.fileno(), 0, size)
        except (OSError, AttributeError):
            zero = b"\0" * (1024 * 1024)
            remaining = size
            while remaining:
                chunk = min(remaining, len(zero))
                f.write(zero[:chunk])
                remaining -= chunk
        f.truncate(size)


def create_blank(image: Path, mb: int, force: bool, zeros: bool = False) -> Meta:
    if image.exists() and not force:
        raise SystemExit(f"{image} exists; use --force to overwrite")
    sectors = mb * 1024 * 1024 // SECTOR
    if zeros:
        with open(image, "wb") as f:
            block = b"\0" * (1024 * 1024)
            for _ in range(mb):
                f.write(block)
    else:
        preallocate(image, sidesector_bytes(mb))
    meta = Meta(capacity_lba=sectors)
    write_meta(image, meta)
    return meta


def detect_iso_sectors(image: Path) -> int | None:
    try:
        with open(image, "rb") as f:
            f.seek(16 * SECTOR)
            pvd = f.read(96)
    except OSError:
        return None
    if len(pvd) >= 88 and pvd[1:6] == b"CD001":
        return struct.unpack_from("<I", pvd, 80)[0]
    return None


def import_iso(iso: Path, image: Path, mb: int, force: bool) -> Meta:
    iso_size = iso.stat().st_size
    if iso_size > mb * 1024 * 1024:
        raise SystemExit(f"ISO is {iso_size} bytes, larger than {mb} MiB capacity")
    sectors = mb * 1024 * 1024 // SECTOR
    used = (iso_size + SECTOR - 1) // SECTOR
    if image.exists() and not force:
        raise SystemExit(f"{image} exists; use --force to overwrite")
    preallocate(image, sidesector_bytes(mb))
    with open(iso, "rb") as src, open(image, "r+b") as dst:
        shutil.copyfileobj(src, dst, 1024 * 1024)
        # Clear the last partial sector.
        dst.seek(used * SECTOR)
    meta = Meta(
        capacity_lba=sectors,
        data_lba=used,
        nwa=used,
        flags=FLAG_COMPLETE,
    )
    write_meta(image, meta)
    return meta


def blank_image(image: Path) -> Meta:
    if not image.exists():
        raise SystemExit(f"{image} does not exist")
    existing = read_meta(image, strict=True)
    if existing and existing.write_protected:
        raise ValueError("disc is write protected")
    meta = Meta(capacity_lba=image.stat().st_size // SECTOR)
    write_meta(image, meta)
    return meta


def print_info(image: Path) -> None:
    if not image.exists():
        raise SystemExit(f"{image} does not exist")
    size = image.stat().st_size
    meta = read_meta(image, strict=True)
    fs_blocks = detect_iso_sectors(image)
    print(f"image          : {image}")
    print(f"size           : {size} bytes ({size / (1024*1024):.2f} MiB)")
    print(f"capacity       : {size // SECTOR} sectors ({size / (1024*1024):.1f} MiB)")
    print(f"metadata       : {meta_path(image)}")
    if meta:
        state = 'blank' if meta.blank else ('complete' if meta.complete else 'incomplete')
        if meta.flags & FLAG_REINITIALIZE:
            state = 'format/erase interrupted; reinitialization required'
        print(f"meta state     : {state}")
        print(f"meta capacity  : {meta.capacity_lba} sectors")
        print(f"lead-out (LBA) : {meta.data_lba}")
        print(f"next writable  : {meta.nwa}")
        print(f"write protected: {meta.write_protected}")
        print(f"sessions       : {meta.session_count}")
        ends = (*meta.session_starts[1:], meta.data_lba)
        for number, (start, end) in enumerate(zip(meta.session_starts, ends), 1):
            layout = "XA Form 1, format 20h" if meta.track_modes[number - 1] == 2 else "Mode 1, format 00h"
            print(f"session {number:<7}: start {start}, end {end} (exclusive), {layout}")
    else:
        print("meta state     : missing (firmware will infer from content)")
    if fs_blocks is not None:
        print(f"ISO9660 PVD    : {fs_blocks} blocks")


def make_iso(folder: Path, output: Path, volume_id: str) -> None:
    if not folder.is_dir():
        raise SystemExit(f"{folder} is not a directory")
    if output.exists():
        raise SystemExit(f"{output} exists; choose another name")
    if shutil.which("xorriso"):
        cmd = [
            "xorriso", "-as", "mkisofs", "-iso-level", "3", "-J", "-joliet-long",
            "-r", "-V", volume_id, "-o", str(output), str(folder),
        ]
    elif shutil.which("genisoimage"):
        cmd = [
            "genisoimage", "-iso-level", "3", "-J", "-joliet-long", "-r",
            "-V", volume_id, "-o", str(output), str(folder),
        ]
    elif shutil.which("mkisofs"):
        cmd = [
            "mkisofs", "-iso-level", "3", "-J", "-joliet-long", "-r",
            "-V", volume_id, "-o", str(output), str(folder),
        ]
    else:
        raise SystemExit("install xorriso, genisoimage or mkisofs to create ISO files")
    subprocess.run(cmd, check=True)
    print(f"created {output} ({output.stat().st_size} bytes)")


def main(argv: list[str]) -> int:
    ap = argparse.ArgumentParser(description="RP2350 CD-RW image tool")
    sub = ap.add_subparsers(dest="cmd", required=True)

    p = sub.add_parser("create", help="create a blank rewritable image")
    p.add_argument("image", type=Path)
    p.add_argument("--size-mb", type=int, default=DEFAULT_MB)
    p.add_argument("--force", action="store_true")
    p.add_argument("--zeros", action="store_true", help="write zeroes instead of fallocate")

    p = sub.add_parser("import", help="import an ISO into a rewritable image")
    p.add_argument("iso", type=Path)
    p.add_argument("image", type=Path)
    p.add_argument("--size-mb", type=int, default=DEFAULT_MB)
    p.add_argument("--force", action="store_true")

    p = sub.add_parser("blank", help="mark an image as blank")
    p.add_argument("image", type=Path)

    p = sub.add_parser("info", help="show image and sidecar state")
    p.add_argument("image", type=Path)

    p = sub.add_parser("mkiso", help="create an ISO9660/Joliet image from a folder")
    p.add_argument("folder", type=Path)
    p.add_argument("output", type=Path)
    p.add_argument("--volume-id", default="CDRW_DATA")

    args = ap.parse_args(argv)
    if args.cmd == "create":
        meta = create_blank(args.image, args.size_mb, args.force, args.zeros)
        print(f"created blank {args.image}: {meta.capacity_lba} sectors")
    elif args.cmd == "import":
        if not args.iso.is_file():
            raise SystemExit(f"{args.iso} not found")
        meta = import_iso(args.iso, args.image, args.size_mb, args.force)
        print(f"imported {args.iso} -> {args.image} ({meta.data_lba} sectors)")
    elif args.cmd == "blank":
        meta = blank_image(args.image)
        print(f"marked {args.image} blank")
    elif args.cmd == "info":
        print_info(args.image)
    elif args.cmd == "mkiso":
        make_iso(args.folder, args.output, args.volume_id)
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main(sys.argv[1:]))
    except (OSError, ValueError) as exc:
        raise SystemExit(str(exc)) from None
