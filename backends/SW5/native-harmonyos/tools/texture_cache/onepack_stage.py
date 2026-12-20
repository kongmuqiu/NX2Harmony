"""Read graphics from a local prepared Z-A image and stage bounded texture containers.

Windows uses its own optional Rust decompressor. Only the resulting temporary
stream crosses into the offline tools container. Never stage item names.
"""

from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
import ctypes
import struct
import argparse
from concurrent.futures import ThreadPoolExecutor
from source_index import prepared, LIMIT

u16 = struct.Struct("<H").unpack_from
i32 = struct.Struct("<i").unpack_from
u32 = struct.Struct("<I").unpack_from
u64 = struct.Struct("<Q").unpack_from


def field(d, t, i):
    v = t - i32(d, t)[0]
    if v < 0 or v + 4 > len(d):
        raise ValueError("bad table")
    if 4 + 2 * i >= u16(d, v)[0]:
        return 0
    k = u16(d, v + 4 + 2 * i)[0]
    return t + k if k else 0


def vector(d, t, i, item):
    p = field(d, t, i)
    if not p:
        return 0, 0
    v = p + u32(d, p)[0]
    n = u32(d, v)[0]
    start = v + 4
    if start + item * n > len(d):
        raise ValueError("invalid vector")
    return start, n


def jobs(d):
    if bytes(d[:8]) != b"ONEPACK\0":
        raise ValueError("missing file")
    s = u64(d, 8)[0]
    r = s + u32(d, s)[0]
    off, n = vector(d, r, 1, 8)
    if n > 500000:
        raise ValueError("too many packs")
    for i in sorted(u64(d, off + 8 * j)[0] for j in range(n)):
        pr = i + u32(d, i)[0]
        p, count = vector(d, pr, 1, 4)
        if count > 1000000:
            raise ValueError("too many items")
        items = []
        for ix in range(p, p + 4 * count, 4):
            t = ix + u32(d, ix)[0]
            a = field(d, t, 1)
            b = field(d, t, 3)
            st, sz = vector(d, t, 4, 1)
            comp = d[a] if a else 0
            size = u64(d, b)[0] if b else 0
            if max(size, sz) > 256 * 1024**2:
                raise ValueError("item too large")
            items.append((st, sz, size, comp))
        yield items


def expand(d, rec, unpack):
    st, sz, size, comp = rec
    data = bytes(d[st : st + sz])
    if comp != 3:
        if sz != size:
            raise ValueError("unsupported compression")
        return data
    out = ctypes.create_string_buffer(size)
    ret = unpack(data, sz, out, size)
    if ret != size:
        raise ValueError("decompression failed")
    return out.raw


def records(data):
    count = 0
    for group in jobs(data):
        for rec in group:
            count += 1
            if count > 4000000:
                raise ValueError("index capacity")
            yield rec


def stage(source, decoder, output, workers, limit=0):
    if not 1 <= workers <= 8 or limit < 0:
        raise ValueError("invalid settings")
    lib = ctypes.CDLL(str(decoder.resolve(strict=True)))
    unpack = lib.unpack_bytes
    unpack.argtypes = [ctypes.c_char_p, ctypes.c_size_t, ctypes.c_void_p, ctypes.c_size_t]
    unpack.restype = ctypes.c_ssize_t
    count = 0
    with prepared(source) as (files, raw), output.open("xb") as stream:
        [entry] = [e for e in files if e["path"] == "arc/data.trpfs"]
        offset = entry["offset"]
        stream.write(b"NX2TEX01")
        with memoryview(raw)[offset : offset + entry["size"]] as data, ThreadPoolExecutor(workers) as pool:

            def member(rec):
                b = expand(data, rec, unpack)
                if b"BNTX\0\0\0\0" in b and b"BRTI" in b:
                    return b
                return None

            # Keep a bounded queue even on Python versions where Executor.map
            # eagerly submits its input iterable.
            pending = []
            current = 0

            def emit():
                nonlocal count
                for b in pool.map(member, pending):
                    if b:
                        if len(b) > LIMIT:
                            raise ValueError("oversize member")
                        stream.write(struct.pack("<I", len(b)))
                        stream.write(b)
                        count += 1
                pending.clear()

            for item in records(data):
                current += item[1] + item[2]
                pending.append(item)
                if len(pending) >= 64 or current >= 32 << 20:
                    emit()
                    current = 0
                    if limit and count >= limit:
                        break
            if pending:
                emit()
    if not count:
        raise ValueError("no supported texture containers")
    print("Staged", count, "graphics containers for local conversion")


if __name__ == "__main__":
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--source", required=True, type=Path)
    p.add_argument("--decoder", required=True, type=Path)
    p.add_argument("--output", required=True, type=Path)
    p.add_argument("--workers", type=int, default=4)
    p.add_argument("--sample", type=int, default=0)
    a = p.parse_args()
    stage(a.source, a.decoder, a.output, a.workers, a.sample)
