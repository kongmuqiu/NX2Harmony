"""Transcode validated BC streams on the owner's PC. No asset discovery or network.
Use the SW5 architecture and its unaltered encoder libraries. Version 2 stores a
checksum per payload, supports both BC6H float kinds without precision reduction,
and puts the index last to allow bounded one-pass construction.
"""

import argparse
import collections
import ctypes as c
import hashlib
import json
import os
from pathlib import Path
import struct
import sys
import time
import zlib
from concurrent.futures import ProcessPoolExecutor
import multiprocessing

MAGIC = b"NXBCPK02"
SREC = struct.Struct("<2BHHHI")
HEADER = struct.Struct("<8sIIQQQQQII")
ENTRY = struct.Struct("<QHHBBHQII")
VERSION = 2
MIB = 1 << 20


def require(ok, why):
    if not ok:
        raise ValueError(why)


def read(f, n):
    b = f.read(n)
    require(len(b) == n, "short stream")
    return b


def batches(f, bc, stats):
    require(read(f, 8) == b"BCSLICE1", "unsupported stream")
    acc = []
    size = 0
    while True:
        head = f.read(SREC.size)
        if not head:
            break
        fmt, levels, w, h, layers, n = SREC.unpack(head)
        require(
            0x41 <= fmt <= 0x50
            and 0 < w <= 16384
            and 0 < h <= 16384
            and 1 <= layers <= 2048
            and 0 < levels <= 16
            and 0 < n <= 256 * MIB,
            "invalid texture",
        )
        fmt = bc.ref.canon(fmt)
        layout = []
        for m in range(levels):
            x, y = max(1, w >> m), max(1, h >> m)
            pitch = ((x + 3) // 4) * bc.ref.bpb(fmt)
            rows = (y + 3) // 4
            layout.append((x, y, pitch, rows))
        require(n == layers * sum(p * r for x, y, p, r in layout), "stream extent mismatch")
        stats["textures"] += 1
        for a in range(layers):
            for x, y, pitch, rows in layout:
                data = read(f, pitch * rows)
                acc.append((fmt, x, y, pitch, rows, data))
                stats["slices"] += 1
                stats["source_bytes"] += len(data)
                size += len(data)
                if size >= 4 * MIB or len(acc) >= 1024:
                    yield acc
                    acc = []
                    size = 0
    if acc:
        yield acc


def source_batches(streams, bc, stats):
    for stream in streams:
        with stream.open("rb", buffering=8 * MIB) as f:
            yield from batches(f, bc, stats)


def encode_batch(batch, config, compress=False):
    import bcpack_build as bc
    result = []
    acc = collections.Counter()
    sse = bc.G["sse"]
    for key, data, pitch, kind in batch:
        hs, w, h, fmt = key
        addr = bc.addr(data)
        size = bc.ref.out_bytes(kind, w, h)
        if kind in bc.ETC_KINDS:
            buf, n = bc.encode(fmt, addr, pitch, w, h, kind, acc)
            require(n == size, "invalid ETC2 result")
        else:
            buf = c.create_string_buffer(size)
            rc = sse.L.bcx_transcode(fmt, addr, pitch, w, h, buf, int(bool(config & 2)), 0)
            require(rc == 0, "BC decoder failed")
        chk = sse.L.bcx_xxh64(c.addressof(buf), size) & 0xFFFFFFFF
        flags = 0
        if compress and 4096 <= size <= 4 * MIB:
            # Lossless storage only. Always verify the original expanded staging checksum.
            stored = zlib.compress(buf.raw, 5)
            if len(stored) + 128 < size:
                require(zlib.decompress(stored) == buf.raw, "lossless round-trip failed")
                flags = 1
                buf = stored
        result.append((key, kind, buf if flags else buf.raw, chk, flags, size))
    return result, acc


def write_batch(f, entries, job, stats, q):
    result, acc = job.result()
    q.update(acc)
    for key, kind, out, chk, flags, size in result:
        off = f.tell()
        n = len(out)
        entries.append((key, kind, off, n, chk, flags))
        stats["stored_zlib"] += flags
        stats["expanded_bytes"] += size
        f.write(out)
        if n % 16:
            f.write(bytes((-n) % 16))
        stats["output_bytes"] += n
        stats[f"kind_{kind}"] += 1
        stats[f"fmt_{key[3]:02x}"] += 1


def build(stream, dest, bc, workers, both=True, e5=False, compress=False):
    tmp = dest.with_suffix(dest.suffix + ".partial")
    require(not dest.exists() and not tmp.exists(), "output must be new")
    config = 1 | int(e5) << 1 | bc.QUALITY << 8 | 1 << 16
    sse = bc.G["sse"]
    seen = {}
    entries = []
    stats = collections.Counter()
    q = collections.Counter()
    start = time.monotonic()
    last = start
    # The stock SW5 codec selects ETC search quality through a process-global
    # variable in phone_glue.c. Sharing it across concurrent ctypes calls makes
    # the chosen pixels depend on scheduling. This x86 Linux container has
    # already joined the input workers. Fork one private codec state per worker,
    # exactly as the SW5 builder does, then commit in source order.
    ctx = multiprocessing.get_context("fork")
    with tmp.open("xb", buffering=8 * MIB) as out, ProcessPoolExecutor(max_workers=workers, mp_context=ctx) as pool:
        out.write(bytes(HEADER.size))
        jobs = collections.deque()
        for batch in source_batches(stream, bc, stats):
            pending = []
            for fmt, w, h, pitch, rows, data in batch:
                hs = sse.tree_hash(bc.addr(data), pitch, pitch, rows)
                check = hashlib.blake2s(data, digest_size=16).digest()
                for fcode in (fmt, 0x83 - fmt) if both and fmt in (0x41, 0x42) else (fmt,):
                    kind = bc.ref.kind(fcode, True, e5)
                    key = (hs, w, h, fcode)
                    prior = seen.get(key)
                    if prior is not None:
                        require(prior == check, "slice key collision")
                        stats["deduplicated"] += 1
                    else:
                        seen[key] = check
                        pending.append((key, data, pitch, kind))
            if pending:
                jobs.append(pool.submit(encode_batch, pending, config, compress))
            if len(jobs) >= workers + 2:
                write_batch(out, entries, jobs.popleft(), stats, q)
            now = time.monotonic()
            if now - last > 12:
                print(
                    "building",
                    stats["textures"],
                    "textures",
                    stats["slices"],
                    "slices",
                    len(entries),
                    "unique written",
                    round(out.tell() / MIB),
                    "MiB",
                    round(now - start, 1),
                    "seconds",
                    flush=True,
                )
                last = now
        while jobs:
            write_batch(out, entries, jobs.popleft(), stats, q)
        require(len(seen) == len(entries) > 0 and len(entries) <= 4000000, "invalid index size")
        require(q[8] <= q[4] and q[8] <= q[5] and q[8] <= q[6], "ETC error regression")
        index_at = out.tell()
        index = b"".join(
            ENTRY.pack(*k, kind, flags, off, n, chk) for k, kind, off, n, chk, flags in sorted(entries)
        )
        out.write(index)
        length = out.tell()
        out.seek(0)
        out.write(
            HEADER.pack(
                MAGIC,
                VERSION,
                config,
                len(entries),
                index_at,
                HEADER.size,
                length,
                sse.xxh64(index),
                bc.TOOL,
                0,
            )
        )
        out.flush()
        os.fsync(out.fileno())
    report = {
        "version": VERSION,
        "config": config,
        "seconds": round(time.monotonic() - start, 2),
        "length": length,
        "entries": len(entries),
        "stats": dict(stats),
        "etc": {
            "candidates": bc.CANDS,
            "error": [q[4], q[5], q[6]],
            "kept": q[8],
            "texels": q[14],
            "blocks": q[10],
            "alpha_error": q[13],
        },
    }
    print("checking", json.dumps(report), flush=True)
    report.update(verify(tmp, bc))
    require(not dest.exists(), "destination appeared")
    tmp.rename(dest)
    dest.with_suffix(dest.suffix + ".json").write_text(json.dumps(report, indent=2) + "\n")
    return report


def verify(p, bc):
    sse = bc.G["sse"]
    length = p.stat().st_size
    sha = hashlib.sha256()
    with p.open("rb", buffering=8 * MIB) as f:
        h = read(f, HEADER.size)
        sha.update(h)
        magic, ver, cfg, count, ioff, start, size, ihash, tool, pad = HEADER.unpack(h)
        require(
            magic == MAGIC
            and ver == VERSION
            and start == HEADER.size
            and size == length
            and 0 < count <= 4000000
            and not pad
            and ioff + count * ENTRY.size == length,
            "invalid header",
        )
        f.seek(ioff)
        index = read(f, count * ENTRY.size)
        require(sse.xxh64(index) == ihash, "invalid index checksum")
        prev = None
        byoff = []
        for hs, w, ht, fmt, k, flags, off, n, chk in ENTRY.iter_unpack(index):
            key = hs, w, ht, fmt
            require(
                (prev is None or key > prev)
                and 0 < w <= 16384
                and 0 < ht <= 16384
                and 0x41 <= fmt <= 0x50
                and bc.ref.canon(fmt) == fmt
                and flags in (0, 1),
                "invalid entry",
            )
            want = bc.ref.out_bytes(k, w, ht)
            require(
                k == bc.ref.kind(fmt, bool(cfg & 1), bool(cfg & 2))
                and (n == want if not flags else 0 < n < want <= 4 * MIB),
                "inconsistent format",
            )
            byoff.append((off, n, chk, flags, want))
            prev = key
        f.seek(start)
        for off, n, chk, flags, want in sorted(byoff):
            require(f.tell() == off and off + n <= ioff and off % 16 == 0, "invalid payload location")
            b = read(f, n)
            sha.update(b)
            if flags:
                dec = zlib.decompressobj()
                b = dec.decompress(b, want + 1)
                require(
                    len(b) == want and dec.eof and not dec.unused_data and not dec.unconsumed_tail,
                    "invalid stored data",
                )
            require(sse.xxh64(b) & 0xFFFFFFFF == chk, "corrupt payload")
            pad = read(f, (-n) % 16)
            sha.update(pad)
            require(not any(pad), "invalid alignment")
        require(f.tell() == ioff, "trailing payload")
        sha.update(index)
    return {"verified": count, "sha256": sha.hexdigest()}


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--tools", type=Path, required=True)
    ap.add_argument("--lib", type=Path, required=True)
    ap.add_argument("--stream", type=Path, action="append")
    ap.add_argument("--pack", type=Path, required=True)
    ap.add_argument("--workers", type=int, default=8)
    ap.add_argument("--verify", action="store_true")
    ap.add_argument("--e5", action="store_true")
    ap.add_argument(
        "--zlib",
        action="store_true",
        help="Compress staging payloads losslessly; requires NXBC_USE_ZLIB in the reader",
    )
    ap.add_argument(
        "--single-bc1",
        action="store_true",
        help="Emit only the declared BC1 kind for sources with known alpha usage",
    )
    args = ap.parse_args()
    require(1 <= args.workers <= 32, "invalid worker count")
    if not __debug__:
        raise SystemExit("self-tests require Python assertions")
    sys.path.insert(0, str(args.tools.resolve()))
    import bcpack_build as bc

    s = bc.Bcx(args.lib / "libbcx-sse41.so")
    h = bc.Bcx(args.lib / "libbcx-hq.so")
    s.selftest()
    h.selftest()
    bc.selftest_best(h, s)
    bc.G.update(sse=s, hq=h)
    print("encoder and hash self-tests passed", flush=True)
    if args.verify:
        r = verify(args.pack, bc)
    else:
        require(args.stream and all(p.is_file() for p in args.stream), "expected explicit BC stream")
        r = build(
            args.stream, args.pack, bc, args.workers, both=not args.single_bc1, e5=args.e5, compress=args.zlib
        )
    print("read-back verified", r["verified"], "entries")


if __name__ == "__main__":
    main()
