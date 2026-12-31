#!/usr/bin/env python3
"""Core desktop + LLM + voice utilities for MiPad-omarchy-dive."""
import array
import ast
import atexit
import base64
import glob
import io
import json
import math
import operator
import os
import re
import select
import signal
import sqlite3
import struct
import subprocess
import threading
import time
import tomllib
import urllib.error
import urllib.parse
import urllib.request
import uuid
import wave
from pathlib import Path

try:
    import requests
    _HTTP = requests.Session()
except Exception:
    requests = None
    _HTTP = None

ROOT = Path(__file__).resolve().parent.parent
CONFIG_PATH = ROOT / "config.toml"
DIVE_INPUT = ROOT / "bin" / "dive-input"
RUNTIME_DIR = Path(os.environ.get("XDG_RUNTIME_DIR", "/run/user/1000"))
SHOT_PATH = RUNTIME_DIR / "o3-dive-shot.jpg"

CANCEL_EVENT = threading.Event()
TTS_IDLE = threading.Event()
TTS_IDLE.set()

_OC_MODELS_CACHE = {"ts": 0.0, "models": []}
_OC_CREDS_CACHE = {"ts": 0.0, "creds": {}}
_OC_HTTP_SESSION = f"dive-{uuid.uuid4().hex[:16]}"
_HYPR_PID_CACHE = {"ts": 0.0, "pid": None}
_LAST_OPEN_URL = {"url": "", "ts": 0.0}
_LAST_FOCUS = {"cls": "", "ts": 0.0}

_GO_OPENAI_MODELS = {
    "deepseek-v4.1-flash", "deepseek-v4.1-flash-fast",
    "mimo-v2.6-flash", "minimax-m3.1-flash",
    "qwen3.8-flash", "glm-5.3-flash", "kimi-k3.2-flash",
    "hy4-flash", "claude-haiku-5-5", "gemini-4-argon",
}
_GO_DEFAULT_FALLBACKS = [
    "opencode-go/deepseek-v4.1-flash-fast",
    "opencode-go/deepseek-v4.1-flash",
    "opencode-go/minimax-m3.1-flash",
    "opencode-go/mimo-v2.6-flash",
]
_WHISPER_VENV = "/home/droid/.local/share/mipad-dive/asr-venv/bin/python"
_WHISPER_SNAPSHOT_GLOB = "/home/droid/.cache/huggingface/hub/models--Systran--faster-whisper-small/snapshots/*"
_SENSEVOICE_DIR = "/home/droid/Games/models/sensevoice-small"
_DUCK_STATE_PATH = RUNTIME_DIR / "o3-dive-duck.json"
_SMALL_MODEL_SCRIPT = "/data/local/tmp/o3_llm/start_small_models.sh"
_SMALL_ROUTER_URL = "http://127.0.0.1:8083/v1/chat/completions"
_SMALL_ROUTER_MODEL = "qwen35-0.8b"
_SMALL_VISION_URL = "http://127.0.0.1:8082/v1/chat/completions"
_SMALL_VISION_MODEL = "lfm25-vl-450m"
_SMALL_CPM_URL = "http://127.0.0.1:8084/v1/chat/completions"
_SMALL_CPM_MODEL = "minicpm5-1b"


def log(msg: str):
    line = f"[{time.strftime('%H:%M:%S')}] {msg}\n"
    try:
        with open(RUNTIME_DIR / "o3-dive.log", "a", encoding="utf-8") as f:
            f.write(line)
    except Exception:
        pass


def load_config() -> dict:
    raw = CONFIG_PATH.read_bytes() if CONFIG_PATH.exists() else b""
    return tomllib.loads(raw.decode("utf-8")) if raw else {}


def _find_hypr_pid():
    now = time.time()
    if now - _HYPR_PID_CACHE["ts"] < 5.0 and _HYPR_PID_CACHE["pid"]:
        return _HYPR_PID_CACHE["pid"]
    pid = None
    try:
        for ent in os.listdir("/proc"):
            if not ent.isdigit():
                continue
            try:
                comm = Path(f"/proc/{ent}/comm").read_text().strip()
            except Exception:
                continue
            if comm == "Hyprland":
                pid = int(ent)
                break
    except Exception:
        pass
    if pid is None:
        try:
            out = subprocess.check_output(["pgrep", "-x", "Hyprland"], text=True, timeout=1).strip().splitlines()
            if out:
                pid = int(out[0])
        except Exception:
            pass
    _HYPR_PID_CACHE["ts"] = now
    _HYPR_PID_CACHE["pid"] = pid
    return pid


def hypr_env() -> dict:
    """Build a complete desktop session environment even if daemon was started minimal."""
    env = os.environ.copy()
    env["HOME"] = env.get("HOME") or "/home/droid"
    env["XDG_RUNTIME_DIR"] = str(RUNTIME_DIR)
    env["WAYLAND_DISPLAY"] = env.get("WAYLAND_DISPLAY") or "wayland-1"
    env["DISPLAY"] = env.get("DISPLAY") or ":0"
    env.setdefault("LANG", "zh_CN.utf8")
    env["PATH"] = (
        "/usr/share/omarchy/bin:/home/droid/.local/bin:/usr/local/sbin:/usr/local/bin:"
        "/usr/bin:/bin:" + env.get("PATH", "")
    )

    # Always refresh from the live Hyprland process environment (GPU/DBus/audio/IME).
    hpid = _find_hypr_pid()
    if hpid:
        try:
            raw = Path(f"/proc/{hpid}/environ").read_bytes().split(b"\0")
            copy_keys = {
                "DBUS_SESSION_BUS_ADDRESS", "PULSE_SERVER", "PIPEWIRE_RUNTIME_DIR",
                "WAYLAND_DISPLAY", "DISPLAY", "HYPRLAND_INSTANCE_SIGNATURE",
                "XDG_RUNTIME_DIR", "XDG_SESSION_TYPE", "XDG_SESSION_DESKTOP",
                "XDG_CURRENT_DESKTOP", "XDG_DATA_DIRS", "DESKTOP_SESSION",
                "OMARCHY_PATH", "VTEST_SOCKET_NAME", "VK_ICD_FILENAMES",
                "GALLIUM_DRIVER", "MESA_LOADER_DRIVER_OVERRIDE", "VN_PERF",
                "ZINK_DEBUG", "HYPRLAND_EGL_NO_MODIFIERS", "AQ_BACKENDS",
                "AQ_DRM_DEVICES", "AQ_NO_MODIFIERS", "LIBSEAT_BACKEND", "LANG",
                "QT_IM_MODULE", "GTK_IM_MODULE", "XMODIFIERS", "XCURSOR_SIZE",
                "GDK_SCALE", "GDK_DPI_SCALE", "QT_ENABLE_HIGHDPI_SCALING",
                "QT_AUTO_SCREEN_SCALE_FACTOR", "QT_SCALE_FACTOR_ROUNDING_POLICY",
                "QT_LINUX_ACCESSIBILITY_ALWAYS_ON",
            }
            for item in raw:
                if b"=" not in item:
                    continue
                k, v = item.split(b"=", 1)
                ks = k.decode("utf-8", "ignore")
                if ks in copy_keys and v:
                    env[ks] = v.decode("utf-8", "ignore")
        except Exception:
            pass

    # Guarantee Venus/Zink GPU stack if the session exposes it.
    if Path("/run/venus/vtest.sock").exists():
        env.setdefault("VTEST_SOCKET_NAME", "/run/venus/vtest.sock")
        env.setdefault("VK_ICD_FILENAMES", "/usr/share/vulkan/icd.d/virtio_icd.aarch64.json")
        env.setdefault("GALLIUM_DRIVER", "zink")
        env.setdefault("MESA_LOADER_DRIVER_OVERRIDE", "zink")
        env.setdefault("VN_PERF", "no_cmd_batching,no_async_present")
        env.setdefault("ZINK_DEBUG", "norp")
        env.setdefault("HYPRLAND_EGL_NO_MODIFIERS", "1")
    env.setdefault("XDG_SESSION_TYPE", "wayland")
    env.setdefault("XDG_SESSION_DESKTOP", "Hyprland")
    env.setdefault("XDG_CURRENT_DESKTOP", "Hyprland")
    env.setdefault("DESKTOP_SESSION", "Hyprland")
    env.setdefault("OMARCHY_PATH", "/usr/share/omarchy")
    env.setdefault("XDG_DATA_DIRS", "/usr/share/omarchy:/usr/local/share:/usr/share")

    hypr_dir = RUNTIME_DIR / "hypr"
    if "HYPRLAND_INSTANCE_SIGNATURE" not in env and hypr_dir.is_dir():
        try:
            subs = sorted(hypr_dir.iterdir())
            if subs:
                env["HYPRLAND_INSTANCE_SIGNATURE"] = subs[-1].name
        except Exception:
            pass
    if not env.get("PULSE_SERVER") and (RUNTIME_DIR / "pulse" / "native").exists():
        env.setdefault("PULSE_SERVER", f"unix:{RUNTIME_DIR}/pulse/native")
    return env


def run_cmd(cmd, timeout=8, env=None):
    try:
        p = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout, env=env or hypr_env(), stdin=subprocess.DEVNULL)
        return p.returncode, p.stdout, p.stderr
    except Exception as e:
        return 1, "", str(e)


def dive_input(*args, timeout=8):
    rc, out, err = run_cmd([str(DIVE_INPUT)] + [str(a) for a in args], timeout=timeout)
    if rc != 0:
        log(f"dive_input {args} rc={rc} err={err.strip()}")
    return rc, out, err


def fast_route(text: str):
    t = text.strip().strip("。！？!?., ")
    if not t:
        return None
    # Instant arithmetic without calling a model (Skydive fast commands).
    calc = _try_calc(t)
    if calc is not None:
        return calc, f"say:{calc}"
    # Bilibili search shortcut before generic "打开..." handling.
    mb = re.match(r"^(?:打开|在|用)?(?:b站|bilibili|哔哩哔哩|小破站)(?:里|上)?(?:搜索|搜一下|搜)\s*[：:]?\s*(.+)$", t, re.I)
    if mb:
        q = mb.group(1).strip()
        if q:
            return f"正在搜索：{q}", f"url:https://search.bilibili.com/all?keyword={urllib.parse.quote(q)}"
    for prefix, base in (
        ("百度搜索", "https://www.baidu.com/s?wd="),
        ("谷歌搜索", "https://www.google.com/search?q="),
        ("必应搜索", "https://www.bing.com/search?q="),
        ("搜索", "https://www.google.com/search?q="),
    ):
        if t.startswith(prefix) and len(t) > len(prefix) + 1:
            q = urllib.parse.quote(t[len(prefix):].strip())
            return f"正在搜索：{t[len(prefix):].strip()}", f"url:{base}{q}"
    # Site search shortcuts: 淘宝搜索X / 京东搜索X / B站搜索X
    m_shop = re.match(r"^(?:打开|在|用)?(?:淘宝|taobao)(?:里|上)?(?:搜索|搜一下|搜)\s*[：:]?\s*(.+)$", t, re.I)
    if m_shop:
        q = m_shop.group(1).strip()
        if q:
            return f"正在搜索：{q}", f"url:https://s.taobao.com/search?q={urllib.parse.quote(q)}"
    m_jd = re.match(r"^(?:打开|在|用)?(?:京东|jd)(?:里|上)?(?:搜索|搜一下|搜)\s*[：:]?\s*(.+)$", t, re.I)
    if m_jd:
        q = m_jd.group(1).strip()
        if q:
            return f"正在搜索：{q}", f"url:https://search.jd.com/Search?keyword={urllib.parse.quote(q)}"

    for prefix in ("打开网址", "访问", "前往", "打开网页"):
        if t.startswith(prefix):
            rest = t[len(prefix):].strip()
            if rest.startswith(("http://", "https://")) or "." in rest:
                url = rest if rest.startswith("http") else f"https://{rest}"
                return f"正在打开 {rest}", f"url:{url}"

    site_map = [
        ("谷歌财经", "正在打开谷歌财经", "https://www.google.com/finance"),
        ("google finance", "正在打开谷歌财经", "https://www.google.com/finance"),
        ("谷歌", "正在打开谷歌", "https://www.google.com"),
        ("google", "正在打开谷歌", "https://www.google.com"),
        ("哔哩哔哩", "正在打开 Bilibili", "https://www.bilibili.com"),
        ("哔哩", "正在打开 Bilibili", "https://www.bilibili.com"),
        ("小破站", "正在打开 Bilibili", "https://www.bilibili.com"),
        ("b站", "正在打开 Bilibili", "https://www.bilibili.com"),
        ("bili", "正在打开 Bilibili", "https://www.bilibili.com"),
        ("百度", "正在打开百度", "https://www.baidu.com"),
        ("github", "正在打开 GitHub", "https://github.com"),
        ("youtube", "正在打开 YouTube", "https://www.youtube.com"),
        ("油管", "正在打开 YouTube", "https://www.youtube.com"),
        ("淘宝", "正在打开淘宝", "https://www.taobao.com"),
        ("京东", "正在打开京东", "https://www.jd.com"),
    ]
    for lead in ("打开", "启动", "开启", "进入"):
        if t.startswith(lead) and len(t) <= 16 and "，" not in t and "," not in t and "然后" not in t:
            target = t[len(lead):].strip().rstrip("吧啊呀呢").strip()
            low = target.lower()
            if "搜索" in low:
                continue
            for key, msg, url in site_map:
                if low == key or (low.startswith(key) and len(low) - len(key) <= 3):
                    return msg, f"url:{url}"
            if target.endswith("搜索"):
                continue
            if target in ("浏览器", "网页", "chrome", "chromium", "谷歌浏览器"):
                return "正在打开 Chromium 浏览器", "app:chromium"
            if target in ("终端", "命令行", "命令行终端"):
                return "正在打开终端", "app:alacritty"
            if target in ("设置", "dive", "dive设置"):
                return "正在打开 MiPad Dive 设置", "app:dive"
            if target == "steam":
                return "正在打开 Steam", "app:steam-panvk"
            if target in ("音乐", "apple music"):
                return "正在打开音乐", "url:https://music.apple.com"
            if target in ("计算器", "计算"):
                return "正在打开计算器", "app:omacalc"
            if target in ("文件管理器", "文件", "文件浏览", "文件夹"):
                return "正在打开文件管理器", "app:thunar"
            if target in ("python",):
                return "正在打开 Python", "app:alacritty"

    actions = {
        "关闭窗口": ("已关闭当前窗口", "win:close"),
        "关掉窗口": ("已关闭当前窗口", "win:close"),
        "关闭当前窗口": ("已关闭当前窗口", "win:close"),
        "最小化": ("已最小化当前窗口", "win:minimize"),
        "最小化窗口": ("已最小化当前窗口", "win:minimize"),
        "最大化": ("已最大化当前窗口", "win:maximize"),
        "最大化窗口": ("已最大化当前窗口", "win:maximize"),
        "全屏": ("已全屏切换", "win:fullscreen"),
        "下一工作区": ("切换到下一个工作区", "ws:next"),
        "上一个工作区": ("切换到上一个工作区", "ws:prev"),
        "暂停": ("已暂停播放", "media:pause"),
        "暂停播放": ("已暂停播放", "media:pause"),
        "继续播放": ("已继续播放", "media:play"),
        "继续": ("已继续播放", "media:play"),
        "下一首": ("下一首", "media:next"),
        "上一首": ("上一首", "media:prev"),
        "静音": ("已切换静音", "audio:mute"),
        "音量加": ("音量 +10%", "audio:up"),
        "音量减": ("音量 -10%", "audio:down"),
    }
    return actions.get(t)


def _try_calc(text: str):
    raw = text.strip()
    if re.fullmatch(r"\d{4}[-/]\d{1,2}[-/]\d{1,2}", raw):
        return None
    if not re.search(r"[+\-*/×÷]|加|减|乘|除|等于|多少|计算|算一下|算算|what\s+is|calculate|=", raw, re.I):
        return None
    s = raw
    s = re.sub(r"^(计算|算一下|算算|what\s+is|calculate)\s*", "", s, flags=re.I)
    s = re.sub(r"(等于多少|是多少|等于几|等于|结果|多少|吧|呢)[?？。！!]*$", "", s).strip()
    s = s.replace("乘以", "*").replace("乘", "*")
    s = s.replace("减去", "-").replace("减", "-")
    s = s.replace("加上", "+").replace("加", "+")
    s = s.replace("除以", "/").replace("除", "/").replace("×", "*").replace("÷", "/")
    if not s or not re.search(r"\d", s) or not re.search(r"[+\-*/]", s):
        return None
    if not re.fullmatch(r"[0-9eE.+\-*/() ]+", s):
        return None
    try:
        tree = ast.parse(s, mode="eval")
    except Exception:
        return None
    ops = {
        ast.Add: operator.add, ast.Sub: operator.sub,
        ast.Mult: operator.mul, ast.Div: operator.truediv,
        ast.FloorDiv: operator.floordiv, ast.Mod: operator.mod,
        ast.USub: operator.neg, ast.UAdd: operator.pos,
    }
    def ev(node):
        if isinstance(node, ast.Expression):
            return ev(node.body)
        if isinstance(node, ast.Constant) and isinstance(node.value, (int, float)):
            return float(node.value)
        if isinstance(node, ast.BinOp) and type(node.op) in ops:
            return ops[type(node.op)](ev(node.left), ev(node.right))
        if isinstance(node, ast.UnaryOp) and type(node.op) in ops:
            return ops[type(node.op)](ev(node.operand))
        raise ValueError("expr")
    try:
        val = ev(tree)
    except Exception:
        return None
    if not math.isfinite(val):
        return None
    if abs(val - round(val)) < 1e-9:
        return str(int(round(val)))
    return f"{val:.6f}".rstrip("0").rstrip(".")


def _reap_child(proc):
    # Wait without a short timeout: a long-lived browser child must be reaped
    # whenever it eventually exits, otherwise it stays as a zombie forever.
    while True:
        try:
            proc.wait()
            return
        except Exception:
            try:
                if proc.poll() is not None:
                    return
            except Exception:
                return


def chromium_running() -> bool:
    try:
        for ent in os.listdir("/proc"):
            if not ent.isdigit():
                continue
            try:
                comm = Path(f"/proc/{ent}/comm").read_text().strip()
                if comm != "chromium":
                    continue
                stat = Path(f"/proc/{ent}/stat").read_text()
                i = stat.rfind(")")
                state = stat[i + 2:i + 3] if i > 0 else ""
                if state and state != "Z":
                    return True
            except Exception:
                continue
    except Exception:
        pass
    return False


def clean_chromium_singletons():
    base = Path("/home/droid/.config/chromium")
    for name in ("SingletonLock", "SingletonCookie", "SingletonSocket"):
        try:
            p = base / name
            if p.is_symlink() or p.exists():
                p.unlink()
        except Exception:
            pass


def focus_app_class(cls: str = "chromium"):
    now = time.time()
    if _LAST_FOCUS["cls"] == cls and now - _LAST_FOCUS["ts"] < 0.25:
        return
    _LAST_FOCUS["cls"] = cls
    _LAST_FOCUS["ts"] = now
    run_cmd(["hyprctl", "dispatch", f'hl.dsp.focus({{window="class:{cls}"}})'], timeout=2)


def _wait_for_browser_ready(url: str = "", timeout_ms: int = 2200, cancel=None):
    """Wait until Chromium has a real (non-empty) window title, capped by timeout."""
    deadline = time.time() + max(0.3, timeout_ms / 1000.0)
    start = time.time()
    saw_browser = False
    while time.time() < deadline:
        if cancel is not None and cancel.is_set():
            break
        rc, out, _ = run_cmd(["hyprctl", "-j", "clients"], timeout=2)
        if rc == 0:
            try:
                clients = json.loads(out)
                for c in clients:
                    cls = str(c.get("class", "")).lower()
                    title = str(c.get("title", "")).strip()
                    if "chrom" in cls and c.get("mapped"):
                        saw_browser = True
                        if title and "about:blank" not in title.lower():
                            return int((time.time() - start) * 1000)
            except Exception:
                pass
        time.sleep(0.15)
    return int((time.time() - start) * 1000)


def open_url(url: str):
    url = str(url or "").strip()
    if not url:
        return False
    if not url.startswith(("http://", "https://", "file://", "chrome://")):
        url = "https://" + url
    now = time.time()
    if _LAST_OPEN_URL["url"] == url and now - _LAST_OPEN_URL["ts"] < 4.0 and chromium_running():
        log(f"open_url dedupe: {url}")
        focus_app_class("chromium")
        return True
    _LAST_OPEN_URL["url"] = url
    _LAST_OPEN_URL["ts"] = now
    env = hypr_env()
    log_path = RUNTIME_DIR / "o3-dive-chromium.log"
    for attempt in range(2):
        running = chromium_running()
        if not running:
            clean_chromium_singletons()
            if not os.access("/dev/shm", os.W_OK):
                log("open_url warning: /dev/shm not writable; trying chmod")
                subprocess.run(["sudo", "-n", "chmod", "1777", "/dev/shm"], capture_output=True, timeout=2)
        log(f"open_url: {url} (chromium_running={running}, attempt={attempt + 1})")
        cmd = ["chromium", "--no-first-run", "--disable-dev-shm-usage", url]
        try:
            if not running:
                fh = open(log_path, "wb")
            else:
                fh = subprocess.DEVNULL
            proc = subprocess.Popen(
                cmd,
                stdin=subprocess.DEVNULL,
                stdout=subprocess.DEVNULL,
                stderr=fh,
                env=env,
                start_new_session=True,
            )
            if not running:
                try:
                    fh.close()
                except Exception:
                    pass
            threading.Thread(target=_reap_child, args=(proc,), daemon=True, name="dive-reap-chromium").start()
        except Exception as e:
            log(f"open_url spawn err: {e}")
        time.sleep(0.18)
        if chromium_running():
            break
        if attempt == 0:
            log("open_url: chromium did not stay alive, cleaning singletons and retrying once")
            clean_chromium_singletons()
            time.sleep(0.4)
    # Focus the browser window (may appear slightly after exec).
    for _ in range(3):
        focus_app_class("chromium")
        time.sleep(0.15)
    return chromium_running()


def wait_for_browser(url: str = "", timeout_ms: int = 2200, cancel=None) -> int:
    return _wait_for_browser_ready(url=url, timeout_ms=timeout_ms, cancel=cancel)


def open_app(name: str, arg: str = ""):
    low = name.lower()
    if low in ("chromium", "browser", "chrome", "浏览器"):
        if arg:
            open_url(arg)
            return
        cmd = ["chromium", "--no-first-run", "--disable-dev-shm-usage"]
    elif low in ("alacritty", "terminal", "终端"):
        cmd = ["alacritty"]
    elif low in ("设置", "dive", "mipad-dive"):
        cmd = ["hyprctl", "dispatch", 'hl.dsp.focus({ window = "title:MiPad" })']
    elif low in ("steam", "steam-panvk"):
        cmd = ["/home/droid/.local/bin/steam-panvk"] if Path("/home/droid/.local/bin/steam-panvk").exists() else ["steam"]
    elif low in ("omacalc", "计算器", "calculator"):
        cmd = ["omacalc"]
    elif low in ("thunar", "filemanager", "文件管理器", "文件"):
        cmd = ["thunar"]
    elif low in ("python",):
        cmd = ["alacritty", "-e", "python3"]
    else:
        cmd = [name] + ([arg] if arg else [])
    log(f"open_app: {cmd}")
    try:
        proc = subprocess.Popen(
            cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, stdin=subprocess.DEVNULL,
            env=hypr_env(), start_new_session=True,
        )
        threading.Thread(target=_reap_child, args=(proc,), daemon=True, name="dive-reap-app").start()
    except Exception as e:
        log(f"open_app err: {e}")


def exec_fast_action(action: str):
    kind, _, val = action.partition(":")
    if kind == "url":
        open_url(val)
    elif kind == "say":
        return
    elif kind == "app":
        open_app(val)
    elif kind == "win":
        rc, out, _ = run_cmd(["hyprctl", "-j", "activewindow"])
        addr = ""
        if rc == 0:
            try:
                addr = json.loads(out).get("address", "")
            except Exception:
                pass
        if not addr:
            return
        if val == "close":
            run_cmd(["hyprctl", "dispatch", f'hl.dsp.window.close({{ window = "address:{addr}" }})'])
        elif val == "minimize":
            run_cmd(["hyprctl", "dispatch", f'hl.dsp.window.move({{ window = "address:{addr}", workspace = "special:minimized", follow = false }})'])
        elif val in ("maximize", "fullscreen"):
            mode = "fullscreen" if val == "fullscreen" else "maximized"
            run_cmd(["hyprctl", "dispatch", f'hl.dsp.window.fullscreen({{ window = "address:{addr}", mode = "{mode}" }})'])
    elif kind == "ws":
        run_cmd(["hyprctl", "dispatch", f'hl.dsp.focus({{ workspace = "{"e+1" if val == "next" else "e-1"}" }})'])
    elif kind == "media":
        run_cmd(["playerctl", val])
    elif kind == "audio":
        if val == "mute":
            run_cmd(["wpctl", "set-mute", "@DEFAULT_AUDIO_SINK@", "toggle"])
        elif val == "up":
            run_cmd(["wpctl", "set-volume", "@DEFAULT_AUDIO_SINK@", "10%+"])
        elif val == "down":
            run_cmd(["wpctl", "set-volume", "@DEFAULT_AUDIO_SINK@", "10%-"])


def capture_screen(cfg: dict):
    scale = float(cfg.get("screenshot_scale", 0.65))
    quality = int(cfg.get("screenshot_quality", 78))
    env = hypr_env()
    t0 = time.perf_counter()
    # Briefly hide the XRING overlay so screenshots show only what the user sees (Skydive Cover::Hidden).
    hide_flag = RUNTIME_DIR / "o3-dive-hide-shot"
    try:
        try:
            hide_flag.write_text("1", encoding="utf-8")
            time.sleep(0.09)
        except Exception:
            pass
        cmd = ["grim", "-t", "jpeg", "-q", str(quality)]
        if scale < 0.999:
            cmd += ["-s", str(scale)]
        cmd.append(str(SHOT_PATH))
        rc, _, _ = run_cmd(cmd, timeout=5, env=env)
        if rc != 0 or not SHOT_PATH.is_file():
            png = RUNTIME_DIR / "o3-dive-shot.png"
            run_cmd(["grim", str(png)], timeout=5, env=env)
            run_cmd(["magick", str(png), "-quality", str(quality), "-resize", f"{int(scale*100)}%", str(SHOT_PATH)], timeout=5, env=env)
    finally:
        # Always restore overlay visibility even if capture is cancelled or fails.
        try:
            hide_flag.write_text("0", encoding="utf-8")
        except Exception:
            pass
    b64 = base64.b64encode(SHOT_PATH.read_bytes()).decode("ascii") if SHOT_PATH.is_file() else ""
    cap_ms = int((time.perf_counter() - t0) * 1000)
    meta = {"capture_ms": cap_ms, "window": "", "app": "", "clients": [], "cursor": None}
    rc, out, _ = run_cmd(["hyprctl", "-j", "activewindow"], timeout=2, env=env)
    if rc == 0:
        try:
            w = json.loads(out)
            meta["app"] = w.get("class", "")
            meta["window"] = w.get("title", "")
        except Exception:
            pass
    rc, out, _ = run_cmd(["hyprctl", "-j", "clients"], timeout=2, env=env)
    if rc == 0:
        try:
            meta["clients"] = [
                {"class": c.get("class", ""), "title": c.get("title", ""), "ws": c.get("workspace", {}).get("id", 0)}
                for c in json.loads(out) if c.get("mapped") and "clash" not in c.get("class", "").lower()
            ]
        except Exception:
            pass
    rc, out, _ = run_cmd(["hyprctl", "cursorpos"], timeout=1.5, env=env)
    if rc == 0:
        try:
            cp = json.loads(out)
            meta["cursor"] = [int(cp.get("x", 0)), int(cp.get("y", 0))]
        except Exception:
            pass
    return b64, meta


def get_api_key(cfg: dict) -> str:
    if cfg.get("api_key"):
        return str(cfg["api_key"]).strip()
    prov = cfg.get("provider", "minimax")
    if prov == "minimax":
        db = Path.home() / ".local/share/opencode/opencode.db"
        if db.is_file():
            try:
                c = sqlite3.connect(f"file:{db}?mode=ro", uri=True)
                row = c.execute("SELECT value FROM credential WHERE integration_id='minimax-cn-coding-plan' AND active=1 LIMIT 1").fetchone()
                c.close()
                if row:
                    v = json.loads(row[0])
                    return str(v.get("key") or v.get("apiKey") or "").strip()
            except Exception as e:
                log(f"cred err: {e}")
    return ""


def _opencode_credential(integration_id: str) -> str:
    now = time.time()
    if now - _OC_CREDS_CACHE["ts"] > 30.0 or not _OC_CREDS_CACHE["creds"]:
        creds = {}
        db = Path.home() / ".local/share/opencode/opencode.db"
        if db.is_file():
            try:
                c = sqlite3.connect(f"file:{db}?mode=ro", uri=True)
                for iid, val in c.execute("SELECT integration_id, value FROM credential WHERE active=1"):
                    try:
                        v = json.loads(val)
                        key = v.get("key") or v.get("apiKey") or ""
                        if key:
                            creds[iid] = str(key)
                    except Exception:
                        pass
                c.close()
            except Exception as e:
                log(f"opencode cred err: {e}")
        _OC_CREDS_CACHE["ts"] = now
        _OC_CREDS_CACHE["creds"] = creds
    return str(_OC_CREDS_CACHE["creds"].get(integration_id) or "")


def _fetch_opencode_models():
    now = time.time()
    if now - _OC_MODELS_CACHE["ts"] < 30.0 and _OC_MODELS_CACHE["models"]:
        return list(_OC_MODELS_CACHE["models"])
    models = []
    try:
        p = subprocess.run(
            ["opencode", "models"],
            capture_output=True, text=True, timeout=5,
            env=hypr_env(), stdin=subprocess.DEVNULL,
        )
        for line in (p.stdout or "").splitlines():
            s = line.strip()
            if "/" in s and " " not in s:
                models.append({"id": s, "label": s})
    except Exception as e:
        log(f"opencode models err: {e}")
    if models:
        _OC_MODELS_CACHE["ts"] = now
        _OC_MODELS_CACHE["models"] = models
    return models


def _split_model_id(model: str):
    model = (model or "").strip()
    if "/" in model:
        prov, mid = model.split("/", 1)
        return prov, mid
    return "opencode", model


def _normalize_tool_call_id(idx: int) -> str:
    return f"call_dive_{idx}_{uuid.uuid4().hex[:8]}"


def _normalize_openai_tool_calls(raw_calls) -> list:
    calls = []
    if not isinstance(raw_calls, list):
        return calls
    for idx, c0 in enumerate(raw_calls):
        if not isinstance(c0, dict):
            continue
        fn = c0.get("function") if isinstance(c0.get("function"), dict) else {}
        name = c0.get("name") or fn.get("name")
        args = c0.get("arguments")
        if args is None:
            args = fn.get("arguments")
        if isinstance(args, str):
            args_str = args
        else:
            args_str = json.dumps(args or {}, ensure_ascii=False)
        if name:
            calls.append({
                "id": str(c0.get("id") or _normalize_tool_call_id(idx)),
                "type": "function",
                "function": {"name": str(name), "arguments": args_str},
            })
    return calls


def _extract_json_obj(raw: str):
    cleaned = (raw or "").strip()
    if cleaned.startswith("```"):
        cleaned = re.sub(r"^```[a-zA-Z]*\s*", "", cleaned)
        cleaned = re.sub(r"\s*```$", "", cleaned)
    obj = None
    try:
        obj = json.loads(cleaned)
    except Exception:
        a = cleaned.find("{")
        b = cleaned.rfind("}")
        if a >= 0 and b > a:
            try:
                obj = json.loads(cleaned[a:b + 1])
            except Exception:
                obj = None
    return obj


def _legacy_obj_to_msg(obj):
    if not isinstance(obj, dict):
        return None
    if obj.get("tool_calls"):
        calls = _normalize_openai_tool_calls(obj.get("tool_calls"))
        if calls:
            return {"role": "assistant", "content": "", "tool_calls": calls}
    if "answer" in obj:
        ans = obj.get("answer")
        return {"role": "assistant", "content": str(ans if ans is not None else "已完成。")}
    if "summary" in obj and not obj.get("tool_calls"):
        return {"role": "assistant", "content": str(obj.get("summary") or "已完成。")}
    return None


def _msg_from_openai(m: dict):
    if not isinstance(m, dict):
        raise RuntimeError("invalid message from model")
    content = m.get("content")
    if isinstance(content, list):
        parts = []
        for b in content:
            if isinstance(b, dict) and b.get("type") == "text":
                parts.append(str(b.get("text") or ""))
            elif isinstance(b, str):
                parts.append(b)
        content = "\n".join(parts)
    if content is None:
        content = ""
    content = str(content)
    calls = _normalize_openai_tool_calls(m.get("tool_calls") or [])
    if not calls:
        obj = _extract_json_obj(content)
        if isinstance(obj, dict) and ("tool_calls" in obj or "answer" in obj or "summary" in obj):
            alt = _legacy_obj_to_msg(obj)
            if alt is not None:
                return alt
    out = {"role": "assistant", "content": content}
    if calls:
        out["tool_calls"] = calls
    if not out["content"].strip() and not calls:
        raise RuntimeError("empty model response")
    return out


def _sanitize_messages(messages: list) -> list:
    """Keep only the newest screenshot; collapse pure-text content lists."""
    last_img_idx = -1
    for i, m in enumerate(messages):
        c = m.get("content")
        if isinstance(c, list) and any(isinstance(b, dict) and b.get("type") == "image_url" for b in c):
            last_img_idx = i
    out = []
    for i, m in enumerate(messages):
        m2 = {"role": str(m.get("role") or "user")}
        c = m.get("content")
        if isinstance(c, list):
            parts = []
            for b in c:
                if not isinstance(b, dict):
                    continue
                if b.get("type") == "image_url":
                    if i == last_img_idx:
                        parts.append(b)
                    else:
                        parts.append({"type": "text", "text": "[earlier screenshot omitted]"})
                else:
                    parts.append(b)
            has_img = any(p.get("type") == "image_url" for p in parts)
            if has_img:
                m2["content"] = parts
            else:
                txt = "\n".join(str(p.get("text", "")) for p in parts if p.get("type") == "text").strip()
                m2["content"] = txt
        elif c is None:
            m2["content"] = ""
        else:
            m2["content"] = str(c)
        if m.get("tool_calls"):
            m2["tool_calls"] = _normalize_openai_tool_calls(m.get("tool_calls"))
        if m.get("tool_call_id"):
            m2["tool_call_id"] = str(m.get("tool_call_id"))
        out.append(m2)
    return out


def _opencode_go_http(model_id: str, messages: list, tools: list, cfg: dict, timeout: int = 25):
    key = _opencode_credential("opencode-go")
    if not key:
        raise RuntimeError("opencode-go credential not found")
    url = "https://opencode.ai/inference/go/openai/v1/chat/completions"
    body = {
        "model": model_id,
        "messages": _sanitize_messages(messages),
        "max_tokens": int(cfg.get("max_tokens", 512)),
        "temperature": float(cfg.get("temperature", 0.1)),
        "reasoning_effort": "low" if cfg.get("thinking", False) else "none",
        "stream": False,
    }
    if tools:
        body["tools"] = tools
        body["tool_choice"] = "auto"
    headers = {
        "Content-Type": "application/json",
        "Accept": "application/json",
        "Authorization": f"Bearer {key}",
        "x-opencode-session": _OC_HTTP_SESSION,
        "User-Agent": "Mozilla/5.0 (X11; Linux aarch64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/148.0.0.0 Safari/537.36",
    }
    req = urllib.request.Request(url, data=json.dumps(body, ensure_ascii=False).encode("utf-8"), headers=headers)
    try:
        with urllib.request.urlopen(req, timeout=timeout) as r:
            data = json.loads(r.read().decode("utf-8", "ignore"))
    except urllib.error.HTTPError as e:
        err_body = ""
        try:
            err_body = e.read().decode("utf-8", "ignore")
        except Exception:
            pass
        raise RuntimeError(f"HTTP {e.code}: {err_body[:260]}")
    except Exception as e:
        raise RuntimeError(str(e))
    choices = data.get("choices") or []
    if not choices:
        raise RuntimeError(f"no choices: {str(data)[:200]}")
    return _msg_from_openai(choices[0].get("message") or {})


def _build_cli_prompt(messages: list, tools: list) -> tuple[str, str, bool]:
    sys_txt = ""
    lines = []
    has_image = False
    for m in messages:
        role = str(m.get("role") or "user")
        c = m.get("content")
        if role == "system" and isinstance(c, str):
            sys_txt = c
        elif isinstance(c, list):
            parts = []
            for blk in c:
                if not isinstance(blk, dict):
                    continue
                if blk.get("type") == "text":
                    parts.append(str(blk.get("text") or ""))
                elif blk.get("type") == "image_url":
                    has_image = True
                    parts.append("[desktop screenshot attached]")
            lines.append(f"[{role}] " + "\n".join(parts))
        elif isinstance(c, str):
            lines.append(f"[{role}] {c}")
        if m.get("tool_calls"):
            for tc in m.get("tool_calls") or []:
                fn = tc.get("function", {})
                lines.append(f"[assistant tool_call] {fn.get('name')} {fn.get('arguments')}")
    tool_desc = []
    for t in tools or []:
        fn = t.get("function", {}) if isinstance(t, dict) else {}
        if fn.get("name"):
            tool_desc.append({
                "name": fn.get("name"),
                "description": fn.get("description", ""),
                "parameters": fn.get("parameters", {}),
            })
    prompt = (
        "You are the JSON-only reasoning engine for MiPad Omarchy Dive.\n"
        "Reply with ONE strict JSON object and NOTHING else (no markdown fences, no extra explanation).\n"
        "Tool call: {\"tool_calls\":[{\"name\":\"<tool_name>\",\"arguments\":{...}}]}\n"
        "Final answer: {\"answer\":\"<concise Simplified Chinese answer>\"}\n"
        "A desktop screenshot is attached as an image file when available.\n\n"
        f"Available tools:\n{json.dumps(tool_desc, ensure_ascii=False)}\n\n"
        f"System guidance:\n{sys_txt}\n\n"
        "Conversation:\n" + "\n".join(lines[-10:])
    )
    return prompt, sys_txt, has_image


def _opencode_cli_chat(cfg: dict, messages: list, tools: list, model: str):
    prompt, _, has_image = _build_cli_prompt(messages, tools)
    cmd = ["opencode", "run", "--format", "json", "--agent", "dive", "-m", model]
    if has_image and SHOT_PATH.is_file():
        cmd += ["-f", str(SHOT_PATH)]
    cmd.append(prompt)
    timeout = int(cfg.get("opencode_timeout", 40))
    p = subprocess.Popen(
        cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, stdin=subprocess.DEVNULL,
        text=True, env=hypr_env(), start_new_session=True,
    )
    try:
        stdout, stderr = p.communicate(timeout=timeout)
    except subprocess.TimeoutExpired:
        try:
            os.killpg(p.pid, signal.SIGKILL)
        except Exception:
            try:
                p.kill()
            except Exception:
                pass
        try:
            p.communicate(timeout=2)
        except Exception:
            pass
        raise TimeoutError(f"opencode timeout after {timeout}s")
    texts = []
    errs = []
    for line in (stdout or "").splitlines():
        s = line.strip()
        if not s.startswith("{"):
            continue
        try:
            ev = json.loads(s)
        except Exception:
            continue
        et = ev.get("type")
        if et == "text":
            part = ev.get("part") if isinstance(ev.get("part"), dict) else {}
            txt = part.get("text") or ev.get("text")
            if txt:
                texts.append(str(txt))
        elif et == "error":
            err = ev.get("error")
            if isinstance(err, dict):
                errs.append(f"{err.get('type', 'error')}: {err.get('message', '')}")
            else:
                errs.append(str(err))
    raw = "\n".join(texts).strip()
    if not raw:
        msg = "; ".join(errs) or (stderr or "").strip() or f"rc={p.returncode}"
        raise RuntimeError(f"opencode cli error: {msg[:300]}")
    obj = _extract_json_obj(raw)
    if isinstance(obj, dict) and ("tool_calls" in obj or "answer" in obj or "summary" in obj):
        alt = _legacy_obj_to_msg(obj)
        if alt is not None:
            return alt
    return {"role": "assistant", "content": raw}


def _openai_compatible_chat(cfg: dict, messages: list, tools: list, model_override: str = None, timeout: int = 25):
    prov = (cfg.get("provider") or "minimax").strip().lower()
    base = (cfg.get("api_base") or ("http://127.0.0.1:8080/v1" if prov == "local" else "https://api.minimaxi.com/v1")).rstrip("/")
    if not base.endswith("/v1") and "chat/completions" not in base:
        base += "/v1"
    model = model_override or cfg.get("model", "MiniMax-M3")
    body = {
        "model": model,
        "messages": _sanitize_messages(messages),
        "max_tokens": int(cfg.get("max_tokens", 256)),
        "temperature": float(cfg.get("temperature", 0.1)),
    }
    if tools:
        body["tools"] = tools
        body["tool_choice"] = "auto"
    if not cfg.get("thinking", False) and prov == "minimax":
        body["thinking"] = {"type": "disabled"}
    key = get_api_key(cfg)
    headers = {"Content-Type": "application/json"}
    if key:
        headers["Authorization"] = f"Bearer {key}"
    elif prov == "local":
        headers["Authorization"] = "Bearer local"
    req = urllib.request.Request(base + "/chat/completions", data=json.dumps(body, ensure_ascii=False).encode("utf-8"), headers=headers)
    try:
        with urllib.request.urlopen(req, timeout=timeout) as r:
            data = json.loads(r.read().decode("utf-8"))
    except urllib.error.HTTPError as e:
        err_body = ""
        try:
            err_body = e.read().decode("utf-8", "ignore")
        except Exception:
            pass
        raise RuntimeError(f"HTTP {e.code}: {err_body[:260]}")
    except Exception as e:
        raise RuntimeError(str(e))
    choices = data.get("choices") or []
    if not choices:
        raise RuntimeError(f"no choices: {str(data)[:200]}")
    return _msg_from_openai(choices[0].get("message") or {})


def llm_chat(cfg: dict, messages: list, tools: list, cancel=None) -> tuple[dict, int]:
    prov_cfg = (cfg.get("provider") or "minimax").strip().lower()
    primary_model = (cfg.get("model") or ("opencode-go/deepseek-v4.1-flash" if prov_cfg == "opencode" else "MiniMax-M3")).strip()

    if prov_cfg == "opencode":
        cands = [primary_model]
        extra = cfg.get("fallback_models") if isinstance(cfg.get("fallback_models"), list) else []
        for m in list(extra) + _GO_DEFAULT_FALLBACKS:
            if isinstance(m, str) and m.strip() and m.strip() not in cands:
                cands.append(m.strip())
        last_err = None
        for cand in cands:
            if cancel is not None and cancel.is_set():
                break
            subprov, mid = _split_model_id(cand)
            attempts = 2
            for attempt in range(attempts):
                t0 = time.perf_counter()
                try:
                    if subprov == "opencode-go" and mid in _GO_OPENAI_MODELS:
                        msg = _opencode_go_http(mid, messages, tools, cfg)
                    elif subprov in ("opencode-go", "opencode"):
                        msg = _opencode_cli_chat(cfg, messages, tools, cand)
                    else:
                        raise RuntimeError(f"unsupported opencode provider {subprov}")
                    ms = int((time.perf_counter() - t0) * 1000)
                    log(f"llm ok {cand} {ms}ms")
                    return msg, ms
                except Exception as e:
                    last_err = e
                    es = str(e)
                    log(f"llm fail {cand} try{attempt + 1}: {es[:240]}")
                    transient = any(k in es.lower() for k in (
                        "429", "500", "502", "503", "504", "timeout", "timed out",
                        "temporarily", "free-limit", "free usage", "connection", "reset", "network",
                    ))
                    if attempt + 1 < attempts and transient:
                        time.sleep(0.6)
                        continue
                    break
        raise RuntimeError(f"LLM 调用失败: {last_err}")

    cands = [primary_model]
    if prov_cfg == "minimax":
        for m in ("MiniMax-M3.1-Flash", "MiniMax-M3"):
            if m not in cands:
                cands.append(m)
    last_err = None
    for cand in cands:
        if cancel is not None and cancel.is_set():
            break
        for attempt in range(2):
            t0 = time.perf_counter()
            try:
                msg = _openai_compatible_chat(cfg, messages, tools, model_override=cand)
                ms = int((time.perf_counter() - t0) * 1000)
                log(f"llm ok {prov_cfg}/{cand} {ms}ms")
                return msg, ms
            except Exception as e:
                last_err = e
                es = str(e)
                log(f"llm fail {prov_cfg}/{cand} try{attempt + 1}: {es[:240]}")
                transient = any(k in es.lower() for k in ("429", "500", "502", "503", "504", "timeout", "timed out", "connection", "reset"))
                if attempt == 0 and transient:
                    time.sleep(0.6)
                    continue
                break
    raise RuntimeError(f"LLM 调用失败: {last_err}")


def _http_session():
    global _HTTP
    if _HTTP is None and requests is not None:
        _HTTP = requests.Session()
    return _HTTP


def _opencode_go_models():
    return _GO_OPENAI_MODELS


def stream_chat_lines(cfg: dict, messages: list, on_delta=None, cancel=None, max_tokens: int = 220) -> tuple[str, int]:
    """Stream minimal line-protocol assistant output. Falls back to non-streaming."""
    prov_cfg = (cfg.get("provider") or "minimax").strip().lower()
    primary = (cfg.get("model") or ("opencode-go/deepseek-v4.1-flash" if prov_cfg == "opencode" else "MiniMax-M3")).strip()
    t0 = time.perf_counter()
    tries = []
    if prov_cfg == "opencode":
        cands = [primary]
        for m in (_GO_DEFAULT_FALLBACKS + ["opencode/deepseek-v4.1-flash-free"]):
            if m not in cands:
                cands.append(m)
        for cand in cands:
            if cancel is not None and cancel.is_set():
                break
            subprov, mid = _split_model_id(cand)
            tries.append((cand, subprov, mid))
    else:
        tries.append((primary, prov_cfg, primary))
    last_err = None
    for cand, subprov, mid in tries:
        if cancel is not None and cancel.is_set():
            break
        for attempt in range(2):
            try:
                if subprov == "opencode-go" and mid in _GO_OPENAI_MODELS:
                    txt = _stream_opencode_go(mid, messages, cfg, on_delta, cancel, max_tokens=max_tokens)
                elif subprov == "opencode":
                    msg = _opencode_cli_chat(cfg, messages, [], cand)
                    txt = (msg.get("content") or "")
                    if on_delta and txt:
                        on_delta(txt, txt)
                elif subprov == "minimax":
                    txt = _stream_openai_compat(cfg, messages, prov_cfg, mid, on_delta, cancel, max_tokens=max_tokens)
                else:
                    txt = _stream_openai_compat(cfg, messages, prov_cfg, mid, on_delta, cancel, max_tokens=max_tokens)
                if not txt.strip():
                    raise RuntimeError("empty streamed response")
                ms = int((time.perf_counter() - t0) * 1000)
                log(f"llm stream ok {cand} {ms}ms")
                return txt, ms
            except Exception as e:
                last_err = e
                es = str(e)
                log(f"llm stream fail {cand} try{attempt + 1}: {es[:240]}")
                transient = any(k in es.lower() for k in ("429", "500", "502", "503", "504", "timeout", "timed out", "connection", "reset", "free-limit", "free usage"))
                if attempt == 0 and transient:
                    time.sleep(0.5)
                    continue
                break
    raise RuntimeError(f"LLM 调用失败: {last_err}")


def _parse_sse_stream(resp, on_delta, cancel):
    buf = b""
    content = ""
    try:
        for chunk in resp.iter_content(chunk_size=None):
            if cancel is not None and cancel.is_set():
                try:
                    resp.close()
                except Exception:
                    pass
                break
            if not chunk:
                continue
            buf += chunk
            while b"\n" in buf:
                raw_line, buf = buf.split(b"\n", 1)
                line = raw_line.strip()
                if not line.startswith(b"data:"):
                    continue
                data = line[5:].strip().decode("utf-8", "ignore")
                if data == "[DONE]":
                    return content
                try:
                    ev = json.loads(data)
                except Exception:
                    continue
                if isinstance(ev, dict) and ev.get("error"):
                    err = ev["error"]
                    raise RuntimeError(f"stream error: {str(err)[:220]}")
                choices = ev.get("choices") or []
                if not choices:
                    continue
                delta = choices[0].get("delta") or {}
                piece = delta.get("content")
                if piece:
                    content += piece
                    if on_delta:
                        try:
                            on_delta(piece, content)
                        except Exception:
                            pass
    finally:
        try:
            resp.close()
        except Exception:
            pass
    return content


def _stream_opencode_go(model_id: str, messages: list, cfg: dict, on_delta, cancel, max_tokens: int = 220) -> str:
    key = _opencode_credential("opencode-go")
    if not key:
        raise RuntimeError("opencode-go credential not found")
    url = "https://opencode.ai/inference/go/openai/v1/chat/completions"
    body = {
        "model": model_id,
        "messages": _sanitize_messages(messages),
        "max_tokens": int(max_tokens),
        "temperature": float(cfg.get("temperature", 0.1)),
        "reasoning_effort": "low" if cfg.get("thinking", False) else "none",
        "stream": True,
    }
    headers = {
        "Content-Type": "application/json",
        "Accept": "text/event-stream",
        "Authorization": f"Bearer {key}",
        "x-opencode-session": _OC_HTTP_SESSION,
        "User-Agent": "Mozilla/5.0 (X11; Linux aarch64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/148.0.0.0 Safari/537.36",
    }
    sess = _http_session()
    if sess is not None:
        try:
            r = sess.post(url, headers=headers, json=body, stream=True, timeout=(6, 25))
        except Exception as e:
            raise RuntimeError(str(e))
        if r.status_code != 200:
            err = ""
            try:
                err = r.text[:260]
            except Exception:
                pass
            r.close()
            raise RuntimeError(f"HTTP {r.status_code}: {err}")
        return _parse_sse_stream(r, on_delta, cancel)
    # urllib fallback (non-streaming)
    msg = _opencode_go_http(model_id, messages, [], cfg)
    txt = msg.get("content") or ""
    if on_delta and txt:
        on_delta(txt, txt)
    return txt


def _stream_openai_compat(cfg: dict, messages: list, prov: str, model: str, on_delta, cancel, max_tokens: int = 220) -> str:
    base = (cfg.get("api_base") or ("http://127.0.0.1:8080/v1" if prov == "local" else "https://api.minimaxi.com/v1")).rstrip("/")
    if not base.endswith("/v1") and "chat/completions" not in base:
        base += "/v1"
    body = {
        "model": model,
        "messages": _sanitize_messages(messages),
        "max_tokens": int(max_tokens),
        "temperature": float(cfg.get("temperature", 0.1)),
        "stream": True,
    }
    if prov == "minimax" and not cfg.get("thinking", False):
        body["thinking"] = {"type": "disabled"}
    key = get_api_key(cfg)
    headers = {"Content-Type": "application/json", "Accept": "text/event-stream"}
    if key:
        headers["Authorization"] = f"Bearer {key}"
    elif prov == "local":
        headers["Authorization"] = "Bearer local"
    sess = _http_session()
    if sess is None:
        msg = _openai_compatible_chat(cfg, messages, [], model_override=model)
        txt = msg.get("content") or ""
        if on_delta and txt:
            on_delta(txt, txt)
        return txt
    r = sess.post(base + "/chat/completions", headers=headers, json=body, stream=True, timeout=(6, 25))
    if r.status_code != 200:
        err = ""
        try:
            err = r.text[:260]
        except Exception:
            pass
        r.close()
        raise RuntimeError(f"HTTP {r.status_code}: {err}")
    return _parse_sse_stream(r, on_delta, cancel)


def _duck_exec(cmd):
    try:
        p = subprocess.run(cmd, capture_output=True, text=True, timeout=2, env=hypr_env(), stdin=subprocess.DEVNULL)
        return p.returncode, p.stdout, p.stderr
    except Exception as e:
        return 1, "", str(e)


def _small_http_alive(url: str, timeout: float = 0.6) -> bool:
    base = url.rsplit("/v1/", 1)[0].rstrip("/")
    try:
        with urllib.request.urlopen(base + "/v1/models", timeout=timeout) as r:
            return r.status == 200
    except Exception:
        return False


def small_router_online() -> bool:
    return _small_http_alive(_SMALL_ROUTER_URL, 0.5)


def small_vision_online() -> bool:
    return _small_http_alive(_SMALL_VISION_URL, 0.5)


def small_cpm_online() -> bool:
    return _small_http_alive(_SMALL_CPM_URL, 0.5)


def small_cpm_reply(text: str, timeout: float = 6.0) -> tuple[str, int]:
    """Fast Chinese chat/answer with local MiniCPM5-1B (non-thinking, ~0.2-1.2s)."""
    if not text or not small_cpm_online():
        return "", 0
    t0 = time.perf_counter()
    try:
        reply = _small_chat(
            _SMALL_CPM_URL,
            _SMALL_CPM_MODEL,
            [
                {"role": "system", "content": "你是 XRING Dive 的本地中文快脑。直接、准确、简洁地用简体中文回答；翻译直接给译文；不要输出思考过程或多余解释。回答不超过80字。"},
                {"role": "user", "content": text},
            ],
            max_tokens=110,
            timeout=timeout,
        )
        ms = int((time.perf_counter() - t0) * 1000)
        reply = (reply or "").strip()
        if reply.startswith("```") and reply.endswith("```"):
            reply = reply.strip("`").strip()
        return reply, ms
    except Exception as e:
        log(f"small cpm err: {e}")
        return "", 0


def ensure_small_models(role: str = "all") -> bool:
    """Ask Android host supervisor to (re)start local compact router/vision/cpm models."""
    if role == "router" and small_router_online():
        return True
    if role == "vision" and small_vision_online():
        return True
    if role == "cpm" and small_cpm_online():
        return True
    if role == "all" and small_router_online() and small_vision_online() and small_cpm_online():
        return True
    try:
        subprocess.run(
            ["sudo", "-n", "chroot", "/proc/1/root", "/system/bin/sh", _SMALL_MODEL_SCRIPT, "start"],
            capture_output=True, text=True, timeout=15, stdin=subprocess.DEVNULL,
        )
    except Exception as e:
        log(f"ensure_small_models err: {e}")
    if role == "router":
        return small_router_online()
    if role == "vision":
        return small_vision_online()
    if role == "cpm":
        return small_cpm_online()
    return small_router_online() and small_vision_online() and small_cpm_online()


def _small_chat(url: str, model: str, messages: list, max_tokens: int = 48, timeout: float = 4.0, temperature: float = 0.0) -> str:
    body = {
        "model": model,
        "messages": messages,
        "max_tokens": int(max_tokens),
        "temperature": float(temperature),
        "stream": False,
        "chat_template_kwargs": {"enable_thinking": False},
    }
    req = urllib.request.Request(
        url,
        data=json.dumps(body, ensure_ascii=False).encode("utf-8"),
        headers={"Content-Type": "application/json"},
    )
    with urllib.request.urlopen(req, timeout=timeout) as r:
        d = json.loads(r.read().decode("utf-8", "ignore"))
    ch = (d.get("choices") or [{}])[0].get("message") or {}
    return str(ch.get("content") or "").strip()


_SMALL_ROUTER_SYS = (
    "你是桌面助手意图路由器，只输出一行，不要解释。\n"
    "规则：\n"
    "- 直接固定动作：输出 CMD <单行指令>，支持 URL <网址> / APP <chromium|alacritty|steam|omacalc|thunar|bilibili> / WIN <close|minimize|maximize|fullscreen> / MEDIA <play|pause|next|prev> / VOL <mute|up|down> / KEY <组合键>\n"
    "  常见站点：哔哩哔哩/B站=https://www.bilibili.com；B站搜索X=https://search.bilibili.com/all?keyword=X；"
    "淘宝搜索X=https://s.taobao.com/search?q=X；京东搜索X=https://search.jd.com/Search?keyword=X；"
    "百度=https://www.baidu.com；GitHub=https://github.com；YouTube=https://www.youtube.com\n"
    "- 需要看当前屏幕：点击、输入、按键、滚动、标注、找按钮/图标/文字、描述/总结/回答当前屏幕或当前页面 -> SCREEN\n"
    "- 纯文本任务：知识问答、写代码、翻译、聊天、笑话、天气 -> CHAT\n"
    "示例：\n"
    "打开b站搜索原神 -> CMD URL https://search.bilibili.com/all?keyword=原神\n"
    "打开终端 -> CMD APP alacritty\n"
    "关闭当前窗口 -> CMD WIN close\n"
    "音量加 -> CMD VOL up\n"
    "讲个笑话 -> CHAT\n"
    "用python写冒泡排序 -> CHAT\n"
    "翻译你好世界 -> CHAT\n"
    "点击屏幕上的登录按钮 -> SCREEN\n"
    "帮我在搜索框输入原神然后回车 -> SCREEN\n"
    "屏幕上有什么 -> SCREEN\n"
    "用红圈标出底部Dock -> SCREEN\n"
    "把页面往下滚动 -> SCREEN\n"
    "当前页面在讲什么 -> SCREEN\n"
    "只输出一行，不要解释。"
)


def small_router_decide(text: str, timeout: float = 2.0) -> tuple[str, str]:
    """Classify a Chinese request with local Qwen3.5-0.8B.

    Returns (intent, payload) where intent is one of: cmd / chat / screen / unknown.
    """
    if not text or not small_router_online():
        return "unknown", ""
    try:
        raw = _small_chat(
            _SMALL_ROUTER_URL,
            _SMALL_ROUTER_MODEL,
            [{"role": "system", "content": _SMALL_ROUTER_SYS}, {"role": "user", "content": text}],
            max_tokens=36,
            timeout=timeout,
        )
    except Exception as e:
        log(f"small router err: {e}")
        return "unknown", ""
    line = (raw or "").strip().splitlines()[0].strip() if raw else ""
    if not line:
        return "unknown", ""
    up = line.upper()
    if up.startswith("CMD "):
        return "cmd", line[4:].strip()
    if up == "CMD":
        return "unknown", ""
    if up.startswith("SCREEN"):
        return "screen", line
    if up.startswith("CHAT"):
        return "chat", line
    if up.startswith("SAY ") or up == "SAY":
        return "say", line
    return "unknown", line


def small_vision_caption(image_b64: str, prompt: str = "用简体中文一句话说出这张屏幕截图里的主要界面和正在显示的内容。", max_tokens: int = 48, timeout: float = 8.0) -> tuple[str, int]:
    """Local LFM2.5-VL-450M screen gloss (approx 0.6-1.2s at 0.5 scale)."""
    if not image_b64:
        return "", 0
    if not small_vision_online():
        ensure_small_models("vision")
    if not small_vision_online():
        return "", 0
    t0 = time.perf_counter()
    try:
        msgs = [{
            "role": "user",
            "content": [
                {"type": "text", "text": prompt},
                {"type": "image_url", "image_url": {"url": f"data:image/jpeg;base64,{image_b64}"}},
            ],
        }]
        body = {
            "model": _SMALL_VISION_MODEL,
            "messages": msgs,
            "max_tokens": int(max_tokens),
            "temperature": 0.0,
            "stream": False,
        }
        req = urllib.request.Request(
            _SMALL_VISION_URL,
            data=json.dumps(body).encode("utf-8"),
            headers={"Content-Type": "application/json"},
        )
        with urllib.request.urlopen(req, timeout=timeout) as r:
            d = json.loads(r.read().decode("utf-8", "ignore"))
        ch = (d.get("choices") or [{}])[0].get("message") or {}
        txt = str(ch.get("content") or "").strip()
        return txt, int((time.perf_counter() - t0) * 1000)
    except Exception as e:
        log(f"small vision err: {e}")
        return "", int((time.perf_counter() - t0) * 1000)


def capture_screen_small(scale: float = 0.48, quality: int = 72):
    """Cheap low-res capture for local 450M vision hints without touching SHOT_PATH."""
    env = hypr_env()
    out = RUNTIME_DIR / "o3-dive-small.jpg"
    cmd = ["grim", "-t", "jpeg", "-q", str(quality)]
    if scale < 0.999:
        cmd += ["-s", str(scale)]
    cmd.append(str(out))
    rc, _, _ = run_cmd(cmd, timeout=4, env=env)
    if rc == 0 and out.is_file():
        try:
            return base64.b64encode(out.read_bytes()).decode("ascii")
        except Exception:
            return ""
    return ""


def _duck_sink_info():
    rc, out, _ = _duck_exec(["pactl", "--format=json", "info"])
    if rc != 0:
        return None, None
    try:
        info = json.loads(out)
        return info.get("default_sink_name"), info
    except Exception:
        return None, None


def _duck_lower():
    if _DUCK_STATE_PATH.exists():
        return False
    # Never leave the overlay hidden by a stale flag from a previous crash.
    try:
        (RUNTIME_DIR / "o3-dive-hide-shot").write_text("0", encoding="utf-8")
    except Exception:
        pass
    # Only duck when something is actually playing to the speakers.
    rc, si_out, _ = _duck_exec(["pactl", "--format=json", "list", "sink-inputs"])
    if rc == 0:
        try:
            inputs = json.loads(si_out)
            playing = any(
                (not i.get("corked")) and (not i.get("mute"))
                and "dive" not in " ".join(str(v) for v in (i.get("properties") or {}).values()).lower()
                for i in inputs
                if isinstance(i, dict)
            )
            if not playing:
                return False
        except Exception:
            return False
    rc, out, _ = _duck_exec(["pactl", "--format=json", "list", "sinks"])
    if rc != 0:
        return False
    try:
        sinks = json.loads(out)
    except Exception:
        return False
    name = None
    data = None
    for s in sinks:
        if s.get("state") == "RUNNING" or s.get("name") == "o3_aaudio_speakers":
            name, data = s.get("name"), s
            if s.get("name") == "o3_aaudio_speakers":
                break
    if not data or data.get("mute") is True:
        return False
    desc = " ".join(str(data.get(k) or "") for k in ("name", "description", "active_port")).lower()
    if any(w in desc for w in ("headphone", "headset", "earbud", "airpod", "bluetooth", "bluez")):
        return False
    vol_map = data.get("volume") or {}
    vols = [int(v.get("value", 0)) for v in vol_map.values() if isinstance(v, dict)]
    if not vols:
        return False
    base = max(vols)
    if base <= 0:
        return False
    low = max(1000, int(base * 0.28))
    try:
        _DUCK_STATE_PATH.write_text(json.dumps({"sink": name, "orig": base, "low": low}), encoding="utf-8")
    except Exception:
        return False
    rc, _, _ = _duck_exec(["pactl", "set-sink-volume", name, str(low)])
    return rc == 0


def _duck_restore():
    try:
        info = json.loads(_DUCK_STATE_PATH.read_text(encoding="utf-8"))
        _DUCK_STATE_PATH.unlink(missing_ok=True)
    except Exception:
        return False
    try:
        name, orig, low = info.get("sink"), int(info.get("orig")), int(info.get("low"))
        rc, out, _ = _duck_exec(["pactl", "--format=json", "list", "sinks"])
        if rc == 0:
            for s in json.loads(out):
                if s.get("name") == name:
                    vols = [int(v.get("value", 0)) for v in (s.get("volume") or {}).values() if isinstance(v, dict)]
                    cur = max(vols) if vols else None
                    if cur is None or abs(cur - low) < 1200:
                        _duck_exec(["pactl", "set-sink-volume", name, str(orig)])
                    break
    except Exception:
        pass
    return True


def _cjk_has(text: str) -> bool:
    return bool(re.search(r"[\u4e00-\u9fff]", text))


def _sink_volume(env):
    rc, out, _ = run_cmd(["wpctl", "get-volume", "@DEFAULT_AUDIO_SINK@"], timeout=2, env=env)
    if rc != 0:
        return None, False
    m = re.search(r"Volume:\s*([0-9.]+)", out or "")
    vol = float(m.group(1)) if m else None
    muted = "[MUTED]" in (out or "")
    return vol, muted


def speak(text: str, cfg: dict, sync: bool = False, force: bool = False):
    if not force and not cfg.get("voice_reply", True):
        log("tts skipped: voice_reply=false")
        TTS_IDLE.set()
        return
    cleaned = text.strip()[:500]
    if not cleaned:
        TTS_IDLE.set()
        return
    edge = Path.home() / ".local/bin/edge-tts"
    mp3 = RUNTIME_DIR / "o3-dive-tts.mp3"
    if not edge.is_file():
        log("tts skipped: edge-tts missing")
        TTS_IDLE.set()
        return
    has_zh = bool(re.search(r"[\u4e00-\u9fff]", cleaned))
    voice = cfg.get("tts_voice_zh", "zh-CN-XiaoxiaoNeural") if has_zh else cfg.get("tts_voice_en", "en-US-AvaNeural")
    try:
        target_vol = float(cfg.get("tts_volume", 0.80))
    except Exception:
        target_vol = 0.80
    target_vol = max(0.0, min(1.0, target_vol))
    env = hypr_env()
    env.setdefault("HTTP_PROXY", "http://127.0.0.1:7890")
    env.setdefault("HTTPS_PROXY", "http://127.0.0.1:7890")
    TTS_IDLE.clear()

    def _run():
        try:
            if target_vol <= 0.01:
                log("tts skipped: tts_volume=0")
                return
            orig_vol, orig_muted = _sink_volume(env)
            run_cmd(["wpctl", "set-mute", "@DEFAULT_AUDIO_SINK@", "0"], timeout=2, env=env)
            run_cmd(["wpctl", "set-volume", "@DEFAULT_AUDIO_SINK@", f"{target_vol:.2f}"], timeout=2, env=env)
            try:
                rc, out, err = run_cmd([str(edge), "--voice", voice, "--text", cleaned, "--write-media", str(mp3)], timeout=14, env=env)
                if rc != 0 or not mp3.is_file():
                    log(f"tts edge-tts fail rc={rc} err={err[:120]}")
                    return
                rc, out, err = run_cmd(["mpv", "--no-video", "--really-quiet", "--audio-display=no", "--ao=pulse,pipewire", str(mp3)], timeout=40, env=env)
                if rc != 0:
                    log(f"tts mpv rc={rc} err={err[:120]}; trying pw-play")
                    rc2, out2, err2 = run_cmd(["pw-play", str(mp3)], timeout=40, env=env)
                    if rc2 != 0:
                        log(f"tts pw-play rc={rc2} err={err2[:120]}")
                    else:
                        log(f"tts pw-play ok ({len(cleaned)} chars, vol={target_vol:.2f})")
                else:
                    log(f"tts mpv ok ({len(cleaned)} chars, vol={target_vol:.2f})")
            finally:
                if orig_vol is not None:
                    run_cmd(["wpctl", "set-volume", "@DEFAULT_AUDIO_SINK@", f"{orig_vol:.2f}"], timeout=2, env=env)
                if orig_muted:
                    run_cmd(["wpctl", "set-mute", "@DEFAULT_AUDIO_SINK@", "1"], timeout=2, env=env)
        except Exception as e:
            log(f"tts err: {e}")
        finally:
            TTS_IDLE.set()

    if not sync:
        threading.Thread(target=_run, daemon=True, name="dive-tts").start()
    else:
        _run()


def save_config(updates: dict):
    """Atomically update config.toml keys while preserving comments & other keys."""
    lines = CONFIG_PATH.read_text(encoding="utf-8").splitlines() if CONFIG_PATH.exists() else []
    remaining = dict(updates)
    out = []
    for line in lines:
        stripped = line.strip()
        matched = False
        for k in list(remaining.keys()):
            if stripped.startswith(f"{k} ") or stripped.startswith(f"{k}="):
                v = remaining.pop(k)
                if isinstance(v, bool):
                    sv = "true" if v else "false"
                elif isinstance(v, (int, float)):
                    sv = str(v)
                else:
                    sv = json.dumps(str(v), ensure_ascii=False)
                out.append(f"{k} = {sv}")
                matched = True
                break
        if not matched:
            out.append(line)
    for k, v in remaining.items():
        if isinstance(v, bool):
            sv = "true" if v else "false"
        elif isinstance(v, (int, float)):
            sv = str(v)
        else:
            sv = json.dumps(str(v), ensure_ascii=False)
        out.append(f"{k} = {sv}")
    tmp = CONFIG_PATH.with_suffix(".tmp")
    tmp.write_text("\n".join(out) + "\n", encoding="utf-8")
    os.replace(tmp, CONFIG_PATH)


PROVIDER_PRESETS = {
    "minimax": {
        "label": "MiniMax 中国 (minimaxi.com)",
        "api_base": "https://api.minimaxi.com/v1",
        "needs_key": True,
        "models": [
            {"id": "MiniMax-M3", "label": "MiniMax-M3（极速识图·无思考）"},
            {"id": "MiniMax-M3.1-Flash", "label": "MiniMax-M3.1-Flash（识图·自适应思考）"},
            {"id": "MiniMax-M4", "label": "MiniMax-M4（旗舰）"},
            {"id": "MiniMax-M2.7", "label": "MiniMax-M2.7"},
            {"id": "DeepSeek-Flash", "label": "DeepSeek-Flash"},
        ],
    },
    "opencode": {
        "label": "OpenCode（多模型 CLI）",
        "api_base": "",
        "needs_key": False,
        "models": [
            {"id": "opencode-go/deepseek-v4.1-flash", "label": "opencode-go/deepseek-v4.1-flash（快·推荐）"},
            {"id": "opencode-go/deepseek-v4.1-flash-fast", "label": "opencode-go/deepseek-v4.1-flash-fast"},
            {"id": "opencode/deepseek-v4.1-flash-free", "label": "opencode/deepseek-v4.1-flash-free"},
            {"id": "opencode-go/minimax-m3", "label": "opencode-go/minimax-m3"},
            {"id": "minimax-cn-coding-plan/MiniMax-M3.1-Flash", "label": "minimax-cn-coding-plan/MiniMax-M3.1-Flash"},
            {"id": "minimax-cn-coding-plan/MiniMax-M4", "label": "minimax-cn-coding-plan/MiniMax-M4"},
            {"id": "opencode-go/claude-haiku-5-5", "label": "opencode-go/claude-haiku-5-5"},
            {"id": "opencode-go/gpt-6-luna", "label": "opencode-go/gpt-6-luna"},
            {"id": "opencode-go/gemini-4-argon", "label": "opencode-go/gemini-4-argon"},
        ],
    },
    "local": {
        "label": "本地 O3 小模型 (≤1B)",
        "api_base": "http://127.0.0.1:8080/v1",
        "needs_key": False,
        "models": [
            {"id": "qwen35-0.8b", "label": "Qwen3.5-0.8B（本地快路由 :8083）"},
            {"id": "minicpm5-1b", "label": "MiniCPM5-1B（本地中文快答 :8084）"},
            {"id": "lfm25-vl-450m", "label": "LFM2.5-VL-450M（本地快捷视觉 :8082）"},
            {"id": "lfm3-1.7b-qad-q4_0", "label": "LFM3-1.7B（本地轻量 :8080）"},
        ],
    },
    "custom": {
        "label": "自定义 OpenAI 兼容接口",
        "api_base": "",
        "needs_key": True,
        "models": [],
    },
}

DECISION_MODELS = [
    {"id": "laya:latest", "label": "laya:latest（自动路由）"},
    {"id": "laya:en", "label": "laya:en（英文 ModernBERT）"},
    {"id": "laya:multilingual", "label": "laya:multilingual（多语言 mmBERT）"},
]


def list_providers_info(cfg: dict) -> dict:
    """Return provider + model options including live local/opencode models."""
    provs = []
    cur_prov = cfg.get("provider", "minimax")
    for pid, info in PROVIDER_PRESETS.items():
        models = list(info["models"])
        if pid == "local":
            try:
                with urllib.request.urlopen("http://127.0.0.1:8080/v1/models", timeout=1.0) as r:
                    d = json.loads(r.read().decode("utf-8", "ignore"))
                for m in d.get("data", []):
                    mid = m.get("id") or m.get("name")
                    if mid and not any(x["id"] == mid for x in models):
                        models.insert(0, {"id": mid, "label": f"{mid}（当前运行）"})
            except Exception:
                pass
            for extra_url, extra_model in (
                (_SMALL_ROUTER_URL, _SMALL_ROUTER_MODEL),
                (_SMALL_VISION_URL, _SMALL_VISION_MODEL),
                (_SMALL_CPM_URL, _SMALL_CPM_MODEL),
            ):
                if not any(x["id"] == extra_model for x in models):
                    try:
                        if _small_http_alive(extra_url, 0.4):
                            models.append({"id": extra_model, "label": f"{extra_model}（运行中）"})
                    except Exception:
                        pass
        elif pid == "opencode":
            for m in _fetch_opencode_models():
                if not any(x["id"] == m["id"] for x in models):
                    models.append(m)
        provs.append({"id": pid, "label": info["label"], "api_base": info["api_base"], "models": models})
    dec_models = list(DECISION_MODELS)
    try:
        dbase = str(cfg.get("decision_base") or "http://127.0.0.1:11435").rstrip("/")
        with urllib.request.urlopen(dbase + "/v1/models", timeout=0.8) as r:
            dd = json.loads(r.read().decode("utf-8", "ignore"))
        live = []
        for m in dd.get("models", []):
            nm = m.get("name")
            if nm:
                known = next((x for x in dec_models if x["id"] == nm), None)
                live.append({"id": nm, "label": known["label"] if known else nm})
        if live:
            dec_models = live
    except Exception:
        pass
    return {
        "current": {
            "provider": cur_prov,
            "model": cfg.get("model", ""),
            "api_base": cfg.get("api_base", ""),
            "voice_reply": bool(cfg.get("voice_reply", True)),
            "tts_volume": float(cfg.get("tts_volume", 0.80)),
            "continuous_dialog": bool(cfg.get("continuous_dialog", True)),
            "decision_enabled": bool(cfg.get("decision_enabled", False)),
            "decision_base": str(cfg.get("decision_base", "http://127.0.0.1:11435")),
            "decision_model": str(cfg.get("decision_model", "laya:latest")),
            "small_router_enabled": bool(cfg.get("small_router_enabled", True)),
            "small_vision_enabled": bool(cfg.get("small_vision_enabled", True)),
            "small_cpm_enabled": bool(cfg.get("small_cpm_enabled", True)),
            "small_main_use_flash_fast": bool(cfg.get("small_main_use_flash_fast", True)),
        },
        "providers": provs,
        "decision_models": dec_models,
    }


def lfm3_online(cfg: dict) -> bool:
    base = (cfg.get("lfm3_url") or "http://127.0.0.1:8080").rstrip("/")
    try:
        u = base if base.endswith("/models") else (base.rsplit("/v1", 1)[0] + "/v1/models")
        with urllib.request.urlopen(u, timeout=1.0) as r:
            return r.status == 200
    except Exception:
        return False


def whisper_available() -> bool:
    if not Path(_WHISPER_VENV).is_file():
        return False
    return bool(glob.glob(_WHISPER_SNAPSHOT_GLOB))


def sensevoice_available() -> bool:
    return (
        Path(_WHISPER_VENV).is_file()
        and Path(_SENSEVOICE_DIR, "model.int8.onnx").is_file()
        and Path(_SENSEVOICE_DIR, "tokens.txt").is_file()
    )


def asr_available(cfg: dict) -> bool:
    return sensevoice_available() or whisper_available() or lfm3_online(cfg)


_SV_LOCK = threading.Lock()
_SV_PROC = None


_SV_WORKER_CODE = r"""
import json, os, select, sys
import numpy as np
import sherpa_onnx

d = '/home/droid/Games/models/sensevoice-small'
try:
    rec = sherpa_onnx.OfflineRecognizer.from_sense_voice(
        model=d + '/model.int8.onnx',
        tokens=d + '/tokens.txt',
        num_threads=4,
        use_itn=True,
        language='zh',
    )
except Exception as e:
    sys.stderr.write(str(e) + '\n')
    sys.exit(2)

def emit(obj):
    sys.stdout.buffer.write((json.dumps(obj, ensure_ascii=False) + '\n').encode('utf-8'))
    sys.stdout.buffer.flush()

emit({'ready': True})
while True:
    try:
        r, _, _ = select.select([sys.stdin.fileno()], [], [], 600)
        if not r:
            break
    except Exception:
        break
    hdr = sys.stdin.buffer.read(4)
    if len(hdr) < 4:
        break
    n = int.from_bytes(hdr, 'big')
    data = bytearray()
    while len(data) < n:
        chunk = sys.stdin.buffer.read(n - len(data))
        if not chunk:
            break
        data.extend(chunk)
    if len(data) < n or n < 2:
        break
    samples = np.frombuffer(bytes(data[: len(data) // 2 * 2]), dtype=np.int16).astype(np.float32) / 32768.0
    try:
        st = rec.create_stream()
        st.accept_waveform(16000, samples)
        rec.decode_stream(st)
        emit({'text': str(getattr(st.result, 'text', '') or '')})
    except Exception as e:
        emit({'error': str(e)[:300]})
"""


def _stop_sv_worker():
    global _SV_PROC
    p = _SV_PROC
    _SV_PROC = None
    if p is not None:
        try:
            p.terminate()
            p.wait(timeout=1.5)
        except Exception:
            try:
                os.killpg(p.pid, signal.SIGKILL)
            except Exception:
                try:
                    p.kill()
                except Exception:
                    pass


atexit.register(_stop_sv_worker)


def _start_sv_worker(cfg: dict):
    global _SV_PROC
    if _SV_PROC is not None and _SV_PROC.poll() is None:
        return _SV_PROC
    if not sensevoice_available():
        raise RuntimeError("SenseVoice model or asr venv missing")
    env = hypr_env()
    env["PYTHONIOENCODING"] = "utf-8"
    env["OMP_NUM_THREADS"] = "4"
    p = subprocess.Popen(
        [_WHISPER_VENV, "-u", "-c", _SV_WORKER_CODE],
        stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
        env=env, start_new_session=True,
    )
    ready = b""
    deadline = time.time() + 18.0
    while time.time() < deadline:
        r, _, _ = select.select([p.stdout], [], [], 0.5)
        if not r:
            if p.poll() is not None:
                break
            continue
        line = p.stdout.readline()
        if not line:
            if p.poll() is not None:
                break
            continue
        ready += line
        if b'"ready"' in ready:
            _SV_PROC = p
            return p
    try:
        err = p.stderr.read().decode("utf-8", "ignore") if p.poll() is not None else ""
        os.killpg(p.pid, signal.SIGKILL)
    except Exception:
        err = ""
    raise RuntimeError(f"sensevoice worker start failed: {err[:200]}")


def sensevoice_transcribe(pcm_bytes: bytes, cfg: dict) -> str:
    """Fast local Chinese ASR (~35-70ms warm) via SenseVoice-Small ONNX worker."""
    if len(pcm_bytes) < 3200:
        return ""
    with _SV_LOCK:
        for attempt in range(2):
            try:
                p = _start_sv_worker(cfg)
                p.stdin.write(struct.pack(">I", len(pcm_bytes)))
                p.stdin.write(pcm_bytes)
                p.stdin.flush()
                r, _, _ = select.select([p.stdout], [], [], 15.0)
                if not r:
                    raise TimeoutError("sensevoice worker timeout")
                line = p.stdout.readline()
                if not line:
                    raise RuntimeError("sensevoice worker closed")
                res = json.loads(line.decode("utf-8", "ignore"))
                if res.get("error"):
                    raise RuntimeError(res["error"])
                raw = str(res.get("text") or "")
                raw = re.sub(r"<\|[^|]*\|>", "", raw)
                return raw.strip()
            except Exception as e:
                log(f"sensevoice attempt {attempt + 1} err: {e}")
                _stop_sv_worker()
                if attempt == 1:
                    raise
        return ""


_WHISPER_LOCK = threading.Lock()
_WHISPER_PROC = None


_WHISPER_WORKER_CODE = r"""
import glob, json, os, select, sys
import numpy as np
from faster_whisper import WhisperModel

root = '/home/droid/.cache/huggingface/hub'
cands = sorted(glob.glob(root + '/models--Systran--faster-whisper-small/snapshots/*'))
model_path = cands[-1] if cands else 'small'
lang = os.environ.get('DIVE_ASR_LANG') or 'zh'
if lang in ('auto', 'none', ''):
    lang = None
try:
    model = WhisperModel(model_path, device='cpu', compute_type='int8', cpu_threads=4)
except Exception as e:
    sys.stderr.write(str(e) + '\n')
    sys.exit(2)

def emit(obj):
    sys.stdout.buffer.write((json.dumps(obj, ensure_ascii=False) + '\n').encode('utf-8'))
    sys.stdout.buffer.flush()

emit({'ready': True})
while True:
    try:
        r, _, _ = select.select([sys.stdin.fileno()], [], [], 600)
        if not r:
            break
    except Exception:
        break
    hdr = sys.stdin.buffer.read(4)
    if len(hdr) < 4:
        break
    n = int.from_bytes(hdr, 'big')
    data = bytearray()
    while len(data) < n:
        chunk = sys.stdin.buffer.read(n - len(data))
        if not chunk:
            break
        data.extend(chunk)
    if len(data) < n or n < 2:
        break
    audio = np.frombuffer(bytes(data), dtype=np.int16).astype(np.float32) / 32768.0
    try:
        segs, info = model.transcribe(
            audio,
            language=lang,
            vad_filter=True,
            beam_size=1,
            condition_on_previous_text=False,
            no_speech_threshold=0.6,
        )
        txt = ''.join(s.text for s in segs).strip()
        emit({'text': txt})
    except Exception as e:
        emit({'error': str(e)[:300]})
"""


def _stop_whisper_worker():
    global _WHISPER_PROC
    p = _WHISPER_PROC
    _WHISPER_PROC = None
    if p is not None:
        try:
            p.terminate()
            p.wait(timeout=1.5)
        except Exception:
            try:
                os.killpg(p.pid, signal.SIGKILL)
            except Exception:
                try:
                    p.kill()
                except Exception:
                    pass


atexit.register(_stop_whisper_worker)


def _start_whisper_worker(cfg: dict):
    global _WHISPER_PROC
    if _WHISPER_PROC is not None and _WHISPER_PROC.poll() is None:
        return _WHISPER_PROC
    if not whisper_available():
        raise RuntimeError("faster-whisper model or venv missing")
    env = hypr_env()
    env["HF_HUB_OFFLINE"] = "1"
    env["OMP_NUM_THREADS"] = "4"
    env["PYTHONIOENCODING"] = "utf-8"
    env["DIVE_ASR_LANG"] = str(cfg.get("language", "zh") or "zh")
    p = subprocess.Popen(
        [_WHISPER_VENV, "-u", "-c", _WHISPER_WORKER_CODE],
        stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
        env=env, start_new_session=True,
    )
    ready = b""
    deadline = time.time() + 18.0
    while time.time() < deadline:
        r, _, _ = select.select([p.stdout], [], [], 0.5)
        if not r:
            if p.poll() is not None:
                break
            continue
        line = p.stdout.readline()
        if not line:
            if p.poll() is not None:
                break
            continue
        ready += line
        if b'"ready"' in ready:
            _WHISPER_PROC = p
            return p
    try:
        err = p.stderr.read().decode("utf-8", "ignore") if p.poll() is not None else ""
        os.killpg(p.pid, signal.SIGKILL)
    except Exception:
        err = ""
    raise RuntimeError(f"whisper worker start failed: {err[:200]}")


def whisper_transcribe(pcm_bytes: bytes, cfg: dict) -> str:
    global _WHISPER_PROC
    if len(pcm_bytes) < 3200:
        return ""
    with _WHISPER_LOCK:
        for attempt in range(2):
            try:
                p = _start_whisper_worker(cfg)
                p.stdin.write(struct.pack(">I", len(pcm_bytes)))
                p.stdin.write(pcm_bytes)
                p.stdin.flush()
                r, _, _ = select.select([p.stdout], [], [], 35.0)
                if not r:
                    raise TimeoutError("whisper worker timeout")
                line = p.stdout.readline()
                if not line:
                    raise RuntimeError("whisper worker closed")
                res = json.loads(line.decode("utf-8", "ignore"))
                if res.get("error"):
                    raise RuntimeError(res["error"])
                return str(res.get("text") or "").strip()
            except Exception as e:
                log(f"whisper attempt {attempt + 1} err: {e}")
                _stop_whisper_worker()
                if attempt == 1:
                    raise
        return ""


def _lfm3_asr_once(pcm_bytes: bytes, cfg: dict, timeout: int = 20) -> str:
    buf = io.BytesIO()
    with wave.open(buf, "wb") as wf:
        wf.setnchannels(1)
        wf.setsampwidth(2)
        wf.setframerate(16000)
        wf.writeframes(pcm_bytes)
    b64 = base64.b64encode(buf.getvalue()).decode("ascii")
    base = (cfg.get("lfm3_url") or "http://127.0.0.1:8080").rstrip("/")
    url = base if base.endswith("/chat/completions") else base.rsplit("/v1", 1)[0] + "/v1/chat/completions"
    body = {
        "model": cfg.get("lfm3_model", "lfm3-omni-2b-q4_0"),
        "messages": [{
            "role": "user",
            "content": [
                {"type": "text", "text": "请逐字转写音频中的普通话或英文内容，保持原语言，只输出原文，不要翻译，不要解释。"},
                {"type": "input_audio", "input_audio": {"data": b64, "format": "wav"}},
            ],
        }],
        "max_tokens": 128,
        "temperature": 0.0,
    }
    req = urllib.request.Request(
        url, data=json.dumps(body).encode("utf-8"),
        headers={"Content-Type": "application/json"},
    )
    try:
        with urllib.request.urlopen(req, timeout=timeout) as r:
            res = json.loads(r.read().decode("utf-8", "ignore"))
    except urllib.error.HTTPError as e:
        err_body = ""
        try:
            err_body = e.read().decode("utf-8", "ignore")
        except Exception:
            pass
        raise RuntimeError(f"HTTP {e.code}: {err_body[:160]}")
    except Exception as e:
        raise RuntimeError(str(e))
    choices = res.get("choices") or []
    if not choices:
        raise RuntimeError("empty asr response")
    return str(choices[0].get("message", {}).get("content") or "")


def clean_transcript(text: str) -> str:
    t = (text or "").strip()
    if not t:
        return ""
    t = re.sub(r"^(转写结果|识别结果|音频内容|内容|原文)\s*[:：]\s*", "", t)
    t = t.strip().strip("\"'“”‘’「」")
    t = re.sub(r"\s+", " ", t).strip()
    return t


_NOISE_PATTERNS = [
    "机器在工作", "低频噪音", "发出持续", "沙沙声", "背景音乐", "背景噪音", "背景音",
    "无语音", "没有语音", "无法识别", "无明显语音", "物体在滑动", "电吉他", "吉他",
    "琴声", "被拨动", "静音", "bubbling", "billy billy", "bili bili", "the guitar",
    "thanks for watching", "thank you for watching", "please subscribe", "subscribe",
    "请不吝点赞", "订阅", "字幕", "amara", "speaking", "foreign language",
]


def _is_noise_hallucination(text: str) -> bool:
    t = (text or "").strip().lower()
    if not t:
        return True
    if not re.search(r"[a-zA-Z0-9\u4e00-\u9fff]", t):
        return True
    for pat in _NOISE_PATTERNS:
        if pat in t:
            return True
    # Pure punctuation / single filler
    if t.strip(" .!?。！？,，") in ("", "the", "a", "嗯", "啊", "哦", "呃"):
        return True
    return False


def transcribe_wav(pcm_bytes: bytes, cfg: dict) -> str:
    if len(pcm_bytes) < 3200:
        return ""
    errs = []
    # fast high-pass + peak normalise (Skydive voice.rs approach)
    try:
        pcm_bytes = normalize_pcm_s16(pcm_bytes)
    except Exception:
        pass
    # Tier 1: ultra-fast local SenseVoice-Small (~35-70ms warm, Chinese/English/Cantonese).
    if sensevoice_available() and bool(cfg.get("sensevoice_prefer", True)):
        try:
            raw_sv = sensevoice_transcribe(pcm_bytes, cfg)
            text = clean_transcript(raw_sv)
            if text and not _is_noise_hallucination(text):
                log(f"asr sensevoice ok: {text[:60]!r}")
                return text
            if text:
                log(f"asr sensevoice rejected noise: {text[:60]!r}")
        except Exception as e:
            errs.append(f"sensevoice: {e}")
            log(f"asr sensevoice fail: {e}")
    # Tier 2: local faster-whisper fallback (~1.5s warm).
    if whisper_available() and bool(cfg.get("whisper_prefer", True)):
        try:
            text = clean_transcript(whisper_transcribe(pcm_bytes, cfg))
            if text and not _is_noise_hallucination(text):
                log(f"asr whisper ok: {text[:60]!r}")
                return text
            if text:
                log(f"asr whisper rejected noise: {text[:60]!r}")
                # If whisper says noise, still give LFM3 a chance for noisy Chinese.
                if not lfm3_online(cfg):
                    return ""
        except Exception as e:
            errs.append(f"whisper: {e}")
            log(f"asr whisper fail: {e}")
    lfm3_succeeded = False
    if lfm3_online(cfg):
        last_e = None
        for attempt in range(2):
            try:
                raw = _lfm3_asr_once(pcm_bytes, cfg)
                lfm3_succeeded = True
                text = clean_transcript(raw)
                if text and not _is_noise_hallucination(text):
                    return text
                if text:
                    log(f"asr lfm3 rejected noise: {text[:60]!r}")
                break
            except Exception as e:
                last_e = e
                es = str(e)
                log(f"asr lfm3 fail try{attempt + 1}: {es[:160]}")
                transient = any(k in es.lower() for k in ("500", "502", "503", "504", "429", "timed out", "timeout", "reset"))
                if attempt == 0 and transient:
                    time.sleep(0.5)
                    continue
                break
        if last_e is not None and not lfm3_succeeded:
            errs.append(f"lfm3: {last_e}")
    if errs:
        raise RuntimeError("; ".join(errs))
    return ""


def normalize_pcm_s16(raw: bytes) -> bytes:
    if len(raw) < 640:
        return raw
    a = array.array("h")
    a.frombytes(raw[: len(raw) // 2 * 2])
    if not a:
        return raw
    alpha = 0.99386
    px = a[0] / 32768.0
    py = 0.0
    absvals = []
    filtered = []
    for x_i in a:
        x = x_i / 32768.0
        y = alpha * (py + x - px)
        px, py = x, y
        filtered.append(y)
        absvals.append(abs(y))
    absvals.sort()
    p995 = absvals[int((len(absvals) - 1) * 0.995)]
    if p995 < 0.008:
        return raw
    gain = max(0.5, min(6.0, 0.78 / p995))
    out = array.array("h")
    out.append(0)
    out.append(0)
    for v in filtered:
        out.append(int(max(-0.98, min(0.98, v * gain)) * 32767))
    return out.tobytes()


def direct_audio_chat(pcm_bytes: bytes, screenshot_b64: str, prompt: str, cfg: dict, on_delta=None, cancel=None) -> tuple[str, int]:
    """Skydive-style audio-in: send WAV + screenshot directly to an audio-capable model."""
    if not _opencode_credential("opencode-go"):
        raise RuntimeError("opencode-go credential not found")
    buf = io.BytesIO()
    with wave.open(buf, "wb") as wf:
        wf.setnchannels(1)
        wf.setsampwidth(2)
        wf.setframerate(16000)
        wf.writeframes(pcm_bytes)
    ab64 = base64.b64encode(buf.getvalue()).decode("ascii")
    parts = [{"type": "text", "text": prompt}, {"type": "input_audio", "input_audio": {"data": ab64, "format": "wav"}}]
    if screenshot_b64:
        parts.append({"type": "image_url", "image_url": {"url": f"data:image/jpeg;base64,{screenshot_b64}"}})
    model = str(cfg.get("audio_model", "mimo-v2.6-flash")).replace("opencode-go/", "")
    body = {
        "model": model,
        "messages": [{"role": "user", "content": parts}],
        "max_tokens": 260,
        "temperature": float(cfg.get("temperature", 0.1)),
        "reasoning_effort": "none",
        "stream": True,
    }
    key = _opencode_credential("opencode-go")
    headers = {
        "Content-Type": "application/json",
        "Accept": "text/event-stream",
        "Authorization": f"Bearer {key}",
        "x-opencode-session": _OC_HTTP_SESSION,
        "User-Agent": "Mozilla/5.0 (X11; Linux aarch64) AppleWebKit/537.36 Chrome/148.0.0.0 Safari/537.36",
    }
    sess = _http_session()
    t0 = time.perf_counter()
    if sess is not None:
        r = sess.post("https://opencode.ai/inference/go/openai/v1/chat/completions", headers=headers, json=body, stream=True, timeout=(6, 30))
        if r.status_code != 200:
            err = ""
            try:
                err = r.text[:240]
            except Exception:
                pass
            r.close()
            raise RuntimeError(f"HTTP {r.status_code}: {err}")
        txt = _parse_sse_stream(r, on_delta, cancel)
    else:
        req = urllib.request.Request(
            "https://opencode.ai/inference/go/openai/v1/chat/completions",
            data=json.dumps({**body, "stream": False}).encode("utf-8"),
            headers={**headers, "Accept": "application/json"},
        )
        with urllib.request.urlopen(req, timeout=30) as resp:
            d = json.loads(resp.read().decode("utf-8", "ignore"))
        txt = str((d.get("choices") or [{}])[0].get("message", {}).get("content") or "")
        if on_delta and txt:
            on_delta(txt, txt)
    return txt, int((time.perf_counter() - t0) * 1000)


def decision_check(cfg: dict, user_text: str, tool_calls: list) -> tuple[bool, str]:
    """Ask ollaya (Laya system-one) whether proposed tool actions are risky."""
    if not cfg.get("decision_enabled", False):
        return False, ""
    base = str(cfg.get("decision_base") or "http://127.0.0.1:11435").rstrip("/")
    model = str(cfg.get("decision_model") or "laya:latest")
    actions = []
    for c in tool_calls or []:
        fn = c.get("function", {}) if isinstance(c, dict) else {}
        actions.append({"name": fn.get("name", ""), "arguments": fn.get("arguments", "")})
    if not actions:
        return False, ""
    body = {
        "model": model,
        "state": {"request": user_text, "actions": actions},
        "questions": {
            "risky": {
                "type": "noul",
                "instructions": "The proposed desktop actions are risky, destructive, unsafe, or require explicit user confirmation (for example deleting or overwriting data, making payments, sending messages, closing apps with unsaved work, or changing system settings).",
            }
        },
    }
    try:
        req = urllib.request.Request(
            base + "/v1/systemone",
            data=json.dumps(body, ensure_ascii=False).encode("utf-8"),
            headers={"Content-Type": "application/json"},
        )
        with urllib.request.urlopen(req, timeout=8) as r:
            data = json.loads(r.read().decode("utf-8", "ignore"))
        ans = (data.get("answers") or {}).get("risky")
        if isinstance(ans, dict):
            score = float(ans.get("noul", ans.get("score", 0.0)))
        else:
            score = float(ans or 0.0)
        if score >= 0.82:
            names = ", ".join(str(a.get("name") or "?") for a in actions)
            return True, f"风险 {int(round(score * 100))}% · {names}"
        return False, f"风险 {int(round(score * 100))}%"
    except Exception as e:
        log(f"decision check err: {e}")
        return False, ""


def rms_s16(chunk: bytes) -> float:
    a = array.array("h")
    a.frombytes(chunk)
    if not a:
        return 0.0
    return math.sqrt(sum(x * x for x in a) / len(a))
