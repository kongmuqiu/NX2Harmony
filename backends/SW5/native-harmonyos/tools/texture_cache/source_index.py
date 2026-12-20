"""Identify bounded regions of existing, prepared local graphics data.

Index paths are selectors only. They never become filesystem paths.
"""

from pathlib import Path
import json
import mmap
from contextlib import contextmanager

LIMIT = 256 << 20


@contextmanager
def prepared(directory: Path):
    index = directory / "index.json"
    data = directory / "romfs.bin"
    if not all(f.is_file() and not f.is_symlink() for f in [index, data]):
        raise ValueError("expected a prepared image and index")
    if index.stat().st_size > 256 << 20:
        raise ValueError("oversize index")
    entries = json.loads(index.read_bytes())["files"]
    if not isinstance(entries, list) or not 0 < len(entries) <= 2000000:
        raise ValueError("invalid index")
    with data.open("rb") as f, mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ) as buf:
        for entry in entries:
            if not isinstance(entry, dict) or not isinstance(entry.get("path"), str):
                raise ValueError("invalid index member")
            start, n = entry.get("offset"), entry.get("size")
            if type(start) != int or type(n) != int or start < 0 or n < 0 or n > len(buf) - start:
                raise ValueError("invalid member bounds")
        yield entries, buf


def block(buf, entry):
    n = entry["size"]
    start = entry["offset"]
    if n > LIMIT or start < 0 or n < 0 or n > len(buf) - start:
        raise ValueError("unsupported item size")
    return buf[start : start + n]
