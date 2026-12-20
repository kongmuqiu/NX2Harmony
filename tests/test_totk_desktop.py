"""Offline tests for the desktop adapter. All filenames and bytes are synthetic."""
from __future__ import annotations

import os
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from nx2h.backends import totk_v143 as totk  # noqa: E402


def adapter():
    # No backend setup, process launch, network or device access.
    be = object.__new__(totk.Backend)
    be.ev = mock.Mock(json=True)
    be.hdc = mock.Mock()
    be.hdc.available.return_value = False
    return be


class DesktopStaging(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.source = self.root / "input"
        self.source.mkdir()
        self.be = adapter()
        self.be.prep = self.root / "prepared"
        work = mock.patch.object(totk.config, "WORK", self.root / "work")
        work.start()
        self.addCleanup(work.stop)

    def check_staged(self, kind, ext, copy=False, alongside=False):
        src = self.source / ("样本 v1.test" + ext)
        src.write_bytes(b"mock input")
        other = self.source / ("other" + ext.lower())
        if alongside:
            other.write_bytes(b"other")
        before = {p.name: p.read_bytes() for p in self.source.iterdir() if p.is_file()}
        with mock.patch.object(totk.os, "link", side_effect=OSError if copy else os.link):
            folder = self.be._stage(kind, src)
        self.assertIsNotNone(folder)
        self.assertNotEqual(folder, self.source)
        self.assertEqual([p.name for p in folder.iterdir()], ["样本 v1.test" + ext.lower()])
        staged = folder / ("样本 v1.test" + ext.lower())
        self.assertEqual(staged.read_bytes(), b"mock input")
        self.assertFalse(staged.is_symlink())
        if copy:
            self.assertFalse(os.path.samefile(src, staged))
        self.assertEqual(self.be._stage(kind, src), folder)
        self.be._unstage(kind, src)
        self.assertFalse(folder.exists())
        self.assertEqual({p.name: p.read_bytes() for p in self.source.iterdir() if p.is_file()}, before)
        src.unlink()
        if alongside:
            other.unlink()

    def test_upper_and_mixed_case(self):
        for kind, ext in (("base", ".NSZ"), ("base", ".XcZ"), ("update", ".NsZ")):
            for alongside in (False, True):
                with self.subTest(kind=kind, ext=ext, alongside=alongside):
                    self.check_staged(kind, ext, alongside=alongside)

    def test_copy_fallback_and_cleanup(self):
        for kind, ext in (("base", ".XCZ"), ("update", ".NSZ")):
            with self.subTest(kind=kind):
                self.check_staged(kind, ext, copy=True)

    def test_existing_lowercase_fast_path_and_uncompressed_names(self):
        for kind, ext in (("base", ".xcz"), ("update", ".nsz"), ("base", ".XCI"), ("base", ".Nsp")):
            with self.subTest(kind=kind, ext=ext):
                src = self.source / ("sample" + ext)
                src.write_bytes(b"mock input")
                self.assertEqual(self.be._stage(kind, src), self.source)
                self.be._unstage(kind, src)
                self.assertEqual(src.read_bytes(), b"mock input")
                src.unlink()

    def test_existing_stage_as_source(self):
        folder = self.be._stage_dirs("update", self.source / "sample.NSZ")[0]
        folder.mkdir(parents=True)
        src = folder / "sample.NSZ"
        src.write_bytes(b"keep me")
        other = self.be._stage("update", src)
        self.assertNotEqual(other, folder)
        self.assertEqual((other / "sample.nsz").read_bytes(), b"keep me")
        self.be._unstage("update", src)
        self.assertEqual(src.read_bytes(), b"keep me")

    def test_missing_original_keeps_last_copy(self):
        src = self.source / "sample.NSZ"
        src.write_bytes(b"keep me")
        with mock.patch.object(totk.os, "link", side_effect=OSError):
            folder = self.be._stage("update", src)
        self.assertNotEqual(folder, self.source)
        src.unlink()
        self.be._unstage("update", src)
        self.assertEqual((folder / "sample.nsz").read_bytes(), b"keep me")

    def test_no_room_for_fallback_does_not_change_original(self):
        src = self.source / "sample.XCZ"
        src.write_bytes(b"keep me")
        with mock.patch.object(totk.os, "link", side_effect=OSError), \
                mock.patch.object(totk.shutil, "disk_usage", return_value=mock.Mock(free=0)):
            self.assertIsNone(self.be._stage("base", src))
        self.assertEqual(src.read_bytes(), b"keep me")
        self.be.ev.red.assert_called_once()


class ScreenThreshold(unittest.TestCase):
    def test_strict_one_percent(self):
        for width in (1600, 1615, 1616, 1617, 1920):
            with self.subTest(width=width):
                be = adapter()
                be.screen = (width, 900)
                expected = be.screen if width > 1616 else None
                self.assertEqual(be.wide_screen(), expected)
                self.assertEqual(be.wide_screen(), expected)
                be.hdc.available.assert_not_called()
                be.ev.say.assert_called_once()
                self.assertIn("1%", be.ev.say.call_args.args[0])

    def test_unknown_screen(self):
        be = adapter()
        self.assertIsNone(be.wide_screen())
        self.assertIsNone(be.wide_screen())
        be.hdc.available.assert_called_once()
        be.hdc.pick.assert_not_called()
        be.hdc.screen.assert_not_called()
