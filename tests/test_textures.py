"""Exercise optional texture preparation without any device, credentials or game data."""
from __future__ import annotations

import hashlib
import json
from pathlib import Path
import sys
import tempfile
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from nx2h import textures as t  # noqa: E402


def make_pair(directory):
    p = directory / "mkw.extra.bcpack"
    payload = t.HEADER.pack(b"NXBCPK02", 2, 0x10303, 1, 80, 64, 112, 0, 0, 0) + bytes(48)
    p.write_bytes(payload)
    receipt = dict(version=2, game="mkw", sample=0, part="extra", config=0x10303, length=len(payload),
                   entries=1, verified=1, sha256=hashlib.sha256(payload).hexdigest())
    p.with_suffix(".bcpack.json").write_text(json.dumps(receipt), encoding="utf-8")
    return p, receipt


class Handset:
    def __init__(self, stamp):
        self.stamp = stamp
        self.target = "test"
        self.app = "nx2h.demo.mkw"
        self.version = "mkw917504"
        self.state = "FREE"
        self.transfer = 0
        self.published = False
        self.marker = b""
        self.staged = False
        self.cleaned = False
        self.busy = self.restarted = self.lose_target = False

    def available(self):
        return True

    def pick(self):
        return self.target

    def targets(self):
        return [] if self.lose_target and self.transfer else [self.target]

    def shell(self, command, timeout=60):
        if command.startswith("bm dump -a"):
            return self.app + "\nNX2_LIST_V1_OK"
        if command.startswith("ls -1 "):
            return self.version
        if command.startswith("test -d "):
            return "BUSY" if self.busy or (self.restarted and self.transfer) else "READY"
        if command.startswith("if test -L "):
            if ".ready" in command:
                return "FILE" if self.published else "FREE"
            if ".next" in command:
                return "FILE" if self.staged else "FREE"
            return self.state
        if command.startswith("df -k "):
            return "storage 32000000 1000 31999000 1% /data"
        if command.startswith("sha256sum "):
            digest = hashlib.sha256(self.marker).hexdigest() if command.endswith(".ready") else self.stamp
            return digest + "  example"
        if command.startswith("test ! -e ") and " || rm -f " in command:
            assert command.split()[-1].endswith(".next")
            self.cleaned = True
            return ""
        raise AssertionError("unrecognized action")

    def send(self, path, target, app):
        assert target.endswith((".next", ".ready")) and app == self.app
        if target.endswith(".next"):
            self.staged = True
        else:
            assert self.staged
            self.marker = path.read_bytes()
            self.published = True
        self.transfer += 1
        return "FileTransfer finish"


class TextureTests(unittest.TestCase):
    def setUp(self):
        d = tempfile.TemporaryDirectory()
        self.addCleanup(d.cleanup)
        self.root = Path(d.name)
        self.p, self.note = make_pair(self.root)
        self.h = Handset(self.note["sha256"])

    def test_nine_pack_roles_and_no_sw5_override(self):
        self.assertEqual(len({t.filename(g, k) for g, parts in t.PARTS.items() for k in parts}), 9)
        for s, k in [("mkw", "all"), ("za", "terrain"), ("sw5", "main"), ("../oot", "main")]:
            with self.assertRaises(t.TextureError):
                t.filename(s, k)

    def test_receipt_rejects_wrong_identity_length_and_sample(self):
        for changes in ({"sample": 8}, {"game": "za"}, {"version": 3}, {"part": "terrain"},
                        {"verified": 0}, {"length": 111}, {"config": 0x10301}):
            self.p.with_suffix(".bcpack.json").write_text(json.dumps({**self.note, **changes}), encoding="utf-8")
            with self.assertRaises(t.TextureError):
                t.receipt(self.p, "mkw", "extra")

    def test_corrupt_content_never_reaches_phone(self):
        b = bytearray(self.p.read_bytes())
        b[-1] = 1
        self.p.write_bytes(b)
        with self.assertRaises(t.TextureError):
            self.send()
        self.assertEqual(self.h.transfer, 0)

    def send(self):
        t.send_cache(self.h, "mkw", "extra", self.p, say=lambda _: None)

    def test_temporary_name_and_publication(self):
        self.send()
        self.assertTrue(self.h.published)
        self.assertEqual(self.h.marker, b"NX2BCOK1" + bytes(64) + self.p.read_bytes()[:64])
        self.send()
        self.assertEqual(self.h.transfer, 2)

    def test_existing_unrecognized_staging_not_touched(self):
        self.h.stamp = "a" * 64
        self.h.staged = True
        with self.assertRaises(t.TextureError):
            self.send()
        self.assertFalse(self.h.transfer or self.h.published or self.h.cleaned)

    def test_valid_staged_file_can_resume_without_retransmission(self):
        self.h.staged = True
        self.send()
        self.assertTrue(self.h.published)
        self.assertEqual(self.h.transfer, 1)

    def test_different_existing_file_is_not_replaced(self):
        self.h.state = "FILE"
        self.send()
        self.h.stamp = "b" * 64
        with self.assertRaises(t.TextureError):
            self.send()
        self.assertEqual(self.h.transfer, 0)

    def test_mismatch_or_in_use_is_not_sent(self):
        self.h.version = "unrecognized"
        with self.assertRaises(t.TextureError):
            self.send()
        self.h.version = "mkw917504"
        self.h.busy = True
        with self.assertRaises(t.TextureError):
            self.send()
        self.assertEqual(self.h.transfer, 0)

    def test_partial_transfer_bad_digest_or_restart(self):
        self.h.stamp = "b" * 64
        with self.assertRaises(t.TextureError):
            self.send()
        self.assertTrue(self.h.cleaned)
        self.h.stamp = self.note["sha256"]
        self.h.restarted = True
        with self.assertRaises(t.TextureError):
            self.send()
        self.assertFalse(self.h.published)

    def test_disconnect_prevents_publication_or_cleanup_on_another_phone(self):
        self.h.lose_target = True
        with self.assertRaises(t.TextureError):
            self.send()
        self.assertFalse(self.h.published or self.h.cleaned)

    def test_preflight_before_docker(self):
        with mock.patch.object(t, "_root", return_value=self.root), mock.patch.object(t, "_docker") as docker:
            with self.assertRaises(t.TextureError):
                t.prepare("mkw", "extra", source=self.root)
            with self.assertRaises(t.TextureError):
                t.prepare("mkw", "extra", workers=0)
            docker.assert_not_called()
