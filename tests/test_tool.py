#!/usr/bin/env python3
"""Tests for tools/cdrw.py (metadata compatibility and image workflows)."""
from __future__ import annotations

import contextlib
import importlib.util
import io
import struct
import tempfile
import unittest
import zlib
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
spec = importlib.util.spec_from_file_location("cdrw", ROOT / "tools" / "cdrw.py")
cdrw = importlib.util.module_from_spec(spec)
assert spec.loader is not None
import sys
sys.modules[spec.name] = cdrw
spec.loader.exec_module(cdrw)


class CdrwToolTests(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory()
        self.dir = Path(self.tmp.name)

    def tearDown(self) -> None:
        self.tmp.cleanup()

    def test_blank_metadata_roundtrip(self) -> None:
        img = self.dir / "blank.cdr"
        meta = cdrw.create_blank(img, 8, force=False)
        self.assertEqual(meta.capacity_lba, 4096)
        self.assertTrue(meta.blank)
        self.assertEqual(img.stat().st_size, 8 * 1024 * 1024)
        raw = (self.dir / "blank.cdr.meta").read_bytes()
        self.assertEqual(len(raw), 48)
        self.assertEqual(raw[:8], b"RPCDRW01")
        self.assertEqual(struct_u32(raw, 44), zlib.crc32(raw[:44]) & 0xFFFFFFFF)
        again = cdrw.read_meta(img)
        self.assertIsNotNone(again)
        self.assertEqual(again.capacity_lba, 4096)
        self.assertTrue(again.blank)
        self.assertEqual(again.session_count, 0)

    def test_import_and_blank(self) -> None:
        iso = self.dir / "tiny.iso"
        # A minimal 3-sector file is enough to test the raw mapping.
        iso.write_bytes(b"A" * (3 * 2048))
        img = self.dir / "disc.cdr"
        meta = cdrw.import_iso(iso, img, 8, force=False)
        self.assertFalse(meta.blank)
        self.assertTrue(meta.complete)
        self.assertEqual(meta.data_lba, 3)
        self.assertEqual(cdrw.read_meta(img).session_starts, (0,))
        self.assertEqual(cdrw.meta_path(img).stat().st_size, 48)
        with open(img, "rb") as f:
            self.assertEqual(f.read(3 * 2048), iso.read_bytes())
        cdrw.blank_image(img)
        self.assertTrue(cdrw.read_meta(img).blank)

    def test_corrupt_meta_rejected(self) -> None:
        img = self.dir / "bad.cdr"
        cdrw.create_blank(img, 8, force=False)
        meta_path = self.dir / "bad.cdr.meta"
        raw = bytearray(meta_path.read_bytes())
        raw[20] ^= 0xFF
        meta_path.write_bytes(raw)
        self.assertIsNone(cdrw.read_meta(img))
        with self.assertRaisesRegex(ValueError, "CRC"):
            cdrw.read_meta(img, strict=True)
        with self.assertRaisesRegex(ValueError, "CRC"):
            cdrw.print_info(img)

    def test_legacy_single_track(self) -> None:
        for version in (1, 2):
            for flags, data, expected_extent in ((0, 27, 27), (cdrw.FLAG_COMPLETE, 0, 512),
                                                  (cdrw.FLAG_SESSION_OPEN, 0, 0)):
                with self.subTest(version=version, flags=flags):
                    raw = struct.pack("<8sHHIIII16x", b"RPCDRW01", version, flags, 512, data, 0, 0)
                    meta = cdrw.Meta.from_bytes(with_crc(raw))
                    self.assertEqual(meta.session_starts, (0,))
                    self.assertEqual(meta.track_modes, (1,))
                    self.assertEqual(meta.data_lba, expected_extent)
                    self.assertEqual(meta.nwa, expected_extent)
                    self.assertEqual(meta.complete, bool(flags & cdrw.FLAG_COMPLETE))

    def test_multisession_layout_info_and_blank(self) -> None:
        img = self.dir / "multi.cdr"
        cdrw.create_blank(img, 1, False)
        starts = (0, 16, 93)
        meta = cdrw.Meta(512, 93, 93, flags=cdrw.FLAG_SESSION_OPEN, session_starts=starts)
        cdrw.write_meta(img, meta)
        raw = cdrw.meta_path(img).read_bytes()
        prefix = struct.pack("<8sHHIIIII12x", b"RPCDRW01", 3, cdrw.FLAG_SESSION_OPEN, 512, 93, 93, 93, 3)
        self.assertEqual(raw, with_crc(prefix + struct.pack("<3I", *starts)))
        self.assertEqual(cdrw.read_meta(img), meta)
        output = io.StringIO()
        with contextlib.redirect_stdout(output):
            cdrw.print_info(img)
        self.assertIn("sessions       : 3", output.getvalue())
        self.assertIn("start 16, end 93 (exclusive)", output.getvalue())
        self.assertIn("start 93, end 93 (exclusive)", output.getvalue())
        cdrw.blank_image(img)
        self.assertEqual(cdrw.meta_path(img).stat().st_size, 48)
        self.assertEqual(cdrw.read_meta(img).session_count, 0)

    def test_xa_table_roundtrip(self) -> None:
        for modes in ((2,), (1, 2), (2, 1) * 49 + (2,)):
            count = len(modes)
            starts = tuple(range(count))
            meta = cdrw.Meta(512, count, count, flags=0, session_starts=starts, track_modes=modes)
            prefix = struct.pack("<8sHHIIIII12x", b"RPCDRW01", 4, 0, 512, count, count, count - 1, count)
            entries = [start | (0x80000000 if mode == 2 else 0) for start, mode in zip(starts, modes)]
            raw = with_crc(prefix + struct.pack(f"<{count}I", *entries))
            self.assertEqual(meta.to_bytes(), raw)
            self.assertEqual(cdrw.Meta.from_bytes(raw), meta)
            img = self.dir / "xa.cdr"
            img.touch()
            cdrw.meta_path(img).write_bytes(raw)
            self.assertEqual(cdrw.read_meta(img, strict=True), meta)
            output = io.StringIO()
            with contextlib.redirect_stdout(output):
                cdrw.print_info(img)
            self.assertIn("XA Form 1, format 20h", output.getvalue())
            # Bit 30 is part of the LBA. Out-of-range entries fail even with a valid CRC.
            corrupt = bytearray(raw[:-4])
            corrupt[47] |= 0x40
            with self.assertRaises(ValueError):
                cdrw.Meta.from_bytes(with_crc(corrupt))

    def test_invalid_multisession_sidecar_preserved(self) -> None:
        img = self.dir / "damaged.cdr"
        cdrw.create_blank(img, 1, False)
        self.assertIsNone(cdrw.read_meta(self.dir / "absent.cdr", strict=True))
        valid = cdrw.Meta(512, 80, 80, flags=0, session_starts=(0, 24)).to_bytes()
        invalid = [valid[:-1], valid + b"\0", valid[:44] + b"\1" + valid[45:]]
        # Exercise data validation even when a full CRC matches.
        for offset, value in ((28, 100), (44, 24), (48, 25), (16, 23), (20, 79)):
            payload = bytearray(valid[:-4])
            struct.pack_into("<I", payload, offset, value)
            invalid.append(with_crc(payload))
        empty = bytearray(valid[:-4])
        struct.pack_into("<II", empty, 16, 24, 24)
        invalid.append(with_crc(empty))
        for raw in invalid:
            with self.subTest(raw=raw.hex()):
                cdrw.meta_path(img).write_bytes(raw)
                with self.assertRaises(ValueError):
                    cdrw.blank_image(img)
                self.assertEqual(cdrw.meta_path(img).read_bytes(), raw)

    def test_session_limit_and_write_protection(self) -> None:
        img = self.dir / "full.cdr"
        cdrw.create_blank(img, 1, False)
        starts = tuple(range(99))
        meta = cdrw.Meta(512, 99, 99, flags=cdrw.FLAG_WRITE_PROTECTED, session_starts=starts)
        cdrw.write_meta(img, meta)
        self.assertEqual(cdrw.meta_path(img).stat().st_size, 444)
        with self.assertRaisesRegex(ValueError, "write protected"):
            cdrw.blank_image(img)
        self.assertEqual(cdrw.read_meta(img), meta)
        with self.assertRaises(ValueError):
            cdrw.Meta(512, 100, 100, flags=0, session_starts=tuple(range(100))).to_bytes()

    def test_mkiso_if_available(self) -> None:
        folder = self.dir / "folder"
        folder.mkdir()
        (folder / "hello.txt").write_text("hello\n")
        if not any(__import__("shutil").which(x) for x in ("xorriso", "genisoimage", "mkisofs")):
            self.skipTest("no ISO authoring tool installed")
        out = self.dir / "out.iso"
        cdrw.make_iso(folder, out, "TESTVOL")
        self.assertGreater(out.stat().st_size, 0)
        data = out.read_bytes()
        self.assertEqual(data[16 * 2048 + 1:16 * 2048 + 6], b"CD001")


def struct_u32(raw: bytes, off: int) -> int:
    return struct.unpack_from("<I", raw, off)[0]


def with_crc(payload: bytes) -> bytes:
    return payload + struct.pack("<I", zlib.crc32(payload))


if __name__ == "__main__":
    unittest.main(verbosity=2)
