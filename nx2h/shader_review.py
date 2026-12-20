"""Read-only shader request inventory for NX2Harmony.

The raw JSON contains program bytes. Never open it, transfer it or use it
as a contribution. Only regular, nonempty names with the expected shape
are compared. IDs and HDC addresses remain out of user-facing summaries.
"""
from __future__ import annotations

import re
from dataclasses import dataclass, field
from datetime import datetime
from pathlib import Path
from typing import Dict, FrozenSet, List, Optional, Tuple

from . import config
from .device import Hdc


@dataclass(frozen=True)
class Profile:
    slug: str
    backend: str
    namespace: str
    version: str
    name: str


# A namespace identifies the port. A few projects contain ancestors' tables;
# never use the first *-variants.tsv found anywhere below the backend.
PROFILES = (
    Profile("totk", "totk_v143", "v143", "1.4.3", "塞尔达传说 王国之泪"),
    Profile("za", "za_202", "za202", "2.0.2", "宝可梦传说 Z-A"),
    Profile("oot", "oot_v131072", "oot131072", "v131072", "塞尔达传说 时之笛"),
    Profile("mkw", "mkw_v917504", "mkw917504", "1.8.0", "马力欧赛车世界"),
    Profile("ksa", "ksa_v327680", "ksa327680", "4.0.0", "星之卡比 新星同盟"),
    Profile("sw5", "sw5_v196608", "sw5196608", "1.03", "战国无双 5"),
)
BY_SLUG = {p.slug: p for p in PROFILES}
VARIANT = re.compile(r"[0-9a-f]{64}-[0-9a-f]{12}")
_APP = re.compile(r"nx2h\.[A-Za-z][A-Za-z0-9_]{0,62}\.([a-z][a-z0-9]{0,15})")
_NAME = re.compile(r"[A-Za-z0-9_.-]{1,255}")
_TARGET = re.compile(r"[0-9A-Za-z][0-9A-Za-z._:-]{0,254}")
_END = "NX2_LIST_V1_OK"
_DETAIL = re.compile(r"([-d])[-rwxsStT]{9}\+?\s+\d+\s+\S+\s+\S+\s+([0-9]{1,18})\s+"
                     r"(\d{4}-\d{2}-\d{2} \d{2}:\d{2})(?::\d{2})?\s+([A-Za-z0-9_.-]{1,255})")
_MAX_LINES = 120000
_MAX_OUTPUT = 32 * 1024 * 1024
_MAX_TABLE = 64 * 1024 * 1024


class ScanError(ValueError):
    """Only raise with a static, user-facing message. Never include HDC output."""


@dataclass(frozen=True)
class Stamp:
    size: int
    modified: str


@dataclass(frozen=True)
class Catalog:
    ids: FrozenSet[str] = field(repr=False)
    bases: FrozenSet[str] = field(repr=False)


@dataclass
class Reading:
    profile: Profile
    state: str
    message: str
    # Private in-memory fields: never serialize the dataclass. Use summary().
    bundle: str = field(default="", repr=False)
    valid: Dict[str, Stamp] = field(default_factory=dict, repr=False)
    candidates: Optional[FrozenSet[str]] = field(default=None, repr=False)
    recent: Optional[FrozenSet[str]] = field(default=None, repr=False)
    exact: Optional[int] = None
    paired: Optional[int] = None
    both: Optional[int] = None
    same_base: Optional[int] = None
    unknown_build: Optional[int] = None
    seed: Optional[Stamp] = None
    invalid: int = 0
    empty: int = 0
    partial: int = 0
    compared: Optional[int] = None
    changed: Optional[int] = None
    baseline: str = ""
    seed_changed: bool = False

    @property
    def readable(self) -> bool:
        return self.state in ("ok", "no_catalog", "no_seed")

    @property
    def latest(self) -> Optional[str]:
        return max((x.modified for x in self.valid.values()), default=None)

    def summary(self) -> dict:
        """Closed set of fields safe to export. No account, device, paths or content."""
        p = self.profile
        return {
            "game": p.slug, "name": p.name, "version": p.version, "namespace": p.namespace,
            "state": self.state, "note": self.message, "requests": len(self.valid) if self.readable else None,
            "distinct_bases": len({k[:64] for k in self.valid}) if self.readable else None,
            "listed": self.exact, "loose_pairs": self.paired, "listed_and_paired": self.both,
            "candidates": len(self.candidates) if self.candidates is not None else None,
            "same_base_only": self.same_base, "unknown_base": self.unknown_build,
            "newer_candidates": len(self.recent) if self.recent is not None else None,
            "seed_time": self.seed.modified if self.seed else None, "latest_request_time": self.latest,
            "empty": self.empty if self.readable else None, "ignored": self.invalid if self.readable else None,
            "incomplete_pairs": self.partial if self.readable else None,
            "baseline_time": self.baseline or None, "new_since_baseline": self.compared,
            "changed_since_baseline": self.changed, "seed_changed": self.seed_changed if self.baseline else None,
        }


@dataclass
class Snapshot:
    target: str = field(repr=False)
    entries: List[Reading]
    checked_at: str

    def summary(self) -> dict:
        games = [r.summary() for r in self.entries]
        return {"format": "nx2-shader-summary-1", "checked_at": self.checked_at, "games": games,
                "totals": {
                    "readable_games": sum(r.readable for r in self.entries),
                    "games_compared": sum(r.candidates is not None for r in self.entries),
                    "games_dated": sum(r.recent is not None for r in self.entries),
                    "requests": _total(games, "requests"),
                    "candidates": _total(games, "candidates"),
                    "newer_candidates": _total(games, "newer_candidates"),
                    "new_since_baseline": _total(games, "new_since_baseline"),
                }}


def _total(games: list, key: str):
    values = [g[key] for g in games if g[key] is not None]
    return sum(values) if values else None


def catalog_for(p: Profile, root: Optional[Path] = None) -> Optional[Catalog]:
    """Compare only the selected namespace. Do not reconfigure the user's backend."""
    folder = config.DEFAULT_BACKENDS[p.backend]
    if root is None:
        sections = config.local().get("backends")
        configured = sections.get(p.backend) if isinstance(sections, dict) else None
        if configured and isinstance(configured, str) and Path(configured).is_dir():
            top = Path(configured)
        else:
            top = config._default_backend(folder)
    else:
        top = root / folder
    manifest = top / "native-harmonyos" / p.slug / (p.namespace + "-variants.tsv")
    try:
        if not manifest.is_file() or manifest.is_symlink() or manifest.stat().st_size > _MAX_TABLE:
            return None
        ids = set()
        with manifest.open(encoding="utf-8-sig") as f:
            for number, line in enumerate(f):
                if number >= _MAX_LINES or len(line) > 65536:
                    return None
                if not line.strip() or line.lstrip().startswith("#"):
                    continue
                parts = line.rstrip("\n\r").split("\t")
                if len(parts) < 3 or not VARIANT.fullmatch(parts[0]):
                    return None
                ids.add(parts[0])
    except (OSError, ValueError):
        return None
    return Catalog(frozenset(ids), frozenset(i[:64] for i in ids)) if ids else None


def _read(phone, cmd: str) -> list:
    """An empty directory and a lost connection must never look the same."""
    text = phone.shell(cmd + " && echo " + _END, timeout=20)
    if not isinstance(text, str) or len(text) > _MAX_OUTPUT:
        raise ScanError("返回信息太大或格式异常。")
    lines = text.replace("\r", "").splitlines()
    if not lines or lines[-1].strip() != _END or len(lines) > _MAX_LINES + 2:
        raise ScanError("未能读完目录。请检查连接及应用的调试权限。")
    return [s.strip() for s in lines[:-1] if s.strip()]


def packages(phone) -> Dict[str, List[str]]:
    result = {p.slug: [] for p in PROFILES}
    found_any = False
    for line in _read(phone, "bm dump -a"):
        if line.startswith(("[Fail]", "[Empty]", "[Error]")):
            raise ScanError("无法读取安装列表。请解锁手机再试。")
        if re.fullmatch(r"[A-Za-z0-9_]+(?:\.[A-Za-z0-9_]+)+", line):
            found_any = True
        m = _APP.fullmatch(line)
        if m and m[1] in result and line not in result[m[1]]:
            result[m[1]].append(line)
    if not found_any:
        raise ScanError("无法确认安装列表，请检查 HDC 授权。")
    return {k: sorted(v) for k, v in result.items()}


def _directory(phone, path: str) -> Dict[str, Stamp]:
    files = {}
    for line in _read(phone, "ls -l " + path):
        if re.fullmatch(r"total\s+\d+", line):
            continue
        m = _DETAIL.fullmatch(line)
        if not m or m[4] in (".", "..") or m[4] in files:
            raise ScanError("目录中有无法确认的条目，未生成统计。")
        if m[1] == "d":
            continue
        try:
            datetime.strptime(m[3], "%Y-%m-%d %H:%M")
        except ValueError:
            raise ScanError("目录日期格式不支持。") from None
        files[m[4]] = Stamp(int(m[2]), m[3])
    return files


def classify(p: Profile, bundle: str, files: Dict[str, Stamp], installed: Dict[str, Stamp],
             table: Optional[Catalog]) -> Reading:
    reading = Reading(p, "ok", "已按标识比对。", bundle=bundle)
    for name, stat in files.items():
        if not name.endswith(".json") or not VARIANT.fullmatch(name[:-5]):
            reading.invalid += 1
        elif stat.size <= 0:
            reading.empty += 1
        else:
            reading.valid[name[:-5]] = stat
    available = {name for name, item in installed.items() if item.size > 0}
    spv = {k[:-4] for k in available if k.endswith(".spv")}
    vk = {k[:-3] for k in available if k.endswith(".vk")}
    ids = set(reading.valid)
    local = ids & spv & vk
    reading.paired = len(local)
    reading.partial = len(ids & (spv ^ vk))
    if "seed.vkpack" in available:
        reading.seed = installed["seed.vkpack"]
    if table is None:
        reading.state = "no_catalog"
        reading.message = "没有可用的同版本追加表，仅统计请求。"
        return reading
    listed = ids & table.ids
    reading.exact = len(listed)
    reading.both = len(listed & local)
    reading.candidates = frozenset(ids - listed - local)
    reading.same_base = sum(k[:64] in table.bases for k in reading.candidates)
    reading.unknown_build = len(reading.candidates) - reading.same_base
    if not reading.seed:
        reading.state = "no_seed"
        reading.message = "没有可用的着色器包时间，无法判断先后。"
        return reading
    reading.recent = frozenset(k for k in reading.candidates if files[k + ".json"].modified > reading.seed.modified)
    return reading


def _game(phone, p: Profile, bundle: str, root: Optional[Path]) -> Reading:
    m = _APP.fullmatch(bundle)
    if not m or m[1] != p.slug or p != BY_SLUG.get(p.slug):
        raise ScanError("应用与版本不匹配。")
    android = "/data/app/el2/100/base/" + bundle + "/haps/entry/files/android/"
    dirs = _read(phone, "ls -1 " + android + "shaders")
    if any(not _NAME.fullmatch(part) for part in dirs):
        raise ScanError("无法识别版本目录。")
    if p.namespace not in dirs or len(dirs) != 1:
        return Reading(p, "ambiguous_version", "没有唯一匹配的版本目录，暂不比对。")
    files = _directory(phone, android + "shader-requests")
    installed = _directory(phone, android + "shaders/" + p.namespace)
    table = catalog_for(p, root)
    return classify(p, bundle, files, installed, table)


def scan(phone=None, *, root: Optional[Path] = None, only: str = "") -> Snapshot:
    """Pin the selected phone, check inventory at both ends. No update, launch or transfer."""
    if only and only not in BY_SLUG:
        raise ScanError("不支持的游戏。")
    h = Hdc() if phone is None else phone
    if not h.available():
        raise ScanError("未找到 HDC，请先检查开发环境。")
    target = h.pick()
    if not target or not _TARGET.fullmatch(target) or target != h.target:
        raise ScanError("未选中唯一的手机。请检查调试连接，或指定目标设备。")
    start = packages(h)
    readings = []
    for p in PROFILES:
        if only and only != p.slug:
            continue
        names = start[p.slug]
        if not names:
            x = Reading(p, "absent", "未识别到对应的 NX2 应用。")
        elif len(names) > 1:
            x = Reading(p, "ambiguous", "找到多个同名版本，未合并数据。")
        else:
            try:
                x = _game(h, p, names[0], root)
            except ScanError as exc:
                x = Reading(p, "unreadable", str(exc))
        readings.append(x)
    if (target not in h.targets() or h.target != target or start != packages(h)):
        raise ScanError("检查期间连接或安装列表发生变化，请重新检查。")
    return Snapshot(target, readings, datetime.now().astimezone().isoformat(timespec="seconds"))
