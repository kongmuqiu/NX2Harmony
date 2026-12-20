"""Native object reuse must survive restored source and header timestamps."""

import ast
import functools
import hashlib
import os
from pathlib import Path
import re
import tempfile
import types
import unittest


ROOT = Path(__file__).resolve().parents[1] / "backends"
BACKENDS = ("KSA", "LZA", "MKW", "NativeGames-harmonyos", "OOT", "SW5")


def builders():
    for name in BACKENDS:
        source = ROOT / name / "native-harmonyos" / "build_ohos.py"
        tree = ast.parse(source.read_text(encoding="utf-8"))
        targets = {"dependency_hash", "build_signature", "compile_one", "compile_cmd", "up_to_date"}
        methods = [node for node in tree.body if isinstance(node, ast.FunctionDef) and node.name in targets]
        env = dict(functools=functools, hashlib=hashlib, os=os, re=re, CC="clang", CXX="clang++")
        exec(compile(ast.Module(body=methods, type_ignores=[]), str(source), "exec"), env)
        yield name, env


class NativeInputs(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.folder = Path(temp.name) / "test inputs"
        self.folder.mkdir()
        self.src = self.folder / "renderer.c"
        self.header = self.folder / "screen fit.h"
        self.out = self.folder / "renderer.c.o"
        self.dep = self.out.with_suffix(".d")
        self.stamp = self.out.with_suffix(".flags")
        self.src.write_bytes(b"source A")
        self.header.write_bytes(b"header A")
        self.out.write_bytes(b"object A")
        src, header = (p.as_posix().replace(" ", "\\ ") for p in (self.src, self.header))
        self.dep.write_text(f"{self.out}: \\\n  {src} \\\n  {header}\n", encoding="utf-8")

    def test_older_and_equal_timestamps(self):
        for name, env in builders():
            with self.subTest(backend=name):
                def reusable():
                    # Each command-line build starts with a fresh per-run header cache.
                    env["dependency_hash"].cache_clear()
                    return env["up_to_date"](self.src, self.out, self.stamp, "flags")
                self.stamp.write_text("flags", encoding="ascii")
                self.assertFalse(reusable())
                sig = env["build_signature"](self.src, self.out, "flags")
                self.assertTrue(sig)
                self.stamp.write_text(sig, encoding="ascii")
                self.assertTrue(reusable())
                self.assertFalse(env["up_to_date"](self.src, self.out, self.stamp, "other"))
                for path in (self.src, self.header, self.out):
                    data = path.read_bytes()
                    original = path.stat().st_mtime_ns
                    for modified in (original, original - 2_000_000_000):
                        path.write_bytes(data[:-1] + b"B")
                        os.utime(path, ns=(modified, modified))
                        self.assertFalse(reusable(), path)
                        path.write_bytes(data)
                        os.utime(path, ns=(modified, modified))
                        self.assertTrue(reusable(), path)
                self.header.unlink()
                self.assertFalse(reusable())
                self.header.write_bytes(b"header A")
                saved = self.dep.read_bytes()
                self.dep.write_bytes(b"truncated")
                self.assertFalse(reusable())
                self.dep.write_bytes(saved)

    def test_failed_job_cannot_leave_a_valid_stamp(self):
        for name, env in builders():
            with self.subTest(backend=name):
                calls = []
                def run(cmd, **kwargs):
                    calls.append(cmd)
                    return types.SimpleNamespace(returncode=1 if len(calls) == 2 else 0, stdout="", stderr="")
                env["obj_for"] = lambda src: self.out
                env["loadsched"] = types.SimpleNamespace(low_priority=lambda: {})
                env["subprocess"] = types.SimpleNamespace(run=run)
                self.stamp.write_bytes(b"")
                job = env["compile_one"]
                self.assertTrue(job((self.src, ["-O2"]))[3])
                self.assertFalse(job((self.src, ["-O2"]))[3])
                self.assertEqual(job((self.src, ["-O3"]))[1], 1)
                self.assertTrue(job((self.src, ["-O2"]))[3])
                self.assertEqual(len(calls), 3)
