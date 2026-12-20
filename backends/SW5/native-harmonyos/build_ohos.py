# Build the Android port's native stack (the totk-android checkout named by TOTK_UPSTREAM, games/totk) for HarmonyOS with the OHOS SDK clang
# (aarch64-linux-ohos, musl). Mirrors games/totk/android/Makefile (the same source lists, parsed from it, and flags):
#   1. stage: the reference sources (runtime/, third_party/d2r_gfx/, android/gfx/, android/compat/) are copied to
#      <out>/src/games/totk, then native-harmonyos/overlay/ on top: the HarmonyOS changes are whole files there, so
#      `git diff --no-index <reference file> <overlay file>` shows each one. Unchanged files keep their time stamps.
#   2. compile: incremental (clang -MD inputs, compile flags and object contents), as many jobs as the machine has free now
#      (loadsched.py), below normal priority.
#   3. link: libtotk_ohos.so (runtime + NVN layer + backend + the HarmonyOS frontend, native-harmonyos/ohos/) and, with
#      --guest <embed folder> (gen_embed_ohos.py), libtotk_guest.so with the rewritten modules at their module offsets.
# usage: python build_ohos.py [--gpu null|vk] [--version oot131072|mkw917504|ksa327680|sw5196608] [--guest <embed dir>] [--only substring] [--no-link]
#                             [--print-cmds]
# --print-cmds stages as usual (the source lists are read from the staged tree), then prints every compile and link
# command with its full arguments, one per line, instead of running them: up-to-date objects too, so two trees give
# comparable lists (docs/DESIGN-SW5.md 4.5 item 8: flags, libraries and the runtime list, not oot_same.py's copied flags).
# Only the commands go to stdout; the progress lines go to stderr.
import argparse, contextlib, hashlib, json, os, re, shutil, subprocess, sys, time, concurrent.futures as cf
import functools
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import loadsched  # noqa: E402

from ohos_env import UPSTREAM, SDK   # TOTK_UPSTREAM / TOTK_OHOS_SDK, or native-harmonyos/local.ohos.env
import upstream  # noqa: E402
REF = UPSTREAM / "games" / "totk"
CC = SDK / "llvm" / "bin" / "clang.exe"
CXX = SDK / "llvm" / "bin" / "clang++.exe"
LIBCXX = [str(SDK / "llvm" / "lib" / "aarch64-linux-ohos" / "libc++.a"), str(SDK / "llvm" / "lib" / "aarch64-linux-ohos" / "libc++abi.a")]
SYSROOT = SDK / "sysroot"
PORT = HERE.parent
OPUS_INC = PORT / "artifacts/native-opus/source/opus-1.6.1/include"
OPUS_LIB = PORT / "artifacts/native-opus/build-ohos/opus/libopus.a"
VPX = PORT / "artifacts/native-vpx/ohos"
DAV1D = PORT / "artifacts/native-dav1d/ohos"   # build_dav1d_ohos.sh: AV1 for the Switch 2's nn::codec (ns2_av1.c)
STAGE_DIRS = ("runtime", "third_party/d2r_gfx", "android/gfx", "android/compat", "android/libtotk.map")

ap = argparse.ArgumentParser()
ap.add_argument("--gpu", default="null", choices=("null", "vk"))
# Per game version: the runtime/game_version.h block (VDEF), the game-patch file standing for $(PATCHES) in the reference
# Makefile's RUNTIME_C, and the game's own runtime sources (overlay/runtime, no reference counterpart).
#   oot131072  The Legend of Zelda: Ocarina of Time (Switch 2, v131072)
#   mkw917504  Mario Kart World 1.8.0 (v917504, docs/DESIGN-MKW.md 4.2): game_patches_mkw.c (the frame step, 4.5) and
#              mkw_hle.c (runtime_mkw_override, 4.6), both overlay/runtime
GAMES = {
    "oot131072": dict(vdef=["-DTOTK_GAME_OOT=1", "-DGAME_NS2=1"], patches="runtime/game_patches_oot.c", runtime=[]),
    "mkw917504": dict(vdef=["-DTOTK_GAME_MKW=1", "-DGAME_NS2=1"], patches="runtime/game_patches_mkw.c", runtime=["runtime/mkw_hle.c"],
                      backend=["android/gfx/vk_sparse.c"]),   # --gpu vk only: native sparse images (P3 phase 1, overlay/android/gfx)
    # Kirby Star Allies 4.0.0 (v327680, NintendoSDK 4.4.1, Switch 1 NVN1; docs/DESIGN-KSA.md): no GAME_NS2. ksa_hle.c is
    # runtime_ksa_override (SDK 4 takeovers), ksa_movie.c the movie::Decoder host (SDK 4 constructors; H.264/AAC through
    # OH_AVCodec, linked from the system's media libraries).
    # The umbrella macros come in here, not only from runtime/game_version.h, because eleven of the files they gate
    # include no header that defines them (docs/review/p0-gates.md:110-116; docs/DESIGN-SW5.md 4.2, as GAME_NS2 above):
    # GAME_SDK_OLD an SDK up to 10, GAME_INIT_START4 the sdk exports only the 4-argument nn::init::Start, GAME_MOVIE_HOST
    # the movie::Decoder host of ksa_movie.c. prepare_guest.sh's DEFS for ksa327680 carry the same three.
    "ksa327680": dict(vdef=["-DTOTK_GAME_KSA=1", "-DGAME_SDK_OLD=1", "-DGAME_INIT_START4=1", "-DGAME_MOVIE_HOST=1"], patches="runtime/game_patches_ksa.c",
                      runtime=["runtime/ksa_hle.c", "runtime/ksa_movie.c"],
                      libs=["-lnative_media_vdec", "-lnative_media_adec", "-lnative_media_acodec", "-lnative_media_codecbase", "-lnative_media_core"]),
    # Samurai Warriors 5 1.03 (v196608, NintendoSDK 10.6.0, Switch 1 NVN1; docs/DESIGN-SW5.md 4.2, 4.4): four modules
    # (gen_embed_ohos.py), no GAME_NS2. Two of Kirby's umbrella macros, not GAME_INIT_START4 (its sdk exports only the
    # 5-argument nn::init::Start; runtime/game_version.h stops a build that has it or lacks the other two). sw5_hle.c is
    # runtime_sw5_override (SW5's own takeovers, asked before everything else, docs/DESIGN-SW5.md section 5, S8); Kirby's
    # SDK <= 10 takeovers (ksa_hle.c) and movie::Decoder protocol layer (ksa_movie.c), with SW5's backends in
    # sw5_movie_be.c, which ksa_movie.c includes (VP9 through libvpx, linked for every game below; Vorbis through
    # third_party/stb_vorbis): no system media library (S11). game_patches_sw5.c starts empty. prepare_guest.sh's
    # sw5196608 DEFS carry the same three macros.
    "sw5196608": dict(vdef=["-DTOTK_GAME_SW5=1", "-DGAME_SDK_OLD=1", "-DGAME_MOVIE_HOST=1"], patches="runtime/game_patches_sw5.c",
                      runtime=["runtime/sw5_hle.c", "runtime/ksa_hle.c", "runtime/ksa_movie.c"]),
}
ap.add_argument("--version", default="oot131072", choices=tuple(GAMES))
ap.add_argument("--guest", type=Path, help="gen_embed_ohos.py output: also link libtotk_guest.so")
ap.add_argument("--only", default="")
ap.add_argument("--no-link", action="store_true")
ap.add_argument("--out", type=Path, help="default artifacts/harmonyos-native")
ap.add_argument("--print-cmds", action="store_true", help="print every compile and link command, one per line, without running them")
a = ap.parse_args()
LOG = sys.stderr if a.print_cmds else sys.stdout   # --print-cmds: stdout is the command list only
with contextlib.redirect_stdout(LOG):
    upstream.require()   # the overlay matches one commit of the Android port (UPSTREAM_PIN)
OUT = a.out or PORT / "artifacts" / "harmonyos-native"
SRC = OUT / "src" / "games" / "totk"
OBJ = OUT / f"obj-{a.gpu}"
LIB = OUT / f"lib-{a.gpu}"
t0 = time.time()


# ---- 1. stage ----
def display_compile_times(source: bytes) -> bytes:
    """Keep the panel's cached display key sensitive to both time and unit."""
    fields = (
        (b"key.compile.ms = decimal_key(p->compile_cost_ns / 1e6);",
         b"key.compile.ms = decimal_key(p->compile_cost_ns / 1e6);"
         b" if (key.compile.ms == -2) { int sec = decimal_key(p->compile_cost_ns / 1e9);"
         b" key.compile.ms = sec < 0 ? 20000 : 10000 + sec; }"),
        (b"decimal(a, key.compile.ms);",
         b"decimal(a, key.compile.ms >= 10000 ? key.compile.ms - 10000 : key.compile.ms);"),
        (b'"COMPILE %s %sMS", b, a',
         b'"COMPILE %s %s%s", b, key.compile.ms == 20000 ? "999+" : a, key.compile.ms >= 10000 ? "S" : "MS"'),
    )
    for before, after in fields:
        if source.count(before) != 1:
            raise ValueError("Review the pinned compile-time display format")
        source = source.replace(before, after)
    return source


def sync_file(src, dst):
    if src.name == "vk_overlay.c" and src.parent.name == "gfx":
        data = display_compile_times(src.read_bytes())
        if dst.exists() and dst.read_bytes() == data:
            return 0
        dst.parent.mkdir(parents=True, exist_ok=True)
        dst.write_bytes(data)
        return 1
    if dst.exists() and dst.stat().st_size == src.stat().st_size and dst.read_bytes() == src.read_bytes():
        return 0
    dst.parent.mkdir(parents=True, exist_ok=True)
    shutil.copy2(src, dst)
    return 1


changed = 0
overlay = HERE / "overlay"
overlaid = {p.relative_to(overlay).as_posix() for p in overlay.rglob("*") if p.is_file()}
for rel in STAGE_DIRS:
    base = REF / rel
    files = [base] if base.is_file() else [p for p in base.rglob("*") if p.is_file()]
    for p in files:
        r = p.relative_to(REF).as_posix()
        changed += sync_file(overlay / r if r in overlaid else p, SRC / r)
for r in overlaid:   # files new in the overlay (no reference counterpart)
    if not (REF / r).exists():
        changed += sync_file(overlay / r, SRC / r)
print(f"stage: {changed} files updated, {len(overlaid)} overlaid", flush=True, file=LOG)

# ---- source lists (games/totk/android/Makefile) ----
mk = (REF / "android" / "Makefile").read_text(encoding="utf-8").replace("\\\n", " ")
def mk_list(name):
    m = re.search(r"^%s :=(.*)$" % re.escape(name), mk, re.M)
    return m.group(1).split()
GAME = GAMES[a.version]
patches = GAME["patches"]   # overlay/runtime: the game-patch file of this version
_rt = mk_list("RUNTIME_C")
_rt = _rt[:next(i for i, t in enumerate(_rt) if t.startswith("$(if"))]   # the APP=1 / headless frontend choice ends the list
# The window build (vk) is the app build: TOTK_ANDROID_APP (the presenter's window code in android/gfx/vk_draw.c) with
# the HarmonyOS window frontend (ohos/frontend_ohos.c, which includes runtime/frontend_headless.c); the null build is
# the headless one.
APP = a.gpu == "vk"
RUNTIME_C = [t.replace("$(PATCHES)", patches) for t in _rt] + ([] if APP else ["runtime/frontend_headless.c"])
# overlay/runtime, no reference counterpart: the AudioOut server (audout:u) on OHAudio, and the Switch 2 host as
# MacNativeGames builds it for GAME_NS2 (offline services, SDK 20-22 calls, nn::codec video and Opus multistream)
RUNTIME_C += ["runtime/audio_out_ohos.c", "runtime/offline_host.c", "runtime/ns2_host.c", "runtime/ns2_codec.c", "runtime/ns2_av1.c", "runtime/ns2_audio.c", "runtime/ns2_sdk22.c", "runtime/ns2_opus_ms.c"]
RUNTIME_C += GAME["runtime"]   # the game's own host sources (none for Ocarina of Time)
RUNTIME_S = mk_list("RUNTIME_S")
if a.gpu == "vk":
    vk = re.search(r"ifeq \(\$\(GPU\),vk\)(.*?)else ifeq", mk, re.S).group(1)
    BACKEND_C = [t.replace("$(TOTK)/", "") for t in vk.split() if t.endswith(".c")] + GAMES[a.version].get("backend", [])
    BACKEND_DEF = ['-DGPU_LOG_PREFIX="[nvn-vk] "', "-DGPU_VK"]
else:
    BACKEND_C, BACKEND_DEF = ["android/gfx/nvn_null.c"], []
GFX_C = sorted(p.relative_to(SRC).as_posix() for d in ("third_party/d2r_gfx/gfx/nvn", "third_party/d2r_gfx/gfx/tex")
               for p in (SRC / d).glob("*.c") if p.name not in ("fps_overlay.c", "totk_sysload.c"))
GFX_C += BACKEND_C + ["android/gfx/nvn_stubs.c"]
GFX_S = ["third_party/d2r_gfx/gfx/nvn/nvn_thunks.S", "third_party/d2r_gfx/gfx/nvn/nvn_entry.S"]
OHOS_C = sorted(p for p in (HERE / "ohos").glob("*.c") if APP or not p.name.startswith("frontend_"))
# C++: the etcpak ETC2 encoder (third_party/etcpak, BSD-3) and its C entry (ohos/etc_encode.cpp); libc++ linked statically
OHOS_CXX = [HERE / "ohos" / "etc_encode.cpp"] + sorted((HERE / "third_party" / "etcpak").glob("*.cpp"))
CXXFLAGS = ["--target=aarch64-linux-ohos", "--sysroot=" + str(SYSROOT), "-O3", "-g", "-fPIC", "-std=c++20", "-fno-exceptions", "-fno-rtti", "-DNDEBUG",
            "-fno-omit-frame-pointer", "-ffile-prefix-map=%s/=" % HERE.as_posix(), "-Wno-everything"]

# 1.4.3 without TOTK_PINNED: the Android build pins its own rewrite's hashes (totk_pins.h); this rewrite differs (musl TLS),
# and runtime/loader.c (TOTK_OHOS) already refuses tables made for another rewrite than the one in libtotk_guest.so.
VDEF = GAME["vdef"]   # runtime/game_version.h (overlay): the game's block, a Switch 2 game
# -fno-emulated-tls: the OHOS target defaults to emulated TLS (__emutls, heap blocks); the thread slots must be real ELF
# TLS at a fixed TP offset (overlay/runtime/host_tp.c), and native TLS is faster for every other __thread too.
COMMON = ["--target=aarch64-linux-ohos", "--sysroot=" + str(SYSROOT), "-O2", "-g", "-fPIC", "-fno-emulated-tls", "-Dmain=totk_host_main",
          "-fno-omit-frame-pointer", "-D_GNU_SOURCE", "-DTOTK_DEV_BUILD=1", "-DTOTK_OHOS=1", *VDEF,
          "-ffile-prefix-map=%s/=" % (OUT / "src").as_posix(), "-I" + str(OUT), "-I" + str(SRC / "runtime"),
          "-I" + str(SRC / "third_party/d2r_gfx/gfx/nvn"), "-I" + str(SRC / "third_party/d2r_gfx/gfx/nvn/include"),
          "-DTOTK_PSO_COLLECT_DEFAULT=0", "-I" + str(HERE / "compat"), "-I" + str(OPUS_INC), "-I" + str(VPX / "include"), "-I" + str(DAV1D / "include"), "-I" + str(HERE / "ohos" / "shaders"),
          *(["-DTOTK_ANDROID_APP"] if APP else [])]
WARN = ["-include", str(HERE / "compat" / "ohos_compat.h"), "-std=gnu11", "-Wall", "-Wno-format",
        "-Wno-misleading-indentation", "-Wno-unused-function"]
COMPAT = ["-I" + str(SRC / "android/compat/include"), "-include", str(SRC / "android/compat/include/darwin_compat.h"),
          "-I" + str(SRC / "third_party/d2r_gfx/host")]

jobs = []
for s in RUNTIME_C: jobs.append((SRC / s, WARN + COMMON))
for s in RUNTIME_S: jobs.append((SRC / s, COMMON))
for s in GFX_C: jobs.append((SRC / s, WARN + ["-Wno-unused-parameter"] + COMMON + COMPAT + BACKEND_DEF))
for s in GFX_S: jobs.append((SRC / s, COMMON))
for s in OHOS_C: jobs.append((s, WARN + COMMON + ["-I" + str(SYSROOT / "usr/include")]))
for s in OHOS_CXX: jobs.append((s, CXXFLAGS))
if a.only: jobs = [j for j in jobs if a.only in str(j[0])]


# ---- 2. compile ----
def obj_for(src):
    rel = src.relative_to(SRC).as_posix() if SRC in src.parents else ("etcpak/" if "etcpak" in src.parts else "ohos/") + src.name
    return OBJ / (rel.replace("/", "_") + ".o")


# One invocation builds one immutable staged tree. Reuse header reads across
# jobs in that invocation only. A restored overlay can keep an old timestamp
# even when its contents changed, so mtimes cannot prove that an object fits.
@functools.lru_cache(maxsize=None)
def dependency_hash(name):
    digest = hashlib.sha256()
    with open(name, "rb") as f:
        for block in iter(lambda: f.read(256 * 1024), b""):
            digest.update(block)
    return digest.digest()


def build_signature(src, out, flags_hash):
    """Bind a successful job to its flags, actual inputs and output."""
    try:
        text = out.with_suffix(".d").read_text(encoding="utf-8").replace("\\\n", " ")
        head = re.match(r"^.*?\.o:\s+", text, re.S)
        if not head or not text[head.end():].strip() or not out.stat().st_size:
            return None
        inputs = {os.path.normcase(os.path.abspath(src))}
        for name in re.split(r"(?<!\\)\s+", text[head.end():].strip()):
            name = name.replace("\\ ", " ").replace("\\#", "#").replace("$$", "$")
            inputs.add(os.path.normcase(os.path.abspath(name)))
        state = hashlib.sha256(b"native-inputs-v2\0" + flags_hash.encode("ascii"))
        for name in sorted(inputs):
            state.update(os.fsencode(name) + b"\0")
            state.update(dependency_hash(name))
        # Objects can be replaced independently of their dependency files.
        # They are rebuilt during this run, so never memoize their contents.
        state.update(hashlib.sha256(out.read_bytes()).digest())
        return state.hexdigest()
    except (OSError, UnicodeError, ValueError):
        return None


def up_to_date(src, out, stamp, flags_hash):
    try:
        previous = stamp.read_text(encoding="ascii")
    except (OSError, UnicodeError):
        return False
    return bool(previous) and previous == build_signature(src, out, flags_hash)


def compile_cmd(src, flags):
    out = obj_for(src)
    return [str(CXX if src.suffix == ".cpp" else CC), *flags, "-MD", "-MF", str(out.with_suffix(".d")), "-c", str(src), "-o", str(out)]


def compile_one(job):
    src, flags = job
    out = obj_for(src)
    stamp = out.with_suffix(".flags")
    compiler = CXX if src.suffix == ".cpp" else CC
    fh = hashlib.sha256("\0".join([str(compiler), *flags]).encode()).hexdigest()
    if up_to_date(src, out, stamp, fh):
        return src, 0, [], False
    # A failed or interrupted compiler must not leave a reusable stamp.
    stamp.write_text("", encoding="ascii")
    cmd = compile_cmd(src, flags)
    r = subprocess.run(cmd, capture_output=True, text=True, errors="replace", **loadsched.low_priority())
    if r.returncode == 0:
        stamp.write_text(build_signature(src, out, fh) or "", encoding="ascii")
    errors = [l for l in (r.stdout + r.stderr).splitlines() if " error:" in l or "fatal error" in l]
    return src, r.returncode, errors, True


if a.print_cmds:   # every job, up to date or not, quoted as subprocess passes it on Windows; nothing is compiled
    for src, flags in jobs:
        print(subprocess.list2cmdline(compile_cmd(src, flags)))
    failed = []
else:
    OBJ.mkdir(parents=True, exist_ok=True)
    n_jobs, why = loadsched.pick_jobs()
    print("compile:", why, flush=True)
    results = []
    with cf.ThreadPoolExecutor(max_workers=n_jobs) as pool:
        for src, rc, errors, built in pool.map(compile_one, jobs):
            results.append({"source": str(src), "rc": rc, "built": built, "errors": errors[:12]})
    failed = [r for r in results if r["rc"]]
    (OUT / f"compile-{a.gpu}.json").write_text(json.dumps(results, indent=1), encoding="utf-8")
    print("compiled %d (%d rebuilt), failed %d, %.0fs" % (len(results) - len(failed), sum(r["built"] for r in results),
                                                         len(failed), time.time() - t0), flush=True)
    for r in failed:
        print("FAIL", r["source"])
        for e in r["errors"][:4]:
            print("   ", e[:260])
if failed or a.no_link or a.only:
    sys.exit(1 if failed else 0)


# ---- 3. link ----
def link(out, args):
    cmd = [str(CC), "--target=aarch64-linux-ohos", "--sysroot=" + str(SYSROOT), "-shared", "-fuse-ld=lld", *args, "-o", str(out)]
    if a.print_cmds:
        print(subprocess.list2cmdline(cmd))
        return
    out.parent.mkdir(parents=True, exist_ok=True)
    r = subprocess.run(cmd, capture_output=True, text=True, errors="replace", **loadsched.low_priority())
    lines = (r.stdout + r.stderr).splitlines()
    undefined = sorted({m.group(1) for l in lines for m in [re.search(r"undefined symbol: (\S+)", l)] if m})
    print(f"link {out.name}: rc={r.returncode}" + (f", {len(undefined)} undefined" if undefined else ""), flush=True)
    if r.returncode:
        for l in (undefined or lines)[:40]:
            print("   ", l[:260])
        sys.exit(1)


objs = [str(obj_for(s)) for s, _ in jobs]
link(LIB / "libtotk_ohos.so", ["-Wl,--build-id=sha1", "-Wl,--version-script=" + str(HERE / "libtotk_ohos.map"),
                               "-Wl,--no-undefined", "-Wl,-soname,libtotk_ohos.so", "-Wl,-z,max-page-size=16384",
                               *objs, str(OPUS_LIB), str(VPX / "lib/libvpx.a"), str(DAV1D / "lib/libdav1d.a"), *LIBCXX, "-lace_napi.z", "-lhilog_ndk.z", "-lohaudio", "-lnative_window", "-lnative_buffer", "-lqos", "-lnative_vsync", "-lohsensor", "-lohvibrator.z", "-lnative_display_manager", "-lbundle_ndk.z", *GAME.get("libs", []), "-lm"])
if a.guest:
    g = a.guest.resolve()
    gobj = OBJ / "guest"
    if not a.print_cmds:
        gobj.mkdir(exist_ok=True)
    for name in ("guest_images.S", "guest_modules.c"):
        cmd = [str(CC), "--target=aarch64-linux-ohos", "--sysroot=" + str(SYSROOT), "-fPIC", "-O2", "-c", str(g / name),
               "-o", str(gobj / (name + ".o"))]
        if a.print_cmds:
            print(subprocess.list2cmdline(cmd))
            continue
        r = subprocess.run(cmd, capture_output=True, text=True, errors="replace", **loadsched.low_priority())
        if r.returncode:
            sys.exit(f"{name}: {r.stderr[:2000]}")
    link(LIB / "libtotk_guest.so", ["-Wl,-T," + str(g / "guest_layout.ld"), "-Wl,-z,max-page-size=16384", "-Wl,--no-undefined",
                                    "-Wl,-soname,libtotk_guest.so", "-nostdlib", str(gobj / "guest_images.S.o"),
                                    str(gobj / "guest_modules.c.o")])
print("done %.0fs" % (time.time() - t0), file=LOG)
