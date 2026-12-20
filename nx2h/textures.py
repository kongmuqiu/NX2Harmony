"""Optional local preprocessing for prepared graphics. No images in a HAP or distribution.

This module knows only cache filenames. All texture decoding is in the backend
tools or their explicitly selected, local Z-A decompressor.
"""
from __future__ import annotations

import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import tempfile
from typing import Optional

from . import config, proc
from .device import Hdc
from .shader_review import BY_SLUG, packages, ScanError

PARTS = {"za": ("main",), "ksa": ("main",), "oot": ("main", "terrain"),
         "mkw": ("main", "extra", "terrain"), "totk": ("main", "extra")}
LABEL = {"main": "主贴图", "extra": "内嵌贴图", "terrain": "地形"}
HEADER = struct.Struct("<8sIIQQQQQII")
IMAGE = "nativegames-tools:1"


class TextureError(Exception):
    pass


def _root(key):
    roots = config.local().get("backends")
    folder = roots.get(key) if isinstance(roots, dict) else None
    if isinstance(folder, str) and folder and Path(folder).is_dir():
        return Path(folder)
    return config._default_backend(config.DEFAULT_BACKENDS[key])


def _selected(slug, part):
    if slug not in PARTS or (part != "all" and part not in PARTS[slug]):
        raise TextureError("所选游戏不支持这类贴图包。")
    return PARTS[slug] if part == "all" else (part,)


def filename(slug, part):
    if part == "all" or _selected(slug, part) != (part,):
        raise TextureError("需要唯一的贴图包类型。")
    return slug + ("" if part == "main" else "." + part) + ".bcpack"


def folder(slug):
    _selected(slug, "main")
    return config.WORK / "texture-cache" / BY_SLUG[slug].namespace


def _sha(path):
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(4 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def _regular(path):
    return path.is_file() and not path.is_symlink()


def receipt(path: Path, slug: str, part: str, *, full=False):
    sidecar = path.with_suffix(".bcpack.json")
    if (path.name != filename(slug, part) or not _regular(path) or not _regular(sidecar)
            or path.parent.is_symlink() or sidecar.stat().st_size > 65536):
        raise TextureError("贴图包或校验记录不可用。")
    try:
        data = json.loads(sidecar.read_bytes())
        with path.open("rb") as f:
            magic, version, cfg, count, index, payload, size, _, _, reserved = HEADER.unpack(f.read(HEADER.size))
        valid = (magic == b"NXBCPK02" and version == data["version"] == 2 and count == data["entries"] ==
                 data["verified"] and 1 <= count <= 4_000_000 and index >= payload == HEADER.size and
                 not index % 16 and index + count * 32 == size == path.stat().st_size == data["length"] and
                 cfg & 0xffff00fc == 0x10000 and cfg & 1 and
                 reserved == 0 and cfg == data["config"] and bool(cfg & 2) == (slug in ("oot", "mkw", "ksa"))
                 and data["game"] == slug and data["part"] == part and data["sample"] == 0 and
                 re.fullmatch(r"[a-f0-9]{64}", data["sha256"]))
    except (KeyError, TypeError, ValueError, struct.error):
        valid = False
    if not valid or (full and _sha(path) != data["sha256"]):
        raise TextureError("贴图包校验不通过，未发送。请重新生成。")
    return data


def _run(argv, *, cwd=None, env=None, error="贴图转换失败。"):
    # Tool output may include private source details. Keep it out of the desktop log.
    try:
        run = proc.run([str(x) for x in argv], cwd=cwd, env=env, capture_output=True)
    except (OSError, subprocess.SubprocessError):
        raise TextureError(error) from None
    if run.returncode:
        raise TextureError(error)


def _mount(path, name, *, writable=False):
    # Explicit single-directory mounts. Neither auto-create a missing Docker source
    # nor allow a drive delimiter to turn into another volume option.
    path = path.resolve(strict=True)
    value = str(path)
    if any(c in value for c in (",", '"', "\r", "\n")):
        raise TextureError("目录名含 Docker 挂载不支持的字符。")
    return ["--mount", "type=bind,source=" + value + ",target=" + name + ("" if writable else ",readonly")]


def _docker(mounts, args):
    _run(["docker", "run", "--rm", "--pull=never", "--network", "none", *mounts, IMAGE, *args],
         error="离线转换失败。请检查本机工具镜像、已准备的游戏数据和磁盘空间。")


def _tools(game_root, upstream: Optional[Path]):
    tools_root = _root("sw5_v196608")
    tools = tools_root / "native-harmonyos" / "tools" / "texture_cache"
    if not _regular(tools / "compile.sh") or not _regular(tools / "build_cache.py"):
        raise TextureError("找不到本版离线贴图工具，请检查后端目录。")
    override = upstream or os.environ.get("TOTK_UPSTREAM")
    if not override:
        path = game_root / "native-harmonyos"
        lookup = proc.run([config.python(), "-I", "-B", "-c",
                           "import sys;sys.path.insert(0,'native-harmonyos');import ohos_env;print(ohos_env.UPSTREAM)"],
                          cwd=game_root, capture_output=True, text=True, errors="replace")
        if not lookup.returncode and lookup.stdout.strip():
            override = lookup.stdout.strip().splitlines()[-1]
        if not override and (path / "upstream.py").is_file():
            override = game_root.parent / "totk-android"
    if not override:
        raise TextureError("请选择构建时使用的参考仓库。")
    checkout = Path(override).resolve()
    env = dict(os.environ, TOTK_UPSTREAM=str(checkout), TOTK_UPSTREAM_UNPINNED="0")
    roots = {key: _root(key) for key in config.DEFAULT_BACKENDS if key in {x.backend for x in BY_SLUG.values()}}
    mounts = _mount(checkout / "games" / "totk", "/up")
    for key, root in roots.items():
        if not root.is_dir():
            raise TextureError("未找到全部六个后端，请检查完整项目的配置。")
        # The shared encoder and all layout objects use the same pinned revision.
        pin = root / "native-harmonyos" / "UPSTREAM_PIN"
        if not pin.is_file() or pin.read_bytes().strip() != (tools_root / "native-harmonyos" / "UPSTREAM_PIN").read_bytes().strip():
            raise TextureError("各后端的参考仓库版本不一致。")
        mounts += _mount(root / "native-harmonyos", "/backends/" + config.DEFAULT_BACKENDS[key] + "/native-harmonyos")
    _run([config.python(), "-I", "-B", tools_root / "native-harmonyos" / "upstream.py", "--check"],
         cwd=tools_root, env=env, error="参考仓库不在本版指定的提交。请先检查构建环境。")
    return mounts, tools


def _za_stage(tools, work, source, sample):
    cargo = shutil.which("cargo")
    if not cargo:
        raise TextureError("宝可梦转换需要本机 Rust 工具链和已缓存的依赖，详见贴图准备说明。")
    target = work / "rust"
    _run([cargo, "build", "--locked", "--offline", "--release", "--manifest-path",
          tools / "onepack" / "Cargo.toml", "--target-dir", target],
         cwd=work, error="本机离线解压工具编译失败，请先按说明准备 Rust 和锁定的依赖。")
    source_stream = work / "containers.bin"
    library = "readpack.dll" if os.name == "nt" else "libreadpack.so"
    _run([config.python(), "-I", "-B", tools / "onepack_stage.py", "--source", source,
          "--decoder", target / "release" / library, "--output", source_stream, "--sample", sample],
         cwd=work, error="宝可梦贴图读取失败，原有数据未改动。")
    return source_stream


def prepare(slug, selection, *, source=None, upstream=None, workers=6, sample=0, say=print):
    parts = _selected(slug, selection)
    if not 1 <= workers <= 24 or not 0 <= sample <= 10000:
        raise TextureError("线程数或试跑数量超出范围。")
    root = _root(BY_SLUG[slug].backend)
    if source is None:
        rel = "totk-v143/extracted/v143" if slug == "totk" else slug
        source = root / "prepared" / rel / "romfs"
    source = Path(source)
    if not all(_regular(source / name) for name in ["index.json", "romfs.bin"]):
        raise TextureError("请先完成对应游戏的数据准备，再生成贴图包。")
    dest = folder(slug)
    if dest.is_symlink() or dest.parent.is_symlink():
        raise TextureError("贴图缓存目录是链接，已停止操作。")
    dest.mkdir(parents=True, exist_ok=True)
    if not sample:
        for part in parts:
            path = dest / filename(slug, part)
            if any(p.exists() or p.is_symlink() for p in [path, path.with_suffix(".bcpack.json")]):
                raise TextureError("同名缓存已存在。请先校验或移走旧包和同名校验记录。")
    say("正在核对参考仓库，编译贴图工具…")
    mounts, tools = _tools(root, upstream)
    with tempfile.TemporaryDirectory(prefix=".prepare-", dir=dest) as tmp:
        work = Path(tmp)
        src = "/backends/SW5/native-harmonyos/tools/texture_cache/compile.sh"
        _docker(mounts + _mount(work, "/out", writable=True), ["sh", "-ec", "tr -d '\\r' < " + src + " | sh"])
        if slug == "za":
            say("正在读取本机宝可梦贴图…")
            source = _za_stage(tools, work, source, sample)
        # The conversion has no access to the rest of the player's library.
        read = _mount(_root("sw5_v196608") / "native-harmonyos", "/nh")
        read += _mount(source, "/input")
        read += _mount(work, "/out", writable=True)
        for part in parts:
            say(f"正在转换并回读校验{LABEL[part]}…")
            _docker(read, ["python3", "-I", "-B", "/nh/tools/texture_cache/build_cache.py", slug,
                           "--lib", "/out/lib", "--output", "/out", "--source", "/input",
                           "--workers", str(workers), "--part", part, "--sample", str(sample)])
            name = filename(slug, part)
            if sample:
                path = work / name.replace(".bcpack", "-probe.bcpack.json")
                info = json.loads(path.read_bytes())
                if not info["verified"] or info["sample"] != sample:
                    raise TextureError("贴图试跑校验失败。")
                say(f"{LABEL[part]}试跑通过，共校验 {info['verified']:,} 条。试跑数据不会发送。")
                continue
            p = work / name
            info = receipt(p, slug, part, full=True)
            final = dest / name
            note = final.with_suffix(".bcpack.json")
            # Publish the small receipt last. A concurrent build cannot clobber one
            # already published on Windows. Both paths are on the same filesystem.
            if final.exists() or note.exists():
                raise TextureError("目标目录已有同名文件。")
            p.rename(final)
            p.with_suffix(".bcpack.json").rename(note)
            skipped = info["source_counts"].get("skipped_items", 0)
            say(f"{LABEL[part]}已就绪，共 {info['verified']:,} 条，{info['length']/2**30:.2f} GiB。跳过 {skipped} 项。")


def _destination(hdc, slug):
    if not hdc.available():
        raise TextureError("未找到 HDC。")
    target = hdc.pick()
    if not target or hdc.target != target or target not in hdc.targets():
        raise TextureError("请先连接并选择一台手机。")
    apps = packages(hdc)[slug]
    if len(apps) != 1:
        raise TextureError("没有唯一的对应游戏，请检查安装版本。")
    app = apps[0]
    root = "/data/app/el2/100/base/" + app + "/haps/entry/files/android"
    names = hdc.shell("ls -1 " + root + "/shaders").strip().splitlines()
    if names != [BY_SLUG[slug].namespace]:
        raise TextureError("手机上的游戏版本与预转换包不一致。")
    return target, app, root


def _idle(hdc, endpoint):
    target, app, root = endpoint
    if target != hdc.target or target not in hdc.targets():
        raise TextureError("手机连接已变化，已停止发送。")
    message = hdc.shell(f"test -d {root} && test ! -L {root} && test -w {root} && "
                        f"if pidof {app} >/dev/null; then echo BUSY; else echo READY; fi")
    if message.strip() != "READY":
        raise TextureError("请先退出游戏并确认调试目录可写。")


def _remote_digest(hdc, name):
    reply = hdc.shell("sha256sum " + name, timeout=1800).strip().split()
    return reply[0] if len(reply) == 2 and re.fullmatch("[0-9a-f]{64}", reply[0]) else ""


def _state(hdc, name):
    return hdc.shell(f"if test -L {name}; then echo LINK; elif test -f {name}; then "
                     f"echo FILE; elif test -e {name}; then echo BUSY; else echo FREE; fi").strip()


def send_cache(hdc, slug, part, path, say=print, *, previous=None):
    """Stage a verified cache. Only a matching local backup can authorize an update."""
    name = filename(slug, part)
    info = receipt(path, slug, part, full=True)
    dest = _destination(hdc, slug)
    _, app, root = dest
    _idle(hdc, dest)
    remote = root + "/" + name
    local = "/data/storage/el2/base/haps/entry/files/android/" + name
    status = _state(hdc, remote)
    before = bytes(HEADER.size)
    if status == "FILE":
        old = _remote_digest(hdc, remote)
        if old == info["sha256"]:
            say(f"{LABEL[part]}与手机一致，已跳过。")
            return
        if previous is None or not _regular(previous) or _sha(previous) != old:
            raise TextureError("手机上有另一版本，已保留。如需更新，请提供已核对的本机旧包。")
        with previous.open("rb") as f:
            before = f.read(HEADER.size)
        if len(before) != HEADER.size or not before.startswith(b"NXBCPK02"):
            raise TextureError("原有贴图包无法确认，未替换。")
    elif status != "FREE":
        raise TextureError("手机上的文件状态无法确认，未覆盖。")
    with path.open("rb") as f:
        marker = b"NX2BCOK1" + before + f.read(HEADER.size)
    digest = hashlib.sha256(marker).hexdigest()
    staged, ready = remote + ".next", remote + ".ready"
    stage_state, ready_state = _state(hdc, staged), _state(hdc, ready)
    if stage_state == "FILE" and _remote_digest(hdc, staged) == info["sha256"]:
        if ready_state == "FILE" and _remote_digest(hdc, ready) == digest:
            say(f"{LABEL[part]}已发送，等待下次启动游戏。")
            return
        if ready_state != "FREE":
            raise TextureError("发现不同的待处理记录，请检查后重试。")
    elif stage_state == ready_state == "FREE":
        space = hdc.shell("df -k /data").strip().splitlines()
        m = re.search(r"\s+\d+\s+\d+\s+(\d+)\s+\d+%", space[-1]) if space else None
        if not m or int(m[1]) * 1024 < info["length"] + (1 << 30):
            raise TextureError("手机剩余空间不足或无法确认。")
        say(f"正在发送{LABEL[part]}，约 {info['length']/2**30:.2f} GiB…")
        _idle(hdc, dest)
        reply = hdc.send(path, local + ".next", app)
        if "FileTransfer finish" not in reply or _remote_digest(hdc, staged) != info["sha256"]:
            if hdc.target == dest[0] and hdc.target in hdc.targets() and _state(hdc, ready) == "FREE":
                hdc.shell(f"test ! -e {staged} || rm -f {staged}")
            raise TextureError("发送未完成或整包校验失败，未启用。")
    else:
        raise TextureError("存在未完成或内容不同的临时包，未覆盖。")
    if _destination(hdc, slug) != dest:
        raise TextureError("目标设备或游戏已变化，未启用。")
    _idle(hdc, dest)
    with tempfile.TemporaryDirectory(prefix="nx2-publish-") as d:
        ok = Path(d) / "ready"
        ok.write_bytes(marker)
        reply = hdc.send(ok, local + ".ready", app)
        if "FileTransfer finish" not in reply or _remote_digest(hdc, ready) != digest:
            raise TextureError("贴图包已传输，但无法确认启用标记。请重新检查。")
    say(f"{LABEL[part]}整包校验通过，下次启动时由游戏检查并启用。")


def command(args):
    try:
        if args.previous and (not args.send or args.part == "all"):
            raise TextureError("旧包只能用于发送单个指定包。")
        if args.game == "sw5":
            if args.prepare or args.send or args.verify or args.sample is not None:
                raise TextureError("战国无双 5 已在标准构建中自动转换并发送，请使用常规构建流程。")
            print("战国无双 5 使用自带的贴图包，随标准构建自动生成和校验。")
            return 0
        if args.prepare or args.sample is not None:
            if args.sample is not None and args.sample <= 0:
                raise TextureError("试跑数量应为正数。")
            prepare(args.game, args.part, source=args.source, upstream=args.upstream,
                    workers=args.workers, sample=args.sample or 0)
        else:
            h = Hdc() if args.send else None
            for part in _selected(args.game, args.part):
                p = folder(args.game) / filename(args.game, part)
                if not p.exists() and not (args.verify or args.send):
                    print(f"{LABEL[part]}未准备。首次遇到时由手机转换。")
                elif args.send:
                    send_cache(h, args.game, part, p, previous=args.previous)
                else:
                    item = receipt(p, args.game, part, full=args.verify)
                    print(f"{LABEL[part]}共 {item['entries']:,} 条，{item['length']/2**30:.2f} GiB。")
        return 0
    except (TextureError, ScanError) as e:
        print(f"贴图处理停止。{e}")
    except (OSError, ValueError, KeyError, subprocess.SubprocessError):
        print("贴图处理停止。请检查本机工具、目录和可用空间。")
    return 1
