"""Stream supported BC slices. Unsupported layouts stay on the runtime converter.

Run inside nativegames-tools with an explicit, read-only prepared source. The
format fields in the optional TexToGo reader were checked against TxtgSharp.
"""

from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
import ctypes as C
import struct
from compression import zstd
from lz4.frame import LZ4FrameDecompressor
from source_index import block, LIMIT

u32 = struct.Struct("<I").unpack_from
u64 = struct.Struct("<Q").unpack_from
formats = {
    0x1A01: 0x42,
    0x1A06: 0x42,
    0x1B01: 0x43,
    0x1B06: 0x43,
    0x1C01: 0x44,
    0x1C06: 0x44,
    0x1D01: 0x49,
    0x1D02: 0x4A,
    0x1E01: 0x4B,
    0x1E02: 0x4C,
    0x1F05: 0x4F,
    0x1F0A: 0x50,
    0x2001: 0x4D,
    0x2006: 0x4D,
}
record = struct.Struct("<2BHHHI")


def surfaces(b):
    pos = 0
    while True:
        ix = b.find(b"BNTX\0\0\0\0", pos)
        if ix < 0:
            return
        pos = ix + 8
        if (
            ix + 0x40 > len(b)
            or b[ix + 0xC : ix + 0xE] != b"\xff\xfe"
            or b[ix + 32 : ix + 36] not in (b"NX  ", b"Ounc")
        ):
            continue
        end = ix + u32(b, ix + 0x1C)[0]
        count = u32(b, ix + 0x24)[0]
        first = ix + u64(b, ix + 0x28)[0]
        if count > 131072 or end > len(b) or first + 8 * count > end or end < ix + 0x40:
            raise ValueError("container range")
        for k in range(count):
            j = ix + u64(b, first + 8 * k)[0]
            if j + 120 > end or b[j : j + 4] != b"BRTI":
                raise ValueError("bad texture pointer")
            flags, dim, tile, swiz, levels, samples, pad, fmt, usage, w, h, z, layers, pkg = struct.unpack_from(
                "<BBHHHHHIIIIIII", b, j + 16
            )
            size = u32(b, j + 0x50)[0]
            table = ix + u64(b, j + 0x70)[0]
            # Some vertically stacked, non-BC images exceed the Vulkan 2D
            # size used for BC. Do not treat a native image as a failed BC job.
            if not 0x1A00 <= fmt <= 0x20FF:
                continue
            if not (1 <= w <= 16384 and 1 <= h <= 16384 and 1 <= layers <= 2048 and 1 <= z <= 2048):
                raise ValueError("bad geometry")
            if levels > 16 or not levels or table + levels * 8 > end:
                raise ValueError("bad levels")
            mip = [ix + n for n in struct.unpack_from(f"<{levels}Q", b, table)]
            if mip[0] + size > end or any(o < mip[0] or o >= mip[0] + size for o in mip):
                raise ValueError("bad payload")
            yield (fmt, w, h, z, layers, levels, pkg, tile, dim, flags, samples, size, mip)
        pos = end


def dec(b, dct=None):
    info = zstd.get_frame_info(b)
    if info.decompressed_size is not None and info.decompressed_size > LIMIT:
        raise ValueError("oversize frame")
    dictionary = (dct or {}).get(info.dictionary_id)
    if info.dictionary_id and dictionary is None:
        raise ValueError("missing dictionary")
    reader = zstd.ZstdDecompressor(
        zstd_dict=dictionary, options={zstd.DecompressionParameter.window_log_max: 28}
    )
    raw = reader.decompress(b, max_length=LIMIT + 1)
    if len(raw) > LIMIT or not reader.eof or reader.unused_data:
        raise ValueError("invalid compressed frame")
    return raw


def dictionaries(files, m):
    paths = [e for e in files if e["path"].endswith("ZsDic.pack.zs")]
    if not paths:
        return {}
    b = dec(block(m, paths[0]))
    if b[:4] != b"SARC" or b[20:24] != b"SFAT":
        raise ValueError("unknown dictionary pack")
    base = struct.unpack_from("<I", b, 12)[0]
    count = struct.unpack_from("<H", b, 26)[0]
    ds = {}
    if count > 64:
        raise ValueError("large dictionary count")
    for i in range(count):
        start, end = struct.unpack_from("<II", b, 40 + 16 * i)
        if not 0 <= start < end <= len(b) - base:
            raise ValueError("invalid dictionary member")
        d = zstd.ZstdDict(b[base + start : base + end])
        if d.dict_id:
            ds[d.dict_id] = d
    return ds


def decode(e, m):
    b = block(m, e)
    if e["path"].endswith(".cmp"):
        n = struct.unpack_from("<I", b)[0]
        if not n or n > 256 * 2**20:
            raise ValueError("invalid output size")
        d = LZ4FrameDecompressor()
        result = d.decompress(b[4:], max_length=n + 1)
        if len(result) != n or not d.eof or d.unused_data:
            raise ValueError("invalid LZ4")
        return result
    return dec(b)


def openlib(title, lab):
    nvn = C.CDLL(str(lab / ("linear-" + title + ".so"))).linear_slices
    nvn.argtypes = (
        [C.c_char_p, C.c_uint64] + [C.c_uint32] * 7 + [C.c_int, C.POINTER(C.c_uint64), C.c_void_p, C.c_uint64]
    )
    nvn.restype = C.c_int64
    return nvn


def convert_item(nvn, data, c, failed):
    out = []
    budget = LIMIT
    c["all_items"] += 1
    for fmt, w, h, z, layers, levels, pkg, tile, dim, flags, samples, size, mip in surfaces(data):
        c["textures"] += 1
        if not 0x1A00 <= fmt <= 0x20FF:
            continue
        c["bc"] += 1
        c["bc_storage"] += size
        c[f"fmt_{fmt:x}"] += 1
        f = formats.get(fmt)
        if (
            f is None
            or tile != 0
            or dim not in (2, 3)
            or samples != 1
            or flags not in (1, 9, 15)
            or z < 1
            or (dim == 2 and z != 1)
            or (dim == 3 and layers > 1)
        ):
            failed["unsupported layout", hex(fmt), tile, dim, flags, samples, z] += 1
            continue
        bpb = 8 if f in (0x42, 0x49, 0x4A) else 16
        lengths = [
            ((max(w >> l, 1) + 3) // 4) * ((max(h >> l, 1) + 3) // 4) * bpb * max(1, z >> l)
            for l in range(levels)
        ]
        n = sum(lengths) * layers
        if not n or n > size or size > 256 * 2**20:
            failed["invalid size", w, h, z, layers, levels, size, n, flags] += 1
            continue
        budget -= n
        if budget < 0:
            raise ValueError("unsupported expansion")
        dst = C.create_string_buffer(n)
        mips = (C.c_uint64 * levels)(*(p - mip[0] for p in mip))
        ret = nvn(
            data[mip[0] : mip[0] + size],
            size,
            f,
            w,
            h,
            layers,
            levels,
            pkg & 255,
            z,
            int(bool(flags & 4)),
            mips,
            dst,
            n,
        )
        if ret != n:
            failed[ret, hex(fmt), w, h, z, layers, levels, hex(pkg), flags, size] += 1
            continue
        if z == 1:
            out.extend((record.pack(f, levels, w, h, layers, n), dst.raw))
        else:
            raw = dst.raw
            k = 0
            for m, ln in enumerate(lengths):
                out.extend(
                    (record.pack(f, 1, max(1, w >> m), max(1, h >> m), max(1, z >> m), ln), raw[k : k + ln])
                )
                k += ln
        c["ok"] += 1
        c["slices"] += sum(max(1, z >> m) * layers for m in range(levels))
        c["bytes"] += n
    return b"".join(out)


PACK = {
    0x202: 0x42,
    0x302: 0x42,
    0x203: 0x42,
    0x303: 0x42,
    0x305: 0x42,
    0x505: 0x44,
    0x602: 0x49,
    0x605: 0x49,
    0x606: 0x49,
    0x607: 0x49,
    0x609: 0x49,
    0x702: 0x4B,
    0x703: 0x4B,
    0x705: 0x4B,
    0x707: 0x4B,
    0x709: 0x4B,
    0x901: 0x4D,
}
NATIVE = {0x101, 0x102, 0x105, 0x106, 0x107, 0x109, 0x10A, 0x10C, 0xA0A, 0xB0B, 0xC0C}


def geometry(w, h, bpb, base_h):
    pitch = ((w + 3) // 4) * bpb
    rows = (h + 3) // 4
    y0 = (base_h + 3) // 4
    gobs = max(1, (y0 + y0 // 2) // 8)
    th = min(4, gobs.bit_length() - 1)
    while th and rows <= (4 << th):
        th -= 1
    gob_width = (pitch + 63) // 64
    bh = 8 << th
    n = ((rows + bh - 1) // bh) * gob_width * (512 << th)
    x = pitch - 1
    y = rows - 1
    gob = (y // bh * gob_width + x // 64) * (512 << th) + (y % bh // 8) * 512
    last = gob + ((x >> 5) & 1) * 256 + ((y >> 1) & 3) * 64 + ((x >> 4) & 1) * 32 + (y & 1) * 16 + (x & 15) + 1
    return pitch * rows, th, last, n


def parsed(nvn, b, c):
    if len(b) < 80 or struct.unpack_from("<H", b)[0] != 80 or b[4:8] != b"6PK0":
        raise ValueError("unexpected container")
    fmt = struct.unpack_from("<H", b, 60)[0]
    w, h, z, levels = struct.unpack_from("<HHHB", b, 8)
    if fmt in NATIVE:
        c["native"] += 1
        return b""
    if fmt not in PACK:
        raise ValueError("unsupported format")
    f = PACK[fmt]
    bpb = 8 if f in (0x42, 0x49) else 16
    if not (0 < w <= 16384 and 0 < h <= 16384 and 0 < z <= 2048 and 0 < levels <= 16):
        raise ValueError("invalid dimensions")
    count = z * levels
    offset = 80 + 12 * count
    if offset > len(b):
        raise ValueError("invalid table")
    seen = set()
    out = []
    budget = LIMIT
    for i in range(count):
        layer, mip, typ = struct.unpack_from("<HBB", b, 80 + i * 4)
        size, flags = struct.unpack_from("<II", b, 80 + 4 * count + 8 * i)
        if layer >= z or mip >= levels or (layer, mip) in seen or not size or offset + size > len(b):
            raise ValueError("bad slice")
        seen.add((layer, mip))
        raw = dec(b[offset : offset + size])
        offset += size
        x = max(w >> mip, 1)
        y = max(h >> mip, 1)
        length, th, last, cap = geometry(x, y, bpb, h)
        if cap > 256 * 2**20 or len(raw) < last or len(raw) > cap:
            raise ValueError(
                f"inconsistent storage {fmt:x}/{w}x{h}/{mip} declared={len(raw)} needed={last} cap={cap}"
            )
        budget -= length
        if budget < 0:
            raise ValueError("unsupported expansion")
        dst = C.create_string_buffer(length)
        # A frame may omit the unreferenced tail of its last storage tile.
        n = nvn(raw.ljust(cap, b"\0"), cap, f, x, y, 1, 1, th, 1, 0, (C.c_uint64 * 1)(0), dst, length)
        if n != length:
            raise ValueError(f"tiling {n}")
        out.extend((record.pack(f, 1, x, y, 1, n), dst.raw))
    if offset != len(b):
        raise ValueError("trailing bytes")
    c["bc"] += 1
    c["slices"] += count
    c["fmt_%02x" % f] += 1
    return b"".join(out)


formats_terrain = {
    (1, 4, 1, 128, 198, 8, 139264): 0x4B,  # one two-component plane
    (1, 4, 6, 128, 200, 8, 835584): 0x4F,  # six signed high dynamic range planes
}


def select(t, m):
    b = block(m, t)
    if not (b.startswith(b"TARB") and len(b) > 24 and struct.unpack_from("<I", b, 16)[0] + 20 == len(b)):
        raise ValueError("terrain header")
    d = dec(b[20:])
    if len(d) < 52 or len(d) != struct.unpack_from("<I", b, 12)[0]:
        raise ValueError("extent mismatch")
    off, size = struct.unpack_from("<II", d, 44)
    if len(d) != 44 + off + size:
        raise ValueError("inconsistent tile")
    key = d[0], d[1], d[3], d[20], d[23], off, size
    f = formats_terrain.get(key)
    if f is None:
        return
    for j in range(d[3]):
        st = 44 + off + j * 139264
        x = d[st : st + 139264]
        yield f, x


def one(lib, f, x, height=3):
    w = h = 260
    n = 65 * 65 * 16
    dst = C.create_string_buffer(n)
    r = lib(x, len(x), f, w, h, 1, 1, height, 1, 0, (C.c_uint64 * 1)(0), dst, n)
    if r != n:
        raise ValueError("layout mismatch")
    return record.pack(f, 1, w, h, 1, n) + dst.raw


EXTENTS = {
    (1, 4, 0x80, 0x30, 41472): (0x42, 260),
    (2, 4, 0x80, 0x30, 147968): (0x42, 516),
    (1, 4, 0x80, 0x34, 78336): (0x44, 260),
}


def tile(lib, source, c):
    if source[:4] != b"TARB" or len(source) < 24 or struct.unpack_from("<I", source, 16)[0] + 20 != len(source):
        raise ValueError("unsupported terrain envelope")
    b = dec(source[20:])
    if len(b) < 52 or len(b) != struct.unpack_from("<I", source, 12)[0]:
        raise ValueError("bad terrain length")
    offset, size = struct.unpack_from("<II", b, 44)
    layout = (b[0], b[1], b[20], b[23], size)
    if layout not in EXTENTS:
        c["excluded"] += 1
        return b""
    fmt, side = EXTENTS[layout]
    if offset != 8 or 44 + offset + size != len(b):
        raise ValueError("bad tile extent")
    pitch = ((side + 3) // 4) * (8 if fmt == 0x42 else 16)
    rows = (side + 3) // 4
    if ((pitch + 63) // 64) * ((rows + 7) // 8) * 512 != size:
        raise ValueError("invalid block footprint")
    raw = b[44 + offset :]
    n = pitch * rows
    dst = C.create_string_buffer(n)
    rc = lib(raw, size, fmt, side, side, 1, 1, 0, 1, 0, (C.c_uint64 * 1)(0), dst, n)
    if rc != n:
        raise ValueError("incompatible tile")
    c["bc"] += 1
    c["ok"] += 1
    c["slices"] += 1
    c["bytes"] += n
    c[f"fmt_{fmt:x}_{side}"] += 1
    return record.pack(fmt, 1, side, side, 1, n) + dst.raw
