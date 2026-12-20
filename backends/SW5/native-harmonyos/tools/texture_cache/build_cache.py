"""Convert a specified, already-prepared image into a private local cache.

Use a fresh output directory for each build. Keep each optional pack separate
so the player can leave terrain or embedded textures on live conversion.
"""

from __future__ import annotations

import argparse
from collections import Counter, deque
from concurrent.futures import ThreadPoolExecutor
import json
from pathlib import Path
import struct
import sys
from tempfile import TemporaryDirectory
import time

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
sys.path.insert(0, str(HERE.parents[1] / "sw5" / "bcpack"))
import bcpack_build as bc
from source_index import prepared, block, LIMIT
import surfaces as layout
import encoder

PARTS = {
    "za": ("main",),
    "totk": ("main", "extra"),
    "ksa": ("main",),
    "oot": ("main", "terrain"),
    "mkw": ("main", "extra", "terrain"),
}


def suffix(game, part):
    if part == "terrain":
        return (".extm",)
    if part == "extra":
        return (".zs",)
    if game == "ksa":
        return (".bfres.cmp", ".arc.cmp", ".ptcl.cmp")
    if game == "totk":
        return (".bntx.zs", ".txtg")
    return (".bntx.zs",)


def elements(game, part, items):
    extensions = suffix(game, part)
    for entry in items:
        name = entry["path"].lower()
        if not name.endswith(extensions):
            continue
        if part == "extra" and name.endswith((".bntx.zs", "zsdic.pack.zs")):
            continue
        yield entry


def za_stream(path):
    with path.open("rb") as f:
        if f.read(8) != b"NX2TEX01":
            raise ValueError("unknown private stage format")
        while True:
            size = f.read(4)
            if not size:
                break
            (n,) = struct.unpack("<I", size)
            if not 0 < n <= LIMIT:
                raise ValueError("invalid container size")
            b = f.read(n)
            if len(b) != n:
                raise ValueError("truncated private stage")
            yield b


def convert(lib, game, part, buf, entry, dicts):
    info = Counter(items=1)
    unsupported = Counter()
    out = b""
    try:
        if game == "za":
            data = entry
        elif part == "terrain":
            if game == "oot":
                out = b"".join(layout.one(lib, f, d) for f, d in layout.select(entry, buf))
            else:
                out = layout.tile(lib, block(buf, entry), info)
            if not out:
                info["unsupported_terrain"] += 1
            return out, info
        elif part == "extra":
            if buf[entry["offset"] : entry["offset"] + 4] != b"\x28\xb5\x2f\xfd":
                return out, info
            data = layout.dec(block(buf, entry), dicts)
            if b"BNTX\0\0\0\0" not in data:
                return out, info
        elif entry["path"].lower().endswith(".txtg"):
            return layout.parsed(lib, block(buf, entry), info), info
        else:
            data = layout.decode(entry, buf)
        out = layout.convert_item(lib, data, info, unsupported)
        info["unsupported_layouts"] += sum(unsupported.values())
    except (ValueError, struct.error, OverflowError, RuntimeError, layout.zstd.ZstdError):
        # A cache cannot replace an unsupported source. Preserve the original
        # live path and surface skipped entries in the result, never their names.
        info["skipped_items"] += 1
        out = b""
    return out, info


def generate(game, part, source, lib, spool, workers, sample=0):
    stats = Counter()
    start = time.monotonic()
    with spool.open("xb", buffering=4 << 20) as w:
        w.write(b"BCSLICE1")

        def read(items, buf=None, dicts=None):
            def consume(task):
                data, metrics = task.result()
                stats.update(metrics)
                if data:
                    stats["converted_items"] += 1
                    w.write(data)
                if stats["items"] % 10000 == 0:
                    print(
                        "Preparing",
                        part,
                        stats["items"],
                        "items",
                        round(time.monotonic() - start, 1),
                        "s",
                        flush=True,
                    )

            pending = deque()
            with ThreadPoolExecutor(min(workers, 4)) as pool:
                for row in items:
                    pending.append(pool.submit(convert, lib, game, part, buf, row, dicts))
                    if len(pending) >= min(workers, 4) + 1:
                        consume(pending.popleft())
                        if sample and stats["converted_items"] >= sample:
                            break
                while pending:
                    consume(pending.popleft())

        if game == "za":
            read(za_stream(source))
        else:
            with prepared(source) as (files, buf):
                selected = sorted(elements(game, part, files), key=lambda e: e["offset"])
                read(selected, buf, layout.dictionaries(files, buf) if part == "extra" else None)
    if not stats["converted_items"]:
        raise ValueError("no supported BC payloads in this selection")
    return dict(stats)


def init_lib(folder):
    if not __debug__:
        raise ValueError("run with assertions enabled")
    s = bc.Bcx(folder / "libbcx-sse41.so")
    h = bc.Bcx(folder / "libbcx-hq.so")
    s.selftest()
    h.selftest()
    bc.selftest_best(h, s)
    bc.G.update(sse=s, hq=h)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("game", choices=tuple(PARTS))
    p.add_argument("--source", type=Path, required=True)
    p.add_argument("--output", type=Path, required=True)
    p.add_argument("--lib", type=Path, required=True)
    p.add_argument("--part", choices=["all", "main", "extra", "terrain"], default="main")
    p.add_argument("--workers", type=int, default=6)
    p.add_argument("--sample", type=int, default=0, help="Test only. Produces a distinct, non-deployable file.")
    p.add_argument("--verify", action="store_true")
    a = p.parse_args()
    if not 1 <= a.workers <= 24 or a.sample < 0:
        p.error("invalid worker or sample count")
    parts = PARTS[a.game]
    if a.part != "all":
        if a.part not in parts:
            p.error("unsupported game and part")
        parts = [a.part]
    init_lib(a.lib)
    lib = layout.openlib(a.game, a.lib)
    for part in parts:
        stem = a.game + ("" if part == "main" else "." + part)
        if a.sample:
            stem += "-probe"
        dest = a.output / (stem + ".bcpack")
        if a.verify:
            print("Verified", part, encoder.verify(dest, bc)["verified"], "entries")
            continue
        if dest.exists() or dest.with_suffix(".bcpack.json").exists():
            raise ValueError("output already exists")
        with TemporaryDirectory(prefix=".slice-", dir=a.output) as d:
            spool = Path(d) / "input.stream"
            metrics = generate(a.game, part, a.source, lib, spool, a.workers, a.sample)
            print("Source counts", json.dumps(metrics), flush=True)
            report = encoder.build(
                [spool],
                dest,
                bc,
                a.workers,
                both=not (a.game == "mkw" and part == "terrain"),
                e5=a.game in ("mkw", "oot", "ksa"),
                compress=a.game == "oot" and part == "terrain",
            )
            report.update(game=a.game, part=part, sample=a.sample, source_counts=metrics)
            dest.with_suffix(".bcpack.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
            print("Read-back verified", part, report["verified"], "entries", flush=True)


if __name__ == "__main__":
    main()
