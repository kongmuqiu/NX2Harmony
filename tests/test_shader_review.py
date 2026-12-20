"""Synthetic inventories only. Do not contact a phone or the user's configuration."""
from __future__ import annotations

import json
import sqlite3
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from nx2h import shader_review as sr, shader_store as store  # noqa: E402

P = sr.BY_SLUG["oot"]
APP = "nx2h.demo.oot"
FIRST = "a" * 64 + "-" + "0" * 12
SECOND = "a" * 64 + "-" + "1" * 12
THIRD = "b" * 64 + "-" + "2" * 12
OLD = sr.Stamp(7, "2026-01-01 00:00")
NEW = sr.Stamp(20, "2026-01-02 12:34")
CAT = sr.Catalog(frozenset((FIRST,)), frozenset((FIRST[:64],)))


class FakePhone:
    def __init__(self):
        self.target = "fakeDevice"
        self.apps = [APP]
        self.versions = [P.namespace]
        self.rows = ["total 1", "-rw------- 1 user group 7 2026-01-01 00:00 " + FIRST + ".json"]
        self.commands = []
        self.end = True

    def available(self):
        return True

    def pick(self):
        return self.target

    def targets(self):
        return [self.target] if self.end else []

    def shell(self, command, timeout):
        self.commands.append(command)
        prefix, end = command.split(" && echo ")
        assert timeout > 0 and end == sr._END
        if prefix == "bm dump -a":
            rows = ["other.app"] + self.apps
        elif prefix.startswith("ls -1 ") and prefix.endswith("/shaders"):
            rows = self.versions
        elif prefix.startswith("ls -l ") and prefix.endswith("/shader-requests"):
            rows = self.rows
        elif prefix.startswith("ls -l ") and prefix.endswith("/shaders/" + P.namespace):
            rows = ["-rw------- 1 user group 100 2026-01-01 08:15:20 seed.vkpack"]
        else:
            raise AssertionError("unexpected device operation")
        return "\r\n".join(rows + [end, ""])


class ReviewTests(unittest.TestCase):
    def setUp(self):
        t = tempfile.TemporaryDirectory()
        self.addCleanup(t.cleanup)
        self.root = Path(t.name)
        self.hist = store.History(self.root / "local" / "baseline.sqlite3")
        self.phone = FakePhone()

    def read(self):
        return sr.scan(self.phone, only=P.slug, root=self.root).entries[0]

    def snap(self, key=FIRST, stamp=OLD, target="fakeDevice", app=APP):
        one = sr.classify(P, app, {key + ".json": stamp}, {"seed.vkpack": OLD}, CAT)
        return sr.Snapshot(target, [one], "2026-01-04T03:02:01Z")

    def test_classification_counts_only_regular_requests_and_nonempty_pairs(self):
        entries = {FIRST + ".json": OLD, SECOND + ".json": NEW, THIRD + ".json": OLD,
                   "ignored": NEW, THIRD + ".json.temp": NEW, "c" * 64 + "-" + "2" * 12 + ".json": sr.Stamp(0, OLD.modified)}
        local = {"seed.vkpack": OLD, FIRST + ".spv": NEW, FIRST + ".vk": NEW,
                 SECOND + ".spv": NEW, SECOND + ".vk": sr.Stamp(0, NEW.modified)}
        r = sr.classify(P, APP, entries, local, CAT)
        self.assertEqual((r.invalid, r.empty, r.partial), (2, 1, 1))
        self.assertEqual((r.exact, r.paired, r.both), (1, 1, 1))
        self.assertEqual((r.same_base, r.unknown_build), (1, 1))
        self.assertEqual(r.candidates, {SECOND, THIRD})
        self.assertEqual(r.recent, {SECOND})
        self.assertIsNone(sr.classify(P, APP, entries, {}, CAT).recent)
        self.assertIsNone(sr.classify(P, APP, entries, local, None).candidates)

    def test_select_exact_table_and_never_read_contents_of_requests(self):
        folder = self.root / sr.config.DEFAULT_BACKENDS[P.backend] / "native-harmonyos" / P.slug
        folder.mkdir(parents=True)
        (folder / "other-variants.tsv").write_text(FIRST + "\tvs\ttest\n", encoding="utf-8")
        self.assertEqual(self.read().state, "no_catalog")
        table = folder / (P.namespace + "-variants.tsv")
        table.write_text("# generated example\n" + FIRST + "\tvs\ttest\n", encoding="utf-8")
        self.assertEqual(self.read().exact, 1)
        table.write_text("malformed\n", encoding="utf-8")
        self.assertEqual(self.read().state, "no_catalog")
        self.assertTrue(all(FIRST not in command for command in self.phone.commands))
        self.assertFalse(self.hist.path.exists())

    def test_ambiguous_missing_and_changed(self):
        self.phone.apps = []
        self.assertEqual(self.read().state, "absent")
        self.phone.apps = [APP, "nx2h.other.oot"]
        self.assertEqual(self.read().state, "ambiguous")
        self.phone.apps = [APP]
        self.phone.versions = ["other", P.namespace]
        self.assertEqual(self.read().state, "ambiguous_version")
        self.phone.end = False
        with self.assertRaises(sr.ScanError):
            self.read()

    def test_malformed_unreadable_truncation_and_unsafe_names(self):
        for bad in ("lrwxrwxrwx 1 a b 2 2026-01-01 00:00 link", "[Fail]",
                    "-rw------- 1 a b 1 2026-13-01 00:00 test"):
            self.phone.rows = [bad]
            self.assertEqual(self.read().state, "unreadable")
        with mock.patch.object(self.phone, "shell", return_value="partial"):
            with self.assertRaises(sr.ScanError):
                self.read()
        with self.assertRaises(sr.ScanError):
            sr._game(self.phone, P, APP + " && echo unsafe", self.root)
        with self.assertRaises(sr.ScanError):
            sr.scan(self.phone, only="../")

    def test_storage_scopes_read_only_scan_and_clear(self):
        a = self.snap()
        self.assertEqual(self.hist.compare(a), 0)
        self.assertFalse(self.hist.path.exists())
        self.assertEqual(self.hist.save(a), 1)
        b = self.snap(FIRST, NEW)
        b.entries[0].valid[SECOND] = NEW
        b.entries[0].seed = NEW
        self.assertEqual(self.hist.compare(b), 1)
        self.assertEqual((b.entries[0].compared, b.entries[0].changed), (1, 1))
        self.assertTrue(b.entries[0].seed_changed)
        self.assertEqual(self.hist.compare(self.snap(target="alternative")), 0)
        self.assertEqual(self.hist.compare(self.snap(app="nx2h.alternative.oot")), 0)
        self.assertEqual(self.hist.compare(b), 1)
        self.assertEqual(b.entries[0].compared, 1)
        self.assertEqual(self.hist.clear(), 1)
        self.assertEqual(self.hist.compare(b), 0)
        self.assertIsNone(b.entries[0].changed)
        self.assertFalse(b.entries[0].seed_changed)

    def test_empty_in_progress_or_failed_read_preserves_baseline(self):
        self.hist.save(self.snap())
        for changed in (self.snap(SECOND, sr.Stamp(0, OLD.modified)), self.snap(SECOND)):
            if not changed.entries[0].empty:
                changed.entries[0].state = "unreadable"
            with self.assertRaises(store.StoreError):
                self.hist.save(changed)
        c = self.snap()
        self.assertEqual(self.hist.compare(c), 1)
        self.assertEqual((c.entries[0].compared, c.entries[0].changed), (0, 0))

    def test_corrupted_or_newer_schema_fails_closed(self):
        self.hist.save(self.snap())
        conn = sqlite3.connect(self.hist.path)
        with conn:
            conn.execute("DELETE FROM entries")
        with self.assertRaises(store.StoreError):
            self.hist.compare(self.snap())
        with conn:
            conn.execute("PRAGMA user_version=999")
        conn.close()
        with self.assertRaises(store.StoreError):
            self.hist.save(self.snap())

    def test_export_is_atomic_and_has_no_raw_identifiers(self):
        s = self.snap()
        self.hist.save(s)
        report = self.root / "summary.json"
        store.export_summary(report, s)
        data = report.read_bytes()
        self.assertEqual(json.loads(data), s.summary())
        for info in (FIRST, APP, s.target):
            self.assertNotIn(info.encode(), data + self.hist.path.read_bytes())
        with mock.patch.object(store.os, "replace", side_effect=OSError):
            with self.assertRaises(store.StoreError):
                store.export_summary(report, self.snap(SECOND, NEW))
        self.assertEqual(report.read_bytes(), data)
        self.assertFalse(list(self.root.glob("*.tmp")))
        with self.assertRaises(store.StoreError):
            store.export_summary(report.with_suffix(".txt"), s)

    def test_unknown_is_distinct_from_an_empty_inventory(self):
        s = sr.Snapshot("fake", [sr.Reading(P, "absent", "missing")], "now")
        self.assertIsNone(s.summary()["totals"]["requests"])
        self.phone.rows = []
        self.assertEqual(self.read().summary()["requests"], 0)
