"""Synthetic fault injection at the host cache boundary, run under Linux."""

import pathlib, sys, subprocess, os, struct, tempfile, zlib

root = pathlib.Path(__file__).resolve().parents[2]
base = root / "backends"
sys.path.insert(0, str(base / "SW5" / "native-harmonyos" / "sw5" / "bcpack"))
import bcpack_ref as ref

headers = [
    base / n / "native-harmonyos" / "overlay" / "android" / "gfx" / "vk_pc_bc.h"
    for n in ["LZA", "NativeGames-harmonyos", "MKW", "OOT", "KSA"]
]
assert len({h.read_bytes() for h in headers}) == 1
keys = sorted([(ref.slice_hash(bytes(range(32))), w, h, 0x4D) for w, h in [(8, 4), (4, 8)]])
raw = bytes(range(127, 95, -1))


def build(problem):
    entries = []
    for i, key in enumerate(keys):
        hs, w, h, f = key
        if i == 1 and problem == "duplicate":
            hs, w, h, f = keys[0]
        if problem == "invalidfmt":
            f = 0x4E
        kind = 3 if problem == "wrongkind" else 1
        payload_offset = 64 + i * 32 if problem != "outside" else 256
        entries.append(
            ref.ENT.pack(hs, w, h, f, kind, 0, payload_offset, len(raw), ref.xxh64(raw) & 0xFFFFFFFF)
        )
    ix = b"".join(entries)
    hd = ref.HDR.pack(
        b"NXBCPK02" if problem != "version" else b"SW5BCPK1",
        2,
        0x10301,
        2,
        128,
        64,
        128 + len(ix),
        ref.xxh64(ix),
        3,
        0,
    )
    b = bytearray(hd + raw + raw + ix)
    if problem == "checksum":
        b[-2] ^= 7
    if problem == "truncated":
        del b[-8:]
    if problem == "payload":
        b[96] ^= 7
    return b


with tempfile.TemporaryDirectory(prefix="bc-check-") as tmp:
    p = pathlib.Path(tmp)
    bin = p / "test"
    subprocess.run(
        [
            "gcc",
            "-D_GNU_SOURCE",
            "-std=c11",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-O2",
            "-pthread",
            "-DNXBC_USE_ZLIB=1",
            "-I",
            str(headers[0].parent),
            str(root / "tests" / "native" / "test_pc_bc.c"),
            "-lz",
            "-o",
            str(bin),
        ],
        check=True,
    )

    def check(test, **kw):
        subprocess.run([str(bin), test], cwd=p, env={**os.environ, **kw}, check=True)

    check("missing")
    file = p / "synthetic.bcpack"
    stage = p / "synthetic.bcpack.next"
    ready = p / "synthetic.bcpack.ready"
    data = build("ok")
    note = b"NX2BCOK1" + bytes(64) + data[:64]
    stage.write_bytes(data)
    check("missing")
    ready.write_bytes(note[:-2])
    check("missing")
    assert not file.exists()
    ready.write_bytes(note)
    check("ok")
    assert not stage.exists() and not ready.exists() and file.read_bytes() == data
    stage.write_bytes(build("wrongkind"))
    ready.write_bytes(note)
    check("ok")
    assert file.read_bytes() == data and stage.exists()
    # A valid but unrelated existing cache must survive even with a valid staged index.
    replacement = bytearray(data)
    replacement[56] = 4
    stage.write_bytes(replacement)
    ready.write_bytes(note[:72] + replacement[:64])
    check("ok")
    assert file.read_bytes() == data and stage.exists()
    ready.write_bytes(b"NX2BCOK1" + data[:64] + replacement[:64])
    stage.write_bytes(replacement[:-5])
    check("ok")
    assert file.read_bytes() == data and stage.exists()
    stage.write_bytes(replacement)
    check("ok")
    assert file.read_bytes() == replacement and not ready.exists() and not stage.exists()
    ready.write_bytes(b"NX2BCOK1" + data[:64] + replacement[:64])
    check("ok")
    assert not ready.exists()
    for issue in ("truncated", "checksum", "wrongkind", "duplicate", "invalidfmt", "outside", "version"):
        file.write_bytes(build(issue))
        check("bad")
    file.write_bytes(build("payload"))
    check("mutated")
    file.write_bytes(build("ok"))
    check("missing", TOTK_OHOS_BCPACK="0")
    check("ok")
    check("short")
    extra = p / "synthetic.extra.bcpack"
    extra.write_bytes(build("ok"))
    check("supplement")
    file.write_bytes(build("payload"))
    check("supplement")
    file.unlink()
    check("supplement")
    file.write_bytes(build("ok"))
    extra.write_bytes(build("truncated"))
    check("ok")
    tiles = p / "synthetic.terrain.bcpack"
    file.unlink()
    tiles.write_bytes(build("ok"))
    check("terrain")
    file.write_bytes(build("wrongkind"))
    check("terrain")
    file.write_bytes(build("ok"))
    tiles.write_bytes(build("outside"))
    check("ok")
    for case in ["ok", "oversized", "short", "corrupt", "trailing", "flags"]:
        plain = b"W" * 32
        z = zlib.compress(plain if case != "oversized" else b"W" * 65536)
        if case == "short":
            z = z[:-1]
        if case == "trailing":
            z += b"!"
        if case == "corrupt":
            z = b"!" + z[1:]
        ix = ref.ENT.pack(*keys[1], 1, 2 if case == "flags" else 1, 64, len(z), ref.xxh64(plain) & 0xFFFFFFFF)
        z += bytes(-len(z) % 16)
        hd = ref.HDR.pack(
            b"NXBCPK02", 2, 0x10301, 1, 64 + len(z), 64, 64 + len(z) + len(ix), ref.xxh64(ix), 3, 0
        )
        file.write_bytes(hd + z + ix)
        check("zlib" if case == "ok" else "bad" if case in ("oversized", "flags") else "bad-zlib")
print("5 copies identical, all positive and failure scenarios passed")
