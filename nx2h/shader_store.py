"""An optional local checkpoint for request names. Never stores device, bundle, or request names.

Saving is a user action. Merely looking at a phone (or comparing it with a
previous scan) must not overwrite the last known good checkpoint.
"""
from __future__ import annotations

import hashlib
import json
import os
import secrets
import sqlite3
import tempfile
from contextlib import contextmanager
from pathlib import Path
from typing import Optional

from . import config
from .shader_review import Snapshot

SCHEMA = 1


class StoreError(Exception):
    pass


def _tag(salt: bytes, *parts: str) -> bytes:
    # Local pseudonyms for equality comparison. Not encryption or an identity
    # service. A fresh salt after wiping makes a new installation independent.
    return hashlib.blake2b("\0".join(parts).encode("utf-8"), key=salt, digest_size=32).digest()


def _scope(salt, reading, snap):
    p = reading.profile
    return _tag(salt, "scope", snap.target, reading.bundle, p.backend, p.namespace, p.version)


def _items(salt, scope, reading):
    for key, stamp in reading.valid.items():
        yield (_tag(salt, "item", scope.hex(), key), stamp.size, stamp.modified)


def _seed(reading) -> str:
    s = reading.seed
    return str(s.size) + "@" + s.modified if s else ""


class History:
    def __init__(self, path: Optional[Path] = None):
        self.path = path if path is not None else config.WORK / "shader-review" / "history.sqlite3"

    @contextmanager
    def _db(self, write: bool):
        conn = None
        try:
            if self.path.is_symlink() or self.path.parent.is_symlink():
                raise StoreError("基线位置是链接，已停止操作。")
            if write:
                self.path.parent.mkdir(parents=True, exist_ok=True)
                conn = sqlite3.connect(str(self.path), timeout=3, isolation_level=None)
            else:
                conn = sqlite3.connect(self.path.resolve().as_uri() + "?mode=ro", uri=True, timeout=3, isolation_level=None)
            conn.execute("PRAGMA foreign_keys=ON")
            conn.execute("PRAGMA trusted_schema=OFF")
            conn.execute("BEGIN IMMEDIATE" if write else "BEGIN")
            ver = conn.execute("PRAGMA user_version").fetchone()[0]
            if ver == 0 and write and not conn.execute("SELECT 1 FROM sqlite_master LIMIT 1").fetchone():
                conn.execute("CREATE TABLE metadata (id INTEGER PRIMARY KEY CHECK(id=1), salt BLOB NOT NULL)")
                conn.execute("INSERT INTO metadata VALUES (1, ?)", (secrets.token_bytes(32),))
                conn.execute("CREATE TABLE checkpoints (scope BLOB PRIMARY KEY, checked_at TEXT NOT NULL, "
                             "seed TEXT NOT NULL, item_count INTEGER NOT NULL)")
                conn.execute("CREATE TABLE entries (scope BLOB NOT NULL REFERENCES checkpoints(scope) ON DELETE CASCADE, "
                             "tag BLOB NOT NULL, bytes INTEGER NOT NULL, stamp TEXT NOT NULL, PRIMARY KEY(scope,tag))")
                conn.execute("PRAGMA user_version=1")
            elif ver != SCHEMA:
                raise StoreError("本地基线的版本无法识别，原文件已保留。")
            row = conn.execute("SELECT salt FROM metadata WHERE id=1").fetchone()
            if not row or not isinstance(row[0], bytes) or len(row[0]) != 32:
                raise StoreError("本地基线不完整，无法比较。")
            yield conn, row[0]
            conn.commit()
        except (OSError, sqlite3.Error, ValueError, OverflowError):
            raise StoreError("本地基线无法读写。请检查可用空间或关闭其他占用它的程序。") from None
        finally:
            if conn is not None:
                if conn.in_transaction:
                    conn.rollback()
                conn.close()

    def compare(self, snap: Snapshot) -> int:
        """Only match a previous reading of the same installation and version."""
        marked = []
        for x in snap.entries:
            x.baseline = ""
            x.compared = x.changed = None
            x.seed_changed = False
        if not self.path.exists():
            return 0
        with self._db(False) as (db, salt):
            for x in snap.entries:
                if not x.readable:
                    continue
                scope = _scope(salt, x, snap)
                checkpoint = db.execute("SELECT checked_at, seed, item_count FROM checkpoints WHERE scope=?", (scope,)).fetchone()
                if checkpoint is None:
                    continue
                prev = {k: (n, t) for k, n, t in db.execute("SELECT tag, bytes, stamp FROM entries WHERE scope=?", (scope,))}
                if len(prev) != checkpoint[2]:
                    raise StoreError("基线记录不完整，已停止比较。")
                created = changed = 0
                for k, n, t in _items(salt, scope, x):
                    if k not in prev:
                        created += 1
                    elif (n, t) != prev[k]:
                        changed += 1
                marked.append((x, checkpoint[0], checkpoint[1] != _seed(x), created, changed))
        for x, checked_at, different, created, changed in marked:
            x.baseline = checked_at
            x.seed_changed = different
            x.compared = created
            x.changed = changed
        return len(marked)

    def save(self, snap: Snapshot) -> int:
        # A zero-byte request might be an in-progress write. Don't turn that
        # transient view (or an unreadable/ambiguous install) into a baseline.
        safe = [x for x in snap.entries if x.readable and not x.empty]
        if not safe:
            raise StoreError("没有完整可读的请求目录，原有基线未更改。")
        with self._db(True) as (db, salt):
            for x in safe:
                scope = _scope(salt, x, snap)
                db.execute("DELETE FROM checkpoints WHERE scope=?", (scope,))
                db.execute("INSERT INTO checkpoints VALUES (?,?,?,?)", (scope, snap.checked_at, _seed(x), len(x.valid)))
                db.executemany("INSERT INTO entries VALUES (?,?,?,?)",
                               ((scope, k, n, t) for k, n, t in _items(salt, scope, x)))
        return len(safe)

    def clear(self) -> int:
        if not self.path.exists():
            return 0
        with self._db(True) as (db, _):
            count = db.execute("SELECT count(*) FROM checkpoints").fetchone()[0]
            db.execute("DELETE FROM checkpoints")
            db.execute("UPDATE metadata SET salt=? WHERE id=1", (secrets.token_bytes(32),))
        return count


def export_summary(path: Path, snapshot: Snapshot) -> None:
    """Replace only the user-selected JSON file after a complete write."""
    if path.suffix.lower() != ".json" or path.is_symlink() or path.is_dir():
        raise StoreError("请另选普通 JSON 文件。")
    raw = (json.dumps(snapshot.summary(), ensure_ascii=False, indent=2) + "\n").encode("utf-8")
    tmp = None
    try:
        with tempfile.NamedTemporaryFile(mode="wb", prefix=".nx2-report-", suffix=".tmp",
                                         dir=str(path.parent), delete=False) as stream:
            tmp = Path(stream.name)
            if stream.write(raw) != len(raw):
                raise OSError("short write")
            stream.flush()
            os.fsync(stream.fileno())
        os.replace(tmp, path)
        tmp = None
    except OSError:
        raise StoreError("未能导出汇总。请检查保存位置，原文件未被替换。") from None
    finally:
        if tmp is not None:
            try:
                tmp.unlink()
            except OSError:
                pass
