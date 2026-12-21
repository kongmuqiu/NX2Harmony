"""What the desktop front end needs, without any drawing: the setup checks (doctor.py), the games in the library folder
(scan.py, games.tsv, their icons) and the folder choices. A build runs `nx2h.py build --progress json` as a child (the
schema nxnative's front ends read). Nothing here reads keys or signing files."""
from __future__ import annotations

import os
from pathlib import Path

from . import config, doctor, scan
from .device import Hdc, USB_ENV, WIFI_ENV, phone_detail, usb_key, usb_targets, wifi_endpoint
from .events import Events


def library_games(folder: str) -> list:
    """The games in the library folder with their state, buildable ones first."""
    if not folder or not Path(folder).is_dir():
        return []
    from .backends import BACKENDS, load, missing
    from . import icon
    rows = {r["title_id"]: r for r in config.games()}
    keys = keys_folder()
    out = []
    for title, its in scan.games_found(scan.find([folder])).items():
        row = rows.get(title)
        ic = icon.cached(title)
        pending = False if ic else icon.extract_later(title, its, keys)
        g = {"title_id": title, "icon": str(ic) if ic else "", "icon_pending": pending,
             "name": row["name"] if row else file_title(its), "version": row["version"] if row else "",
             "status": row["status"] if row else "未适配", "needs": row["needs"] if row else "",
             "files": [{"kind": it.kind, "name": it.path.name, "titles": [list(t) for t in it.titles]} for it in its],
             "buildable": False, "prepared": False, "problems": []}
        gone = missing(row["backend"]) if row and row["status"] in config.BUILDABLE and row["backend"] in BACKENDS else ""
        if gone:   # no backend project: nothing it has made can be seen, so the game is not buildable yet
            g["problems"] = [gone]
        elif row and row["status"] in config.BUILDABLE and row["backend"] in BACKENDS:
            be = load(row["backend"])(Events(), Hdc())
            _, problems = be.pick_inputs(its)
            prepared = not be.needs_inputs()
            g["problems"] = [] if prepared else problems
            g["bundle"] = be.bundle
            g["prepared"] = prepared
            g["buildable"] = not g["problems"]
        out.append(g)
    return sorted(out, key=lambda g: (not g["buildable"], g["status"] not in config.BUILDABLE, g["status"] != "已验证", g["name"]))


def file_title(items: list) -> str:
    """A game this project has no row for: its name as the file says it, without the [tags]."""
    import re
    from .icon import nup_name
    for it in items:   # a NUP may carry the name (what its packer typed)
        if it.kind == "nup" and it.base_title:
            n = nup_name(it.path, it.base_title)
            if n:
                return n
    base = next((it for it in items if any(r == "base" for _, _, r in it.titles)), items[0])
    name = re.sub(r"\[[^\]]*\]|\([^)]*\)", "", base.path.stem).strip(" -_.")
    return name or "未登记的游戏"


def checks_json(fix: bool = False) -> list:
    cs = doctor.checks()
    if fix and any(c.ok is False and c.fix for c in cs):
        cs = doctor.fix(cs)
    return [{"key": c.key, "label": c.label, "ok": c.ok, "detail": c.detail, "how": c.how if c.ok is False else "",
             "fixable": bool(c.fix) and c.ok is False, "verb": c.verb} for c in cs]


def keys_folder() -> str:
    return config.local().get("keys") or next((str(p) for p in config.key_candidates()), "")


def set_folder(kind: str, path: str) -> str:
    """Remember the library or keys folder; '' when a keys folder holds no prod.keys (the file is not opened)."""
    if kind == "keys" and not (Path(path) / "prod.keys").is_file():
        return ""
    config.save_local(**{kind: path})
    return path


_phone_names = {}


def wifi_choice() -> str:
    return wifi_endpoint(os.environ.get(WIFI_ENV, ""))


def manual_connection() -> bool:
    return bool(wifi_choice() or os.environ.get(USB_ENV))


def connect_usb() -> str:
    """Choose only a single connected USB transport, even when TCP sees the same phone."""
    h = Hdc()
    if not h.available():
        raise RuntimeError("未找到 hdc，请先检查 DevEco Studio 和 HarmonyOS SDK。")
    devices = usb_targets(h.run("list", "targets", "-v", timeout=6, with_target=False))
    if not devices:
        raise RuntimeError("没有可用的 USB 连接。请连接数据线，在手机上开启 USB 调试并允许连接。")
    if len(devices) != 1:
        raise RuntimeError("检测到多个 USB 连接。请只保留要使用的 USB 手机。")
    h.target = devices[0]
    if h.shell("echo NX2H_CONNECTED", timeout=3).strip() != "NX2H_CONNECTED":
        raise RuntimeError("USB 手机没有响应。请确认手机已授权，并检查数据线。")
    return h.target


def connect_wifi(text: str) -> str:
    """Called off the GUI thread. Failed attempts leave the current target untouched."""
    endpoint = wifi_endpoint(text)
    if not endpoint:
        raise ValueError("请输入手机无线调试页面显示的 IPv4 地址和端口。")
    h = Hdc()
    if not h.available():
        raise RuntimeError("未找到 hdc，请先检查 DevEco Studio 和 HarmonyOS SDK。")
    h.target = endpoint
    if not h.connect_wifi(manual=True):
        raise RuntimeError("未能连接指定手机。请检查无线调试地址和端口，并在手机上确认调试授权。")
    return endpoint


def choose_wifi(endpoint: str) -> None:
    """Called on the GUI thread after verification or when clearing a temporary choice."""
    if endpoint:
        if wifi_endpoint(endpoint) != endpoint:
            raise ValueError("无线调试地址无效。")
        os.environ[WIFI_ENV] = endpoint
    else:
        os.environ.pop(WIFI_ENV, None)
    os.environ.pop(USB_ENV, None)
    _phone_names.clear()


def choose_usb(target: str) -> None:
    """Called on the GUI thread only after a successful USB probe."""
    if not usb_key(target):
        raise ValueError("无效的 USB 连接。")
    os.environ[USB_ENV] = target
    os.environ.pop(WIFI_ENV, None)
    _phone_names.clear()


def phone_status() -> tuple:
    """(connected, "model · system") for the top bar, polled every few seconds; the names are asked once per phone, and
    again at the next poll while it does not tell them (just plugged in: hdc's "need connect-key")."""
    h = Hdc()
    target = h.pick() if h.available() else ""
    if not target:
        _phone_names.clear()
        return False, h.selection_issue
    name = _phone_names.get(target) or h.model()
    if name:
        _phone_names[target] = name
    return True, phone_detail(target, name)
