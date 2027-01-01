#!/usr/bin/env python3
# o3-systemd - unified fake-systemd compatibility layer for the Omarchy
# Android/chroot container (no PID namespaces, no real systemd/logind).
#
# Installed under /usr/local/libexec/o3-systemd.py; the /usr/local/bin and
# /usr/bin frontends dispatch here by basename.  State lives in
# /run/o3-systemd (system) and /run/user/<uid>/o3-systemd (user), journals in
# journal.jsonl next to state.json.  Omdrop's tested narrow emulator
# (o3-omdrop-systemd.py) remains the backend for airdrop-receiver/omdrop-*
# units and its detached-app launch path; everything else is handled here.
# Safety: reboot/poweroff/halt are refused (temporary root would be lost);
# suspend delegates to o3-suspend; /run/systemd/system is never created.

import contextlib
import errno
import fcntl
import fnmatch
import glob
import grp
import hashlib
import json
import os
import pwd
import re
import shlex
import shutil
import signal
import socket
import stat
import subprocess
import sys
import tempfile
import threading
import time
import traceback
import uuid

VERSION = "1.1.5"
SELF = os.path.abspath(__file__)
PYTHON = "/usr/bin/python3" if os.path.exists("/usr/bin/python3") else sys.executable
LEGACY_OMDROP = "/usr/local/libexec/o3-omdrop-systemd.py"
LOGIND_WRAPPER = "/usr/local/lib/rustdesk-o3/fake-o3-logind.py"
JOURNAL_MAX = 4 * 1024 * 1024
VALID_UNIT_RE = re.compile(r"^[A-Za-z0-9_.:@\-]+$")
OMDROP_UNIT_RE = re.compile(r"^(airdrop-receiver\.service|omdrop-[A-Za-z0-9_.:@\-]+\.(service|timer))$")
UNIT_SUFFIXES = (".service", ".socket", ".timer", ".target", ".scope", ".slice",
                 ".mount", ".automount", ".swap", ".path", ".device")
DYNAMIC_ENV_KEYS = {
    "DBUS_SESSION_BUS_ADDRESS", "WAYLAND_DISPLAY", "HYPRLAND_INSTANCE_SIGNATURE",
    "DISPLAY", "XDG_RUNTIME_DIR", "SWAYSOCK", "HYPRLAND_IPC_SOCKET",
    "XDG_SESSION_ID",
}
EXCLUDED_SESSION_ENV = {"MALLOC_CONF", "TMPDIR", "QS_DISABLE_FILE_WATCHER",
                        "QS_NO_RELOAD_POPUP", "QS_DISABLE_CRASH_HANDLER",
                        "OMARCHY_STARTUP_BACKGROUND", "SHLVL", "_", "PWD",
                        "OLDPWD"}
TEST_ROOT = os.environ.get("O3_SYSTEMD_TEST_ROOT")

_BTIME = None
_CLK_TCK = os.sysconf("SC_CLK_TCK") if hasattr(os, "sysconf") else 100
_HOSTNAME = None
_BOOT_ID = None


def eprint(*a, **kw):
    print(*a, file=sys.stderr, **kw)


def hostname():
    global _HOSTNAME
    if _HOSTNAME is None:
        try:
            _HOSTNAME = open("/etc/hostname", encoding="utf-8", errors="replace").read().strip() or socket.gethostname()
        except OSError:
            _HOSTNAME = socket.gethostname()
    return _HOSTNAME


def boot_id():
    global _BOOT_ID
    if _BOOT_ID is None:
        try:
            _BOOT_ID = open("/proc/sys/kernel/random/boot_id").read().strip().replace("-", "")
        except OSError:
            _BOOT_ID = "0" * 32
    return _BOOT_ID


def btime():
    global _BTIME
    if _BTIME is None:
        try:
            for line in open("/proc/stat"):
                if line.startswith("btime "):
                    _BTIME = int(line.split()[1])
                    break
        except Exception:
            pass
        if _BTIME is None:
            _BTIME = int(time.time()) - int(time.monotonic())
    return _BTIME


def uid_name_gid(uid):
    try:
        p = pwd.getpwuid(int(uid))
        return p.pw_name, p.pw_gid, p.pw_dir, p.pw_shell
    except KeyError:
        return str(uid), int(uid), "/", "/bin/sh"


def user_gids(name, primary_gid):
    try:
        return os.getgrouplist(name, primary_gid)
    except OSError:
        return [primary_gid]


def runtime_dir_for(uid):
    if TEST_ROOT:
        return os.path.join(TEST_ROOT, "run", f"user-{uid}")
    return f"/run/user/{int(uid)}"


def state_dir(scope, uid):
    if TEST_ROOT:
        return os.path.join(TEST_ROOT, "system" if scope == "system" else f"user-{int(uid)}")
    if scope == "system":
        return "/run/o3-systemd"
    return os.path.join(runtime_dir_for(uid), "o3-systemd")


def state_files(scope, uid):
    d = state_dir(scope, uid)
    return d, os.path.join(d, "state.json"), os.path.join(d, "lock"), os.path.join(d, "journal.jsonl")


def _chown_if_root(path, uid, scope):
    if scope == "user" and os.geteuid() == 0:
        try:
            name, gid, _, _ = uid_name_gid(uid)
            os.chown(path, int(uid), int(gid))
        except OSError:
            pass


def ensure_state_dir(scope, uid):
    d = state_dir(scope, uid)
    os.makedirs(d, mode=0o700 if scope == "user" else 0o755, exist_ok=True)
    try:
        os.chmod(d, 0o700 if scope == "user" else 0o755)
    except OSError:
        pass
    _chown_if_root(d, uid, scope)
    return d


def _empty_state():
    return {"version": 1, "env": {}, "units": {}, "timers": {},
            "masks": {}, "enabled": {}, "meta": {}}


def load_state(scope, uid):
    _, sp, _, _ = state_files(scope, uid)
    try:
        with open(sp, "r", encoding="utf-8") as f:
            d = json.load(f)
        if not isinstance(d, dict):
            return _empty_state()
    except (OSError, ValueError):
        return _empty_state()
    base = _empty_state()
    for k, v in base.items():
        if k not in d or not isinstance(d[k], type(v)):
            d[k] = v
    return d


def save_state(st, scope, uid):
    d, sp, _, _ = state_files(scope, uid)
    ensure_state_dir(scope, uid)
    tmp = f"{sp}.tmp.{os.getpid()}"
    mode = 0o600 if scope == "user" else 0o644
    fd = os.open(tmp, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, mode)
    try:
        with os.fdopen(fd, "w", encoding="utf-8") as f:
            json.dump(st, f, separators=(",", ":"), ensure_ascii=False)
            f.flush()
        os.chmod(tmp, mode)
        _chown_if_root(tmp, uid, scope)
        os.replace(tmp, sp)
    except Exception:
        try:
            os.unlink(tmp)
        except OSError:
            pass
        raise


@contextlib.contextmanager
def state_lock(scope, uid):
    d, _, lp, _ = state_files(scope, uid)
    ensure_state_dir(scope, uid)
    fd = os.open(lp, os.O_RDWR | os.O_CREAT, 0o600)
    _chown_if_root(lp, uid, scope)
    try:
        fcntl.flock(fd, fcntl.LOCK_EX)
        yield
    finally:
        try:
            fcntl.flock(fd, fcntl.LOCK_UN)
        finally:
            os.close(fd)


def proc_stat(pid):
    try:
        data = open(f"/proc/{int(pid)}/stat", "r", encoding="utf-8", errors="replace").read()
    except OSError:
        return None
    i = data.rfind(")")
    if i < 0:
        return None
    rest = data[i + 2:].split()
    if len(rest) < 20:
        return None
    try:
        return {"state": rest[0], "ppid": int(rest[1]), "starttime": int(rest[19])}
    except (ValueError, IndexError):
        return None


def get_starttime(pid):
    st = proc_stat(pid)
    return st["starttime"] if st else None


def proc_alive(pid, starttime):
    if not pid or starttime is None:
        return False
    st = proc_stat(pid)
    return bool(st and st["starttime"] == int(starttime) and st["state"] not in ("Z", "X"))


def proc_start_epoch(pid, starttime=None):
    if starttime is None:
        starttime = get_starttime(pid)
    if starttime is None:
        return None
    return btime() + int(starttime) / _CLK_TCK


def terminate_pid(pid, starttime=None, group=False, timeout=5.0):
    if not pid:
        return True
    if starttime is not None and not proc_alive(pid, starttime):
        return True
    if starttime is None and proc_stat(pid) is None:
        return True

    def send(sig):
        try:
            if group:
                os.killpg(int(pid), sig)
            else:
                os.kill(int(pid), sig)
        except (ProcessLookupError, PermissionError, OSError):
            pass

    send(signal.SIGTERM)
    deadline = time.monotonic() + max(0.1, timeout)
    while time.monotonic() < deadline:
        if not pid_alive_any(pid, starttime):
            return True
        time.sleep(0.05)
    send(signal.SIGKILL)
    deadline = time.monotonic() + 1.0
    while time.monotonic() < deadline:
        if not pid_alive_any(pid, starttime):
            return True
        time.sleep(0.05)
    return not pid_alive_any(pid, starttime)


def pid_alive_any(pid, starttime=None):
    if starttime is None:
        st = proc_stat(pid)
        return bool(st and st["state"] not in ("Z", "X"))
    return proc_alive(pid, starttime)


def read_proc_env(pid):
    try:
        raw = open(f"/proc/{int(pid)}/environ", "rb").read()
    except OSError:
        return {}
    out = {}
    for item in raw.split(b"\0"):
        if not item or b"=" not in item:
            continue
        k, v = item.split(b"=", 1)
        try:
            out[k.decode("utf-8", "replace")] = v.decode("utf-8", "replace")
        except Exception:
            pass
    return out


def proc_info(pid):
    st = proc_stat(pid)
    if not st or st["state"] in ("Z", "X"):
        return None
    try:
        raw = open(f"/proc/{pid}/cmdline", "rb").read()
    except OSError:
        return None
    cmdline = [x.decode("utf-8", "replace") for x in raw.split(b"\0") if x]
    if not cmdline:
        return None
    uid = gid = None
    comm = ""
    try:
        for line in open(f"/proc/{pid}/status", "r", encoding="utf-8", errors="replace"):
            if line.startswith("Name:"):
                comm = line.split(":", 1)[1].strip()
            elif line.startswith("Uid:"):
                uid = int(line.split()[1])
            elif line.startswith("Gid:"):
                gid = int(line.split()[1])
    except OSError:
        return None
    if comm == "":
        try:
            data = open(f"/proc/{pid}/stat", "r", encoding="utf-8", errors="replace").read()
            comm = data[data.find("(") + 1:data.rfind(")")]
        except OSError:
            comm = os.path.basename(cmdline[0])
    exe = None
    try:
        exe = os.readlink(f"/proc/{pid}/exe")
    except OSError:
        pass
    return {"pid": int(pid), "uid": uid, "gid": gid, "gid": gid,
            "ppid": st["ppid"], "starttime": st["starttime"],
            "state": st["state"], "comm": comm, "cmdline": cmdline, "exe": exe}


def scan_procs():
    out = []
    try:
        names = os.listdir("/proc")
    except OSError:
        return out
    for n in names:
        if not n.isdigit():
            continue
        pid = int(n)
        if pid <= 1:
            continue
        p = proc_info(pid)
        if p:
            out.append(p)
    return out


def _argv_base(p):
    for a in p.get("cmdline") or []:
        if a:
            return os.path.basename(a)
    return p.get("comm") or ""


def _any_contains(p, text):
    s = " ".join(p.get("cmdline") or []) + " " + (p.get("exe") or "")
    return text in s


def _is_base(*names):
    return lambda p: _argv_base(p) in names


def _is_stem(*names):
    return lambda p: any(_argv_base(p).startswith(n) for n in names)


UNIT_PROC_MATCHERS = {
    "pipewire.service": _is_base("pipewire"),
    "pipewire-pulse.service": _is_base("pipewire-pulse"),
    "wireplumber.service": _is_base("wireplumber"),
    "xdg-desktop-portal.service": _is_base("xdg-desktop-portal"),
    "xdg-desktop-portal-hyprland.service": _is_base("xdg-desktop-portal-hyprland"),
    "xdg-desktop-portal-gtk.service": _is_base("xdg-desktop-portal-gtk"),
    "xdg-document-portal.service": _is_base("xdg-document-portal"),
    "xdg-permission-store.service": _is_base("xdg-permission-store"),
    "at-spi-dbus-bus.service": _is_base("at-spi-bus-launcher"),
    "gnome-keyring-daemon.service": _is_base("gnome-keyring-daemon"),
    "gcr-ssh-agent.service": _is_base("gcr-ssh-agent"),
    "ssh-agent.service": _is_base("ssh-agent"),
    "omarchy-fcitx5.service": _is_base("fcitx5"),
    "hyprsunset.service": _is_base("hyprsunset"),
    "mpris-proxy.service": _is_base("mpris-proxy"),
    "owlyd.service": _is_base("owlyd"),
    "bluetooth.service": lambda p: _any_contains(p, "o3-bluez-shim") or _argv_base(p) == "bluetoothd",
    "NetworkManager.service": _is_base("NetworkManager"),
    "wpa_supplicant.service": _is_base("wpa_supplicant"),
    "upower.service": _is_base("upowerd"),
    "polkit.service": _is_base("polkitd"),
    "udisks2.service": _is_base("udisksd"),
    "accounts-daemon.service": _is_base("accounts-daemon"),
    "sshd.service": lambda p: p.get("comm") == "sshd" and any("listener" in a for a in p.get("cmdline") or []),
    "seatd.service": _is_base("seatd"),
    "systemd-udevd.service": _is_base("systemd-udevd"),
    "rustdesk.service": lambda p: _argv_base(p) == "rustdesk" and "--service" in (p.get("cmdline") or []),
    "omarchy-camera-relay.service": _is_base("omarchy-camera-relay", "v4l2-relayd"),
    "omarchy-camera-guard.service": _is_base("omarchy-camera-guard"),
    "omarchy-crash-watch.service": _is_base("omarchy-crash-watch"),
    "omarchy-sleep-lock.service": _is_base("omarchy-system-sleep-monitor"),
    "omarchy-tailscale-receive.service": _is_base("omarchy-tailscale-receive"),
    "xdg-user-dirs.service": _is_base("xdg-user-dirs-update"),
}
# Units whose lifecycle is owned by an o3 host bridge; restart/stop are no-ops
# so Omarchy helpers cannot replace them with a conflicting stock daemon.
BRIDGE_UNITS = {"bluetooth.service"}


def has_live_session(uid, procs=None):
    if procs is None:
        procs = scan_procs()
    for p in procs:
        if p["uid"] != uid:
            continue
        if _argv_base(p) in ("Hyprland", "quickshell", "start-hyprland"):
            return True
    return False


def find_hyprland_pid(uid, procs=None):
    if procs is None:
        procs = scan_procs()
    for p in procs:
        if p["uid"] == uid and _argv_base(p) in ("Hyprland", "start-hyprland"):
            return p["pid"]
    return None


def _accept_socket_paths(uid):
    return [
        os.path.join(runtime_dir_for(uid), "wayland-1"),
        os.path.join(runtime_dir_for(uid), "wayland-0"),
    ]


def find_session_env(uid, procs=None):
    if TEST_ROOT:
        env = {"HOME": uid_name_gid(uid)[2], "USER": uid_name_gid(uid)[0],
               "LOGNAME": uid_name_gid(uid)[0],
               "XDG_RUNTIME_DIR": runtime_dir_for(uid),
               "PATH": "/usr/local/sbin:/usr/local/bin:/usr/bin:/bin",
               "OMARCHY_PATH": "/usr/share/omarchy",
               "LANG": "C.UTF-8"}
        extra = os.environ.get("O3_TEST_SESSION_ENV_JSON")
        if extra:
            try:
                env.update(json.loads(extra))
            except Exception:
                pass
        for k in ("O3_SYSTEMD_TEST_ROOT",):
            if os.environ.get(k):
                env[k] = os.environ[k]
        return env
    if procs is None:
        procs = scan_procs()
    hypr = None
    shell = None
    fcitx = None
    for p in procs:
        if p["uid"] != uid:
            continue
        b = _argv_base(p)
        if b == "Hyprland":
            if hypr is None or p["pid"] > hypr["pid"]:
                hypr = p
        elif b == "quickshell":
            shell = p
        elif b == "fcitx5" and fcitx is None:
            fcitx = p
    env = {}
    if hypr:
        env.update(read_proc_env(hypr["pid"]))
    if shell:
        se = read_proc_env(shell["pid"])
        for k, v in se.items():
            if k in ("WAYLAND_DISPLAY", "HYPRLAND_INSTANCE_SIGNATURE", "DISPLAY") or k not in env:
                env[k] = v
    if fcitx:
        fe = read_proc_env(fcitx["pid"])
        for k in ("DBUS_SESSION_BUS_ADDRESS", "WAYLAND_DISPLAY", "HYPRLAND_INSTANCE_SIGNATURE", "DISPLAY"):
            if k in fe and (not env.get(k) or k == "DBUS_SESSION_BUS_ADDRESS"):
                env[k] = fe[k]
    name, _, home, _ = uid_name_gid(uid)
    env.setdefault("HOME", home)
    env.setdefault("USER", name)
    env.setdefault("LOGNAME", name)
    env.setdefault("XDG_RUNTIME_DIR", runtime_dir_for(uid))
    env.setdefault("PATH", "/usr/share/omarchy/bin:/home/droid/.local/bin:/usr/local/sbin:/usr/local/bin:/usr/bin:/bin")
    env.setdefault("OMARCHY_PATH", "/usr/share/omarchy")
    env.setdefault("XDG_DATA_DIRS", "/usr/share/omarchy:/usr/local/share:/usr/share")
    env.setdefault("LANG", "C.UTF-8")
    env.setdefault("XDG_SESSION_ID", "1")
    env.setdefault("XDG_SEAT", "seat0")
    env.setdefault("XDG_VTNR", "1")
    env.setdefault("XDG_SESSION_CLASS", "user")
    if not env.get("XDG_RUNTIME_DIR"):
        env["XDG_RUNTIME_DIR"] = runtime_dir_for(uid)
    if "/usr/local/bin" not in env.get("PATH", ""):
        env["PATH"] = env.get("PATH", "/usr/bin:/bin") + ":/usr/local/bin"
    for k in list(env):
        if k in EXCLUDED_SESSION_ENV or k.startswith("QS_"):
            env.pop(k, None)
    return env


def get_manager_env(scope, uid, procs=None):
    st = load_state(scope, uid)
    stored = st.get("env") or {}
    if scope == "user":
        env = find_session_env(uid, procs)
        for k, v in stored.items():
            if k in DYNAMIC_ENV_KEYS and k in env:
                continue
            env[k] = str(v)
        if not has_live_session(uid, procs) and not env.get("DBUS_SESSION_BUS_ADDRESS"):
            # Permit offline/SSH use before a live session exists.
            cur = os.environ
            env.setdefault("DBUS_SESSION_BUS_ADDRESS", cur.get("DBUS_SESSION_BUS_ADDRESS", ""))
        env.setdefault("HOME", uid_name_gid(uid)[2])
        env.setdefault("USER", uid_name_gid(uid)[0])
        env.setdefault("LOGNAME", uid_name_gid(uid)[0])
        env.setdefault("XDG_RUNTIME_DIR", runtime_dir_for(uid))
        return {k: v for k, v in env.items() if v != ""}
    # system scope
    env = {
        "PATH": "/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin",
        "HOME": "/root", "USER": "root", "LOGNAME": "root",
        "LANG": "C.UTF-8", "SHELL": "/bin/bash",
    }
    for k, v in stored.items():
        env[k] = str(v)
    return env


def shell_quote_env(v):
    if v == "" or re.match(r"^[A-Za-z0-9_./:@%+,\-]+$", v):
        return v
    return shlex.quote(v)


def expand_specifiers(s, scope, uid, unit=None):
    if not s or "%" not in s:
        return s
    name, gid, home, shell = uid_name_gid(uid)
    rt = runtime_dir_for(uid) if scope == "user" else "/run"
    if scope == "user":
        conf = os.environ.get("XDG_CONFIG_HOME") if uid == os.getuid() else None
        conf = conf or os.path.join(home, ".config")
        state = os.path.join(home, ".local", "state")
        cache = os.path.join(home, ".cache")
    else:
        conf = "/etc"
        state = "/var/lib"
        cache = "/var/cache"
    inst = ""
    prefix = ""
    if unit:
        base = unit
        for suf in UNIT_SUFFIXES:
            if base.endswith(suf):
                base = base[:-len(suf)]
                break
        if "@" in base:
            prefix, inst = base.split("@", 1)
        else:
            prefix = base
    mapping = {
        "h": home, "u": name, "U": str(uid), "g": name, "G": str(gid),
        "s": shell, "t": rt, "E": conf, "S": state, "C": cache,
        "L": os.path.join(state, "log") if scope == "user" else "/var/log",
        "T": "/tmp", "V": "/var/tmp", "H": hostname(),
        "m": boot_id().replace("-", ""), "b": boot_id(),
        "i": inst, "I": inst, "p": prefix, "P": prefix,
        "%": "%",
    }
    out = []
    i = 0
    n = len(s)
    while i < n:
        if s[i] == "%" and i + 1 < n:
            c = s[i + 1]
            if c in mapping:
                out.append(mapping[c])
                i += 2
                continue
            out.append("%" + c)
            i += 2
            continue
        out.append(s[i])
        i += 1
    return "".join(out)


def normalize_unit(name):
    if not name:
        return name
    if name.endswith(UNIT_SUFFIXES):
        return name
    return name + ".service"


def unit_dirs(scope, uid, global_only=False):
    if scope == "user":
        if global_only:
            return ["/etc/systemd/user"]
        home = uid_name_gid(uid)[2]
        dirs = []
        conf = os.environ.get("XDG_CONFIG_HOME")
        if conf:
            dirs.append(os.path.join(conf, "systemd", "user"))
        home_conf = os.path.join(home, ".config", "systemd", "user")
        for d in (home_conf, "/etc/systemd/user", "/run/systemd/user",
                  "/usr/lib/systemd/user", "/usr/local/lib/systemd/user"):
            if d not in dirs:
                dirs.append(d)
        return dirs
    return ["/etc/systemd/system", "/run/systemd/system",
            "/usr/lib/systemd/system", "/usr/local/lib/systemd/system"]


def config_dir(scope, uid, global_only=False):
    if global_only:
        return "/etc/systemd/user" if scope == "user" else "/etc/systemd/system"
    if scope == "user":
        conf = os.environ.get("XDG_CONFIG_HOME")
        if conf:
            return os.path.join(conf, "systemd", "user")
        return os.path.join(uid_name_gid(uid)[2], ".config", "systemd", "user")
    return "/etc/systemd/system"


def find_unit_file(unit, scope, uid, global_only=False):
    """Return (state, path) where state is 'loaded'|'masked' or (None, None)."""
    dirs = unit_dirs(scope, uid, global_only)
    for idx, d in enumerate(dirs):
        p = os.path.join(d, unit)
        try:
            if os.path.islink(p) and os.path.realpath(p) == "/dev/null":
                # only the highest-precedence entry wins
                return "masked", p
            if os.path.isfile(p):
                return "loaded", p
        except OSError:
            pass
    return None, None


_RAW_UNIT_CACHE = {}


def _read_unit_file(path):
    if path in _RAW_UNIT_CACHE:
        return _RAW_UNIT_CACHE[path]
    try:
        data = open(path, "r", encoding="utf-8", errors="replace").read()
    except OSError:
        data = ""
    _RAW_UNIT_CACHE[path] = data
    return data


def _iter_unit_lines(text):
    section = None
    cont = ""
    for raw in text.splitlines():
        line = raw
        if cont:
            line = cont + line.lstrip()
            cont = ""
        if line.rstrip().endswith("\\"):
            cont = line.rstrip()[:-1]
            continue
        s = line.strip()
        if not s or s[0] in "#;":
            continue
        if s.startswith("[") and s.endswith("]"):
            section = s[1:-1].strip()
            continue
        if "=" in s:
            k, v = s.split("=", 1)
            yield section, k.strip(), v.strip()


def unit_files_for_cat(unit, scope, uid):
    base_state, base = find_unit_file(unit, scope, uid)
    if base_state == "masked":
        return [("/dev/null", "")]
    if not base:
        return []
    files = [(base, _read_unit_file(base))]
    # Drop-ins: ascending precedence so higher-priority files come later.
    drop = {}
    for d in reversed(unit_dirs(scope, uid)):
        dd = os.path.join(d, unit + ".d")
        try:
            for name in os.listdir(dd):
                if name.endswith(".conf") and os.path.isfile(os.path.join(dd, name)):
                    drop[name] = os.path.join(dd, name)
        except OSError:
            pass
    for name in sorted(drop):
        p = drop[name]
        files.append((p, _read_unit_file(p)))
    return files


_UNIT_CACHE = {}


def load_unit(unit, scope, uid, global_only=False):
    key = (unit, scope, int(uid), global_only, TEST_ROOT or "")
    if key in _UNIT_CACHE:
        return _UNIT_CACHE[key]
    st = load_state(scope, uid)
    masked_runtime = False
    if scope == "user":
        masked_runtime = st.get("masks", {}).get(unit) == "runtime"
    else:
        masked_runtime = st.get("masks", {}).get(unit) == "runtime"
    fstate, path = find_unit_file(unit, scope, uid, global_only)
    out = {
        "name": unit, "load": "not-found", "path": None, "files": [],
        "description": "", "conditions": [], "asserts": [],
        "exec_condition": [], "exec_start_pre": [], "exec_start": [],
        "exec_start_post": [], "exec_stop": [], "env": {}, "unset_env": [],
        "working_directory": None, "runtime_directory": [],
        "runtime_directory_mode": None, "type": "simple", "restart": "no",
        "restart_sec": 0.1, "remain_after_exit": False, "oom_policy": "stop",
        "timeout_start_sec": 15.0, "timeout_stop_sec": 5.0,
        "install": {"wanted_by": [], "required_by": [], "also": [], "alias": []},
        "timer": {}, "socket": {}, "user": None, "group": None,
        "properties": {}, "raw": {},
    }
    if masked_runtime or fstate == "masked":
        out["load"] = "masked"
        out["path"] = path if path else None
        _UNIT_CACHE[key] = out
        return out
    if not path:
        _UNIT_CACHE[key] = out
        return out
    out["load"] = "loaded"
    out["path"] = path

    def clear_list(name):
        out[name] = []

    def append_cmd(name, val):
        if val == "":
            out[name] = []
        else:
            out[name].append(val)

    def set_env(val):
        if val == "":
            out["env"] = {}
            return
        try:
            parts = shlex.split(val)
        except ValueError:
            parts = val.split()
        for token in parts:
            token = expand_specifiers(token, scope, uid, unit)
            if token.startswith("-"):
                out["unset_env"].append(token[1:])
                out["env"].pop(token[1:], None)
            elif "=" in token:
                k, v = token.split("=", 1)
                out["env"][k] = v
            elif token:
                out["unset_env"].append(token)

    files = unit_files_for_cat(unit, scope, uid)
    out["files"] = [p for p, _ in files]
    for fpath, text in files:
        if fpath == "/dev/null":
            continue
        for section, k, v in _iter_unit_lines(text):
            ev = expand_specifiers(v, scope, uid, unit)
            if section == "Unit":
                if k == "Description":
                    out["description"] = ev
                elif k in ("ConditionPathExists", "ConditionPathExistsGlob",
                           "ConditionPathIsDirectory", "ConditionPathIsSymbolicLink",
                           "ConditionPathIsExecutable", "ConditionEnvironment",
                           "ConditionUser", "ConditionVirtualization",
                           "ConditionKernelCommandLine", "ConditionSecurity",
                           "ConditionCapability", "ConditionFirstBoot",
                           "ConditionMemory", "ConditionCPUs", "ConditionArchitecture"):
                    out["conditions"].append((k, ev))
                elif k in ("AssertPathExists", "AssertPathIsDirectory",
                           "AssertPathExistsGlob", "AssertEnvironment"):
                    out["asserts"].append((k, ev))
            elif section == "Service":
                if k == "Type":
                    out["type"] = ev or "simple"
                elif k == "ExecCondition":
                    append_cmd("exec_condition", ev)
                    out["raw"]["exec_condition_" + str(len(out["raw"]))] = v
                elif k == "ExecStartPre":
                    append_cmd("exec_start_pre", ev)
                elif k == "ExecStart":
                    append_cmd("exec_start", ev)
                elif k == "ExecStartPost":
                    append_cmd("exec_start_post", ev)
                elif k == "ExecStop":
                    append_cmd("exec_stop", ev)
                elif k == "Environment":
                    set_env(v)
                elif k == "UnsetEnvironment":
                    out["unset_env"].extend(ev.split())
                elif k == "WorkingDirectory":
                    out["working_directory"] = ev or None
                elif k == "RuntimeDirectory":
                    if ev == "":
                        out["runtime_directory"] = []
                    else:
                        out["runtime_directory"].extend(ev.split())
                elif k == "RuntimeDirectoryMode":
                    out["runtime_directory_mode"] = ev or None
                elif k == "Restart":
                    out["restart"] = ev or "no"
                elif k == "RestartSec":
                    out["restart_sec"] = parse_timespan_sec(ev) or 0.1
                elif k == "RemainAfterExit":
                    out["remain_after_exit"] = ev.lower() in ("yes", "true", "1", "on")
                elif k == "OOMPolicy":
                    out["oom_policy"] = ev or "stop"
                elif k == "TimeoutStartSec":
                    out["timeout_start_sec"] = max(1.0, parse_timespan_sec(ev) or 15.0)
                elif k == "TimeoutStopSec":
                    out["timeout_stop_sec"] = max(0.5, parse_timespan_sec(ev) or 5.0)
                elif k == "User":
                    out["user"] = ev or None
                elif k == "Group":
                    out["group"] = ev or None
                elif k == "Slice":
                    out["properties"]["Slice"] = ev
                elif k == "BusName":
                    out["properties"]["BusName"] = ev
                elif k == "KillMode":
                    out["properties"]["KillMode"] = ev
                else:
                    out["properties"][k] = ev
            elif section == "Timer":
                if k == "OnCalendar":
                    out["timer"].setdefault("on_calendar", []).append(ev)
                elif k in ("OnActiveSec", "OnBootSec", "OnStartupSec",
                           "OnUnitActiveSec", "OnUnitInactiveSec"):
                    out["timer"].setdefault("on_rel", []).append((k, ev))
                elif k == "Unit":
                    out["timer"]["unit"] = ev
                elif k == "Persistent":
                    out["timer"]["persistent"] = ev
            elif section == "Socket":
                if k == "ListenStream":
                    out["socket"].setdefault("listen_stream", []).append(ev)
                elif k == "ExecStartPost":
                    out["socket"].setdefault("exec_start_post", []).append(ev)
                elif k == "DirectoryMode":
                    out["socket"]["directory_mode"] = ev
            elif section == "Install":
                if k == "WantedBy":
                    out["install"]["wanted_by"].extend(ev.split())
                elif k == "RequiredBy":
                    out["install"]["required_by"].extend(ev.split())
                elif k == "Also":
                    out["install"]["also"].extend(ev.split())
                elif k == "Alias":
                    out["install"]["alias"].extend(ev.split())
    _UNIT_CACHE[key] = out
    return out


def parse_timespan_sec(s):
    if s is None:
        return None
    s = str(s).strip()
    if not s:
        return None
    if re.match(r"^[0-9]+(\.[0-9]+)?$", s):
        return float(s)
    total = 0.0
    pos = 0
    units = {
        "us": 1e-6, "usec": 1e-6, "µs": 1e-6,
        "ms": 1e-3, "msec": 1e-3,
        "s": 1.0, "sec": 1.0, "second": 1.0, "seconds": 1.0,
        "m": 60.0, "min": 60.0, "minute": 60.0, "minutes": 60.0,
        "h": 3600.0, "hr": 3600.0, "hour": 3600.0, "hours": 3600.0,
        "d": 86400.0, "day": 86400.0, "days": 86400.0,
        "w": 604800.0, "week": 604800.0, "weeks": 604800.0,
    }
    matched = False
    for m in re.finditer(r"([0-9]+(?:\.[0-9]+)?)\s*([A-Za-zµ]+)", s):
        num = float(m.group(1))
        unit = m.group(2).lower()
        if unit not in units:
            return None
        total += num * units[unit]
        matched = True
    if matched:
        return total
    # systemd-analyze fallback
    try:
        r = subprocess.run(["/usr/bin/systemd-analyze", "timespan", s],
                           capture_output=True, text=True, timeout=5)
        if r.returncode == 0:
            for line in r.stdout.splitlines():
                if "μs" in line and ":" in line:
                    v = line.split(":", 1)[1].strip()
                    if v.isdigit():
                        return int(v) / 1e6
    except Exception:
        pass
    return None


def eval_condition(key, val, env, uid):
    neg = False
    v = val
    if key in ("ConditionEnvironment",):
        if v.startswith("!"):
            neg = True
            v = v[1:]
        res = v in env
        return (not res) if neg else res
    if key == "ConditionUser":
        if v.startswith("!"):
            neg = True
            v = v[1:]
        name = uid_name_gid(uid)[0]
        res = v in (name, str(uid))
        if not res and "-" in v:
            try:
                lo, hi = v.split("-", 1)
                res = int(lo) <= int(uid) <= int(hi)
            except ValueError:
                res = False
        return (not res) if neg else res
    if key in ("ConditionPathExists", "AssertPathExists",
               "ConditionPathExistsGlob", "AssertPathExistsGlob",
               "ConditionPathIsDirectory", "AssertPathIsDirectory",
               "ConditionPathIsSymbolicLink", "ConditionPathIsExecutable"):
        if v.startswith("!"):
            neg = True
            v = v[1:]
        if "Glob" in key:
            res = bool(glob.glob(v))
        elif "IsDirectory" in key:
            res = os.path.isdir(v)
        elif "IsSymbolicLink" in key:
            res = os.path.islink(v)
        elif "IsExecutable" in key:
            res = os.path.isfile(v) and os.access(v, os.X_OK)
        else:
            res = os.path.exists(v)
        return (not res) if neg else res
    if key == "ConditionKernelCommandLine":
        try:
            cmdline = open("/proc/cmdline").read().split()
        except OSError:
            cmdline = []
        tokens = v.split()
        res = all(t in cmdline for t in tokens)
        if v.startswith("!"):
            res = not res
        return res
    if key == "ConditionFirstBoot":
        return not os.path.exists("/etc/machine-id")
    if key == "ConditionArchitecture":
        return v in ("arm64", "aarch64")
    if key in ("ConditionVirtualization", "ConditionSecurity"):
        return v in ("none", "!container", "!kvm", "!docker")
    return True


def eval_conditions(ud, env, uid, scope):
    for k, v in ud.get("asserts", []):
        if not eval_condition(k, v, env, uid):
            eprint(f"Assertion failed for {ud['name']}: {k}={v}")
            return False, "assert"
    for k, v in ud.get("conditions", []):
        if not eval_condition(k, v, env, uid):
            return True, "skip"
    return True, "ok"


def parse_command_spec(spec, scope, uid, unit=None):
    """Return {'argv': [...], 'ignore': bool, 'flags': str} or None."""
    s = expand_specifiers(spec.strip(), scope, uid, unit)
    flags = ""
    while s and s[0] in "-@+!:":
        flags += s[0]
        s = s[1:]
    if not s:
        return None
    try:
        argv = shlex.split(s)
    except ValueError as e:
        return {"error": str(e)}
    if not argv:
        return None
    return {"argv": argv, "ignore": "-" in flags, "flags": flags}


# -------------------- journal --------------------

def journal_path(scope, uid):
    return state_files(scope, uid)[3]


def _journal_write_locked(path, line_bytes, scope, uid):
    d = os.path.dirname(path)
    os.makedirs(d, exist_ok=True)
    if scope == "user" and os.geteuid() == 0:
        _chown_if_root(d, uid, scope)
    lockp = path + ".lock"
    lfd = os.open(lockp, os.O_RDWR | os.O_CREAT, 0o600)
    _chown_if_root(lockp, uid, scope)
    try:
        fcntl.flock(lfd, fcntl.LOCK_EX)
        try:
            size = os.path.getsize(path)
        except OSError:
            size = 0
        if size > JOURNAL_MAX:
            old = path + ".1"
            try:
                if os.path.exists(old):
                    os.unlink(old)
                os.replace(path, old)
            except OSError:
                pass
            size = 0
        if size == 0:
            fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_APPEND, 0o644)
            _chown_if_root(path, uid, scope)
        else:
            fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_APPEND, 0o644)
        try:
            os.write(fd, line_bytes)
        finally:
            os.close(fd)
    finally:
        try:
            fcntl.flock(lfd, fcntl.LOCK_UN)
        finally:
            os.close(lfd)


def journal_append(scope, uid, fields):
    entry = {
        "__REALTIME_TIMESTAMP": str(int(time.time() * 1e6)),
        "__MONOTONIC_TIMESTAMP": str(int(time.monotonic() * 1e6)),
        "_BOOT_ID": boot_id(),
        "_HOSTNAME": hostname(),
        "PRIORITY": "6",
        "_TRANSPORT": "journal",
    }
    for k, v in fields.items():
        if v is None:
            continue
        if isinstance(v, bytes):
            v = v.decode("utf-8", "replace")
        entry[k] = str(v)
    line = (json.dumps(entry, ensure_ascii=False, separators=(",", ":")) + "\n").encode("utf-8", "replace")
    path = journal_path(scope, uid)
    try:
        _journal_write_locked(path, line, scope, uid)
    except OSError:
        # fall back to user-private location if root-owned /run/o3-logs is not writable
        if scope == "user":
            try:
                d = runtime_dir_for(uid)
                p2 = os.path.join(d, "o3-systemd", "journal.jsonl")
                _journal_write_locked(p2, line, scope, uid)
            except OSError:
                pass


def journal_unit_tags(scope, unit):
    if scope == "user":
        return {"_SYSTEMD_USER_UNIT": unit, "USER_UNIT": unit}
    return {"_SYSTEMD_UNIT": unit, "UNIT": unit}


def journal_read_file(path, start=0):
    """Yield (entry, new_offset) for complete JSONL lines from start."""
    try:
        st = os.stat(path)
    except OSError:
        return
    if st.st_size < start:
        start = 0
    try:
        with open(path, "rb") as f:
            f.seek(start)
            pos = start
            for raw in f:
                if not raw.endswith(b"\n"):
                    break
                pos += len(raw)
                try:
                    ent = json.loads(raw.decode("utf-8", "replace"))
                except ValueError:
                    continue
                if isinstance(ent, dict):
                    yield ent, pos
    except OSError:
        return


def format_journal_timestamp(usec, mode="short"):
    if usec is None:
        return "Jan 01 00:00:00"
    t = float(usec) / 1e6
    lt = time.localtime(t)
    months = ["Jan", "Feb", "Mar", "Apr", "May", "Jun",
              "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"]
    if mode == "short-iso":
        off = time.strftime("%z", lt)
        return time.strftime("%Y-%m-%dT%H:%M:%S", lt) + f".{int(usec) % 1000000:06d}" + off
    if mode == "short-precise":
        return f"{months[lt.tm_mon - 1]} {lt.tm_mday:02d} {lt.tm_hour:02d}:{lt.tm_min:02d}:{lt.tm_sec:02d}.{int(usec) % 1000000:06d}"
    return f"{months[lt.tm_mon - 1]} {lt.tm_mday:02d} {lt.tm_hour:02d}:{lt.tm_min:02d}:{lt.tm_sec:02d}"


def format_journal_entry(ent, output):
    msg = ent.get("MESSAGE", "")
    if isinstance(msg, list):
        try:
            msg = bytes(int(x) for x in msg).decode("utf-8", "replace")
        except Exception:
            msg = str(msg)
    if output == "cat":
        return str(msg)
    if output in ("json", "json-pretty"):
        if output == "json":
            return json.dumps(ent, ensure_ascii=False, separators=(",", ":"))
        return json.dumps(ent, ensure_ascii=False, indent=2)
    usec = ent.get("__REALTIME_TIMESTAMP")
    try:
        usec_i = int(usec) if usec is not None else int(time.time() * 1e6)
    except Exception:
        usec_i = int(time.time() * 1e6)
    ts = format_journal_timestamp(usec_i, output if output in ("short-precise", "short-iso") else "short")
    host = ent.get("_HOSTNAME", hostname())
    ident = ent.get("SYSLOG_IDENTIFIER") or ent.get("_COMM") or "unknown"
    pid = ent.get("_PID")
    if pid:
        head = f"{ts} {host} {ident}[{pid}]: "
    else:
        head = f"{ts} {host} {ident}: "
    if output == "with-unit":
        unit = ent.get("_SYSTEMD_USER_UNIT") or ent.get("_SYSTEMD_UNIT") or ""
        if unit:
            head = f"{ts} {host} {ident}[{pid}] ({unit}): " if pid else f"{ts} {host} {ident} ({unit}): "
    return head + str(msg)


def print_journal_entry(ent, output):
    text = format_journal_entry(ent, output)
    sys.stdout.write(text + "\n")
    sys.stdout.flush()


def _priority_num(v):
    names = {"emerg": 0, "alert": 1, "crit": 2, "err": 3, "error": 3,
             "warning": 4, "warn": 4, "notice": 5, "info": 6, "debug": 7}
    if v is None:
        return None
    v = str(v).strip().lower()
    if v.isdigit():
        return int(v)
    return names.get(v)


def _priority_matches(entry_prio, filters):
    if not filters:
        return True
    try:
        p = int(entry_prio)
    except Exception:
        p = 6
    for f in filters:
        f = f.strip()
        if ".." in f:
            a, b = f.split("..", 1)
            lo, hi = _priority_num(a), _priority_num(b)
            if lo is not None and hi is not None and lo <= p <= hi:
                return True
        else:
            n = _priority_num(f)
            if n is not None and p == n:
                return True
    return False


def _is_receiver_watch_args(args):
    user = False
    unit = None
    follow = False
    lines = None
    output = None
    i = 0
    while i < len(args):
        a = args[i]
        if a == "--user":
            user = True
            i += 1
        elif a in ("-u", "--unit"):
            if i + 1 >= len(args) or unit is not None:
                return False
            unit = args[i + 1]
            i += 2
        elif a.startswith("--unit="):
            if unit is not None:
                return False
            unit = a.split("=", 1)[1]
            i += 1
        elif a in ("-f", "--follow"):
            follow = True
            i += 1
        elif a in ("-n", "--lines"):
            if i + 1 >= len(args):
                return False
            lines = args[i + 1]
            i += 2
        elif a.startswith("--lines="):
            lines = a.split("=", 1)[1]
            i += 1
        elif a.startswith("-n") and len(a) > 2:
            lines = a[2:]
            i += 1
        elif a in ("-o", "--output"):
            if i + 1 >= len(args):
                return False
            output = args[i + 1]
            i += 2
        elif a.startswith("--output="):
            output = a.split("=", 1)[1]
            i += 1
        elif a.startswith("-o") and len(a) > 2:
            output = a[2:]
            i += 1
        else:
            return False
    return user and unit == "airdrop-receiver.service" and follow and lines == "0" and output == "cat"


def _default_user_uid():
    if os.geteuid() != 0:
        return os.geteuid()
    for var in ("SUDO_UID", "PKEXEC_UID"):
        v = os.environ.get(var)
        if v and v.isdigit():
            return int(v)
    if os.environ.get("O3_SYSTEMD_USER_UID"):
        try:
            return int(os.environ["O3_SYSTEMD_USER_UID"])
        except ValueError:
            pass
    try:
        pw = pwd.getpwnam("droid")
        if has_live_session(pw.pw_uid) or os.path.isdir(runtime_dir_for(pw.pw_uid)):
            return pw.pw_uid
    except KeyError:
        pass
    return os.geteuid()


def _current_user_uid():
    if os.geteuid() != 0:
        return os.geteuid()
    for var in ("SUDO_UID", "PKEXEC_UID"):
        v = os.environ.get(var)
        if v and v.isdigit():
            return int(v)
    return os.geteuid()


def cmd_journalctl(args):
    if _is_receiver_watch_args(args) and os.path.exists(LEGACY_OMDROP):
        os.execv(PYTHON, [PYTHON, LEGACY_OMDROP, "journalctl"] + list(args))
    if "--version" in args:
        print(f"systemd {VERSION} (o3-systemd compat)")
        return 0
    if "-h" in args or "--help" in args:
        print("journalctl [OPTIONS...] [MATCHES...]  (o3-systemd compatibility layer)")
        return 0
    user = False
    unit = None
    units = []
    follow = False
    lines = None
    output = "short"
    identifiers = []
    priorities = []
    field_groups = {}
    reverse = False
    i = 0
    opts_with_value = {"-D", "--directory", "--file", "--root", "--machine", "-M",
                       "--since", "--until", "-F", "--field", "--output-fields",
                       "--vacuum-size", "--vacuum-time", "--vacuum-files",
                       "--cursor", "--after-cursor", "--file", "-b", "--boot"}
    ignore_flags = {"-x", "--catalog", "-a", "--all", "--no-pager", "-q", "--quiet",
                    "--no-hostname", "--utc", "--no-full", "--merge", "-m",
                    "--system", "--reverse", "-r", "--dmesg", "-k", "--full",
                    "--pager-end", "-e", "--no-tail", "--all"}
    while i < len(args):
        a = args[i]
        if a == "--":
            i += 1
            while i < len(args):
                tok = args[i]
                if "=" in tok:
                    k, v = tok.split("=", 1)
                    field_groups.setdefault(k, []).append(v)
                i += 1
            break
        if a == "--user":
            user = True
            i += 1
            continue
        if a.startswith("--user="):
            user = True
            i += 1
            continue
        if a in ("-u", "--unit"):
            if i + 1 < len(args):
                units.append(normalize_unit(args[i + 1]))
                i += 2
            else:
                i += 1
            continue
        if a.startswith("--unit="):
            units.append(normalize_unit(a.split("=", 1)[1]))
            i += 1
            continue
        if a.startswith("-u") and len(a) > 2:
            units.append(normalize_unit(a[2:]))
            i += 1
            continue
        if a in ("-f", "--follow"):
            follow = True
            i += 1
            continue
        if a in ("-n", "--lines"):
            if i + 1 < len(args):
                lines = args[i + 1]
                i += 2
            else:
                i += 1
            continue
        if a.startswith("--lines="):
            lines = a.split("=", 1)[1]
            i += 1
            continue
        if a.startswith("-n") and len(a) > 2:
            lines = a[2:]
            i += 1
            continue
        if a in ("-o", "--output"):
            if i + 1 < len(args):
                output = args[i + 1]
                i += 2
            else:
                i += 1
            continue
        if a.startswith("--output="):
            output = a.split("=", 1)[1]
            i += 1
            continue
        if a.startswith("-o") and len(a) > 2:
            output = a[2:]
            i += 1
            continue
        if a in ("-t", "--identifier"):
            if i + 1 < len(args):
                identifiers.append(args[i + 1])
                i += 2
            else:
                i += 1
            continue
        if a.startswith("--identifier="):
            identifiers.append(a.split("=", 1)[1])
            i += 1
            continue
        if a in ("-p", "--priority"):
            if i + 1 < len(args):
                priorities.extend(args[i + 1].split(","))
                i += 2
            else:
                i += 1
            continue
        if a.startswith("--priority="):
            priorities.extend(a.split("=", 1)[1].split(","))
            i += 1
            continue
        if a in ("-r", "--reverse"):
            reverse = True
            i += 1
            continue
        if a == "--vacuum-size" or a.startswith("--vacuum-size="):
            print("Vacuuming done, 0B freed.")
            return 0
        if a == "--vacuum-time" or a.startswith("--vacuum-time="):
            print("Vacuuming done, 0B freed.")
            return 0
        if a == "--disk-usage":
            print("Archived and active journals take up 0B on disk.")
            return 0
        if a in ignore_flags:
            if a in ("-b", "--boot"):
                if i + 1 < len(args) and re.match(r"^-?[0-9]+$", args[i + 1]):
                    i += 2
                    continue
            i += 1
            continue
        if a.startswith("--boot=") or a.startswith("--since=") or a.startswith("--until=") or a.startswith("--machine=") or a.startswith("--root=") or a.startswith("--directory=") or a.startswith("--file=") or a.startswith("--cursor="):
            i += 1
            continue
        if a in opts_with_value:
            if a == "-b" or a == "--boot":
                if i + 1 < len(args) and re.match(r"^-?[0-9]+$", args[i + 1]):
                    i += 2
                else:
                    i += 1
                continue
            i += 2
            continue
        if a.startswith("-"):
            i += 1
            continue
        if "=" in a:
            k, v = a.split("=", 1)
            field_groups.setdefault(k, []).append(v)
            i += 1
            continue
        i += 1

    # Resolve journal paths.
    if TEST_ROOT:
        if user:
            paths = [journal_path("user", _current_user_uid())]
        else:
            paths = [journal_path("system", 0)]
    else:
        if user:
            paths = [journal_path("user", _current_user_uid())]
        else:
            paths = [journal_path("system", 0)]
            for p in sorted(glob.glob("/run/user/*/o3-systemd/journal.jsonl")):
                paths.append(p)
    # For non-root system journalctl also allow own user journal.
    if not user and os.geteuid() != 0 and not TEST_ROOT:
        up = journal_path("user", os.geteuid())
        if up not in paths:
            paths.append(up)
    if TEST_ROOT:
        # allow both test journals for default query
        if not user:
            for p in glob.glob(os.path.join(TEST_ROOT, "user-*", "journal.jsonl")):
                if p not in paths:
                    paths.append(p)

    def match(ent):
        if units:
            ok = False
            for u in units:
                if user:
                    if ent.get("_SYSTEMD_USER_UNIT") == u or ent.get("USER_UNIT") == u:
                        ok = True
                else:
                    if ent.get("_SYSTEMD_UNIT") == u or ent.get("UNIT") == u:
                        ok = True
                    # system journal query should also find systemd-cat entries without unit tag
            if not ok:
                return False
        if identifiers:
            ident = ent.get("SYSLOG_IDENTIFIER") or ent.get("_COMM") or ""
            if not any(ident == t or fnmatch.fnmatch(ident, t) for t in identifiers):
                return False
        if priorities:
            if not _priority_matches(ent.get("PRIORITY", "6"), priorities):
                return False
        for k, vals in field_groups.items():
            v = ent.get(k)
            if v is None:
                return False
            if str(v) not in vals:
                return False
        return True

    # Parse tail count.
    tail = None
    if lines == "0":
        tail = 0
    elif lines in ("all", None):
        tail = None
    else:
        try:
            tail = int(lines)
        except ValueError:
            tail = None
    if follow and lines is None and tail is None:
        tail = 10

    matched = []
    if tail != 0:
        for p in paths:
            for ent, _off in journal_read_file(p, 0):
                if match(ent):
                    matched.append(ent)
        # sort by realtime timestamp
        matched.sort(key=lambda e: int(e.get("__REALTIME_TIMESTAMP", "0") or 0))
        if reverse:
            matched.reverse()
        if tail is not None and tail >= 0:
            matched = matched[-tail:] if not reverse else matched[:tail]
        for ent in matched:
            try:
                print_journal_entry(ent, output)
            except BrokenPipeError:
                return 0
            except OSError:
                return 0
        if reverse and tail is not None and not follow:
            pass
    if not follow:
        return 0

    # Follow: begin at current EOF for files that exist now; newly created
    # journal files are read from byte 0 so early lines are not missed.
    offsets = {}
    inodes = {}
    known = set()

    for p in paths:
        try:
            st = os.stat(p)
            offsets[p] = st.st_size
            inodes[p] = (st.st_dev, st.st_ino)
            known.add(p)
        except OSError:
            pass

    def current_paths():
        ps = list(paths)
        if TEST_ROOT:
            if not user:
                for p in sorted(glob.glob(os.path.join(TEST_ROOT, "user-*", "journal.jsonl"))):
                    if p not in ps:
                        ps.append(p)
        elif not user:
            for p in sorted(glob.glob("/run/user/*/o3-systemd/journal.jsonl")):
                if p not in ps:
                    ps.append(p)
        return ps

    stop = {"flag": False}

    def handle_sig(signum, frame):
        stop["flag"] = True

    try:
        signal.signal(signal.SIGTERM, handle_sig)
        signal.signal(signal.SIGINT, handle_sig)
        signal.signal(signal.SIGHUP, handle_sig)
    except Exception:
        pass
    while not stop["flag"]:
        for p in current_paths():
            try:
                st = os.stat(p)
            except OSError:
                continue
            ident = (st.st_dev, st.st_ino)
            if p not in known:
                known.add(p)
                offsets[p] = 0
                inodes[p] = ident
            elif inodes.get(p) != ident:
                # rotated/replaced file: start from its beginning
                offsets[p] = 0
                inodes[p] = ident
            if st.st_size < offsets.get(p, 0):
                offsets[p] = 0
            off = offsets.get(p, 0)
            for ent, new_off in journal_read_file(p, off):
                off = new_off
                if match(ent):
                    try:
                        print_journal_entry(ent, output)
                    except (BrokenPipeError, OSError):
                        return 0
            offsets[p] = off
        time.sleep(0.12)
    return 0


# -------------------- systemd-cat / systemd-notify --------------------

def cmd_systemd_cat(args):
    scope = None
    target_uid = os.geteuid()
    ident = None
    priority = 6
    stderr_flag = True  # capture both streams by default for Omarchy logs
    cmd = []
    i = 0
    while i < len(args):
        a = args[i]
        if a == "--":
            i += 1
            cmd = args[i:]
            break
        if not a.startswith("-") or a == "-":
            cmd = args[i:]
            break
        if a in ("-h", "--help"):
            print("systemd-cat [OPTIONS...] [COMMAND [ARG...]]  (o3-systemd compatibility layer)")
            return 0
        if a == "--version":
            print(f"systemd {VERSION} (o3-systemd compat)")
            return 0
        if a == "--user":
            scope = "user"
            i += 1
            continue
        if a == "--system":
            scope = "system"
            i += 1
            continue
        if a in ("-t", "--identifier"):
            if i + 1 < len(args):
                ident = args[i + 1]
                i += 2
            else:
                i += 1
            continue
        if a.startswith("--identifier="):
            ident = a.split("=", 1)[1]
            i += 1
            continue
        if a.startswith("-t") and len(a) > 2:
            ident = a[2:]
            i += 1
            continue
        if a in ("-p", "--priority"):
            if i + 1 < len(args):
                priority = _priority_num(args[i + 1]) or 6
                i += 2
            else:
                i += 1
            continue
        if a.startswith("--priority="):
            priority = _priority_num(a.split("=", 1)[1]) or 6
            i += 1
            continue
        if a.startswith("-p") and len(a) > 2:
            priority = _priority_num(a[2:]) or 6
            i += 1
            continue
        if a == "--stderr":
            stderr_flag = True
            i += 1
            continue
        if a.startswith("--stderr="):
            stderr_flag = a.split("=", 1)[1].lower() not in ("no", "false", "0", "off")
            i += 1
            continue
        if a.startswith("--level-prefix") or a.startswith("--namespace") or a.startswith("--prefix"):
            if "=" in a:
                i += 1
            else:
                i += 2
            continue
        # unknown option before command: treat as command if no more? error
        cmd = args[i:]
        break
    if scope is None:
        scope = "user" if os.geteuid() != 0 else "system"
        target_uid = os.geteuid() if scope == "user" else 0
    if scope == "system":
        target_uid = 0
    elif target_uid == 0:
        target_uid = _current_user_uid()

    def log_line(msg, pid, comm):
        entry = {
            "MESSAGE": msg,
            "PRIORITY": str(priority),
            "_TRANSPORT": "journal",
            "SYSLOG_IDENTIFIER": ident or comm or "systemd-cat",
            "_PID": str(pid),
            "_UID": str(target_uid),
            "_COMM": comm or (ident or "systemd-cat"),
        }
        journal_append(scope, target_uid, entry)

    if not cmd:
        ident = ident or "systemd-cat"
        try:
            for raw in sys.stdin.buffer:
                msg = raw.decode("utf-8", "replace").rstrip("\r\n")
                log_line(msg, os.getpid(), ident)
        except (BrokenPipeError, KeyboardInterrupt, OSError):
            pass
        return 0
    default_ident = ident or os.path.basename(cmd[0])
    try:
        proc = subprocess.Popen(cmd, stdin=None,
                                stdout=subprocess.PIPE,
                                stderr=subprocess.STDOUT if stderr_flag else None,
                                close_fds=True)
    except OSError as e:
        eprint(f"systemd-cat: {cmd[0]}: {e}")
        return 127 if getattr(e, "errno", None) == errno.ENOENT else 1

    def pump(stream, pid, comm):
        try:
            for raw in stream:
                msg = raw.decode("utf-8", "replace").rstrip("\r\n")
                log_line(msg, pid, comm)
        except Exception:
            pass

    threads = []
    t = threading.Thread(target=pump, args=(proc.stdout, proc.pid, default_ident), daemon=True)
    t.start()
    threads.append(t)
    if stderr_flag and proc.stderr is not None:
        t2 = threading.Thread(target=pump, args=(proc.stderr, proc.pid, default_ident), daemon=True)
        t2.start()
        threads.append(t2)

    def forward(signum, frame):
        try:
            proc.send_signal(signum)
        except OSError:
            pass

    for sig in (signal.SIGTERM, signal.SIGINT, signal.SIGHUP):
        try:
            signal.signal(sig, forward)
        except Exception:
            pass
    rc = proc.wait()
    for t in threads:
        t.join(timeout=0.3)
    if rc < 0:
        return 128 + (-rc)
    return rc


def cmd_systemd_notify(args):
    if "--help" in args or "-h" in args:
        print("systemd-notify [OPTIONS...]  (o3-systemd compatibility layer)")
        return 0
    if "--version" in args:
        print(f"systemd {VERSION} (o3-systemd compat)")
        return 0
    status = ""
    ready = False
    reloading = False
    stopping = False
    pid = None
    i = 0
    while i < len(args):
        a = args[i]
        if a == "--ready":
            ready = True
            i += 1
        elif a == "--reloading":
            reloading = True
            i += 1
        elif a == "--stopping":
            stopping = True
            i += 1
        elif a.startswith("--status="):
            status = a.split("=", 1)[1]
            i += 1
        elif a == "--status":
            if i + 1 < len(args):
                status = args[i + 1]
                i += 2
            else:
                i += 1
        elif a.startswith("--pid="):
            try:
                pid = int(a.split("=", 1)[1])
            except ValueError:
                pass
            i += 1
        elif a == "--pid":
            if i + 1 < len(args):
                try:
                    pid = int(args[i + 1])
                except ValueError:
                    pass
                i += 2
            else:
                i += 1
        elif a.startswith("--pidfile="):
            try:
                pid = int(open(a.split("=", 1)[1]).read().strip())
            except Exception:
                pass
            i += 1
        elif a in ("--no-block", "--no-ask-password", "--user", "--system", "--inherit"): 
            i += 1
        elif a.startswith("--"):
            i += 1
        elif a == "READY=1":
            ready = True
            i += 1
        elif a == "RELOADING=1":
            reloading = True
            i += 1
        elif a == "STOPPING=1":
            stopping = True
            i += 1
        else:
            i += 1
    lines = []
    if ready:
        lines.append("READY=1")
    if reloading:
        lines.append("RELOADING=1")
    if stopping:
        lines.append("STOPPING=1")
    if status:
        lines.append("STATUS=" + status)
    if pid:
        lines.append("MAINPID=" + str(pid))
    sock = os.environ.get("NOTIFY_SOCKET", "")
    if sock and lines:
        try:
            if sock.startswith("@"):
                addr = "\0" + sock[1:]
            else:
                addr = sock
            s = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
            s.sendto(("\n".join(lines) + "\n").encode(), addr)
            s.close()
        except OSError:
            pass
    # Always succeed in this fake environment so splash/hold and units that
    # call systemd-notify --ready do not fail without a notify socket.
    return 0


# -------------------- systemd-inhibit --------------------

def _get_login1_manager(use_session=False):
    import dbus
    bus = dbus.SessionBus() if use_session else dbus.SystemBus()
    obj = bus.get_object("org.freedesktop.login1", "/org/freedesktop/login1")
    return bus, dbus.Interface(obj, "org.freedesktop.login1.Manager")


def _ensure_logind_daemon():
    # If the bus service file is patched to Exec=/usr/local/bin/o3-logind-daemon,
    # activating org.freedesktop.login1 via D-Bus starts the unified daemon.
    # If an old shim is currently owning the name, ask it to retire.
    try:
        r = subprocess.run(["/usr/bin/busctl", "--system", "--no-pager", "status", "org.freedesktop.login1"],
                           stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, timeout=2, text=True)
        if r.returncode == 0:
            # Check whether it exports InhibitDelayMaxUSec (unified daemon does).
            chk = subprocess.run(["/usr/bin/busctl", "--system", "get-property", "org.freedesktop.login1",
                                  "/org/freedesktop/login1", "org.freedesktop.login1.Manager", "InhibitDelayMaxUSec"],
                                 stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, timeout=2, text=True)
            if chk.returncode == 0:
                return True
            # Old fake-o3-logind.py shim is owning the name. Try graceful retire
            # if it exposes O3Retire (it may not); otherwise start unified on
            # another invocation after restarting via sudo in login helper.
            ret = subprocess.run(["/usr/bin/busctl", "--system", "call", "org.freedesktop.login1",
                                  "/org/freedesktop/login1", "org.freedesktop.login1.Manager", "O3Retire"],
                                 stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=2)
            if ret.returncode == 0:
                time.sleep(0.25)
            else:
                # Kill only the legacy minimal shim (never other processes).
                subprocess.run(["/usr/bin/pkill", "-f", "fake-o3-logind\\.py"],
                               stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
                time.sleep(0.2)
    except Exception:
        pass
    daemon = "/usr/local/bin/o3-logind-daemon"
    if not os.path.exists(daemon):
        return False
    logp = "/run/o3-logs/logind.log"
    try:
        os.makedirs(os.path.dirname(logp), exist_ok=True)
        logf = open(logp, "ab")
    except OSError:
        logf = subprocess.DEVNULL
    prefix = []
    if os.geteuid() != 0:
        try:
            if subprocess.run(["/usr/bin/sudo", "-n", "true"], stdout=subprocess.DEVNULL,
                              stderr=subprocess.DEVNULL, timeout=2).returncode != 0:
                return False
        except Exception:
            return False
        prefix = ["/usr/bin/sudo", "-n"]
    try:
        subprocess.Popen(prefix + [daemon], stdin=subprocess.DEVNULL,
                         stdout=logf, stderr=subprocess.STDOUT,
                         start_new_session=True, close_fds=True)
    except OSError:
        return False
    finally:
        if logf is not subprocess.DEVNULL:
            try:
                logf.close()
            except Exception:
                pass
    deadline = time.monotonic() + 1.5
    while time.monotonic() < deadline:
        try:
            r = subprocess.run(["/usr/bin/busctl", "--system", "--no-pager", "status", "org.freedesktop.login1"],
                               stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=1)
            if r.returncode == 0:
                return True
        except Exception:
            pass
        time.sleep(0.1)
    return False


def _systemd_inhibit_acquire(what, who, why, mode):
    use_session = os.environ.get("O3_LOGIND_TEST_BUS") == "session"
    for attempt in (0, 1):
        try:
            bus, iface = _get_login1_manager(use_session=use_session)
            fd = iface.Inhibit(what or "sleep", who or "unknown", why or "", mode or "block")
            raw = fd.take()
            return raw, bus
        except Exception:
            if attempt == 0 and not use_session:
                if _ensure_logind_daemon():
                    continue
            return None, None
    return None, None


def cmd_systemd_inhibit(args):
    what = ""
    who = ""
    why = ""
    mode = "block"
    list_mode = False
    list_types = False
    cmd = []
    i = 0
    while i < len(args):
        a = args[i]
        if a == "--":
            i += 1
            cmd = args[i:]
            break
        if not a.startswith("-"):
            cmd = args[i:]
            break
        if a in ("-h", "--help"):
            print("systemd-inhibit [OPTIONS...] COMMAND [ARG...]  (o3-systemd compatibility layer)")
            return 0
        if a == "--version":
            print(f"systemd {VERSION} (o3-systemd compat)")
            return 0
        if a == "--list":
            list_mode = True
            i += 1
            continue
        if a == "--list-types":
            list_types = True
            i += 1
            continue
        if a == "--no-ask-password":
            i += 1
            continue
        if a == "--what":
            if i + 1 < len(args):
                what = args[i + 1]
                i += 2
            else:
                i += 1
            continue
        if a.startswith("--what="):
            what = a.split("=", 1)[1]
            i += 1
            continue
        if a == "--who":
            if i + 1 < len(args):
                who = args[i + 1]
                i += 2
            else:
                i += 1
            continue
        if a.startswith("--who="):
            who = a.split("=", 1)[1]
            i += 1
            continue
        if a == "--why":
            if i + 1 < len(args):
                why = args[i + 1]
                i += 2
            else:
                i += 1
            continue
        if a.startswith("--why="):
            why = a.split("=", 1)[1]
            i += 1
            continue
        if a == "--mode":
            if i + 1 < len(args):
                mode = args[i + 1]
                i += 2
            else:
                i += 1
            continue
        if a.startswith("--mode="):
            mode = a.split("=", 1)[1]
            i += 1
            continue
        i += 1
    if list_types:
        print("block\ndelay")
        return 0
    if list_mode:
        print("WHO            UID  PID WHAT                        WHY                                      MODE")
        try:
            use_session = os.environ.get("O3_LOGIND_TEST_BUS") == "session"
            bus, iface = _get_login1_manager(use_session=use_session)
            rows = iface.ListInhibitors()
            for row in rows:
                # (what, who, why, mode, uid, pid)
                rwhat, rwho, rwhy, rmode, ruid, rpid = row
                print(f"{str(rwho):<14} {int(ruid):<4} {int(rpid):<4} {str(rwhat):<27} {str(rwhy):<40} {str(rmode)}")
        except Exception:
            pass
        return 0
    if not cmd:
        eprint("systemd-inhibit: no command given")
        return 1
    fd, bus = _systemd_inhibit_acquire(what, who, why, mode)
    try:
        child = subprocess.Popen(cmd)
    except OSError as e:
        if fd is not None:
            try:
                os.close(fd)
            except OSError:
                pass
        eprint(f"systemd-inhibit: {cmd[0]}: {e}")
        return 127 if getattr(e, "errno", None) == errno.ENOENT else 1

    def forward(signum, frame):
        try:
            child.send_signal(signum)
        except OSError:
            pass

    old = {}
    for sig in (signal.SIGTERM, signal.SIGINT, signal.SIGHUP):
        try:
            old[sig] = signal.getsignal(sig)
            signal.signal(sig, forward)
        except Exception:
            pass
    try:
        while True:
            try:
                rc = child.wait()
                break
            except InterruptedError:
                continue
            except KeyboardInterrupt:
                forward(signal.SIGINT, None)
    finally:
        for sig, h in old.items():
            try:
                signal.signal(sig, h)
            except Exception:
                pass
        if fd is not None:
            try:
                os.close(fd)
            except OSError:
                pass
            # let login1 notice EOF before callers immediately list inhibitors
            time.sleep(0.03)
    if rc < 0:
        return 128 + (-rc)
    return rc


# -------------------- systemd-run --------------------

def _append_job_path(scope, uid):
    d = ensure_state_dir(scope, uid)
    jd = os.path.join(d, "jobs")
    os.makedirs(jd, exist_ok=True)
    if scope == "user" and os.geteuid() == 0:
        _chown_if_root(jd, uid, scope)
    return jd


def _drop_priv_fn(run_uid, run_gid):
    def fn():
        if os.geteuid() == 0 and run_uid not in (0, None):
            name = uid_name_gid(run_uid)[0]
            try:
                os.setgroups(user_gids(name, run_gid))
            except Exception:
                pass
            try:
                os.setgid(run_gid)
            except Exception:
                pass
            try:
                os.setuid(run_uid)
            except Exception:
                pass
    return fn


def _exec_prefix(scope, uid, spec=None):
    if (scope == "user" and not TEST_ROOT
            and not os.environ.get("O3_SYSTEMD_NO_NSENTER")
            and not (spec or {}).get("no_nsenter")):
        procs = scan_procs()
        hpid = find_hyprland_pid(uid, procs)
        if hpid:
            try:
                my_ns = os.readlink("/proc/self/ns/mnt")
                h_ns = os.readlink(f"/proc/{hpid}/ns/mnt")
            except OSError:
                my_ns = h_ns = None
            if my_ns and h_ns and my_ns != h_ns:
                if os.geteuid() == 0:
                    return ["/usr/bin/nsenter", "-t", str(hpid), "-m", "-r", "--"]
                try:
                    r = subprocess.run(["/usr/bin/sudo", "-n", "true"],
                                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=4)
                    if r.returncode == 0:
                        return ["/usr/bin/sudo", "-n", "/usr/bin/nsenter",
                                "-t", str(hpid), "-m", "-r", "--"]
                except Exception:
                    pass
    return []


def _spawn_worker_and_wait(spec, token=None, wait_oneshot=False, timeout=None):
    scope = spec["scope"]
    uid = int(spec["uid"])
    unit = spec["unit"]
    token = token or spec["token"]
    jd = _append_job_path(scope, uid)
    sf = os.path.join(jd, f"{unit}.{token}.json")
    tmp = sf + ".tmp"
    with open(tmp, "w", encoding="utf-8") as f:
        json.dump(spec, f, separators=(",", ":"), ensure_ascii=False)
    os.chmod(tmp, 0o600)
    if scope == "user" and os.geteuid() == 0:
        _chown_if_root(tmp, uid, scope)
    os.replace(tmp, sf)
    errp = os.path.join(jd, f"{unit}.{token}.err")
    worker_argv = [PYTHON, SELF, "_service-exec", sf]
    prefix = _exec_prefix(scope, uid, spec)
    errf = open(errp, "wb")
    try:
        worker = subprocess.Popen(prefix + worker_argv, stdin=subprocess.DEVNULL,
                                  stdout=errf, stderr=subprocess.STDOUT,
                                  start_new_session=True, close_fds=True)
    except OSError as e:
        errf.close()
        try:
            os.unlink(sf)
        except OSError:
            pass
        return None, None, str(e)
    errf.close()
    if timeout is None:
        timeout = 45.0 if wait_oneshot else 10.0
    deadline = time.monotonic() + timeout
    result = 1
    while time.monotonic() < deadline:
        st = load_state(scope, uid)
        rec = st.get("units", {}).get(unit)
        if not rec or rec.get("token") != token:
            result = 1
            break
        phase = rec.get("phase")
        if wait_oneshot:
            if phase in ("inactive", "failed", "active") and rec.get("start_done"):
                rc = rec.get("exit_code")
                result = int(rc) if isinstance(rc, int) else (0 if phase != "failed" else 1)
                # Clean up collect=yes oneshot records after reading the result.
                if rec.get("collect"):
                    with state_lock(scope, uid):
                        s2 = load_state(scope, uid)
                        r2 = s2.get("units", {}).get(unit)
                        if r2 and r2.get("token") == token:
                            s2["units"].pop(unit, None)
                            save_state(s2, scope, uid)
                break
        else:
            if phase == "active":
                result = 0
                break
            if phase in ("failed", "inactive"):
                if wait_oneshot:
                    # a failing oneshot updates phase to failed with start_done
                    rc = rec.get("exit_code")
                    if rec.get("start_done") and isinstance(rc, int):
                        result = rc
                        break
                    # still finalising; keep waiting
                else:
                    result = int(rec.get("exit_code") or 1) if rec.get("spawn_error") else 0
                    break
        if worker.poll() is not None and phase in ("activating", None):
            try:
                err = open(errp, "r", encoding="utf-8", errors="replace").read().strip()
            except OSError:
                err = ""
            if err:
                eprint(err.splitlines()[-1])
            result = 1
            break
        time.sleep(0.03)
    else:
        eprint(f"Timed out waiting for {unit} to start")
        result = 1
    try:
        errf.close()
    except Exception:
        pass
    # best-effort cleanup of spec/error files
    for p in (sf, errp):
        try:
            os.unlink(p)
        except OSError:
            pass
    return worker, token, result


def run_service_exec(spec_path):
    try:
        with open(spec_path, "r", encoding="utf-8") as f:
            spec = json.load(f)
    except Exception as e:
        eprint(f"o3-systemd worker: cannot read spec: {e}")
        return 1
    try:
        os.unlink(spec_path)
    except OSError:
        pass
    scope = spec.get("scope", "system")
    uid = int(spec.get("uid", 0))
    run_uid = spec.get("run_uid")
    if run_uid is None:
        run_uid = 0 if scope == "system" else uid
    run_gid = spec.get("run_gid")
    if run_gid is None:
        run_gid = 0 if scope == "system" else uid_name_gid(run_uid)[1]
    unit = spec["unit"]
    token = spec["token"]
    argv = spec["argv"]
    env = spec.get("env") or {}
    cwd = spec.get("cwd") or "/"
    if cwd and not os.path.isdir(cwd):
        cwd = "/"
    typ = spec.get("type", "simple")
    restart_policy = spec.get("restart", "no")
    restart_sec = float(spec.get("restart_sec", 0.1) or 0.1)
    remain = bool(spec.get("remain_after_exit"))
    collect = bool(spec.get("collect"))
    stdout_null = bool(spec.get("stdout_null"))
    runtime_max = float(spec.get("runtime_max_sec", 0) or 0)
    ident = spec.get("log_identifier") or os.path.basename(argv[0])
    preexec = _drop_priv_fn(run_uid, run_gid) if (os.geteuid() == 0 and run_uid not in (0, None)) else None

    def update_rec(fn):
        with state_lock(scope, uid):
            st = load_state(scope, uid)
            rec = st.setdefault("units", {}).get(unit)
            if not rec or rec.get("token") != token:
                return False
            fn(rec, st)
            save_state(st, scope, uid)
            return True

    def append_log(msg, pid=os.getpid(), priority="6", transport="journal"):
        tags = journal_unit_tags(scope, unit)
        fields = {
            "MESSAGE": msg, "PRIORITY": priority, "SYSLOG_IDENTIFIER": ident,
            "_PID": str(pid), "_UID": str(run_uid), "_COMM": os.path.basename(argv[0]),
            "_EXE": argv[0], "_TRANSPORT": transport,
            "O3_UNIT_MSG": "1",
        }
        fields.update(tags)
        journal_append(scope, uid, fields)

    if not spec.get("silent", False):
        try:
            append_log(f"Starting {unit}...", priority="6")
        except Exception:
            pass

    loop_count = 0
    while True:
        loop_count += 1
        # stop requested while worker was starting?
        st = load_state(scope, uid)
        rec = st.get("units", {}).get(unit)
        if not rec or rec.get("token") != token:
            return 0
        proc = None
        spawn_err = None
        try:
            if stdout_null:
                proc = subprocess.Popen(argv, cwd=cwd, env=env, stdin=subprocess.DEVNULL,
                                        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                                        start_new_session=True, close_fds=True,
                                        preexec_fn=preexec)
            else:
                proc = subprocess.Popen(argv, cwd=cwd, env=env, stdin=subprocess.DEVNULL,
                                        stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                        start_new_session=True, close_fds=True,
                                        preexec_fn=preexec)
        except OSError as e:
            spawn_err = f"Failed to execute {argv[0]}: {e}"
            def fail_rec(r, s):
                r.update({"phase": "failed", "sub_state": "dead", "pid": 0, "starttime": None,
                          "spawn_error": spawn_err, "start_done": True, "result": "exec",
                          "exit_code": 1, "active_state": "failed"})
            update_rec(fail_rec)
            try:
                append_log(spawn_err, priority="3")
            except Exception:
                pass
            return 1
        pid = proc.pid
        starttime = get_starttime(pid) or 0
        invocation = uuid.uuid4().hex
        now_us = int(time.time() * 1e6)

        if typ in ("oneshot",):
            # Log output and wait for exit; mark active exited only with RemainAfterExit.
            if proc.stdout is not None:
                for raw in proc.stdout:
                    append_log(raw.decode("utf-8", "replace").rstrip("\r\n"), pid=pid, transport="stdout")
            rc = proc.wait()
            exit_code = rc if rc >= 0 else 128 + (-rc)
            def done_oneshot(r, s):
                r["start_done"] = True
                r["exit_code"] = exit_code
                r["pid"] = 0
                r["starttime"] = None
                if rc == 0 and remain:
                    r.update({"phase": "active", "active_state": "active", "sub_state": "exited",
                              "invocation": invocation, "active_since_us": now_us,
                              "result": "success"})
                elif rc == 0:
                    r.update({"phase": "inactive", "active_state": "inactive", "sub_state": "dead",
                              "result": "success"})
                else:
                    r.update({"phase": "failed", "active_state": "failed", "sub_state": "failed",
                              "result": "exit-code"})
            update_rec(done_oneshot)
            try:
                append_log(f"Finished {unit} (exit {exit_code})." if rc == 0 else f"{unit} failed with exit {exit_code}.",
                           priority="6" if rc == 0 else "3")
            except Exception:
                pass
            return 0 if rc == 0 else exit_code

        # Background service types.
        def active_rec(r, s):
            r.update({"phase": "active", "active_state": "active", "sub_state": "running",
                      "pid": pid, "pgid": pid, "starttime": starttime,
                      "invocation": invocation, "active_since_us": now_us,
                      "last_change_us": now_us, "start_done": True,
                      "result": "success", "spawn_error": None})
        if not update_rec(active_rec):
            try:
                os.killpg(pid, signal.SIGTERM)
            except OSError:
                pass
            try:
                proc.wait(timeout=1)
            except Exception:
                pass
            return 0

        timer = None
        if runtime_max > 0:
            def kill_later():
                try:
                    os.killpg(pid, signal.SIGTERM)
                    time.sleep(1)
                    if proc.poll() is None:
                        os.killpg(pid, signal.SIGKILL)
                except OSError:
                    pass
            timer = threading.Timer(runtime_max, kill_later)
            timer.daemon = True
            timer.start()

        def pump_out(stream, spid):
            try:
                for raw in stream:
                    append_log(raw.decode("utf-8", "replace").rstrip("\r\n"),
                               pid=spid, transport="stdout")
            except Exception:
                pass

        reader = None
        if proc.stdout is not None:
            reader = threading.Thread(target=pump_out, args=(proc.stdout, pid), daemon=True)
            reader.start()
        rc = proc.wait()
        if timer is not None:
            timer.cancel()
        if reader is not None:
            reader.join(timeout=0.4)
        exit_code = rc if rc >= 0 else 128 + (-rc)

        # Check whether stop was requested or token replaced.
        st = load_state(scope, uid)
        rec = st.get("units", {}).get(unit)
        if not rec or rec.get("token") != token or rec.get("phase") in ("inactive", "failed", "deactivating"):
            return 0

        restart = False
        if restart_policy in ("always",):
            restart = True
        elif restart_policy in ("on-failure", "on-abnormal", "on-abort") and rc != 0:
            restart = True
        elif restart_policy in ("on-success",) and rc == 0:
            restart = True
        if restart:
            try:
                append_log(f"{unit} exited (code {exit_code}), restarting in {restart_sec:g}s...", priority="4")
            except Exception:
                pass
            deadline = time.monotonic() + max(0.05, restart_sec)
            while time.monotonic() < deadline:
                st = load_state(scope, uid)
                rec = st.get("units", {}).get(unit)
                if not rec or rec.get("token") != token or rec.get("phase") in ("inactive", "failed"):
                    return 0
                time.sleep(min(0.1, max(0.01, deadline - time.monotonic())))
            continue

        def done_rec(r, s):
            r["pid"] = 0
            r["starttime"] = None
            r["exit_code"] = exit_code
            if rc == 0:
                r.update({"phase": "inactive", "active_state": "inactive", "sub_state": "dead",
                          "result": "success"})
            else:
                r.update({"phase": "failed", "active_state": "failed", "sub_state": "failed",
                          "result": "exit-code"})
            if collect and not remain and rc == 0:
                s.get("units", {}).pop(unit, None)
        update_rec(done_rec)
        try:
            append_log(f"{unit} exited (code {exit_code}).", priority="6" if rc == 0 else "3")
        except Exception:
            pass
        return 0


def cmd_systemd_run(args, prog_name="systemd-run"):
    # Omdrop context is routed by main() before this; this is generic.
    if "--version" in args:
        print(f"systemd {VERSION} (o3-systemd compat)")
        return 0
    if "-h" in args or "--help" in args:
        print("systemd-run [OPTIONS...] COMMAND [ARGS...]  (o3-systemd compatibility layer)")
        return 0
    opts = {
        "user": False, "system": False, "scope": False, "quiet": False,
        "unit": None, "description": None, "properties": {},
        "on_active": None, "on_calendar": None, "on_boot": None,
        "on_startup": None, "on_unit_active": None, "on_unit_inactive": None,
        "working_directory": None, "same_dir": False, "env": {},
        "uid": None, "gid": None, "nice": None, "collect": False,
        "wait": False, "no_block": False, "service_type": None,
        "on_calendar_extra": [], "remain": False, "shell": False,
        "pty": False, "pipe": False, "ignore_failure": False,
    }
    value_long = {
        "--unit": "unit", "--description": "description",
        "--slice": "slice", "--service-type": "service_type",
        "--uid": "uid", "--gid": "gid", "--nice": "nice",
        "--working-directory": "working_directory", "--setenv": "setenv",
        "--on-active": "on_active", "--on-calendar": "on_calendar",
        "--on-boot": "on_boot", "--on-startup": "on_startup",
        "--on-unit-active": "on_unit_active", "--on-unit-inactive": "on_unit_inactive",
        "--timer-property": "timer_property", "--property": "property",
        "--job-mode": "ignore", "--output": "ignore", "--json": "ignore",
        "--background": "ignore", "--host": "ignore", "--machine": "ignore",
        "--capsule": "ignore", "--root-directory": "ignore",
        "--path-property": "ignore", "--socket-property": "ignore",
        "--expand-environment": "ignore", "--drop-in": "ignore",
    }
    short_val = {"-u": "--unit", "-p": "--property", "-E": "--setenv",
                 "-H": "--host", "-M": "--machine", "-C": "--capsule"}
    cmd = []
    i = 0
    while i < len(args):
        a = args[i]
        if a == "--":
            cmd = args[i + 1:]
            break
        if not a.startswith("-") or a == "-":
            cmd = args[i:]
            break
        # long options with = value
        if a.startswith("--") and "=" in a:
            name, val = a.split("=", 1)
            i += 1
            if name in ("--user",):
                opts["user"] = val.lower() not in ("no", "false", "0")
            elif name == "--system":
                opts["system"] = True
            elif name == "--unit":
                opts["unit"] = val
            elif name == "--description":
                opts["description"] = val
            elif name == "--working-directory":
                opts["working_directory"] = val
            elif name == "--setenv":
                if "=" in val:
                    k, v = val.split("=", 1)
                    opts["env"][k] = v
                elif val in os.environ:
                    opts["env"][val] = os.environ[val]
            elif name == "--property":
                if "=" in val:
                    k, v = val.split("=", 1)
                    opts["properties"][k] = v
            elif name == "--on-active":
                opts["on_active"] = val
            elif name == "--on-calendar":
                if opts["on_calendar"] is None:
                    opts["on_calendar"] = val
                else:
                    opts["on_calendar_extra"].append(val)
            elif name == "--on-boot":
                opts["on_boot"] = val
            elif name == "--on-startup":
                opts["on_startup"] = val
            elif name == "--on-unit-active":
                opts["on_unit_active"] = val
            elif name == "--on-unit-inactive":
                opts["on_unit_inactive"] = val
            elif name == "--service-type":
                opts["service_type"] = val
            elif name == "--uid":
                opts["uid"] = val
            elif name == "--gid":
                opts["gid"] = val
            elif name == "--nice":
                opts["nice"] = val
            elif name == "--collect":
                opts["collect"] = val.lower() not in ("no", "false", "0")
            elif name == "--wait":
                opts["wait"] = val.lower() not in ("no", "false", "0")
            continue
        if a in ("--user",):
            opts["user"] = True; i += 1; continue
        if a in ("--system",):
            opts["system"] = True; i += 1; continue
        if a in ("--scope",):
            opts["scope"] = True; i += 1; continue
        if a in ("--quiet", "-q"):
            opts["quiet"] = True; i += 1; continue
        if a in ("--collect", "-G"):
            opts["collect"] = True; i += 1; continue
        if a in ("--wait",):
            opts["wait"] = True; i += 1; continue
        if a in ("--no-block", "--no-ask-password", "--no-pager", "-v", "--verbose",
                 "--ignore-failure", "--same-root-dir", "-R", "--slice-inherit",
                 "--pty", "-t", "--pty-late", "-T", "--pipe", "-P", "--shell", "-S",
                 "--remain-after-exit", "-r", "--send-sighup"):
            if a in ("--remain-after-exit", "-r"):
                opts["remain"] = True
            elif a in ("--pty", "-t"):
                opts["pty"] = True
            elif a in ("--pipe", "-P"):
                opts["pipe"] = True
            elif a in ("--shell", "-S"):
                opts["shell"] = True
            elif a == "--ignore-failure":
                opts["ignore_failure"] = True
            i += 1
            continue
        if a in ("-d", "--same-dir"):
            opts["same_dir"] = True; i += 1; continue
        # separate value options
        key = None
        if a in short_val:
            key = short_val[a]
        elif a in value_long:
            key = a
        if key:
            if i + 1 >= len(args):
                eprint(f"systemd-run: option {a} requires an argument")
                return 1
            val = args[i + 1]
            i += 2
            if key == "--unit":
                opts["unit"] = val
            elif key == "--description":
                opts["description"] = val
            elif key == "--working-directory":
                opts["working_directory"] = val
            elif key == "--setenv":
                if "=" in val:
                    k, v = val.split("=", 1)
                    opts["env"][k] = v
                elif val in os.environ:
                    opts["env"][val] = os.environ[val]
            elif key == "--property":
                if "=" in val:
                    k, v = val.split("=", 1)
                    opts["properties"][k] = v
            elif key == "--on-active":
                opts["on_active"] = val
            elif key == "--on-calendar":
                if opts["on_calendar"] is None:
                    opts["on_calendar"] = val
                else:
                    opts["on_calendar_extra"].append(val)
            elif key == "--on-boot":
                opts["on_boot"] = val
            elif key == "--on-startup":
                opts["on_startup"] = val
            elif key == "--on-unit-active":
                opts["on_unit_active"] = val
            elif key == "--on-unit-inactive":
                opts["on_unit_inactive"] = val
            elif key == "--service-type":
                opts["service_type"] = val
            elif key == "--uid":
                opts["uid"] = val
            elif key == "--gid":
                opts["gid"] = val
            elif key == "--nice":
                opts["nice"] = val
            continue
        if a.startswith("-") and len(a) > 2 and not a.startswith("--") and a[1] in "upE":
            # attached short value, e.g. -uNAME, -EKEY=VAL
            flag, val = a[:2], a[2:]
            i += 1
            if flag == "-u":
                opts["unit"] = val
            elif flag == "-E":
                if "=" in val:
                    k, v = val.split("=", 1)
                    opts["env"][k] = v
                elif val in os.environ:
                    opts["env"][val] = os.environ[val]
            elif flag == "-p":
                if "=" in val:
                    k, v = val.split("=", 1)
                    opts["properties"][k] = v
            continue
        # unknown option: skip it
        i += 1

    scope = "user" if opts["user"] else "system"
    uid = _default_user_uid() if scope == "user" else 0
    if not cmd and opts["shell"]:
        cmd = [os.environ.get("SHELL", "/bin/bash")]
    if not cmd:
        eprint("systemd-run: no command given")
        return 1

    # --scope: run command synchronously in caller's context.
    if opts["scope"]:
        env = os.environ.copy()
        for k, v in opts["env"].items():
            env[k] = v
        try:
            proc = subprocess.Popen(cmd, cwd=opts["working_directory"] if opts["working_directory"] else None,
                                    env=env)
            rc = proc.wait()
            return rc if rc >= 0 else 128 + (-rc)
        except OSError as e:
            eprint(f"systemd-run: {cmd[0]}: {e}")
            return 127 if getattr(e, "errno", None) == errno.ENOENT else 1

    timer_mode = any(opts[k] is not None for k in ("on_active", "on_calendar", "on_boot", "on_startup", "on_unit_active", "on_unit_inactive"))

    env = get_manager_env(scope, uid)
    if scope == "user" and opts["env"]:
        env.update(opts["env"])
    elif scope == "system" and opts["env"]:
        env.update(opts["env"])
    # Explicit --setenv overrides always; copy current variable if bare name.
    for k, v in opts["env"].items():
        env[k] = v
    def _safe_cwd():
        try:
            c = os.getcwd()
            if os.path.isdir(c):
                return c
        except OSError:
            pass
        return env.get("HOME") if os.path.isdir(env.get("HOME", "")) else "/"

    if opts["working_directory"]:
        cwd = opts["working_directory"]
    elif opts["same_dir"]:
        cwd = _safe_cwd()
    else:
        cwd = _safe_cwd()
    if not os.path.isdir(cwd):
        cwd = "/"
    run_uid = 0 if scope == "system" else uid
    run_gid = 0 if scope == "system" else uid_name_gid(uid)[1]
    if opts["uid"] is not None:
        try:
            run_uid = int(opts["uid"]) if str(opts["uid"]).isdigit() else pwd.getpwnam(opts["uid"]).pw_uid
        except KeyError:
            eprint(f"systemd-run: unknown user {opts['uid']}")
            return 1
    if opts["gid"] is not None:
        try:
            run_gid = int(opts["gid"]) if str(opts["gid"]).isdigit() else grp.getgrnam(opts["gid"]).gr_gid
        except KeyError:
            eprint(f"systemd-run: unknown group {opts['gid']}")
            return 1
    elif opts["uid"] is not None:
        run_gid = uid_name_gid(run_uid)[1]
    if run_uid != 0 and scope == "system":
        # system transient running as User; ensure HOME etc sane
        env.setdefault("HOME", uid_name_gid(run_uid)[2])
        env.setdefault("USER", uid_name_gid(run_uid)[0])
        env.setdefault("LOGNAME", uid_name_gid(run_uid)[0])

    props = dict(opts["properties"])
    typ = opts["service_type"] or props.get("Type", "simple")
    stdout_null = str(props.get("StandardOutput", "")).lower() in ("null", "none")
    runtime_max = parse_timespan_sec(props.get("RuntimeMaxSec")) or 0
    restart = props.get("Restart", "no")
    oom_policy = props.get("OOMPolicy", "stop")

    if timer_mode:
        timer_unit, service_unit = normalize_timer_unit(opts["unit"])
        if not VALID_UNIT_RE.match(timer_unit) or not VALID_UNIT_RE.match(service_unit):
            eprint(f"Invalid unit name: {timer_unit}")
            return 1
        deadline_info = compute_timer_deadline(opts)
        if deadline_info is None:
            eprint("systemd-run: failed to parse timer deadline")
            return 1
        deadline_wall, next_us = deadline_info
        token = uuid.uuid4().hex
        unit = timer_unit
        # check existing armed timer
        with state_lock(scope, uid):
            st = load_state(scope, uid)
            old = st.setdefault("timers", {}).get(timer_unit)
            if old and old.get("armed") and proc_alive(old.get("daemon_pid"), old.get("daemon_starttime")):
                eprint(f"Failed to start transient timer unit: Unit {timer_unit} already exists.")
                return 1
            entry = {
                "unit": timer_unit, "service_unit": service_unit, "armed": True,
                "fired": False, "deadline_wall": deadline_wall, "next_us": next_us,
                "daemon_pid": None, "daemon_starttime": None, "token": token,
                "command": list(cmd), "env": env, "cwd": cwd,
                "run_uid": run_uid, "run_gid": run_gid, "type": typ,
                "collect": bool(opts["collect"]), "transient": True,
                "props": props, "stdout_null": stdout_null,
                "runtime_max_sec": runtime_max, "restart": restart,
                "description": opts["description"] or f"Transient timer {timer_unit}",
                "last_us": 0,
            }
            st["timers"][timer_unit] = entry
            save_state(st, scope, uid)
        # If deadline already passed for @epoch, leave armed=false inactive.
        if next_us is not None and next_us <= int(time.time() * 1e6):
            with state_lock(scope, uid):
                st = load_state(scope, uid)
                ent = st["timers"].get(timer_unit)
                if ent and ent.get("token") == token:
                    ent["armed"] = False
                    ent["fired"] = True
                    ent["next_us"] = 0
                    if ent.get("collect"):
                        st["timers"].pop(timer_unit, None)
                    save_state(st, scope, uid)
            return 0
        # spawn timer daemon
        jd = _append_job_path(scope, uid)
        errp = os.path.join(jd, f"timer-{timer_unit}-{token}.log")
        env_d = {k: str(v) for k, v in env.items()}
        env_d.pop("O3_OMDROP_LAUNCH", None)
        if TEST_ROOT:
            env_d["O3_SYSTEMD_TEST_ROOT"] = TEST_ROOT
        with open(errp, "ab") as lf:
            try:
                dproc = subprocess.Popen(
                    [PYTHON, SELF, "_timer-daemon", scope, str(uid), timer_unit, token],
                    stdin=subprocess.DEVNULL, stdout=lf, stderr=subprocess.STDOUT,
                    start_new_session=True, close_fds=True, env=env_d)
            except OSError as e:
                eprint(f"Failed to start transient timer unit: {e}")
                return 1
        dst = get_starttime(dproc.pid) or 0
        with state_lock(scope, uid):
            st = load_state(scope, uid)
            ent = st["timers"].get(timer_unit)
            if ent and ent.get("token") == token:
                ent["daemon_pid"] = dproc.pid
                ent["daemon_starttime"] = dst
                save_state(st, scope, uid)
        if not opts["quiet"]:
            print(f"Running timer as unit: {timer_unit}")
        return 0

    # Transient service (non-timer)
    unit = opts["unit"]
    if unit:
        if unit.endswith(".timer"):
            unit = unit[:-6] + ".service"
        elif not unit.endswith(".service"):
            unit += ".service"
    else:
        unit = f"run-{os.getpid()}-{uuid.uuid4().hex[:8]}.service"
    if not VALID_UNIT_RE.match(unit):
        eprint(f"Invalid unit name: {unit}")
        return 1
    token = uuid.uuid4().hex
    now_us = int(time.time() * 1e6)
    # Refuse if active existing
    with state_lock(scope, uid):
        st = load_state(scope, uid)
        rec = st.get("units", {}).get(unit)
        if rec and rec.get("phase") in ("active", "activating") and proc_alive(rec.get("pid"), rec.get("starttime")):
            eprint(f"Failed to start transient service unit: Unit {unit} already exists.")
            return 1
        st["units"][unit] = {
            "unit": unit, "scope": scope, "phase": "activating", "active_state": "activating",
            "sub_state": "start", "pid": 0, "starttime": None, "pgid": None,
            "token": token, "invocation": "", "active_since_us": None,
            "last_change_us": now_us, "command": list(cmd), "working_directory": cwd,
            "unit_file": None, "transient": True, "collect": bool(opts["collect"]),
            "description": opts["description"] or f"Transient service {unit}",
            "properties": {"Type": typ, "OOMPolicy": oom_policy, **props},
            "source": "transient", "start_done": False,
        }
        save_state(st, scope, uid)
    spec = {
        "unit": unit, "scope": scope, "uid": uid, "run_uid": run_uid, "run_gid": run_gid,
        "argv": list(cmd), "env": env, "cwd": cwd, "type": typ,
        "restart": restart, "restart_sec": parse_timespan_sec(props.get("RestartSec")) or 0.1,
        "remain_after_exit": bool(opts["remain"]) or props.get("RemainAfterExit", "").lower() in ("yes", "true", "1"),
        "collect": bool(opts["collect"]), "token": token,
        "stdout_null": stdout_null, "runtime_max_sec": runtime_max,
        "log_identifier": os.path.basename(cmd[0]), "transient": True,
        "properties": props,
    }
    # --wait: force oneshot semantics so _spawn_worker_and_wait records exit_code.
    if opts["wait"]:
        spec["type"] = "oneshot" if not opts["service_type"] else typ
        spec["remain_after_exit"] = False
    if opts["wait"] or typ == "oneshot":
        _w, _t, rc = _spawn_worker_and_wait(spec, token=token,
                                            wait_oneshot=True,
                                            timeout=3600 if opts["wait"] else 60)
        if opts["wait"] and spec.get("collect"):
            with state_lock(scope, uid):
                st2 = load_state(scope, uid)
                r2 = st2.get("units", {}).get(unit)
                if r2 and r2.get("token") == token:
                    st2["units"].pop(unit, None)
                    save_state(st2, scope, uid)
        return int(rc) if isinstance(rc, int) else 0
    _w, _t, rc = _spawn_worker_and_wait(spec, token=token, wait_oneshot=False, timeout=10)
    if rc != 0:
        return int(rc) if isinstance(rc, int) else 1
    if not opts["quiet"]:
        print(f"Running as unit: {unit}")
    return 0


def normalize_timer_unit(unit):
    if not unit:
        base = f"run-{os.getpid()}-{uuid.uuid4().hex[:8]}"
        return base + ".timer", base + ".service"
    if unit.endswith(".timer"):
        return unit, unit[:-6] + ".service"
    if unit.endswith(".service"):
        return unit[:-8] + ".timer", unit
    return unit + ".timer", unit + ".service"


def compute_timer_deadline(opts):
    now_wall = time.time()
    candidates = []
    if opts.get("on_active") is not None:
        sec = parse_timespan_sec(opts["on_active"])
        if sec is None:
            return None
        candidates.append(now_wall + sec)
    for k in ("on_boot", "on_startup", "on_unit_active", "on_unit_inactive"):
        if opts.get(k) is not None:
            sec = parse_timespan_sec(opts[k])
            if sec is None:
                return None
            candidates.append(now_wall + sec)
    if opts.get("on_calendar") is not None:
        specs = [opts["on_calendar"]] + list(opts.get("on_calendar_extra") or [])
        for spec in specs:
            t = parse_calendar_epoch(spec)
            if t is None:
                return None
            candidates.append(t)
    if not candidates:
        return None
    ts = min(candidates)
    return ts, int(ts * 1e6)


def parse_calendar_epoch(spec):
    spec = spec.strip()
    if re.match(r"^@-?[0-9]+(\.[0-9]+)?$", spec):
        try:
            return float(spec[1:])
        except ValueError:
            return None
    try:
        r = subprocess.run(["/usr/bin/systemd-analyze", "calendar", "--iterations=1", spec],
                           capture_output=True, text=True, timeout=10)
    except Exception:
        return None
    if r.returncode != 0:
        return None
    out = r.stdout
    if "Next elapse: never" in out or "Next elapse: n/a" in out:
        return None
    m = re.search(r"\(in UTC\):\s*(.+)", out)
    date_str = None
    if m:
        date_str = m.group(1).strip()
    else:
        m = re.search(r"Next elapse:\s*(.+)", out)
        if m and "never" not in m.group(1):
            date_str = m.group(1).strip()
    if not date_str:
        return None
    try:
        d = subprocess.run(["/bin/date", "-d", date_str, "+%s.%6N"],
                           capture_output=True, text=True, timeout=5,
                           env={**os.environ, "LC_ALL": "C"})
        if d.returncode == 0:
            return float(d.stdout.strip())
    except Exception:
        pass
    return None


def timer_daemon(scope, uid_s, timer_unit, token):
    uid = int(uid_s)
    while True:
        st = load_state(scope, uid)
        t = st.get("timers", {}).get(timer_unit)
        if not t or t.get("token") != token or not t.get("armed"):
            return 0
        deadline = float(t.get("deadline_wall") or 0)
        now = time.time()
        if now >= deadline:
            break
        time.sleep(min(max(deadline - now, 0.01), 0.25))
    fired = None
    with state_lock(scope, uid):
        st = load_state(scope, uid)
        t = st.get("timers", {}).get(timer_unit)
        if not t or t.get("token") != token or not t.get("armed"):
            return 0
        fired = dict(t)
        t["armed"] = False
        t["fired"] = True
        t["next_us"] = 0
        t["last_us"] = int(time.time() * 1e6)
        t["daemon_pid"] = None
        t["daemon_starttime"] = None
        t["token"] = None
        if t.get("collect"):
            # keep the record long enough to locate the target below, then remove
            pass
        save_state(st, scope, uid)
    service_unit = fired.get("service_unit") or (timer_unit[:-6] + ".service")
    # Evaluate unit file timer if this was not a transient systemd-run timer
    if fired.get("transient") and fired.get("command"):
        cmd = fired["command"]
        env = fired.get("env") or get_manager_env(scope, uid)
        cwd = fired.get("cwd") or "/"
        run_uid = int(fired.get("run_uid", uid))
        run_gid = int(fired.get("run_gid", uid_name_gid(run_uid)[1]))
        now_us = int(time.time() * 1e6)
        token2 = uuid.uuid4().hex
        collect = bool(fired.get("collect"))
        with state_lock(scope, uid):
            st = load_state(scope, uid)
            st["units"][service_unit] = {
                "unit": service_unit, "scope": scope, "phase": "activating",
                "active_state": "activating", "sub_state": "start",
                "pid": 0, "starttime": None, "pgid": None, "token": token2,
                "invocation": "", "active_since_us": None, "last_change_us": now_us,
                "command": list(cmd), "working_directory": cwd, "unit_file": None,
                "transient": True, "collect": collect,
                "description": fired.get("description") or f"Transient service {service_unit}",
                "properties": fired.get("props") or {}, "source": "transient",
                "start_done": False,
            }
            save_state(st, scope, uid)
        spec = {
            "unit": service_unit, "scope": scope, "uid": uid,
            "run_uid": run_uid, "run_gid": run_gid, "argv": list(cmd),
            "env": env, "cwd": cwd, "type": fired.get("type", "simple"),
            "restart": fired.get("restart", "no"),
            "restart_sec": 0.1,
            "remain_after_exit": False, "collect": collect, "token": token2,
            "stdout_null": bool(fired.get("stdout_null")),
            "runtime_max_sec": float(fired.get("runtime_max_sec") or 0),
            "log_identifier": os.path.basename(cmd[0]), "transient": True,
            "silent": True,
        }
        # Spawn worker without blocking the timer daemon on oneshot long runs
        _spawn_worker_and_wait_internal_async(spec, token2)
        if collect:
            with state_lock(scope, uid):
                st = load_state(scope, uid)
                st.get("timers", {}).pop(timer_unit, None)
                save_state(st, scope, uid)
        return 0
    # Unit-file timer: start the target service unit now.
    if collect:
        with state_lock(scope, uid):
            st = load_state(scope, uid)
            st.get("timers", {}).pop(timer_unit, None)
            save_state(st, scope, uid)
    # timer daemon is running as manager scope user; start unit file service
    try:
        start_unit(service_unit, scope, uid, opts={"quiet": True}, from_timer=True)
    except Exception as e:
        eprint(f"timer {timer_unit}: failed to start {service_unit}: {e}")
    return 0


def _spawn_worker_and_wait_internal_async(spec, token):
    # Start the worker detached; do not wait (used by timer daemon).
    scope = spec["scope"]
    uid = int(spec["uid"])
    unit = spec["unit"]
    jd = _append_job_path(scope, uid)
    sf = os.path.join(jd, f"{unit}.{token}.json")
    with open(sf + ".tmp", "w", encoding="utf-8") as f:
        json.dump(spec, f, separators=(",", ":"), ensure_ascii=False)
    os.chmod(sf + ".tmp", 0o600)
    if scope == "user" and os.geteuid() == 0:
        _chown_if_root(sf + ".tmp", uid, scope)
    os.replace(sf + ".tmp", sf)
    errp = os.path.join(jd, f"{unit}.{token}.err")
    prefix = _exec_prefix(scope, uid, spec)
    with open(errp, "wb") as errf:
        try:
            subprocess.Popen(prefix + [PYTHON, SELF, "_service-exec", sf],
                             stdin=subprocess.DEVNULL, stdout=errf,
                             stderr=subprocess.STDOUT, start_new_session=True,
                             close_fds=True)
        except OSError as e:
            eprint(f"systemd timer worker failed: {e}")


# More functions are appended below (unit start/stop, systemctl, loginctl,
# timedatectl/hostnamectl/localectl, pkexec, uwsm, login1 daemon, main).


# -------------------- live process adoption & unit state --------------------

SOCKET_DAEMON_MAP = {
    "pipewire.socket": "pipewire.service",
    "pipewire-pulse.socket": "pipewire-pulse.service",
    "gnome-keyring-daemon.socket": "gnome-keyring-daemon.service",
    "gcr-ssh-agent.socket": "gcr-ssh-agent.service",
}

SYSTEM_PROTECTED_UNITS = {
    "NetworkManager.service", "wpa_supplicant.service", "sshd.service",
    "seatd.service", "upower.service", "polkit.service", "udisks2.service",
    "rustdesk.service", "owlyd.service", "systemd-udevd.service",
    "systemd-logind.service", "dbus.service", "dbus-broker.service",
}
USER_PROTECTED_UNITS = {
    "pipewire.service", "pipewire-pulse.service", "wireplumber.service",
    "xdg-desktop-portal.service", "xdg-desktop-portal-hyprland.service",
    "xdg-desktop-portal-gtk.service", "xdg-document-portal.service",
    "xdg-permission-store.service", "omarchy-fcitx5.service",
    "at-spi-dbus-bus.service", "gnome-keyring-daemon.service",
    "dconf.service", "gvfs-daemon.service",
}


def _is_protected_unit(unit, scope):
    if scope == "system":
        return unit in SYSTEM_PROTECTED_UNITS
    return unit in USER_PROTECTED_UNITS


def _is_protected_restart(unit, scope):
    # Core session/system plumbing must not be restarted piecemeal through
    # systemctl; user apps/helpers (portals, fcitx5, crash-watch, cameras,
    # timers, transient units) may be freely restarted.
    if scope == "system":
        return True
    return unit in {
        "pipewire.service", "pipewire-pulse.service", "wireplumber.service",
        "dbus.service", "dbus-broker.service", "dbus.socket",
    }


def _adopted_procs(unit, scope, uid, procs):
    matcher = UNIT_PROC_MATCHERS.get(unit)
    if not matcher:
        return []
    out = []
    for p in procs:
        if scope == "user":
            if p.get("uid") != uid:
                continue
        else:
            if p.get("uid") == uid and unit not in ("rustdesk.service", "sshd.service"):
                # system units should not adopt user processes (e.g. root's user daemons)
                pass
        try:
            if matcher(p):
                out.append(p)
        except Exception:
            pass
    out.sort(key=lambda p: p["pid"])
    return out


def _derived_active(unit, scope, uid, procs):
    """Return (pid, starttime) for a live unit when not managed by state."""
    if unit in SOCKET_DAEMON_MAP:
        target = SOCKET_DAEMON_MAP[unit]
        ps = _adopted_procs(target, scope, uid, procs)
        if ps:
            return ps[0]["pid"], ps[0]["starttime"]
        if unit == "gcr-ssh-agent.socket":
            return None
        return None
    if unit in UNIT_PROC_MATCHERS:
        ps = _adopted_procs(unit, scope, uid, procs)
        if ps:
            return ps[0]["pid"], ps[0]["starttime"]
        return None
    if scope == "user":
        live = has_live_session(uid, procs)
        if unit in ("graphical-session.target", "graphical-session-pre.target",
                    "default.target", "basic.target", "sockets.target",
                    "hyprland-session.target", "wayland-session-waitenv.service",
                    "wayland-session-xdg-autostart@hyprland.desktop.target",
                    "xdg-desktop-autostart.target",
                    "wayland-session@hyprland.desktop.target"):
            if live:
                return 0, 0
        if unit in ("dbus.service", "dbus.socket", "dbus-broker.service"):
            env = find_session_env(uid, procs)
            addr = env.get("DBUS_SESSION_BUS_ADDRESS", "")
            if addr.startswith("unix:path="):
                path = addr[len("unix:path="):].split(",")[0]
                if os.path.exists(path):
                    return 0, 0
            return None
    else:
        if unit in ("multi-user.target", "basic.target", "default.target",
                    "sysinit.target", "sockets.target", "systemd-udevd.service"):
            return 0, 0
        if unit in ("dbus.service", "dbus.socket", "dbus-broker.service"):
            if os.path.exists("/run/dbus/system_bus_socket"):
                return 0, 0
        if unit == "local-fs.target":
            return 0, 0
    return None


def effective_units(scope, uid, st=None, procs=None):
    """Return (units_dict, procs) where each unit dict has effective phase/pid."""
    if st is None:
        st = load_state(scope, uid)
    if procs is None:
        procs = scan_procs()
    units = {}
    for name, rec in (st.get("units") or {}).items():
        if not isinstance(rec, dict):
            continue
        eff = dict(rec)
        phase = eff.get("phase", "inactive")
        pid = eff.get("pid")
        stt = eff.get("starttime")
        if phase in ("active", "activating", "deactivating"):
            if pid and pid > 0:
                if not proc_alive(pid, stt):
                    # worker may not have updated yet; detect dead.
                    if phase == "activating" and not eff.get("start_done"):
                        eff["active_state"] = "activating"
                    elif eff.get("result") == "failed":
                        eff["phase"] = "failed"
                        eff["active_state"] = "failed"
                        eff["sub_state"] = "failed"
                        eff["pid"] = 0
                        eff["starttime"] = None
                    else:
                        eff["phase"] = "inactive"
                        eff["active_state"] = "inactive"
                        eff["sub_state"] = "dead"
                        eff["pid"] = 0
                        eff["starttime"] = None
                else:
                    eff["active_state"] = "active" if phase == "active" else phase
        elif phase == "failed":
            eff["active_state"] = "failed"
        elif phase == "inactive":
            eff["active_state"] = "inactive"
        else:
            eff["active_state"] = "inactive"
        if phase == "activating" and not eff.get("start_done"):
            eff["active_state"] = "activating"
        units[name] = eff
    # derived live units not in state or state not live
    derived_names = set(UNIT_PROC_MATCHERS) | set(SOCKET_DAEMON_MAP)
    if scope == "user":
        derived_names |= {
            "graphical-session.target", "graphical-session-pre.target",
            "default.target", "basic.target", "sockets.target",
            "hyprland-session.target", "wayland-session-waitenv.service",
            "wayland-session@hyprland.desktop.target",
            "wayland-session-xdg-autostart@hyprland.desktop.target",
            "xdg-desktop-autostart.target", "dbus.service", "dbus.socket",
            "dbus-broker.service",
        }
    else:
        derived_names |= {
            "multi-user.target", "basic.target", "default.target",
            "sysinit.target", "sockets.target", "systemd-udevd.service",
            "dbus.service", "dbus.socket", "dbus-broker.service",
            "local-fs.target",
        }
    for name in sorted(derived_names):
        cur = units.get(name)
        if cur and cur.get("phase") in ("active", "activating"):
            continue
        live = _derived_active(name, scope, uid, procs)
        if live:
            pid, starttime = live
            now_us = int(time.time() * 1e6)
            enter_epoch = proc_start_epoch(pid, starttime) if pid and starttime else time.time()
            inv = hashlib.md5(f"{name}:{pid}:{starttime}".encode()).hexdigest() if pid else hashlib.md5(f"{name}:target".encode()).hexdigest()
            rec = dict(cur or {})
            rec.update({
                "unit": name, "scope": scope, "phase": "active",
                "active_state": "active", "sub_state": "running" if pid else "active",
                "pid": pid or 0, "starttime": starttime, "pgid": pid,
                "invocation": rec.get("invocation") or inv,
                "active_since_us": int(enter_epoch * 1e6) if enter_epoch else now_us,
                "last_change_us": int(enter_epoch * 1e6) if enter_epoch else now_us,
                "source": rec.get("source") or "adopted",
                "transient": rec.get("transient", False),
                "unit_file": rec.get("unit_file"),
                "description": rec.get("description", ""),
                "properties": rec.get("properties", {}),
            })
            units[name] = rec
    # Also expose armed timers as active units so is-active/show/list-units work.
    for name, ent in (st.get("timers") or {}).items():
        if not isinstance(ent, dict):
            continue
        armed = bool(ent.get("armed"))
        if armed and ent.get("event_only"):
            live = True
        else:
            live = armed and (ent.get("event_only") or proc_alive(ent.get("daemon_pid"), ent.get("daemon_starttime")))
        if not live:
            continue
        cur = units.get(name)
        if cur and cur.get("phase") == "active":
            continue
        rec = dict(cur or {})
        next_us = int(ent.get("next_us") or 0)
        deadline_wall = ent.get("deadline_wall")
        since_us = int((deadline_wall - 86400) * 1e6) if deadline_wall else int(time.time() * 1e6)
        rec.update({
            "unit": name, "scope": scope, "phase": "active",
            "active_state": "active", "sub_state": "waiting",
            "pid": 0, "starttime": None, "pgid": None,
            "invocation": rec.get("invocation") or hashlib.md5(f"{name}:{ent.get('daemon_pid')}:{ent.get('token')}".encode()).hexdigest(),
            "active_since_us": since_us, "last_change_us": since_us,
            "source": "timer", "transient": ent.get("transient", False),
            "unit_file": ent.get("unit_file"),
            "description": ent.get("description", ""),
            "properties": rec.get("properties", {}),
            "timer_service": ent.get("service_unit") or (name[:-6] + ".service" if name.endswith(".timer") else name + ".service"),
        })
        units[name] = rec
    return units, procs


def unit_effective_state(unit, scope, uid, st=None, procs=None):
    units, procs = effective_units(scope, uid, st, procs)
    rec = units.get(unit)
    fstate, path = find_unit_file(unit, scope, uid)
    if rec:
        phase = rec.get("active_state", "inactive")
        if phase == "failed":
            return "failed", rec
        if phase in ("active", "activating", "deactivating"):
            return phase, rec
    if fstate == "masked":
        return "masked", rec
    if not path and not rec:
        return "not-found", rec
    return "inactive", rec or {"unit": unit, "scope": scope, "phase": "inactive",
                               "active_state": "inactive", "sub_state": "dead",
                               "pid": 0, "starttime": None}


# -------------------- unit operations --------------------

def _omdrop_route(args):
    if TEST_ROOT:
        return False
    return os.path.exists(LEGACY_OMDROP)


def _legacy_omdrop(mode, *args):
    argv = [PYTHON, LEGACY_OMDROP, mode] + list(args)
    try:
        os.execv(PYTHON, argv)
    except OSError:
        pass


def _is_omdrop_unit(unit):
    return bool(unit and OMDROP_UNIT_RE.match(unit))


def _enabled_symlinks(unit, scope, uid, global_only=False):
    """Return list of existing symlink paths enabling unit."""
    found = []
    dirs = []
    if scope == "user":
        if global_only:
            dirs.append("/etc/systemd/user")
        else:
            dirs.append(config_dir("user", uid))
            dirs.append("/etc/systemd/user")
            dirs.append("/usr/lib/systemd/user")
    else:
        dirs.append("/etc/systemd/system")
        dirs.append("/usr/lib/systemd/system")
    upath = None
    for d in dirs:
        for root, subdirs, files in os.walk(d):
            depth = root[len(d):].count(os.sep)
            if depth > 1:
                subdirs[:] = []
                continue
            for f in files:
                p = os.path.join(root, f)
                try:
                    if os.path.islink(p) and os.path.realpath(p).endswith("/" + unit):
                        found.append(p)
                except OSError:
                    pass
    return found


def _is_enabled(unit, scope, uid, global_only=False, st=None):
    if unit in (st or {}).get("enabled", {}):
        ent = st["enabled"][unit]
        if ent == "enabled" or ent == "runtime":
            if unit in (st or {}).get("enabled", {}) and not _enabled_symlinks(unit, scope, uid, global_only):
                # state may have been cleared by disable
                pass
            return "enabled"
    if st and st.get("masks", {}).get(unit) == "runtime":
        return "masked"
    fstate, path = find_unit_file(unit, scope, uid, global_only)
    if fstate == "masked":
        return "masked"
    if _enabled_symlinks(unit, scope, uid, global_only):
        return "enabled"
    if path:
        ud = load_unit(unit, scope, uid, global_only)
        inst = ud.get("install", {})
        if inst.get("wanted_by") or inst.get("required_by") or inst.get("alias"):
            return "disabled"
        return "static"
    if st and unit in st.get("enabled", {}):
        return st["enabled"][unit]
    return "not-found"


def enable_unit(unit, scope, uid, runtime=False, global_only=False, force=False):
    if _is_omdrop_unit(unit) and os.path.exists(LEGACY_OMDROP):
        return None  # signal legacy in caller
    unit = normalize_unit(unit)
    if scope == "user":
        if global_only:
            base = "/etc/systemd/user"
            target_uid = 0
        else:
            base = config_dir("user", uid)
            target_uid = uid
    else:
        base = "/etc/systemd/system"
        target_uid = 0
    if scope == "system" or global_only:
        # system/global changes need root; if not root can't write. Record state anyway.
        can_write = os.geteuid() == 0
    else:
        can_write = True
    fstate, path = find_unit_file(unit, scope, uid, global_only)
    if fstate == "masked":
        eprint(f"Failed to enable unit: Unit file {unit} is masked.")
        return 1
    ud = load_unit(unit, scope, uid, global_only) if path else {"install": {"wanted_by": [], "required_by": [], "also": []}}
    inst = ud.get("install", {})
    targets = inst.get("wanted_by", []) + inst.get("required_by", [])
    if not targets and not inst.get("also"):
        # static unit: real enable reports "unit has no install info" rc1 unless already enabled?
        if not path:
            eprint(f"Failed to enable unit: Unit file {unit} does not exist.")
            return 1
        print(f"Unit {unit} has no installation config (static).")
        return 0
    link_target = path or f"/usr/lib/systemd/{'user' if scope == 'user' else 'system'}/{unit}"
    created = []
    for tgt in targets:
        wd = os.path.join(base, tgt + ".wants" if tgt in inst.get("wanted_by", []) else tgt + ".requires")
        linkp = os.path.join(wd, unit)
        created.append(linkp)
        if not can_write:
            continue
        try:
            os.makedirs(wd, exist_ok=True)
            if os.path.islink(linkp) or os.path.exists(linkp):
                try:
                    os.unlink(linkp)
                except OSError:
                    pass
            os.symlink(link_target, linkp)
            if scope == "user" and not global_only and os.geteuid() == 0:
                _chown_if_root(wd, uid, scope)
                try:
                    os.lchown(linkp, int(uid), uid_name_gid(uid)[1])
                except OSError:
                    pass
        except OSError as e:
            eprint(f"Failed to enable unit {unit}: {e}")
            return 1
    # Also= units
    for also in inst.get("also", []):
        if also and also != unit:
            enable_unit(also, scope, uid, runtime=runtime, global_only=global_only, force=force)
    with state_lock(scope, uid):
        st = load_state(scope, uid)
        st.setdefault("enabled", {})[unit] = "runtime" if runtime else "enabled"
        save_state(st, scope, uid)
    return 0


def disable_unit(unit, scope, uid, global_only=False):
    unit = normalize_unit(unit)
    st = load_state(scope, uid)
    # remove symlinks in user config / etc (not system /usr/lib package links)
    dirs = ["/etc/systemd/user" if scope == "user" else "/etc/systemd/system"]
    if scope == "user" and not global_only:
        dirs.insert(0, config_dir("user", uid))
    removed = False
    for d in dirs:
        for root, subdirs, files in os.walk(d):
            depth = root[len(d):].count(os.sep)
            if depth > 1:
                subdirs[:] = []
                continue
            for f in files:
                p = os.path.join(root, f)
                try:
                    if os.path.islink(p) and os.path.realpath(p).endswith("/" + unit):
                        os.unlink(p)
                        removed = True
                except OSError:
                    pass
    fstate, path = find_unit_file(unit, scope, uid)
    if not path and not removed and unit not in st.get("enabled", {}):
        eprint(f"Failed to disable unit: Unit file {unit} does not exist.")
        return 1
    with state_lock(scope, uid):
        st = load_state(scope, uid)
        st.get("enabled", {}).pop(unit, None)
        save_state(st, scope, uid)
    return 0


def mask_unit(unit, scope, uid, runtime=False):
    unit = normalize_unit(unit)
    if runtime:
        with state_lock(scope, uid):
            st = load_state(scope, uid)
            st.setdefault("masks", {})[unit] = "runtime"
            save_state(st, scope, uid)
        # also stop if active? real mask does not stop without --now
        return 0
    base = config_dir("user", uid) if scope == "user" else "/etc/systemd/system"
    p = os.path.join(base, unit)
    try:
        os.makedirs(base, exist_ok=True)
        if os.path.lexists(p):
            os.unlink(p)
        os.symlink("/dev/null", p)
    except OSError as e:
        eprint(f"Failed to mask unit {unit}: {e}")
        return 1
    return 0


def unmask_unit(unit, scope, uid, runtime=False):
    unit = normalize_unit(unit)
    with state_lock(scope, uid):
        st = load_state(scope, uid)
        st.get("masks", {}).pop(unit, None)
        save_state(st, scope, uid)
    base = config_dir("user", uid) if scope == "user" else "/etc/systemd/system"
    p = os.path.join(base, unit)
    try:
        if os.path.islink(p) and os.path.realpath(p) == "/dev/null":
            os.unlink(p)
    except OSError:
        pass
    return 0


def reset_failed(unit, scope, uid):
    with state_lock(scope, uid):
        st = load_state(scope, uid)
        changed = False
        if unit:
            rec = st.get("units", {}).get(unit)
            if rec and rec.get("active_state") == "failed":
                st["units"].pop(unit, None)
                changed = True
        else:
            for k in list(st.get("units", {})):
                if st["units"][k].get("active_state") == "failed":
                    st["units"].pop(k, None)
                    changed = True
        if changed:
            save_state(st, scope, uid)
    return 0


def _wait_for_active(unit, scope, uid, expect_pid=None, timeout=8.0):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        st = load_state(scope, uid)
        rec = st.get("units", {}).get(unit)
        if rec:
            phase = rec.get("phase")
            if phase == "active":
                pid = rec.get("pid")
                if not expect_pid or pid != expect_pid:
                    if proc_alive(pid, rec.get("starttime")):
                        return True, rec
            if phase in ("failed", "inactive") and rec.get("start_done"):
                return False, rec
        time.sleep(0.03)
    return False, None


def _collect_unit_pids(unit, scope, uid, procs):
    pids = []
    matcher = UNIT_PROC_MATCHERS.get(unit)
    if matcher:
        for p in _adopted_procs(unit, scope, uid, procs):
            if p["pid"] != os.getpid():
                pids.append((p["pid"], p["starttime"]))
    return pids


def _send_prepare_for_sleep(value):
    # Notify login1 daemon (if running) to emit PrepareForSleep to listeners.
    try:
        import dbus
        bus = dbus.SystemBus()
        obj = bus.get_object("org.freedesktop.login1", "/org/freedesktop/login1")
        iface = dbus.Interface(obj, "org.freedesktop.login1.Manager")
        iface.EmitSleepSignal(dbus.Boolean(bool(value)))
    except Exception:
        pass


def stop_unit(unit, scope, uid, opts=None, from_restart=False):
    opts = opts or {}
    unit = normalize_unit(unit)
    if _is_omdrop_unit(unit) and os.path.exists(LEGACY_OMDROP):
        return None
    if _is_protected_restart(unit, scope):
        # infrastructure / host bridge: never stop or restart from systemctl
        return 0
    if unit.endswith(".timer"):
        stop_timer_unit(unit, scope, uid)
        return 0
    if unit.endswith(".socket"):
        with state_lock(scope, uid):
            st = load_state(scope, uid)
            st.get("units", {}).pop(unit, None)
            save_state(st, scope, uid)
        return 0
    st = load_state(scope, uid)
    rec = st.get("units", {}).get(unit)
    timeout = 5.0
    if rec:
        ud = load_unit(unit, scope, uid) if rec.get("unit_file") else None
        if ud:
            timeout = ud.get("timeout_stop_sec", 5.0)
    procs = scan_procs()
    killed = []
    # Managed PID first (including process group if our worker/service started it)
    if rec and rec.get("pid"):
        pid = rec["pid"]
        stt = rec.get("starttime")
        if proc_alive(pid, stt):
            terminate_pid(pid, stt, group=True, timeout=timeout)
            killed.append(pid)
    # Adopted processes matching this unit
    for pid, stt in _collect_unit_pids(unit, scope, uid, procs):
        if pid == os.getpid():
            continue
        terminate_pid(pid, stt, group=False, timeout=timeout)
        killed.append(pid)
    with state_lock(scope, uid):
        st = load_state(scope, uid)
        r = st.get("units", {}).get(unit)
        if r:
            if r.get("transient") and r.get("collect"):
                st["units"].pop(unit, None)
            else:
                r.update({"phase": "inactive", "active_state": "inactive",
                          "sub_state": "dead", "pid": 0, "starttime": None,
                          "pgid": None})
                r.pop("active_since_us", None)
            save_state(st, scope, uid)
    if killed:
        try:
            journal_append(scope, uid, {
                "MESSAGE": f"Stopped {unit}.", "PRIORITY": "6",
                "SYSLOG_IDENTIFIER": "systemd", "_PID": str(os.getpid()),
                **journal_unit_tags(scope, unit),
            })
        except Exception:
            pass
    return 0


def _exec_unit_steps(steps, env, cwd, uid, scope, unit, log_prefix):
    """Run ExecStartPre / ExecCondition commands; return (ok, skipped, rc)."""
    for spec in steps:
        pc = parse_command_spec(spec, scope, uid, unit)
        if not pc:
            continue
        if pc.get("error"):
            eprint(f"{unit}: {pc['error']}")
            return False, False, 1
        argv = pc["argv"]
        ignore = pc.get("ignore", False)
        try:
            r = subprocess.run(argv, cwd=cwd if cwd and os.path.isdir(cwd) else None,
                               env=env, stdin=subprocess.DEVNULL,
                               stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                               timeout=40)
        except OSError as e:
            if ignore:
                continue
            eprint(f"{unit}: Failed to execute {argv[0]}: {e}")
            return False, False, 127
        except subprocess.TimeoutExpired:
            if ignore:
                continue
            eprint(f"{unit}: {argv[0]} timed out")
            return False, False, 124
        out = r.stdout.decode("utf-8", "replace")
        if out.strip():
            for line in out.rstrip("\n").splitlines():
                try:
                    journal_append(scope, uid, {
                        "MESSAGE": line, "PRIORITY": "6",
                        "SYSLOG_IDENTIFIER": os.path.basename(argv[0]),
                        "_PID": str(os.getpid()), **journal_unit_tags(scope, unit),
                    })
                except Exception:
                    pass
        if r.returncode != 0 and not ignore:
            if log_prefix == "ExecCondition":
                return True, True, r.returncode
            if out:
                eprint(out.rstrip("\n"))
            return False, False, r.returncode
    return True, False, 0


def start_unit(unit, scope, uid, opts=None, from_timer=False):
    opts = opts or {}
    unit = normalize_unit(unit)
    if _is_omdrop_unit(unit) and os.path.exists(LEGACY_OMDROP):
        return None

    # Timer unit on-demand start: compute deadline and arm daemon.
    if unit.endswith(".timer"):
        return start_timer_unit(unit, scope, uid)

    fstate, path = find_unit_file(unit, scope, uid)
    if fstate == "masked" or (load_state(scope, uid).get("masks", {}).get(unit) == "runtime"):
        eprint(f"Failed to start {unit}: Unit {unit} is masked.")
        return 1
    if not path and not (unit in UNIT_PROC_MATCHERS or unit in SOCKET_DAEMON_MAP or unit.endswith(".target")):
        # Try Omdrop legacy if it claims it, else not found
        eprint(f"Failed to start {unit}: Unit {unit} not found.")
        return 1

    # If already active, return success (except oneshot which re-runs)
    st = load_state(scope, uid)
    eff, procs = effective_units(scope, uid, st)
    cur = eff.get(unit)
    ud = load_unit(unit, scope, uid) if path else None
    typ = (ud or {}).get("type", "simple")
    if cur and cur.get("phase") == "active" and typ != "oneshot":
        return 0
    if cur and cur.get("phase") == "active" and typ == "oneshot" and not (ud and ud.get("exec_start")):
        return 0
    if unit.endswith(".target"):
        # targets are synthetic active once session/system is up
        return 0
    if unit.endswith(".socket"):
        # Socket units: mark active, run ExecStartPost lines (e.g. set-environment)
        if ud:
            env = get_manager_env(scope, uid, procs)
            post = [parse_command_spec(s, scope, uid, unit) for s in ud.get("socket", {}).get("exec_start_post", [])]
            for pc in post:
                if not pc or not pc.get("argv"):
                    continue
                try:
                    subprocess.run(pc["argv"], env=env, timeout=5,
                                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
                except Exception:
                    pass
        with state_lock(scope, uid):
            st = load_state(scope, uid)
            now_us = int(time.time() * 1e6)
            st["units"][unit] = {
                "unit": unit, "scope": scope, "phase": "active",
                "active_state": "active", "sub_state": "listening",
                "pid": 0, "starttime": None, "pgid": None,
                "invocation": uuid.uuid4().hex, "active_since_us": now_us,
                "last_change_us": now_us, "source": "socket", "transient": False,
                "unit_file": path, "description": (ud or {}).get("description", ""),
                "properties": (ud or {}).get("properties", {}), "start_done": True,
                "result": "success",
            }
            save_state(st, scope, uid)
        # For gcr-ssh-agent.socket, also spawn the service if executable and socket dir works
        if unit == "gcr-ssh-agent.socket":
            try:
                start_unit("gcr-ssh-agent.service", scope, uid, opts={"quiet": True})
            except Exception:
                pass
        return 0

    if not ud:
        # derived live unit: if not live, cannot start without file
        eprint(f"Failed to start {unit}: Unit {unit} not found.")
        return 1

    # assertions / conditions
    env = get_manager_env(scope, uid, procs)
    for k, v in ud.get("env", {}).items():
        env[k] = v
    for k in ud.get("unset_env", []):
        env.pop(k, None)
    # Type=oneshot env may have DBus from session; ok.
    ok, why = eval_conditions(ud, env, uid, scope)
    if not ok:
        return 1
    if why == "skip":
        with state_lock(scope, uid):
            st = load_state(scope, uid)
            now_us = int(time.time() * 1e6)
            st["units"][unit] = {
                "unit": unit, "scope": scope, "phase": "inactive",
                "active_state": "inactive", "sub_state": "dead",
                "pid": 0, "starttime": None, "invocation": "",
                "last_change_us": now_us, "source": "file", "unit_file": path,
                "description": ud.get("description", ""), "result": "success",
                "condition_result": "skipped", "start_done": True,
                "transient": False,
            }
            save_state(st, scope, uid)
        return 0

    cwd = ud.get("working_directory") or "/"
    if cwd.startswith("-"):
        cwd = cwd[1:]
    if cwd and not os.path.isdir(cwd):
        cwd = "/"

    if ud.get("exec_condition"):
        ok, skipped, rc = _exec_unit_steps(ud["exec_condition"], env, cwd, uid, scope, unit, "ExecCondition")
        if skipped:
            with state_lock(scope, uid):
                st = load_state(scope, uid)
                now_us = int(time.time() * 1e6)
                st["units"][unit] = {
                    "unit": unit, "scope": scope, "phase": "inactive",
                    "active_state": "inactive", "sub_state": "dead",
                    "pid": 0, "starttime": None, "invocation": "",
                    "last_change_us": now_us, "source": "file", "unit_file": path,
                    "description": ud.get("description", ""), "result": "success",
                    "condition_result": "skipped", "start_done": True,
                    "transient": False,
                }
                save_state(st, scope, uid)
            return 0
        if not ok:
            return 1

    if ud.get("exec_start_pre"):
        ok, _sk, _rc = _exec_unit_steps(ud["exec_start_pre"], env, cwd, uid, scope, unit, "ExecStartPre")
        if not ok:
            with state_lock(scope, uid):
                st = load_state(scope, uid)
                st["units"][unit] = {
                    "unit": unit, "scope": scope, "phase": "failed",
                    "active_state": "failed", "sub_state": "failed",
                    "pid": 0, "starttime": None, "invocation": "",
                    "last_change_us": int(time.time() * 1e6), "source": "file",
                    "unit_file": path, "description": ud.get("description", ""),
                    "result": "exit-code", "start_done": True, "transient": False,
                }
                save_state(st, scope, uid)
            return 1

    # RuntimeDirectory creation
    for rd in ud.get("runtime_directory", []):
        rp = rd if rd.startswith("/") else os.path.join(runtime_dir_for(uid), rd)
        try:
            os.makedirs(rp, exist_ok=True)
            mode = ud.get("runtime_directory_mode") or "0755"
            os.chmod(rp, int(str(mode), 8))
            if os.geteuid() == 0 and scope == "user":
                _chown_if_root(rp, uid, scope)
        except Exception:
            pass

    # Determine commands (strip prefix flags)
    exec_starts = ud.get("exec_start") or []
    if not exec_starts:
        eprint(f"Failed to start {unit}: Unit has no ExecStart.")
        return 1
    run_argv = None
    for raw in exec_starts:
        pc = parse_command_spec(raw, scope, uid, unit)
        if not pc or not pc.get("argv"):
            continue
        run_argv = pc["argv"]
        break
    if not run_argv:
        eprint(f"Failed to start {unit}: invalid ExecStart.")
        return 1
    # Unrendered Omarchy camera template placeholders cannot run
    if any("@" in a and re.match(r"^@[A-Z0-9_]+@$", a) for a in run_argv):
        eprint(f"Failed to start {unit}: unrendered unit template")
        return 1
    # Resolve executable path
    if not os.path.isabs(run_argv[0]):
        w = shutil.which(run_argv[0], path=env.get("PATH"))
        if not w:
            eprint(f"Failed to start {unit}: executable {run_argv[0]} not found")
            return 1
        run_argv[0] = w
    elif not os.path.exists(run_argv[0]):
        eprint(f"Failed to start {unit}: executable {run_argv[0]} not found")
        return 1

    # User / Group for system unit
    run_uid = 0 if scope == "system" else uid
    run_gid = 0 if scope == "system" else uid_name_gid(uid)[1]
    if scope == "system" and ud.get("user"):
        try:
            pw = pwd.getpwnam(ud["user"])
            run_uid = pw.pw_uid
            run_gid = pw.pw_gid
        except KeyError:
            try:
                run_uid = int(ud["user"])
                run_gid = uid_name_gid(run_uid)[1]
            except ValueError:
                eprint(f"Failed to start {unit}: unknown user {ud['user']}")
                return 1
    if scope == "system" and not ud.get("user"):
        # Omarchy's polkitd binary refuses to run as root; the unit's own
        # User=polkitd is absent in this image's systemd unit, so default it.
        if unit == "polkit.service":
            try:
                pw = pwd.getpwnam("polkitd")
                run_uid, run_gid = pw.pw_uid, pw.pw_gid
            except KeyError:
                pass
        elif unit == "upower.service":
            if os.path.exists("/usr/lib/upowerd"):
                run_uid, run_gid = 0, 0
    if scope == "system" and ud.get("group"):
        try:
            run_gid = grp.getgrnam(ud["group"]).gr_gid
        except KeyError:
            pass
    if run_uid != 0:
        env["HOME"] = uid_name_gid(run_uid)[2]
        env.setdefault("USER", uid_name_gid(run_uid)[0])
        env.setdefault("LOGNAME", uid_name_gid(run_uid)[0])

    now_us = int(time.time() * 1e6)
    token = uuid.uuid4().hex
    with state_lock(scope, uid):
        st = load_state(scope, uid)
        st["units"][unit] = {
            "unit": unit, "scope": scope, "phase": "activating",
            "active_state": "activating", "sub_state": "start",
            "pid": 0, "starttime": None, "pgid": None, "token": token,
            "invocation": "", "active_since_us": None, "last_change_us": now_us,
            "command": list(run_argv), "working_directory": cwd,
            "unit_file": path, "transient": False, "collect": False,
            "description": ud.get("description", ""), "properties": ud.get("properties", {}),
            "source": "file", "start_done": False,
            "type": typ, "restart": ud.get("restart", "no"),
            "restart_sec": ud.get("restart_sec", 0.1),
            "remain_after_exit": ud.get("remain_after_exit", False),
        }
        save_state(st, scope, uid)
    spec = {
        "unit": unit, "scope": scope, "uid": uid, "run_uid": run_uid, "run_gid": run_gid,
        "argv": list(run_argv), "env": env, "cwd": cwd, "type": typ,
        "restart": ud.get("restart", "no"), "restart_sec": ud.get("restart_sec", 0.1),
        "remain_after_exit": ud.get("remain_after_exit", False),
        "collect": False, "token": token, "stdout_null": False,
        "runtime_max_sec": 0, "log_identifier": os.path.basename(run_argv[0]),
        "transient": False,
    }
    if typ == "oneshot":
        _w, _t, rc = _spawn_worker_and_wait(spec, token=token, wait_oneshot=True, timeout=60)
        if rc != 0:
            return int(rc) if isinstance(rc, int) else 1
        rc_good = True
    else:
        _w, _t, rc = _spawn_worker_and_wait(spec, token=token, wait_oneshot=False, timeout=8)
        if rc != 0:
            return int(rc) if isinstance(rc, int) else 1
    # ExecStartPost
    if ud.get("exec_start_post"):
        try:
            _exec_unit_steps(ud["exec_start_post"], env, cwd, uid, scope, unit, "ExecStartPost")
        except Exception:
            pass
    return 0


def restart_unit(unit, scope, uid, opts=None):
    opts = opts or {}
    unit = normalize_unit(unit)
    if _is_omdrop_unit(unit) and os.path.exists(LEGACY_OMDROP):
        return None
    if _is_protected_restart(unit, scope):
        return 0
    rc = stop_unit(unit, scope, uid, opts=opts, from_restart=True)
    if rc is None:
        return None
    if rc:
        return rc
    # small settle for sockets/wayland teardown
    if scope == "user" and unit in ("pipewire.service", "pipewire-pulse.service", "wireplumber.service",
                                     "xdg-desktop-portal.service", "xdg-desktop-portal-hyprland.service",
                                     "omarchy-fcitx5.service"):
        time.sleep(0.15)
    return start_unit(unit, scope, uid, opts=opts)


def try_restart_unit(unit, scope, uid, opts=None):
    unit = normalize_unit(unit)
    if _is_omdrop_unit(unit) and os.path.exists(LEGACY_OMDROP):
        return None
    state, _rec = unit_effective_state(unit, scope, uid)
    if state not in ("active", "activating", "reloading"):
        return 0
    if _is_protected_restart(unit, scope):
        return 0
    return restart_unit(unit, scope, uid, opts=opts)


def start_timer_unit(timer_unit, scope, uid):
    fstate, path = find_unit_file(timer_unit, scope, uid)
    if not path or fstate == "masked":
        eprint(f"Failed to start {timer_unit}: Unit {timer_unit} not found.")
        return 1
    ud = load_unit(timer_unit, scope, uid)
    td = ud.get("timer", {})
    service_unit = td.get("unit") or (timer_unit[:-6] + ".service")
    now_wall = time.time()
    candidates = []
    for spec in td.get("on_calendar", []):
        t = parse_calendar_epoch(spec)
        if t is not None and t > now_wall:
            candidates.append(t)
    for k, v in td.get("on_rel", []):
        sec = parse_timespan_sec(v)
        if sec is not None:
            candidates.append(now_wall + sec)
    if not candidates:
        # OnClockChange/OnTimezoneChange or inactive schedule: mark inactive active? Real timer
        # with only OnClockChange is active waiting on kernel timerfd.
        with state_lock(scope, uid):
            st = load_state(scope, uid)
            now_us = int(time.time() * 1e6)
            st["timers"][timer_unit] = {
                "unit": timer_unit, "service_unit": service_unit, "armed": bool(td.get("on_calendar") or td.get("on_rel")) or True,
                "fired": False, "deadline_wall": None, "next_us": int(now_us),
                "daemon_pid": None, "daemon_starttime": None, "token": None,
                "transient": False, "unit_file": path, "collect": False,
                "description": ud.get("description", ""), "event_only": True,
            }
            save_state(st, scope, uid)
        return 0
    next_ts = min(candidates)
    token = uuid.uuid4().hex
    with state_lock(scope, uid):
        st = load_state(scope, uid)
        old = st["timers"].get(timer_unit)
        if old and old.get("armed") and old.get("daemon_pid") and proc_alive(old.get("daemon_pid"), old.get("daemon_starttime")):
            return 0
        st["timers"][timer_unit] = {
            "unit": timer_unit, "service_unit": service_unit, "armed": True,
            "fired": False, "deadline_wall": next_ts, "next_us": int(next_ts * 1e6),
            "daemon_pid": None, "daemon_starttime": None, "token": token,
            "transient": False, "unit_file": path, "collect": False,
            "description": ud.get("description", ""),
        }
        save_state(st, scope, uid)
    jd = _append_job_path(scope, uid)
    errp = os.path.join(jd, f"timer-{timer_unit}-{token}.log")
    env = {k: str(v) for k, v in get_manager_env(scope, uid).items()}
    if TEST_ROOT:
        env["O3_SYSTEMD_TEST_ROOT"] = TEST_ROOT
    with open(errp, "ab") as lf:
        try:
            dproc = subprocess.Popen(
                [PYTHON, SELF, "_timer-daemon", scope, str(uid), timer_unit, token],
                stdin=subprocess.DEVNULL, stdout=lf, stderr=subprocess.STDOUT,
                start_new_session=True, close_fds=True, env=env)
        except OSError as e:
            eprint(f"Failed to start timer {timer_unit}: {e}")
            return 1
    dst = get_starttime(dproc.pid) or 0
    with state_lock(scope, uid):
        st = load_state(scope, uid)
        ent = st["timers"].get(timer_unit)
        if ent and ent.get("token") == token:
            ent["daemon_pid"] = dproc.pid
            ent["daemon_starttime"] = dst
            save_state(st, scope, uid)
    return 0


def stop_timer_unit(timer_unit, scope, uid):
    kill = None
    with state_lock(scope, uid):
        st = load_state(scope, uid)
        ent = st.get("timers", {}).get(timer_unit)
        if not ent:
            return 0
        pid = ent.get("daemon_pid")
        pst = ent.get("daemon_starttime")
        if pid and pst and proc_alive(pid, pst):
            kill = (pid, pst)
        if ent.get("collect"):
            st["timers"].pop(timer_unit, None)
        else:
            ent["armed"] = False
            ent["next_us"] = 0
            ent["deadline_wall"] = None
            ent["daemon_pid"] = None
            ent["daemon_starttime"] = None
            ent["token"] = None
        save_state(st, scope, uid)
    if kill:
        terminate_pid(kill[0], kill[1], group=True, timeout=1.0)
    return 0


# -------------------- systemctl CLI --------------------

def _parse_systemctl_args(args):
    opts = {
        "scope": "system", "global": False, "quiet": False, "no_pager": False,
        "no_block": False, "no_wall": False, "plain": False, "all": False,
        "full": False, "no_legend": False, "value": False, "properties": [],
        "timestamp": None, "type": None, "state": None, "lines": None,
        "output": None, "json": None, "now": False, "runtime": False,
        "force": False, "no_reload": False, "signal": None, "kill_whom": None,
        "machine": None, "global_only": False, "fail": False, "show_types": False,
        "reverse": False, "root": None, "no_ask_password": False,
        "after_dashdash": False, "help": False, "version": False,
        "firmware_setup": False, "no_trim": False, "marked": False,
        "wait": False, "job_mode": None, "message": None, "when": None,
        "check_inhibitors": False, "boot_loader_menu": False,
        "boot_loader_entry": None, "reboot_argument": None,
    }
    positional = []
    i = 0
    n = len(args)
    cmd = None
    # options taking a value if separate form
    val_long = {
        "--property", "--timestamp", "--type", "--state", "--lines", "--output",
        "--signal", "--kill-whom", "--machine", "--root", "--job-mode",
        "--message", "--when", "--reboot-argument", "--boot-loader-entry",
        "--boot-loader-menu", "--image", "--image-policy", "--preset-mode",
        "--kill-signal", "--what",
    }
    flag_long = {
        "--user", "--system", "--global", "--quiet", "--no-pager", "--no-block",
        "--no-wall", "--plain", "--all", "--full", "--no-legend", "--legend",
        "--value", "--now", "--runtime", "--force", "--no-reload",
        "--no-ask-password", "--help", "--version", "--failed", "--show-types",
        "--reverse", "--firmware-setup", "--no-trim", "--wait", "--marked",
        "--check-inhibitors", "--no-block", "--boot-loader-menu",
        "--no-password-required", "--dry-run", "--recursive", "--with-dependencies",
        "--no-legend", "--lines", "--kill-who", "--no-wall",
    }
    while i < n:
        a = args[i]
        if a == "--":
            opts["after_dashdash"] = True
            i += 1
            continue
        if opts["after_dashdash"] or not a.startswith("-") or a == "-":
            if cmd is None:
                cmd = a
            else:
                positional.append(a)
            i += 1
            continue
        # long options
        if a.startswith("--"):
            name, eq, val = a.partition("=")
            if name in ("--user",):
                opts["scope"] = "user"
                i += 1
                continue
            if name == "--system":
                opts["scope"] = "system"
                i += 1
                continue
            if name == "--global":
                opts["global"] = True
                opts["scope"] = "user"
                if not eq:
                    opts["global_only"] = True
                else:
                    opts["global_only"] = val not in ("no", "false", "0")
                i += 1
                continue
            if name == "--quiet":
                opts["quiet"] = True; i += 1; continue
            if name == "--no-pager":
                opts["no_pager"] = True; i += 1; continue
            if name == "--no-block":
                opts["no_block"] = True; i += 1; continue
            if name == "--no-wall":
                opts["no_wall"] = True; i += 1; continue
            if name == "--plain":
                opts["plain"] = True; i += 1; continue
            if name == "--all":
                opts["all"] = True; i += 1; continue
            if name == "--full":
                opts["full"] = True; i += 1; continue
            if name == "--no-legend":
                opts["no_legend"] = True; i += 1; continue
            if name == "--legend":
                opts["no_legend"] = False; i += 1; continue
            if name == "--value":
                opts["value"] = True; i += 1; continue
            if name == "--now":
                opts["now"] = True; i += 1; continue
            if name == "--runtime":
                opts["runtime"] = True; i += 1; continue
            if name == "--force":
                opts["force"] = True; i += 1; continue
            if name == "--no-reload":
                opts["no_reload"] = True; i += 1; continue
            if name == "--no-ask-password":
                opts["no_ask_password"] = True; i += 1; continue
            if name == "--failed":
                opts["state"] = "failed"; i += 1; continue
            if name == "--show-types":
                opts["show_types"] = True; i += 1; continue
            if name == "--reverse":
                opts["reverse"] = True; i += 1; continue
            if name == "--help":
                opts["help"] = True; i += 1; continue
            if name == "--version":
                opts["version"] = True; i += 1; continue
            if name == "--firmware-setup":
                opts["firmware_setup"] = True; i += 1; continue
            if name == "--no-trim":
                opts["no_trim"] = True; i += 1; continue
            if name == "--wait":
                opts["wait"] = True; i += 1; continue
            if name == "--check-inhibitors":
                opts["check_inhibitors"] = True; i += 1; continue
            # options with optional/required value
            if name in ("--property", "--timestamp", "--type", "--state",
                        "--lines", "--output", "--signal", "--kill-whom",
                        "--machine", "--root", "--job-mode", "--message",
                        "--when", "--reboot-argument", "--boot-loader-entry"):
                if not eq:
                    if i + 1 < n:
                        val = args[i + 1]
                        i += 2
                    else:
                        i += 1
                        continue
                else:
                    i += 1
                if name == "--property":
                    opts["properties"].extend(x for x in val.split(",") if x)
                elif name == "--timestamp":
                    opts["timestamp"] = val
                elif name == "--type":
                    opts["type"] = val
                elif name == "--state":
                    opts["state"] = val
                elif name == "--lines":
                    opts["lines"] = val
                elif name == "--output":
                    opts["output"] = val
                elif name == "--signal":
                    opts["signal"] = val
                elif name == "--kill-whom":
                    opts["kill_whom"] = val
                elif name == "--machine":
                    opts["machine"] = val
                elif name == "--root":
                    opts["root"] = val
                elif name == "--job-mode":
                    opts["job_mode"] = val
                elif name == "--message":
                    opts["message"] = val
                elif name == "--when":
                    opts["when"] = val
                elif name == "--reboot-argument":
                    opts["reboot_argument"] = val
                continue
            if name == "--json":
                opts["json"] = val if eq else "short"
                i += 1
                continue
            # ignore other long options
            if not eq and name in ("--image", "--image-policy", "--boot-loader-menu", "--what"):
                i += 2
            else:
                i += 1
            continue
        # short options, possibly bundled like -q, -a, -l, -f, -pX, -PX, -n0, -o json
        s = a[1:]
        j = 0
        consumed_next = False
        while j < len(s):
            ch = s[j]
            if ch == "q":
                opts["quiet"] = True; j += 1
            elif ch == "a":
                opts["all"] = True; j += 1
            elif ch == "l":
                opts["full"] = True; j += 1
            elif ch == "f":
                opts["force"] = True; j += 1
            elif ch == "r":
                opts["reverse"] = True; j += 1
            elif ch == "h":
                opts["help"] = True; j += 1
            elif ch in ("p", "P"):
                if j + 1 < len(s):
                    val = s[j + 1:]
                    j = len(s)
                elif i + 1 < n:
                    val = args[i + 1]
                    consumed_next = True
                    i += 1
                    j = len(s)
                else:
                    val = ""
                    j += 1
                if val:
                    opts["properties"].extend(x for x in val.split(",") if x)
                if ch == "P":
                    opts["value"] = True
            elif ch in ("t", "n", "o", "s"):
                if j + 1 < len(s):
                    val = s[j + 1:]
                    j = len(s)
                elif i + 1 < n:
                    val = args[i + 1]
                    consumed_next = True
                    i += 1
                    j = len(s)
                else:
                    val = ""
                    j += 1
                if ch == "t":
                    opts["type"] = val
                elif ch == "n":
                    opts["lines"] = val
                elif ch == "o":
                    opts["output"] = val
                elif ch == "s":
                    opts["signal"] = val
            else:
                # ignore unknown short flag
                j += 1
        i += 1
        continue
    return cmd, positional, opts


def _format_timestamp_us(usec, fmt=None):
    if not usec:
        return "n/a"
    try:
        t = float(usec) / 1e6
    except Exception:
        return "n/a"
    if fmt and str(fmt).lower() in ("unix",):
        return str(int(t))
    return time.strftime("%a %Y-%m-%d %H:%M:%S UTC", time.gmtime(t))


def _format_execstart(cmd, pid, active_since_us=None, active=False):
    if not cmd:
        return ""
    path = cmd[0]
    argv_s = " ".join(shlex.quote(str(x)) if " " in str(x) else str(x) for x in cmd)
    st_str = _format_timestamp_us(active_since_us) if active and active_since_us else "n/a"
    stop_str = "n/a"
    pidv = pid if active and pid else 0
    return (f"{{ path={path} ; argv[]={argv_s} ; ignore_errors=no ; "
            f"start_time=[{st_str}] ; stop_time=[{stop_str}] ; pid={pidv} ; "
            f"code=(null) ; status=0/0 }}")


def _effective_cmd(unit, scope, uid, rec):
    if rec and rec.get("command"):
        return list(rec["command"])
    ud = load_unit(unit, scope, uid)
    for raw in ud.get("exec_start", []):
        pc = parse_command_spec(raw, scope, uid, unit)
        if pc and pc.get("argv"):
            return pc["argv"]
    return []


def unit_properties(unit, scope, uid, st, units, procs, opts):
    state, rec = unit_effective_state(unit, scope, uid, st, procs)
    ud = load_unit(unit, scope, uid)
    fstate, path = find_unit_file(unit, scope, uid)
    enabled = _is_enabled(unit, scope, uid, opts.get("global_only", False), st)
    props = {}

    def add(k, v):
        props[k] = "" if v is None else str(v)

    add("Id", unit)
    add("Names", unit)
    desc = (rec or {}).get("description") or ud.get("description") or unit
    add("Description", desc)
    add("LoadState", "masked" if fstate == "masked" else ("loaded" if (path or rec) else "not-found"))
    add("ActiveState", state if state != "masked" and state != "not-found" else ("inactive" if state == "masked" else "inactive"))
    sub = (rec or {}).get("sub_state") or ("running" if state == "active" else ("dead" if state in ("inactive", "not-found", "masked") else ("start" if state == "activating" else "failed")))
    if unit.endswith(".socket") and state == "active":
        sub = "listening"
    if unit.endswith(".target") and state == "active":
        sub = "active"
    add("SubState", sub)
    add("UnitFileState", enabled if enabled != "not-found" or fstate == "masked" else "disabled")
    add("UnitFilePreset", "enabled")
    active = state == "active"
    pid = int((rec or {}).get("pid") or 0) if active else 0
    if rec and rec.get("scope") is None:
        rec["scope"] = scope
    # Determine active_since_us
    since_us = (rec or {}).get("active_since_us") if rec else None
    if active and not since_us and pid:
        ep = proc_start_epoch(pid, (rec or {}).get("starttime"))
        if ep:
            since_us = int(ep * 1e6)
    if active and not since_us:
        since_us = int(time.time() * 1e6)
    inv = (rec or {}).get("invocation") or ""
    if active and not inv and pid:
        inv = hashlib.md5(f"{unit}:{pid}:{(rec or {}).get('starttime')}".encode()).hexdigest()
    if active and not inv:
        inv = hashlib.md5(f"{unit}:active".encode()).hexdigest()
    add("InvocationID", inv)
    add("MainPID", pid)
    add("ExecMainPID", pid)
    add("ControlPID", 0)
    add("ExecMainStatus", (rec or {}).get("exit_code", 0) if rec else 0)
    add("Result", (rec or {}).get("result", "success") if rec else "success")
    add("StateChangeTimestamp", _format_timestamp_us((rec or {}).get("last_change_us") or since_us))
    add("StateChangeTimestampMonotonic", 0)
    add("ActiveEnterTimestamp", _format_timestamp_us(since_us) if active else "n/a")
    add("ActiveEnterTimestampMonotonic", 0)
    add("ActiveExitTimestamp", "n/a")
    add("InactiveEnterTimestamp", "n/a")
    add("InactiveExitTimestamp", _format_timestamp_us(since_us) if since_us else "n/a")
    typ = (rec or {}).get("type") or ud.get("type") or ("oneshot" if unit.endswith(".target") else "simple")
    add("Type", typ)
    add("Restart", (rec or {}).get("restart") or ud.get("restart", "no"))
    add("RestartUSec", int(float((rec or {}).get("restart_sec") or ud.get("restart_sec") or 0.1) * 1e6))
    add("OOMPolicy", (rec or {}).get("properties", {}).get("OOMPolicy") or ud.get("oom_policy", "stop"))
    add("RemainAfterExit", "yes" if (rec or {}).get("remain_after_exit") or ud.get("remain_after_exit") else "no")
    cmd = _effective_cmd(unit, scope, uid, rec)
    add("ExecStart", _format_execstart(cmd, pid, since_us, active))
    add("FragmentPath", path or "")
    add("SourcePath", path or "")
    add("DropInPaths", " ".join(p for p in ud.get("files", []) if p != path))
    add("Documentation", "")
    env_str = " ".join(f'"{k}={v}"' for k, v in (ud.get("env") or {}).items())
    add("Environment", env_str)
    add("EnvironmentFiles", "")
    add("WorkingDirectory", (rec or {}).get("working_directory") or ud.get("working_directory") or "/")
    add("RootDirectory", "/")
    add("User", ud.get("user") or "")
    add("Group", ud.get("group") or "")
    add("Slice", ud.get("properties", {}).get("Slice", "system.slice" if scope == "system" else "app.slice"))
    add("BusName", ud.get("properties", {}).get("BusName", ""))
    add("KillMode", ud.get("properties", {}).get("KillMode", "control-group"))
    add("StandardOutput", "journal")
    add("StandardError", "journal")
    add("TimeoutStartUSec", int(ud.get("timeout_start_sec", 15.0) * 1e6))
    add("TimeoutStopUSec", int(ud.get("timeout_stop_sec", 5.0) * 1e6))
    add("RuntimeDirectory", " ".join(ud.get("runtime_directory") or []))
    add("TasksCurrent", 1 if active and pid else 0)
    add("MemoryCurrent", "[not set]")
    add("CPUUsageNSec", "[not set]")
    add("CanStart", "yes")
    add("CanStop", "yes")
    add("CanReload", "yes")
    add("Job", "")
    add("WantedBy", " ".join(ud.get("install", {}).get("wanted_by", [])))
    add("RequiredBy", " ".join(ud.get("install", {}).get("required_by", [])))
    if unit.endswith(".timer"):
        t = (st.get("timers") or {}).get(unit) or {}
        armed = bool(t.get("armed"))
        if armed:
            props["ActiveState"] = "active"
            props["SubState"] = "waiting"
            props["NextElapseUSecRealtime"] = _format_timestamp_us(t.get("next_us"))
            props["NextElapseUSecMonotonic"] = "0"
        else:
            props["ActiveState"] = "inactive"
            props["SubState"] = "dead"
            props["NextElapseUSecRealtime"] = ""
            props["NextElapseUSecMonotonic"] = "0"
        add("LastTriggerUSec", _format_timestamp_us(t.get("last_us")) if t.get("last_us") else "n/a")
        add("Triggers", t.get("service_unit") or (unit[:-6] + ".service"))
        add("TimersCalendar", "")
        add("TimersMonotonic", "")
    if unit.endswith(".socket"):
        add("Listen", " ".join(ud.get("socket", {}).get("listen_stream", [])))
    return props


def cmd_systemctl(args):
    cmd, ops, opts = _parse_systemctl_args(args)
    if opts["version"]:
        print(f"systemd {VERSION} (o3-systemd compat)")
        return 0
    if opts["help"] or not cmd:
        print("systemctl [OPTIONS...] COMMAND ...  (o3-systemd compatibility layer)")
        return 0
    scope = opts["scope"]
    global_only = opts["global_only"]
    machine_uid = None
    if opts.get("machine"):
        m = opts["machine"]
        user_part = m.split("@", 1)[0] if "@" in m else ""
        if user_part:
            try:
                machine_uid = pwd.getpwnam(user_part).pw_uid
            except KeyError:
                machine_uid = None
        if opts["machine"].endswith("@"):
            scope = "user"
    if scope == "user":
        if machine_uid is not None:
            uid = machine_uid
        else:
            uid = _default_user_uid()
    else:
        uid = 0
        if machine_uid is not None and opts["machine"] and not opts["machine"].endswith("@"):
            # --machine=user@host style is normally for --user; ignore
            pass
    root_fs = opts.get("root")
    if root_fs and root_fs not in ("/", ""):
        # offline root operations: use the original systemctl binary directly
        return _exec_real("/usr/bin/systemctl.o3-real", args)

    def route_legacy_if_needed(unit_list):
        if not _omdrop_route([]):
            return False
        for u in unit_list:
            if _is_omdrop_unit(normalize_unit(u)):
                return True
        return False

    # Any mention of an Omdrop unit routes to the tested Omdrop emulator.
    if cmd not in ("suspend", "hibernate", "hybrid-sleep", "suspend-then-hibernate",
                   "reboot", "poweroff", "halt", "kexec", "firmware-setup"):
        if _omdrop_route([]):
            scan = list(ops)
            if not scan:
                scan = [x for x in args if not x.startswith("-")]
            for tok in scan:
                for part in str(tok).split(","):
                    cand = normalize_unit(part)
                    if _is_omdrop_unit(cand) or _is_omdrop_unit(part):
                        _legacy_omdrop("systemctl", *args)
                        return 0

    if cmd in ("daemon-reload", "daemon-reexec"):
        return 0
    if cmd == "cancel":
        # cancel pending jobs: kill timer daemons? real cancel only jobs; no-op
        return 0
    if cmd in ("reset-failed",):
        if not ops:
            reset_failed(None, scope, uid)
        else:
            for u in ops:
                reset_failed(normalize_unit(u), scope, uid)
        return 0
    if cmd == "show-environment":
        env = get_manager_env(scope, uid)
        for k in sorted(env):
            if k in ("_", "SHLVL", "PWD", "OLDPWD"):
                continue
            print(f"{k}={env[k]}")
        return 0
    if cmd == "set-environment":
        updates = {}
        for o in ops:
            if "=" in o:
                k, v = o.split("=", 1)
                updates[k] = v
        with state_lock(scope, uid):
            st = load_state(scope, uid)
            st.setdefault("env", {}).update(updates)
            save_state(st, scope, uid)
        return 0
    if cmd == "unset-environment":
        with state_lock(scope, uid):
            st = load_state(scope, uid)
            for k in ops:
                st.get("env", {}).pop(k, None)
            save_state(st, scope, uid)
        return 0
    if cmd == "import-environment":
        names = [x for x in ops if not x.startswith("-")]
        updates = {}
        if not names:
            names = list(os.environ.keys())
        for k in names:
            if k in os.environ:
                updates[k] = os.environ[k]
        with state_lock(scope, uid):
            st = load_state(scope, uid)
            st.setdefault("env", {}).update(updates)
            save_state(st, scope, uid)
        return 0
    if cmd in ("suspend", "hibernate", "hybrid-sleep", "suspend-then-hibernate"):
        if cmd != "suspend":
            # only suspend is supported on this tablet; map hibernate-like to suspend?
            eprint(f"o3: {cmd} is not supported; suspending to RAM instead")
        _send_prepare_for_sleep(True)
        if os.path.exists("/usr/local/bin/o3-suspend"):
            try:
                rc = subprocess.call(["/usr/local/bin/o3-suspend"], env=get_manager_env("system", 0))
            except OSError:
                rc = 1
            _send_prepare_for_sleep(False)
            return rc
        _legacy_wrapper("/usr/bin/systemctl.o3-orig", args)
        return 0
    if cmd in ("reboot", "poweroff", "halt", "kexec", "firmware-setup", "rescue", "emergency", "soft-reboot"):
        msg = "重启/关机已禁用：会丢失临时 root。请用 o3-exit 回到 Android（或用主机 adb 重启）"
        if not opts["quiet"]:
            try:
                if shutil.which("notify-send"):
                    subprocess.Popen(["notify-send", "-u", "critical", "o3", msg],
                                     stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            except Exception:
                pass
            eprint(msg)
        return 1
    if cmd in ("is-system-running",):
        print("running")
        return 0
    if cmd == "default-target" or cmd == "get-default":
        print("graphical.target")
        return 0
    if cmd in ("set-default", "set-account", "set-image-policy", "add-wants", "add-requires", "revert"):
        # Best-effort: add-wants enable unit into target wants
        if cmd in ("add-wants", "add-requires") and len(ops) >= 2:
            for u in ops[1:]:
                enable_unit(u, scope, uid, runtime=opts["runtime"], global_only=global_only)
        return 0
    if cmd == "cat":
        units = [normalize_unit(u) for u in ops] or []
        if route_legacy_if_needed(units):
            return None
        rc = 0
        for u in units:
            files = unit_files_for_cat(u, scope, uid)
            if not files:
                eprint(f"No files found for '{u}'.")
                rc = 1
                continue
            for p, text in files:
                print(f"# {p}")
                if text:
                    sys.stdout.write(text)
                    if not text.endswith("\n"):
                        sys.stdout.write("\n")
        return rc
    if cmd == "show":
        units = [normalize_unit(u) for u in ops]
        if route_legacy_if_needed(units):
            return None
        if not units:
            units = [""]
        st = load_state(scope, uid)
        eff, procs = effective_units(scope, uid, st)
        want_props = opts["properties"]
        rc = 0
        for idx, unit in enumerate(units):
            if not unit:
                # `systemctl show` no args: manager properties; minimal
                if not want_props:
                    print("Version=" + VERSION)
                    print("Architecture=arm64")
                    print("Virtualization=")
                    print("SystemState=running")
                continue
            state, _r = unit_effective_state(unit, scope, uid, st, procs)
            props = unit_properties(unit, scope, uid, st, eff, procs, opts)
            if unit.endswith(".timer") and state == "inactive":
                props["ActiveState"] = "inactive"
                props["SubState"] = "dead"
            if want_props:
                vals = []
                for p in want_props:
                    if p in props:
                        vals.append(props[p])
                    else:
                        vals.append("")
                if opts["value"]:
                    for v in vals:
                        print(v)
                else:
                    for p, v in zip(want_props, vals):
                        print(f"{p}={v}")
            else:
                for k, v in props.items():
                    print(f"{k}={v}")
            if state == "not-found" and not want_props and idx == len(units) - 1:
                pass
        return rc
    if cmd == "is-active":
        units = [normalize_unit(u) for u in ops]
        if route_legacy_if_needed(units):
            return None
        st = load_state(scope, uid)
        eff, procs = effective_units(scope, uid, st)
        all_ok = True
        if not units:
            all_ok = False
        for u in units:
            state, _r = unit_effective_state(u, scope, uid, st, procs)
            word = state if state in ("active", "activating", "deactivating", "failed", "inactive") else ("unknown" if state == "not-found" else "inactive")
            if not opts["quiet"]:
                print(word)
            if state not in ("active", "activating", "deactivating", "reloading"):
                all_ok = False
        return 0 if all_ok and units else 3
    if cmd == "is-failed":
        units = [normalize_unit(u) for u in ops]
        if route_legacy_if_needed(units):
            return None
        st = load_state(scope, uid)
        eff, procs = effective_units(scope, uid, st)
        all_failed = True
        for u in units:
            state, _r = unit_effective_state(u, scope, uid, st, procs)
            if not opts["quiet"]:
                print(state if state in ("failed",) else "active" if state == "active" else "inactive")
            if state != "failed":
                all_failed = False
        return 0 if units and all_failed else 1
    if cmd == "is-enabled":
        units = [normalize_unit(u) for u in ops]
        if route_legacy_if_needed(units):
            return None
        rc = 0
        for u in units:
            st = load_state(scope, uid)
            en = _is_enabled(u, scope, uid, global_only, st)
            if not opts["quiet"]:
                print(en)
            if en in ("enabled", "static", "alias", "generated"):
                pass
            elif en == "not-found":
                rc = max(rc, 4)
            else:
                rc = max(rc, 1)
        return rc if units else 1
    if cmd in ("enable", "disable", "reenable"):
        units = [normalize_unit(u) for u in ops]
        if route_legacy_if_needed(units):
            return None
        rc = 0
        for u in units:
            if cmd in ("enable", "reenable"):
                if cmd == "reenable":
                    disable_unit(u, scope, uid, global_only=global_only)
                r = enable_unit(u, scope, uid, runtime=opts["runtime"], global_only=global_only, force=opts["force"])
                if r not in (None, 0):
                    rc = r
                if r is None:
                    _legacy_omdrop("systemctl", "--user" if scope == "user" else "", "enable", u)
                if opts["now"]:
                    sr = start_unit(u, scope, uid, opts)
                    if sr not in (None, 0):
                        rc = sr
            else:
                if opts["now"]:
                    # stop timer/service before disable
                    sr = stop_unit(u, scope, uid, opts)
                    if sr is None:
                        _legacy_omdrop("systemctl", "--user", "stop", u)
                r = disable_unit(u, scope, uid, global_only=global_only)
                if r not in (None, 0):
                    rc = r
        return rc
    if cmd == "mask":
        units = [normalize_unit(u) for u in ops]
        rc = 0
        for u in units:
            if _is_omdrop_unit(u):
                # always use legacy? legacy returns 0
                pass
            r = mask_unit(u, scope, uid, runtime=opts["runtime"])
            if r:
                rc = r
            if opts["now"]:
                sr = stop_unit(u, scope, uid, opts)
                if sr is None:
                    _legacy_omdrop("systemctl", "--user", "stop", u)
        return rc
    if cmd == "unmask":
        units = [normalize_unit(u) for u in ops]
        rc = 0
        for u in units:
            r = unmask_unit(u, scope, uid, runtime=opts["runtime"])
            if r:
                rc = r
        return rc
    if cmd in ("start", "stop", "restart", "try-restart", "reload-or-restart", "try-reload-or-restart", "reload", "condrestart", "force-reload"):
        # expand glob patterns against state/procs/unit files for patterns
        req_units = []
        for o in ops:
            if any(ch in o for ch in "*?["):
                st0 = load_state(scope, uid)
                eff0, _ = effective_units(scope, uid, st0)
                matched = sorted(set(list(eff0.keys()) + list(st0.get("timers", {}).keys()) + list(st0.get("units", {}).keys())))
                # also unit files in dirs
                for d in unit_dirs(scope, uid):
                    try:
                        matched.extend(os.listdir(d))
                    except OSError:
                        pass
                for cand in sorted(set(matched)):
                    if fnmatch.fnmatch(cand, o):
                        req_units.append(cand)
                continue
            req_units.append(normalize_unit(o))
        # preserve raw unit names for legacy Omdrop routing (timer etc already suffix)
        if route_legacy_if_needed(req_units):
            return None
        if cmd in ("reload",):
            return 0
        if not req_units:
            return 0
        rc = 0
        for u in req_units:
            if cmd == "start":
                r = start_unit(u, scope, uid, opts)
            elif cmd == "stop":
                r = stop_unit(u, scope, uid, opts)
            elif cmd in ("restart", "reload-or-restart", "force-reload"):
                r = restart_unit(u, scope, uid, opts)
            elif cmd in ("try-restart", "condrestart"):
                r = try_restart_unit(u, scope, uid, opts)
            elif cmd == "try-reload-or-restart":
                r = try_restart_unit(u, scope, uid, opts)
            else:
                r = 0
            if r is not None and r != 0:
                rc = r if isinstance(r, int) else 1
        return rc
    if cmd == "kill":
        sig = signal.SIGTERM
        if opts.get("signal"):
            try:
                s = str(opts["signal"]).upper()
                if s.isdigit():
                    sig = int(s)
                else:
                    sig = getattr(signal, "SIG" + s.replace("SIG", ""), signal.SIGTERM)
            except Exception:
                pass
        st = load_state(scope, uid)
        eff, procs = effective_units(scope, uid, st)
        for u in [normalize_unit(x) for x in ops]:
            if _is_protected_unit(u, scope):
                continue
            for pid, stt in _collect_unit_pids(u, scope, uid, procs):
                try:
                    os.kill(pid, sig)
                except OSError:
                    pass
            r = eff.get(u)
            if r and r.get("pid") and r["pid"] > 0 and proc_alive(r["pid"], r.get("starttime")):
                try:
                    os.kill(r["pid"], sig)
                except OSError:
                    pass
        return 0
    if cmd == "status":
        units = [normalize_unit(u) for u in ops]
        if route_legacy_if_needed(units):
            return None
        if not units:
            # manager status summary
            print("● omarchy (o3-systemd compat)")
            print(f"    State: running (fake systemd {VERSION}, no PID namespaces)")
            if scope == "user":
                print(f"    UID: {uid} ({uid_name_gid(uid)[0]})")
            return 0
        st = load_state(scope, uid)
        eff, procs = effective_units(scope, uid, st)
        rc = 0
        for idx, u in enumerate(units):
            state, rec = unit_effective_state(u, scope, uid, st, procs)
            props = unit_properties(u, scope, uid, st, eff, procs, opts)
            if idx:
                print()
            dot = "●" if state in ("active", "failed") else "○"
            print(f"{dot} {u} - {props.get('Description', '')}")
            print(f"     Loaded: {props.get('LoadState')} ({props.get('FragmentPath') or 'none'}; {props.get('UnitFileState')})")
            active_line = f"     Active: {state}"
            sub = props.get("SubState", "")
            if state == "active":
                active_line += f" ({sub}) since {props.get('ActiveEnterTimestamp')}"
            else:
                active_line += f" ({sub})"
            print(active_line)
            if int(props.get("MainPID") or 0) > 0:
                print(f"   Main PID: {props.get('MainPID')} ({cmd_name_for_pid(int(props['MainPID']))})")
            if props.get("Truncated", "") == "yes":
                pass
            # Recent logged lines
            if not opts["quiet"]:
                jp = journal_path(scope, uid)
                entries = []
                for ent, _off in journal_read_file(jp, 0):
                    if ent.get("_SYSTEMD_UNIT") == u or ent.get("_SYSTEMD_USER_UNIT") == u or ent.get("USER_UNIT") == u:
                        entries.append(ent)
                for ent in entries[-10:]:
                    print(" " + format_journal_entry(ent, "short"))
            if state not in ("active", "activating", "deactivating"):
                rc = 3 if state in ("inactive", "masked", "not-found") else 1
        return rc
    if cmd == "list-units":
        st = load_state(scope, uid)
        eff, procs = effective_units(scope, uid, st)
        # Add timers active
        rows = []
        wanted_types = None
        if opts.get("type"):
            wanted_types = set(x.strip() for x in opts["type"].split(",") if x.strip())
        state_filter = None
        if opts.get("state"):
            state_filter = set(x.strip() for x in opts["state"].split(",") if x.strip())
        patterns = [o for o in ops if not o.startswith("-")]
        for name in sorted(eff):
            rec = eff[name]
            phase = rec.get("active_state") or "inactive"
            if wanted_types:
                suffix = "." + name.rsplit(".", 1)[-1]
                if suffix[1:] not in wanted_types and suffix not in wanted_types:
                    continue
            if state_filter and phase not in state_filter:
                continue
            if not state_filter and not opts["all"] and phase not in ("active", "activating", "deactivating", "reloading", "failed"):
                continue
            if patterns and not any(fnmatch.fnmatch(name, p) for p in patterns):
                continue
            desc = rec.get("description") or ""
            if not desc:
                ud = load_unit(name, scope, uid)
                desc = ud.get("description") or name
            rows.append((name, rec.get("load_state", "loaded"), phase, rec.get("sub_state", "running"), desc))
        if not opts["no_legend"]:
            print("  UNIT LOAD ACTIVE SUB DESCRIPTION")
        for name, load, phase, sub, desc in rows:
            print(f"  {name} {load} {phase} {sub} {desc}")
        return 0
    if cmd == "list-unit-files":
        patterns = [o for o in ops if not o.startswith("-")]
        seen = {}
        for d in unit_dirs(scope, uid):
            try:
                names = os.listdir(d)
            except OSError:
                continue
            for name in names:
                if not name.endswith(UNIT_SUFFIXES):
                    continue
                if name in seen:
                    continue
                fstate, path = find_unit_file(name, scope, uid)
                if not path and fstate != "masked":
                    continue
                en = _is_enabled(name, scope, uid, global_only, load_state(scope, uid))
                seen[name] = en
        if not opts["no_legend"]:
            print("UNIT FILE STATE PRESET")
        for name in sorted(seen):
            if patterns and not any(fnmatch.fnmatch(name, p) for p in patterns):
                continue
            print(f"{name} {seen[name]} enabled")
        if not seen and not opts["no_legend"]:
            print("\n0 unit files listed.")
        elif not opts["no_legend"]:
            print(f"\n{len(seen)} unit files listed.")
        return 0
    if cmd == "list-timers":
        st = load_state(scope, uid)
        patterns = [o for o in ops if not o.startswith("-")]
        entries = []
        for name, ent in (st.get("timers") or {}).items():
            if not isinstance(ent, dict):
                continue
            armed = bool(ent.get("armed"))
            live = False
            if armed:
                if ent.get("event_only"):
                    live = True
                elif proc_alive(ent.get("daemon_pid"), ent.get("daemon_starttime")):
                    live = True
            if patterns and not any(fnmatch.fnmatch(name, p) for p in patterns):
                continue
            if not opts["all"] and not live:
                continue
            next_us = int(ent.get("next_us") or 0) if live else 0
            service_unit = ent.get("service_unit") or (name[:-6] + ".service" if name.endswith(".timer") else name + ".service")
            entries.append({
                "unit": name, "next": next_us, "left": max(0, next_us - int(time.time() * 1e6)) if next_us else 0,
                "last": int(ent.get("last_us") or 0), "passed": 0,
                "activates": service_unit, "activates_time": 0,
            })
        entries.sort(key=lambda e: (e["next"] or 0, e["unit"]))
        if opts.get("json") or str(opts.get("output") or "").lower() == "json" or (opts.get("output") == "json"):
            print(json.dumps(entries, ensure_ascii=False))
            return 0
        if not opts["no_legend"]:
            print("NEXT LEFT LAST PASSED UNIT ACTIVATES")
        for e in entries:
            nxt = _format_short_timer(e["next"]) if e["next"] else "n/a"
            left = _format_duration(e["left"]) if e["left"] else "n/a"
            print(f"{nxt} {left} n/a n/a {e['unit']} {e['activates']}")
        if not opts["no_legend"]:
            print(f"\n{len(entries)} timers listed.")
        return 0
    if cmd == "list-jobs":
        # No queued jobs in fake manager; still surface units currently activating
        st = load_state(scope, uid)
        eff, procs = effective_units(scope, uid, st)
        patterns = [o for o in ops if not o.startswith("-")]
        rows = []
        for name, rec in eff.items():
            if rec.get("phase") == "activating":
                if patterns and not any(fnmatch.fnmatch(name, p) for p in patterns):
                    continue
                rows.append((name, "start", "running"))
        if not opts["no_legend"]:
            print("JOB UNIT TYPE STATE")
        for idx, (name, typ, statew) in enumerate(rows, 1):
            print(f"{idx} {name} {typ} {statew}")
        return 0
    if cmd == "list-sockets":
        print("LISTEN UNIT ACTIVATES")
        return 0
    if cmd == "list-machines":
        print("MACHINE CLASS SERVICE OS VERSION ADDRESSES")
        return 0
    if cmd in ("list-dependencies", "show-environment", "help", "--help"):
        return 0
    if cmd == "log-level":
        return 0
    eprint(f"Unknown command verb {cmd}.")
    return 1


def _format_short_timer(usec):
    try:
        t = time.time() if not usec else usec / 1e6
        lt = time.localtime(t)
        days = ["Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"]
        if abs(t - time.time()) < 20 * 3600:
            return time.strftime("%a %H:%M:%S", lt)
        return f"{days[(lt.tm_wday)]} {lt.tm_year}-{lt.tm_mon:02d}-{lt.tm_mday:02d} {lt.tm_hour:02d}:{lt.tm_min:02d}:{lt.tm_sec:02d}"
    except Exception:
        return "n/a"


def _format_duration(us):
    if not us or us <= 0:
        return "0s"
    s = int(float(us) / 1e6)
    if s < 60:
        return f"{s}s"
    if s < 3600:
        return f"{s // 60}min {s % 60}s"
    if s < 86400:
        return f"{s // 3600}h {s % 3600 // 60}min"
    return f"{s // 86400}d {s % 86400 // 3600}h"


def cmd_name_for_pid(pid):
    try:
        return open(f"/proc/{int(pid)}/comm").read().strip()
    except OSError:
        return "?"


# -------------------- loginctl / synthetic login state --------------------

def _login1_uid():
    if os.geteuid() != 0:
        return os.geteuid()
    su = os.environ.get("SUDO_UID") or os.environ.get("PKEXEC_UID")
    if su and su.isdigit():
        return int(su)
    try:
        pwd.getpwnam("droid")
        return pwd.getpwnam("droid").pw_uid
    except KeyError:
        return 0


def _session_leader_pid(uid, procs=None):
    if procs is None:
        procs = scan_procs()
    hpid = find_hyprland_pid(uid, procs)
    if hpid:
        return hpid
    for p in procs:
        if p["uid"] == uid and _argv_base(p) in ("quickshell", "start-hyprland"):
            return p["pid"]
    return 1


def _session_properties(uid, procs=None):
    name, gid, home, shell = uid_name_gid(uid)
    leader = _session_leader_pid(uid, procs)
    runtime = runtime_dir_for(uid)
    return {
        "Id": "1",
        "User": f"{uid}",
        "Name": name,
        "Seat": "seat0",
        "TTY": "tty1",
        "Display": ":0",
        "State": "active",
        "Type": "wayland",
        "Class": "user",
        "Active": "yes",
        "Remote": "no",
        "RemoteHost": "",
        "RemoteUser": "",
        "LockedHint": "no",
        "IdleHint": "no",
        "Leader": str(leader),
        "Scope": "session-1.scope",
        "Service": "wayland-session@Hyprland.service",
        "Desktop": "Hyprland",
        "VTNr": "1",
        "Audit": "0",
        "RuntimePath": runtime,
        "Home": home,
        "Shell": shell,
        "Timestamp": time.strftime("%a %Y-%m-%d %H:%M:%S UTC", time.gmtime()),
        "TimestampMonotonic": "0",
    }


def _user_properties(uid):
    name, gid, home, shell = uid_name_gid(uid)
    runtime = runtime_dir_for(uid)
    return {
        "UID": str(uid),
        "GID": str(gid),
        "Name": name,
        "RuntimePath": runtime,
        "Service": f"user@{uid}.service",
        "Slice": f"user-{uid}.slice",
        "State": "active",
        "Sessions": "1",
        "Display": "1",
        "Linger": "no",
        "IdleHint": "no",
        "Timestamp": time.strftime("%a %Y-%m-%d %H:%M:%S UTC", time.gmtime()),
        "TimestampMonotonic": "0",
        "Home": home,
        "Shell": shell,
    }


def _seat_properties(uid):
    return {
        "Id": "seat0",
        "ActiveSession": "1",
        "CanMultiSession": "yes",
        "CanTTY": "no",
        "CanGraphical": "yes",
        "Sessions": "1",
        "IdleHint": "no",
        "IdleSinceHint": "0",
        "IdleSinceHintMonotonic": "0",
    }


def _loginctl_parse(args):
    opts = {"no_legend": False, "props": [], "value": False, "no_pager": False,
            "user": False, "machine": None, "timestamp": None, "all": False,
            "quiet": False}
    positional = []
    cmd = None
    i = 0
    n = len(args)
    while i < n:
        a = args[i]
        if a == "--":
            positional.extend(args[i + 1:])
            break
        if a.startswith("-") and a != "-":
            if a in ("-n", "--no-legend"):
                opts["no_legend"] = True; i += 1; continue
            if a in ("--no-pager", "-l", "--full", "-a", "--all"):
                opts["no_pager"] = True; i += 1; continue
            if a in ("-q", "--quiet"):
                opts["quiet"] = True; i += 1; continue
            if a in ("-p", "--property"):
                if i + 1 < n:
                    opts["props"].extend(x for x in args[i + 1].split(",") if x)
                    i += 2
                else:
                    i += 1
                continue
            if a.startswith("--property="):
                opts["props"].extend(x for x in a.split("=", 1)[1].split(",") if x)
                i += 1; continue
            if a.startswith("-p") and len(a) > 2:
                opts["props"].extend(x for x in a[2:].split(",") if x)
                i += 1; continue
            if a == "-P":
                if i + 1 < n:
                    opts["props"].extend(x for x in args[i + 1].split(",") if x)
                    i += 2
                else:
                    i += 1
                continue
            if a == "--value":
                opts["value"] = True; i += 1; continue
            if a == "--timestamp":
                if i + 1 < n:
                    opts["timestamp"] = args[i + 1]; i += 2
                else:
                    i += 1
                continue
            if a.startswith("--timestamp="):
                opts["timestamp"] = a.split("=", 1)[1]; i += 1; continue
            if a == "--machine":
                if i + 1 < n:
                    opts["machine"] = args[i + 1]; i += 2
                else:
                    i += 1
                continue
            if a.startswith("--machine="):
                opts["machine"] = a.split("=", 1)[1]; i += 1; continue
            if a == "--user":
                opts["user"] = True; i += 1; continue
            if a.startswith("-"):
                i += 1; continue
        if cmd is None:
            cmd = a
        else:
            positional.append(a)
        i += 1
    return cmd, positional, opts


def _print_props(props, wanted, value):
    if not wanted:
        for k in props:
            print(f"{k}={props[k]}")
        return
    for p in wanted:
        v = props.get(p, "")
        if value:
            print(v)
        else:
            print(f"{p}={v}")


def cmd_loginctl(args):
    if "--version" in args or any(a == "--version" for a in args[:1]):
        print(f"systemd {VERSION} (o3-systemd compat)")
        return 0
    if "-h" in args or "--help" in args:
        print("loginctl [OPTIONS...] COMMAND ...  (o3-systemd compatibility layer)")
        return 0
    cmd, ops, opts = _loginctl_parse(args)
    uid = _login1_uid()
    uid = 1000 if uid_name_gid(1000)[0] != "1000" and os.path.exists("/home/droid") else uid
    # Prefer droid (the tablet's user) for synthetic session unless caller is a different human user
    if os.geteuid() != 0:
        uid = os.geteuid()
    elif not pwd.getpwuid(uid):
        uid = 1000
    if not cmd or cmd == "list-sessions":
        props = _session_properties(uid)
        if not opts["no_legend"]:
            print("SESSION  UID USER SEAT  TTY")
        print(f"      1 {uid} {props['Name']} seat0 tty1")
        if not opts["no_legend"]:
            print("\n1 sessions listed.")
        return 0
    if cmd == "list-users":
        props = _user_properties(uid)
        if not opts["no_legend"]:
            print(" UID USER  LINGER STATE")
        state = "active" if has_live_session(uid) else "online"
        print(f"{uid:>4} {props['Name']:<5} no     {state}")
        if not opts["no_legend"]:
            print(f"\n1 users listed.")
        return 0
    if cmd == "list-seats":
        if not opts["no_legend"]:
            print("SEAT")
        print("seat0")
        if not opts["no_legend"]:
            print("\n1 seats listed.")
        return 0
    if cmd == "show-session":
        props = _session_properties(uid)
        if ops and ops[0] not in ("", "1", "self", "auto", "c1"):
            eprint(f"Session {ops[0]} does not exist")
            return 1
        _print_props(props, opts["props"], opts["value"])
        return 0
    if cmd == "show-user":
        target = uid
        if ops and ops[0] not in ("", "self", "auto"):
            v = ops[0]
            if v.isdigit():
                target = int(v)
            else:
                try:
                    target = pwd.getpwnam(v).pw_uid
                except KeyError:
                    eprint(f"User {v} does not exist")
                    return 1
        if target != uid and not os.path.exists(uid_name_gid(target)[2]):
            eprint(f"User {target} does not exist")
            return 1
        props = _user_properties(target)
        _print_props(props, opts["props"], opts["value"])
        return 0
    if cmd == "show-seat":
        if ops and ops[0] not in ("", "seat0", "self"):
            eprint(f"Seat {ops[0]} does not exist")
            return 1
        _print_props(_seat_properties(uid), opts["props"], opts["value"])
        return 0
    if cmd in ("session-status", "user-status", "seat-status"):
        if cmd == "session-status":
            print(f"1 - {uid_name_gid(uid)[0]} (1000)")
            print("\t   Active: active")
            print("\t   Seat: seat0; tty1")
        elif cmd == "user-status":
            print(f"{uid_name_gid(uid)[0]} - {uid_name_gid(uid)[0]} (1000)")
            print(f"\t   State: active")
            print("\tSessions: 1")
        else:
            print("seat0")
            print("\tActive: yes")
            print("\t CanGraphical: yes")
        return 0
    if cmd in ("lock-session", "lock-sessions"):
        lock = "/usr/bin/omarchy-system-lock"
        if os.path.exists(lock):
            try:
                os.execv(lock, [lock])
            except OSError as e:
                eprint(f"loginctl: {e}")
                return 1
        return 0
    if cmd in ("unlock-session", "unlock-sessions"):
        # Unlock is only relock-safe when the compositor owns the lock; no-op success.
        return 0
    if cmd == "activate":
        return 0
    if cmd in ("suspend", "hibernate", "hybrid-sleep", "suspend-then-hibernate"):
        if cmd != "suspend":
            eprint(f"loginctl: {cmd} is not supported; suspending to RAM instead")
        sp = "/usr/local/bin/o3-suspend"
        if os.path.exists(sp):
            try:
                os.execv(sp, [sp])
            except OSError as e:
                eprint(f"loginctl: {e}")
                return 1
        return 0
    if cmd == "clear":
        return 0
    if cmd == "flush-caches":
        return 0
    if cmd in ("can-suspend",):
        print("yes")
        return 0
    if cmd in ("can-hibernate", "can-hybrid-sleep", "can-power-off", "can-reboot"):
        print("no")
        return 1 if cmd in ("can-power-off", "can-reboot") else 0
    if cmd in ("terminate-session", "terminate-user", "kill-session", "kill-user"):
        eprint("loginctl: terminating the live tablet session is disabled by o3")
        return 1
    if cmd in ("set-user-linger", "set-linger"):
        return 0
    if cmd in ("show-user-linger", "show-linger"):
        print("no")
        return 0
    if cmd == "inhibit":
        return 0
    if cmd in ("help", "--help", "-h"):
        print("loginctl [OPTIONS...] COMMAND ...  (o3-systemd compatibility layer)")
        return 0
    if cmd == "--version":
        print(f"systemd {VERSION} (o3-systemd compat)")
        return 0
    return 0


# -------------------- timedatectl / hostnamectl / localectl --------------------

def _read_timezone():
    try:
        t = open("/etc/timezone").read().strip()
        if t:
            return t
    except OSError:
        pass
    try:
        real = os.path.realpath("/etc/localtime")
        prefix = "/usr/share/zoneinfo/"
        if real.startswith(prefix):
            return real[len(prefix):]
    except OSError:
        pass
    return "UTC"


def _write_root_file(path, text, mode=0o644):
    tmp = path + f".o3tmp.{os.getpid()}"
    try:
        with open(tmp, "w", encoding="utf-8") as f:
            f.write(text)
        os.chmod(tmp, mode)
        os.replace(tmp, path)
        return True
    except OSError as e:
        eprint(f"o3: cannot write {path}: {e}")
        try:
            os.unlink(tmp)
        except OSError:
            pass
        return False


def _maybe_sudo_self(args, root_cmd):
    if os.geteuid() == 0:
        return None
    if os.environ.get("O3_PKEXEC_REINVOKED"):
        return None
    su = os.environ.get("SUDO_UID") or os.environ.get("PKEXEC_UID")
    if su and su.isdigit():
        return None
    # Try passwordless sudo to run ourselves as root.
    try:
        r = subprocess.run(["/usr/bin/sudo", "-n", "true"], stdout=subprocess.DEVNULL,
                           stderr=subprocess.DEVNULL, timeout=4)
    except Exception:
        r = None
    if r is not None and r.returncode == 0:
        prog = os.path.basename(sys.argv[0]) if len(sys.argv) and sys.argv[0] else ""
        front = "/usr/local/bin/" + prog if prog and os.path.exists("/usr/local/bin/" + prog) else None
        argv = ["/usr/bin/sudo", "-n", "/usr/bin/env", "O3_PKEXEC_REINVOKED=1"]
        if front:
            argv += [front] + list(args)
        else:
            argv += [PYTHON, SELF, root_cmd] + list(args)
        try:
            return subprocess.call(argv)
        except OSError:
            return None
    return None


def cmd_timedatectl(args):
    if "--version" in args:
        print(f"systemd {VERSION} (o3-systemd compat)")
        return 0
    if "-h" in args or "--help" in args:
        print("timedatectl [OPTIONS...] COMMAND ...  (o3-systemd compatibility layer)")
        return 0
    props_wanted = []
    value = False
    i = 0
    rest = []
    while i < len(args):
        a = args[i]
        if a in ("--no-pager", "--no-ask-password", "--adjust-system-clock", "-a", "--all"):
            i += 1; continue
        if a in ("-p", "--property"):
            if i + 1 < len(args):
                props_wanted.extend(x for x in args[i + 1].split(",") if x); i += 2
            else:
                i += 1
            continue
        if a.startswith("--property="):
            props_wanted.extend(x for x in a.split("=", 1)[1].split(",") if x); i += 1; continue
        if a.startswith("-p") and len(a) > 2:
            props_wanted.extend(x for x in a[2:].split(",") if x); i += 1; continue
        if a == "-P":
            if i + 1 < len(args):
                props_wanted.extend(x for x in args[i + 1].split(",") if x); i += 2
            else:
                i += 1
            value = True
            continue
        if a == "--value":
            value = True; i += 1; continue
        if a in ("-H", "--host", "-M", "--machine"):
            i += 2; continue
        if a.startswith("--host=") or a.startswith("--machine=") or a.startswith("-H") or a.startswith("-M"):
            i += 1; continue
        rest.append(a); i += 1
    cmd = rest[0] if rest else "status"
    ops = rest[1:]
    tz = _read_timezone()
    now = time.time()
    now_us = int(now * 1e6)
    tzinfo = time.localtime(now)
    utc_off = time.strftime("%z", tzinfo)
    if utc_off:
        utc_off = utc_off[:3] + ":" + utc_off[3:]
    props = {
        "Timezone": tz,
        "LocalRTC": "no",
        "CanNTP": "yes",
        "NTP": "yes",
        "NTPSynchronized": "yes",
        "TimeUSec": time.strftime("%a %Y-%m-%d %H:%M:%S UTC", time.gmtime(now)),
        "RTCTimeUSec": time.strftime("%a %Y-%m-%d %H:%M:%S UTC", time.gmtime(now)),
        "Time": time.strftime("%a %Y-%m-%d %H:%M:%S ", tzinfo) + tz,
        "LocalTime": time.strftime("%a %Y-%m-%d %H:%M:%S ", tzinfo) + tz + " (" + tz + ", " + utc_off + ")",
        "UniversalTime": time.strftime("%a %Y-%m-%d %H:%M:%S UTC", time.gmtime(now)),
        "RTCInLocalTZ": "no",
        "DST": "yes" if tzinfo.tm_isdst > 0 else "no",
    }
    if cmd in ("status", "show"):
        if props_wanted:
            _print_props(props, props_wanted, value)
            return 0
        if cmd == "show":
            for k in props:
                print(f"{k}={props[k]}")
            return 0
        print(f"               Local time: {props['LocalTime']}")
        print(f"           Universal time: {props['UniversalTime']}")
        print(f"                 RTC time: {props['RTCTimeUSec']}")
        print(f"                Time zone: {tz} ({tz}, {utc_off})")
        print("System clock synchronized: yes")
        print("              NTP service: active")
        print("          RTC in local TZ: no")
        return 0
    if cmd == "list-timezones":
        zones = set()
        base = "/usr/share/zoneinfo"
        if os.path.isdir(base):
            for root, dirs, files in os.walk(base):
                rel = os.path.relpath(root, base)
                top = rel.split(os.sep)[0]
                if top in ("posix", "right"):
                    dirs[:] = []
                    continue
                dirs[:] = [d for d in dirs if d not in ("posix", "right")]
                for f in files:
                    p = os.path.join(root, f)
                    try:
                        with open(p, "rb") as fh:
                            if fh.read(4) != b"TZif":
                                continue
                    except OSError:
                        continue
                    name = os.path.join(rel, f) if rel != "." else f
                    name = name.replace(os.sep, "/")
                    if name in ("posixrules", "Factory", "localtime") or name.startswith("posix/") or name.startswith("right/"):
                        continue
                    zones.add(name)
        if zones:
            for z in sorted(zones):
                print(z)
        else:
            print("UTC\nAsia/Shanghai\nAmerica/New_York\nEurope/London\nEurope/Berlin\nAsia/Tokyo")
        return 0
    if cmd == "set-timezone":
        if not ops:
            eprint("timedatectl: missing timezone")
            return 1
        zone = ops[0]
        if zone.startswith("/"):
            zone = zone.lstrip("/")
        if zone.startswith("zoneinfo/"):
            zone = zone[len("zoneinfo/"):]
        if ".." in zone.split("/") or not os.path.isfile("/usr/share/zoneinfo/" + zone):
            eprint(f"Failed to set time zone: Invalid or not installed time zone '{ops[0]}'")
            return 1
        if os.geteuid() != 0:
            rc = _maybe_sudo_self(args, "timedatectl")
            if rc is None:
                eprint("Failed to set time zone: Access denied")
                return 1
            return rc
        _write_root_file("/etc/timezone", zone + "\n", 0o644)
        try:
            tmp = "/etc/.localtime.o3tmp"
            if os.path.lexists(tmp):
                os.unlink(tmp)
            os.symlink("/usr/share/zoneinfo/" + zone, tmp)
            os.replace(tmp, "/etc/localtime")
        except OSError as e:
            eprint(f"Failed to set time zone: {e}")
            return 1
        if shutil.which("hwclock"):
            try:
                subprocess.run(["/usr/sbin/hwclock", "--systz"], stdout=subprocess.DEVNULL,
                               stderr=subprocess.DEVNULL, timeout=3)
            except Exception:
                pass
        print(f"Set timezone to {zone}.")
        return 0
    if cmd == "set-time":
        if os.geteuid() != 0:
            rc = _maybe_sudo_self(args, "timedatectl")
            return rc if rc is not None else 1
        if not ops:
            eprint("timedatectl: missing time")
            return 1
        spec = " ".join(ops)
        try:
            ep = subprocess.check_output(["/bin/date", "-d", spec, "+%s"], text=True,
                                         env={**os.environ, "LC_ALL": "C"}).strip()
            ts = int(ep)
            now = time.time()
            import ctypes
            libc = ctypes.CDLL("libc.so.6", use_errno=True)
            class Timespec(ctypes.Structure):
                _fields_ = [("tv_sec", ctypes.c_long), ("tv_nsec", ctypes.c_long)]
            tspec = Timespec(ts, 0)
            if libc.clock_settime(0, ctypes.byref(tspec)) != 0:
                eprint("Failed to set time: Operation not permitted")
                return 1
        except Exception as e:
            eprint(f"Failed to set time: {e}")
            return 1
        return 0
    if cmd == "set-local-rtc":
        if os.geteuid() != 0:
            rc = _maybe_sudo_self(args, "timedatectl")
            return rc if rc is not None else 1
        val = "yes" if ops and ops[0].lower() in ("1", "yes", "true", "on") else "no"
        path = "/etc/adjtime"
        try:
            cur = open(path).read().splitlines() if os.path.exists(path) else []
            cur = (cur + ["0.0 0 0.0", "0", "UTC"])[:3]
            cur[2] = "LOCAL" if val == "yes" else "UTC"
            _write_root_file(path, "\n".join(cur) + "\n")
        except Exception:
            pass
        return 0
    if cmd == "set-ntp":
        # No timesyncd here; accept the request and record desired state.
        with state_lock("system", 0):
            st = load_state("system", 0)
            st.setdefault("env", {})["O3_NTP"] = "yes" if ops and ops[0].lower() in ("1", "yes", "true", "on") else "no"
            save_state(st, "system", 0)
        return 0
    if cmd in ("timesync-status", "show-timesync"):
        print("Server: 223.5.5.5 (223.5.5.5)")
        print("Poll interval: 34min 8s (min: 32s; max 34min 8s)")
        print("Leap: normal")
        print("Version: 4")
        print("Stratum: 2")
        print("Reference: 203.107.6.88")
        print("Precision: 1us")
        print("Root distance: 24ms")
        print("Offset: 0.000s")
        print("Delay: 15ms")
        print("Jitter: 0.000s")
        print("Packet count: 1")
        print("Packet loss: 0.0%")
        return 0
    return 0


def cmd_hostnamectl(args):
    if "--version" in args:
        print(f"systemd {VERSION} (o3-systemd compat)")
        return 0
    if "-h" in args or "--help" in args:
        print("hostnamectl [OPTIONS...] COMMAND ...  (o3-systemd compatibility layer)")
        return 0
    json_fmt = None
    rest = []
    i = 0
    while i < len(args):
        a = args[i]
        if a in ("--no-ask-password", "--static", "--transient", "--pretty", "--apply"):
            i += 1; continue
        if a in ("-H", "--host", "-M", "--machine"):
            i += 2; continue
        if a.startswith("--json="):
            json_fmt = a.split("=", 1)[1]; i += 1; continue
        if a == "--json":
            json_fmt = "short"; i += 1; continue
        if a == "-j":
            json_fmt = "pretty" if sys.stdout.isatty() else "short"; i += 1; continue
        if a.startswith("--host=") or a.startswith("--machine="):
            i += 1; continue
        rest.append(a); i += 1
    cmd = rest[0] if rest else "status"
    ops = rest[1:]
    name = hostname()
    props = {
        "Static hostname": name,
        "Pretty hostname": name,
        "Transient hostname": name,
        "Icon name": "computer-tablet",
        "Chassis": "tablet",
        "Machine ID": open("/etc/machine-id").read().strip() if os.path.exists("/etc/machine-id") else "0" * 32,
        "Boot ID": boot_id(),
        "Virtualization": "",
        "Operating System": "Arch Linux ARM",
        "Kernel": os.uname().release,
        "Architecture": "arm64",
    }
    if cmd == "status":
        if json_fmt:
            obj = {"Hostname": name, "StaticHostname": name, "PrettyHostname": name,
                   "IconName": "computer-tablet", "Chassis": "tablet",
                   "MachineID": props["Machine ID"], "BootID": boot_id(),
                   "OperatingSystemPrettyName": "Arch Linux ARM",
                   "KernelRelease": os.uname().release, "Architecture": "arm64"}
            print(json.dumps(obj, indent=2 if json_fmt == "pretty" else None))
            return 0
        print(f" Static hostname: {props['Static hostname']}")
        print(f"       Icon name: {props['Icon name']}")
        print(f"         Chassis: tablet")
        print(f"      Machine ID: {props['Machine ID']}")
        print(f"         Boot ID: {props['Boot ID']}")
        print(f"  Virtualization: {props['Virtualization']}")
        print(f"Operating System: {props['Operating System']}")
        print(f"          Kernel: {props['Kernel']}")
        print(f"    Architecture: arm64")
        return 0
    if cmd in ("hostname", "icon-name", "chassis", "deployment", "location"):
        if not ops:
            print({"hostname": name, "icon-name": "computer-tablet", "chassis": "tablet",
                   "deployment": "", "location": ""}[cmd])
            return 0
        if cmd != "hostname":
            return 0
        val = ops[0]
        if os.geteuid() != 0:
            rc = _maybe_sudo_self(args, "hostnamectl")
            if rc is None:
                eprint("Failed to set hostname: Access denied")
                return 1
            return rc
        if not re.match(r"^[A-Za-z0-9]([A-Za-z0-9.-]*[A-Za-z0-9])?$", val):
            eprint(f"Invalid hostname: {val}")
            return 1
        if not _write_root_file("/etc/hostname", val + "\n"):
            return 1
        try:
            import ctypes
            libc = ctypes.CDLL("libc.so.6")
            libc.sethostname(val.encode(), len(val))
        except Exception:
            pass
        return 0
    if cmd == "set-hostname":
        if not ops:
            eprint("hostnamectl: missing hostname")
            return 1
        # delegate as hostname setter by calling ourselves mode
        return cmd_hostnamectl(["hostname"] + ops)
    if cmd in ("set-icon-name", "set-chassis", "set-deployment", "set-location", "set-tags"):
        if cmd == "set-chassis" and ops and os.geteuid() != 0:
            rc = _maybe_sudo_self(args, "hostnamectl")
            return rc if rc is not None else 0
        return 0
    return 0


def cmd_localectl(args):
    if "--version" in args:
        print(f"systemd {VERSION} (o3-systemd compat)")
        return 0
    if "-h" in args or "--help" in args:
        print("localectl [OPTIONS...] COMMAND ...  (o3-systemd compatibility layer)")
        return 0
    rest = []
    i = 0
    while i < len(args):
        a = args[i]
        if a in ("--no-pager", "--no-ask-password", "--no-convert", "-l", "--full"):
            i += 1; continue
        if a in ("-H", "--host", "-M", "--machine"):
            i += 2; continue
        if a.startswith("--host=") or a.startswith("--machine="):
            i += 1; continue
        rest.append(a); i += 1
    cmd = rest[0] if rest else "status"
    ops = rest[1:]
    kv = {}
    for k in ("LANG", "LANGUAGE", "LC_CTYPE", "LC_NUMERIC", "LC_TIME", "LC_COLLATE",
              "LC_MONETARY", "LC_MESSAGES", "LC_PAPER", "LC_NAME", "LC_ADDRESS",
              "LC_TELEPHONE", "LC_MEASUREMENT", "LC_IDENTIFICATION"):
        kv[k] = os.environ.get(k, "")
    if os.path.exists("/etc/locale.conf"):
        try:
            for line in open("/etc/locale.conf"):
                line = line.strip()
                if not line or line.startswith("#") or "=" not in line:
                    continue
                k, v = line.split("=", 1)
                v = v.strip().strip('"').strip("'")
                if k in kv:
                    kv[k] = v
                else:
                    kv[k] = v
        except OSError:
            pass
    vc = {}
    if os.path.exists("/etc/vconsole.conf"):
        try:
            for line in open("/etc/vconsole.conf"):
                line = line.strip()
                if not line or line.startswith("#") or "=" not in line:
                    continue
                k, v = line.split("=", 1)
                vc[k.strip()] = v.strip().strip('"').strip("'")
        except OSError:
            pass
    x11 = {"layout": "", "model": "", "variant": "", "options": ""}
    xkb = "/etc/X11/xorg.conf.d/00-keyboard.conf"
    if os.path.exists(xkb):
        try:
            txt = open(xkb).read()
            m = re.search(r'Option\s+"XkbLayout"\s+"([^"]*)"', txt)
            if m:
                x11["layout"] = m.group(1)
            m = re.search(r'Option\s+"XkbModel"\s+"([^"]*)"', txt)
            if m:
                x11["model"] = m.group(1)
            m = re.search(r'Option\s+"XkbVariant"\s+"([^"]*)"', txt)
            if m:
                x11["variant"] = m.group(1)
            m = re.search(r'Option\s+"XkbOptions"\s+"([^"]*)"', txt)
            if m:
                x11["options"] = m.group(1)
        except OSError:
            pass
    keymap = vc.get("KEYMAP", "us")
    if cmd == "status":
        print(f"System Locale: {kv.get('LANG', '')}")
        print(f"    VC Keymap: {keymap}")
        print(f"   X11 Layout: {x11['layout']}")
        if x11.get("variant"):
            print(f"  X11 Variant: {x11['variant']}")
        print(f"    X11 Model: {x11['model']}")
        if x11.get("options"):
            print(f"  X11 Options: {x11['options']}")
        return 0
    if cmd == "list-locales":
        locs = set()
        try:
            for line in open("/usr/share/i18n/SUPPORTED", encoding="utf-8", errors="replace"):
                line = line.strip()
                if not line or line.startswith("#"):
                    continue
                name, charset = line.split(None, 1)
                if "UTF-8" in charset or "utf8" in charset.lower():
                    locs.add(name + ".UTF-8")
        except OSError:
            pass
        try:
            out = subprocess.check_output(["/usr/bin/locale", "-a"], text=True, stderr=subprocess.DEVNULL)
            for x in out.splitlines():
                if x.strip():
                    locs.add(x.strip())
        except Exception:
            pass
        if not locs:
            locs.update(["C.UTF-8", "en_US.UTF-8", "zh_CN.UTF-8"])
        for x in sorted(locs):
            print(x)
        return 0
    if cmd == "list-keymaps":
        maps = set()
        base = "/usr/share/kbd/keymaps"
        if os.path.isdir(base):
            for root, dirs, files in os.walk(base):
                for f in files:
                    if f.endswith(".map.gz"):
                        name = f[:-len(".map.gz")]
                        if name != "include":
                            maps.add(name)
        for x in sorted(maps):
            print(x)
        return 0
    if cmd == "set-keymap":
        if not ops:
            eprint("localectl: missing keymap")
            return 1
        if os.geteuid() != 0:
            rc = _maybe_sudo_self(args, "localectl")
            return rc if rc is not None else 0
        name = ops[0]
        if not os.path.exists(f"/usr/share/kbd/keymaps/{name}.map.gz") and not any(
                os.path.exists(os.path.join(r, f"{name}.map.gz")) for r, _d, _f in os.walk("/usr/share/kbd/keymaps")):
            eprint(f"Failed to set keymap: Keymap {name} is not installed")
            return 1
        vc["KEYMAP"] = name
        lines = [f'{k}="{v}"' if " " in v else f"{k}={v}" for k, v in vc.items() if v]
        _write_root_file("/etc/vconsole.conf", "\n".join(lines) + "\n")
        return 0
    if cmd == "set-locale":
        if not ops:
            eprint("localectl: missing locale")
            return 1
        if os.geteuid() != 0:
            rc = _maybe_sudo_self(args, "localectl")
            return rc if rc is not None else 0
        new = {}
        for o in ops:
            if "=" in o:
                k, v = o.split("=", 1)
                new[k] = v
            else:
                new["LANG"] = o
        lines = [f'{k}="{v}"' if " " in v else f"{k}={v}" for k, v in new.items()]
        _write_root_file("/etc/locale.conf", "\n".join(lines) + "\n")
        return 0
    if cmd == "set-x11-keymap":
        if not ops:
            eprint("localectl: missing layout")
            return 1
        if os.geteuid() != 0:
            rc = _maybe_sudo_self(args, "localectl")
            return rc if rc is not None else 0
        layout = ops[0]
        model = ops[1] if len(ops) > 1 else ""
        variant = ops[2] if len(ops) > 2 else ""
        options = ops[3] if len(ops) > 3 else ""
        txt = 'Section "InputClass"\n    Identifier "system-keyboard"\n    MatchIsKeyboard "on"\n'
        txt += f'    Option "XkbLayout" "{layout}"\n'
        if model:
            txt += f'    Option "XkbModel" "{model}"\n'
        if variant:
            txt += f'    Option "XkbVariant" "{variant}"\n'
        if options:
            txt += f'    Option "XkbOptions" "{options}"\n'
        txt += "EndSection\n"
        try:
            os.makedirs("/etc/X11/xorg.conf.d", exist_ok=True)
        except OSError:
            pass
        _write_root_file("/etc/X11/xorg.conf.d/00-keyboard.conf", txt)
        return 0
    if cmd in ("list-x11-keymap-layouts", "list-x11-keymap-models",
               "list-x11-keymap-variants", "list-x11-keymap-options"):
        # Parse /usr/share/X11/xkb/rules/evdev.lst if available.
        fields = {
            "list-x11-keymap-layouts": "! layout",
            "list-x11-keymap-models": "! model",
            "list-x11-keymap-variants": "! variant",
            "list-x11-keymap-options": "! option",
        }
        want = fields[cmd]
        seen = set()
        try:
            in_sec = False
            for line in open("/usr/share/X11/xkb/rules/evdev.lst", encoding="utf-8", errors="replace"):
                if line.startswith("!"):
                    in_sec = line.strip().startswith(want)
                    continue
                if in_sec:
                    tok = line.strip().split()
                    if tok and tok[0] not in seen:
                        seen.add(tok[0])
                        print(tok[0])
        except OSError:
            pass
        return 0
    return 0


# -------------------- pkexec / uwsm / busctl --------------------

def _is_allowed_root_helper(path):
    if path not in (
        "/usr/lib/omdrop-core/omdrop-radio",
        "/usr/lib/omdrop/omdrop-discoverable",
    ):
        return False
    try:
        st = os.stat(path)
    except OSError:
        return False
    return bool(
        stat.S_ISREG(st.st_mode)
        and st.st_uid == 0
        and (st.st_mode & stat.S_IXUSR)
        and (st.st_mode & (stat.S_IWGRP | stat.S_IWOTH)) == 0
    )


def _exec_real(real_name, args):
    if os.path.isabs(real_name):
        path = real_name
    else:
        path = f"/usr/bin/{real_name}.o3-real"
        if not os.path.exists(path):
            path = f"/usr/bin/{real_name}"
    argv = [path] + list(args)
    try:
        os.execv(path, argv)
    except OSError as e:
        eprint(f"{path}: {e}")
        return 127 if getattr(e, "errno", None) == errno.ENOENT else 126


def cmd_pkexec(args):
    target_user = "root"
    keep_cwd = False
    i = 0
    n = len(args)
    while i < n:
        a = args[i]
        if a == "--":
            i += 1
            break
        if a == "--user":
            if i + 1 < n:
                target_user = args[i + 1]
                i += 2
            else:
                i += 1
            continue
        if a.startswith("--user="):
            target_user = a.split("=", 1)[1]
            i += 1
            continue
        if a == "--disable-internal-agent":
            i += 1
            continue
        if a == "--keep-cwd":
            keep_cwd = True
            i += 1
            continue
        if a.startswith("-"):
            # Unsupported option: use the real pkexec unchanged.
            return _exec_real("pkexec", args)
        break
    if i >= n:
        return _exec_real("pkexec", args)
    prog = args[i]
    rest = args[i + 1:]
    is_omdrop_helper = _is_allowed_root_helper(prog)
    uid = os.getuid()
    suid = os.environ.get("SUDO_UID") or str(uid)
    if target_user == "root":
        home, shell, user_name, logname = "/root", "/bin/bash", "root", "root"
        t_uid = 0
    else:
        try:
            pw = pwd.getpwnam(target_user)
            t_uid = pw.pw_uid
            home, shell, user_name, logname = pw.pw_dir, pw.pw_shell, pw.pw_name, pw.pw_name
        except KeyError:
            eprint(f"pkexec: user {target_user} does not exist")
            return 127
    # Check if passwordless sudo is usable (this tablet's droid user has NOPASSWD).
    sudo_ok = False
    sudo_argv = ["/usr/bin/sudo", "-n"]
    if target_user != "root":
        sudo_argv += ["-u", target_user]
    try:
        r = subprocess.run(sudo_argv + ["true"], stdout=subprocess.DEVNULL,
                           stderr=subprocess.DEVNULL, timeout=3)
        sudo_ok = (r.returncode == 0)
    except Exception:
        sudo_ok = False
    if not is_omdrop_helper and not sudo_ok:
        # No passwordless authorization available: fall back to real polkit pkexec.
        return _exec_real("pkexec", args)
    # Run with a sanitized environment (pkexec clears it; preserve a few display vars).
    env = {
        "PATH": "/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin",
        "HOME": home,
        "USER": user_name,
        "LOGNAME": logname,
        "SHELL": shell,
        "LANG": "C.UTF-8",
        "PKEXEC_UID": str(uid),
        "SUDO_UID": str(suid),
    }
    for k in ("TERM", "COLORTERM", "DISPLAY", "WAYLAND_DISPLAY", "XDG_RUNTIME_DIR",
              "XDG_SESSION_TYPE", "XDG_CURRENT_DESKTOP", "DBUS_SESSION_BUS_ADDRESS"):
        if k in os.environ:
            env[k] = os.environ[k]
    if is_omdrop_helper:
        # Preserve Omdrop helper's minimal env expectations.
        env = {
            "PATH": "/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin",
            "LANG": "C.1", "PKEXEC_UID": str(uid), "SUDO_UID": str(suid),
            "HOME": home, "USER": user_name, "LOGNAME": logname, "SHELL": shell,
        }
        env["LANG"] = "C.UTF-8"
    # Resolve program path for non-absolute names like env, usermod, tailscale...
    prog_path = prog
    if not os.path.isabs(prog):
        found = shutil.which(prog, path=env["PATH"])
        if not found:
            eprint(f"Error executing command as another user: No such file or directory")
            return 127
        prog_path = found
    argv = ["/usr/bin/sudo", "-n"]
    if target_user != "root":
        argv += ["-u", target_user]
    argv += ["/usr/bin/env", "-i"] + [f"{k}={v}" for k, v in env.items()] + [prog_path] + rest
    try:
        os.execve("/usr/bin/sudo", argv, os.environ.copy())
    except OSError as e:
        eprint(f"pkexec: {e}")
        return 127 if getattr(e, "errno", None) == errno.ENOENT else 126


def _is_omdrop_launch_context(cmd):
    if os.environ.get("O3_OMDROP_LAUNCH"):
        return True
    try:
        exe = os.readlink(f"/proc/{os.getppid()}/exe")
    except OSError:
        exe = ""
    if exe.endswith(" (deleted)"):
        exe = exe[:-10]
    if exe == "/usr/bin/omdrop":
        return True
    if cmd and os.path.basename(str(cmd[0])) == "omdrop":
        return True
    return False


def _legacy_launcher(prog, args):
    if os.path.exists(LEGACY_OMDROP):
        os.execv(PYTHON, [PYTHON, LEGACY_OMDROP, "launcher", prog] + list(args))
    return 1


def cmd_systemd_run_entry(args, prog="systemd-run"):
    if _is_omdrop_launch_context(None):
        return _legacy_launcher(prog, args)
    # Check cmd basename omdrop after parsing -- quickly (without full parse):
    i = 0
    while i < len(args):
        a = args[i]
        if a == "--":
            i += 1
            break
        if a.startswith("-"):
            # skip option values for known value options
            if "=" in a:
                i += 1
            elif a in ("-u", "--unit", "-p", "--property", "--description",
                       "--working-directory", "-E", "--setenv", "--on-active",
                       "--on-calendar", "--timer-property", "--slice", "--service-type",
                       "--uid", "--gid", "--nice", "--on-boot", "--on-startup",
                       "--on-unit-active", "--on-unit-inactive", "-H", "-M", "-C"):
                i += 2
            else:
                i += 1
            continue
        break
    if i < len(args) and os.path.basename(args[i]) == "omdrop":
        return _legacy_launcher(prog, args)
    return cmd_systemd_run(args, prog)


def cmd_uwsm(args):
    if not args:
        return 0
    cmd = args[0]
    if cmd == "stop":
        # Run as the desktop user so hyprctl reaches the real Wayland instance.
        uid = _login1_uid()
        env = get_manager_env("user", uid)
        env["XDG_RUNTIME_DIR"] = runtime_dir_for(uid)
        try:
            r = subprocess.run(["/usr/bin/hyprctl", "dispatch", "exit"], env=env,
                               stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            if r.returncode == 0:
                return 0
        except OSError:
            pass
        for c in (["/usr/local/bin/hyprctl", "dispatch", "exit"],
                  ["/usr/bin/hyprctl", "dispatch", "hl.dsp.exit()"]):
            if os.path.exists(c[0]):
                try:
                    os.execv(c[0], c)
                except OSError:
                    pass
        return 0
    if cmd == "start":
        # The session is already started by o3-drm-session; accept and return.
        return 0
    return 0


def cmd_uwsm_app(args, prog="uwsm-app"):
    if _is_omdrop_launch_context(args):
        return _legacy_launcher(prog, args)
    # parse options like the old shim, preserving -p values and --
    i = 0
    n = len(args)
    value_opts = {"--unit", "-u", "--property", "-p", "--description",
                  "--working-directory", "-E", "--setenv", "-G", "-S", "-T",
                  "-N", "--slice", "--service-type", "--slice-inherit"}
    while i < n:
        a = args[i]
        if a == "--":
            i += 1
            break
        if a in value_opts:
            i += 2
            continue
        if a.startswith("-"):
            i += 1
            continue
        break
    cmd = args[i:]
    if not cmd:
        eprint(f"{prog}: no command given")
        return 1
    if _is_omdrop_launch_context(cmd):
        return _legacy_launcher(prog, args)
    try:
        os.execvp(cmd[0], cmd)
    except OSError as e:
        eprint(f"{prog}: {cmd[0]}: {e}")
        return 127 if getattr(e, "errno", None) == errno.ENOENT else 1


def cmd_busctl(args):
    # Intercept `busctl --user --machine=<user>@ ...` by resolving the user's
    # session bus address and execing the real busctl without --machine.
    user_flag = False
    machine = None
    out = []
    i = 0
    n = len(args)
    passthrough = False
    while i < n:
        a = args[i]
        if passthrough:
            out.append(a)
            i += 1
            continue
        if a == "--":
            passthrough = True
            out.append(a)
            i += 1
            continue
        if a == "--user":
            user_flag = True
            out.append(a)
            i += 1
            continue
        if a == "--system":
            user_flag = False
            out.append(a)
            i += 1
            continue
        if a in ("--machine", "-M"):
            if i + 1 < n:
                machine = args[i + 1]
                i += 2
            else:
                i += 1
            continue
        if a.startswith("--machine="):
            machine = a.split("=", 1)[1]
            i += 1
            continue
        if a.startswith("-M") and len(a) > 2:
            machine = a[2:]
            i += 1
            continue
        if a in ("-H", "--host"):
            # pass host through; not supported but real handles/errors
            out.append(a)
            if i + 1 < n:
                out.append(args[i + 1])
            i += 2
            continue
        out.append(a)
        i += 1
    if user_flag and (machine is not None or not os.environ.get("DBUS_SESSION_BUS_ADDRESS")):
        uid = None
        if machine:
            u = machine.split("@", 1)[0]
            if u:
                if u.isdigit():
                    uid = int(u)
                else:
                    try:
                        uid = pwd.getpwnam(u).pw_uid
                    except KeyError:
                        uid = None
        if uid is None:
            if os.geteuid() == 0:
                uid = _login1_uid()
            else:
                uid = os.geteuid()
        env = get_manager_env("user", uid)
        addr = env.get("DBUS_SESSION_BUS_ADDRESS")
        if addr and os.environ.get("DBUS_SESSION_BUS_ADDRESS") != addr:
            os.environ["DBUS_SESSION_BUS_ADDRESS"] = addr
        if env.get("XDG_RUNTIME_DIR") and not os.environ.get("XDG_RUNTIME_DIR"):
            os.environ["XDG_RUNTIME_DIR"] = env["XDG_RUNTIME_DIR"]
    os.execv("/usr/bin/busctl.o3-real" if os.path.exists("/usr/bin/busctl.o3-real") else "/usr/bin/busctl",
             ["/usr/bin/busctl"] + out)


def cmd_session_bus(args):
    uid = int(args[0]) if args and args[0].isdigit() else _login1_uid()
    env = get_manager_env("user", uid)
    addr = env.get("DBUS_SESSION_BUS_ADDRESS", "")
    if addr:
        print(addr)
        return 0
    return 1


# -------------------- login1 D-Bus daemon --------------------

def _sleep_signal_path(uid):
    return os.path.join(state_dir("user", uid), "sleep-signal")


def _notify_sleep(uid, value):
    try:
        d = ensure_state_dir("user", uid)
        p = _sleep_signal_path(uid)
        tmp = p + f".tmp.{os.getpid()}"
        with open(tmp, "w", encoding="utf-8") as f:
            f.write("1\n" if value else "0\n")
        os.chmod(tmp, 0o666)
        os.replace(tmp, p)
    except OSError:
        pass


def cmd_login1_daemon(args):
    use_session = "--session" in args or os.environ.get("O3_LOGIND_SESSION") == "1"
    try:
        import dbus
        import dbus.service
        import dbus.mainloop.glib
        from gi.repository import GLib
    except Exception as e:
        eprint(f"o3-logind: python dbus/gi unavailable: {e}")
        return 1
    dbus.mainloop.glib.DBusGMainLoop(set_as_default=True)
    bus = dbus.SessionBus() if use_session else dbus.SystemBus()
    MANAGER_PATH = "/org/freedesktop/login1"
    SEAT_PATH = "/org/freedesktop/login1/seat/seat0"
    SESSION_ID = "1"
    SESSION_PATH = "/org/freedesktop/login1/session/_31"
    USER_PATH = "/org/freedesktop/login1/user/_1000"
    uid = 1000
    try:
        pw = pwd.getpwnam("droid")
        uid = pw.pw_uid
    except KeyError:
        uid = _login1_uid()
    name, gid, home, shell = uid_name_gid(uid)
    runtime = runtime_dir_for(uid)

    def dt_so(tup):
        return dbus.Struct((dbus.String(tup[0]), dbus.ObjectPath(tup[1])), signature="so")

    def dt_uo(tup):
        return dbus.Struct((dbus.UInt32(tup[0]), dbus.ObjectPath(tup[1])), signature="uo")

    def dt_approx(ts):
        return dbus.UInt64(int(ts * 1e6))

    def all_props_for(which):
        if which == "manager":
            return {
                "PreparingForSleep": dbus.Boolean(False),
                "InhibitDelayMaxUSec": dbus.UInt64(15000000),
                "InhibitDelayMaxSec": dbus.UInt64(15),
                "HandlePowerKey": dbus.String("ignore"),
                "HandleSuspendKey": dbus.String("ignore"),
                "HandleHibernateKey": dbus.String("ignore"),
                "HandleLidSwitch": dbus.String("ignore"),
                "HandleLidSwitchExternalPower": dbus.String("ignore"),
                "HandleLidSwitchDocked": dbus.String("ignore"),
                "IdleAction": dbus.String("ignore"),
                "IdleActionUSec": dbus.UInt64(0),
                "SleepOperation": dbus.String("suspend"),
                "KillUserProcesses": dbus.Boolean(False),
                "KillOnlyUsers": dbus.Array([], signature="s"),
                "KillExcludeUsers": dbus.Array([dbus.String("root")], signature="s"),
                "SessionsMax": dbus.UInt32(8192),
                "NAutoVTs": dbus.UInt32(6),
                "HoldoffTimeoutUSec": dbus.UInt64(30000000),
                "RuntimeDirectoryInodesMax": dbus.UInt64(524288),
            }
        if which == "seat":
            return {
                "Id": dbus.String("seat0"),
                "ActiveSession": dt_so((SESSION_ID, SESSION_PATH)),
                "CanMultiSession": dbus.Boolean(True),
                "CanTTY": dbus.Boolean(False),
                "CanGraphical": dbus.Boolean(True),
                "Sessions": dbus.Array([dt_so((SESSION_ID, SESSION_PATH))], signature="(so)"),
                "IdleHint": dbus.Boolean(False),
                "IdleSinceHint": dbus.UInt64(0),
                "IdleSinceHintMonotonic": dbus.UInt64(0),
            }
        if which == "session":
            return {
                "Id": dbus.String(SESSION_ID),
                "User": dt_uo((uid, USER_PATH)),
                "Name": dbus.String(name),
                "Seat": dt_so(("seat0", SEAT_PATH)),
                "TTY": dbus.String("tty1"),
                "Display": dbus.String(":0"),
                "Remote": dbus.Boolean(False),
                "RemoteHost": dbus.String(""),
                "RemoteUser": dbus.String(""),
                "Service": dbus.String("wayland-session@Hyprland.service"),
                "Desktop": dbus.String("Hyprland"),
                "Scope": dbus.String("session-1.scope"),
                "Leader": dbus.UInt32(int(_session_leader_pid(uid))),
                "Type": dbus.String("wayland"),
                "Class": dbus.String("user"),
                "State": dbus.String("active"),
                "Active": dbus.Boolean(True),
                "LockedHint": dbus.Boolean(False),
                "IdleHint": dbus.Boolean(False),
                "Timestamp": dt_approx(time.time()),
                "TimestampMonotonic": dbus.UInt64(0),
                "VTNr": dbus.UInt32(1),
                "Audit": dbus.UInt32(0),
            }
        if which == "user":
            return {
                "UID": dbus.UInt32(uid),
                "GID": dbus.UInt32(gid),
                "Name": dbus.String(name),
                "RuntimePath": dbus.String(runtime),
                "Service": dbus.String(f"user@{uid}.service"),
                "Slice": dbus.String(f"user-{uid}.slice"),
                "State": dbus.String("active"),
                "Sessions": dbus.Array([dt_so((SESSION_ID, SESSION_PATH))], signature="(so)"),
                "Display": dt_so((SESSION_ID, SESSION_PATH)),
                "Linger": dbus.Boolean(False),
                "IdleHint": dbus.Boolean(False),
                "Timestamp": dt_approx(time.time()),
                "TimestampMonotonic": dbus.UInt64(0),
                "Home": dbus.String(home),
                "Shell": dbus.String(shell),
            }
        return {}

    class PropsMixin:
        _which = "manager"

        def _props(self, iface=None):
            return all_props_for(self._which)

        @dbus.service.method("org.freedesktop.DBus.Properties", in_signature="ss", out_signature="v")
        def Get(self, iface, prop):
            d = self._props(iface)
            if prop in d:
                return d[prop]
            raise dbus.exceptions.DBusException(
                f"No such property '{prop}' on interface '{iface}'",
                name="org.freedesktop.DBus.Error.UnknownProperty")

        @dbus.service.method("org.freedesktop.DBus.Properties", in_signature="s", out_signature="a{sv}")
        def GetAll(self, iface):
            return self._props(iface)

        @dbus.service.method("org.freedesktop.DBus.Properties", in_signature="ssv")
        def Set(self, iface, prop, value):
            if prop in ("LockedHint", "IdleHint"):
                return
            raise dbus.exceptions.DBusException(
                f"Property '{prop}' is read-only",
                name="org.freedesktop.DBus.Error.PropertyReadOnly")

    inhibitors = []
    inh_lock = threading.Lock()
    service_conn = None

    def _sender_pid_uid(sender):
        if not sender:
            return os.getpid(), os.geteuid()
        try:
            dbus_obj = bus.get_object("org.freedesktop.DBus", "/org/freedesktop/DBus")
            dbus_iface = dbus.Interface(dbus_obj, "org.freedesktop.DBus")
            pid = int(dbus_iface.GetConnectionUnixProcessID(sender))
            u = int(dbus_iface.GetConnectionUnixUser(sender))
            return pid, u
        except Exception:
            return os.getpid(), os.geteuid()

    def _remove_inhibitor(rec):
        with inh_lock:
            if rec in inhibitors:
                try:
                    inhibitors.remove(rec)
                except ValueError:
                    pass
        try:
            rec["sock"].close()
        except Exception:
            pass

    def _watch_inhibitor(rec):
        s = rec["sock"]
        try:
            while True:
                data = s.recv(1)
                if not data:
                    break
        except OSError:
            pass
        finally:
            _remove_inhibitor(rec)

    class Manager(PropsMixin, dbus.service.Object):
        _which = "manager"

        def __init__(self, bus):
            super().__init__(bus, MANAGER_PATH)
            self._preparing = False

        @dbus.service.signal("org.freedesktop.login1.Manager", signature="b")
        def PrepareForSleep(self, start):
            pass

        @dbus.service.signal("org.freedesktop.login1.Manager", signature="b")
        def PrepareForShutdown(self, start):
            pass

        @dbus.service.method("org.freedesktop.login1.Manager", in_signature="ssss",
                             out_signature="h", sender_keyword="sender")
        def Inhibit(self, what, who, why, mode, sender=None):
            what = str(what)
            who = str(who)
            why = str(why)
            mode = str(mode)
            if mode not in ("block", "delay"):
                raise dbus.exceptions.DBusException(
                    "Invalid inhibitor mode", name="org.freedesktop.DBus.Error.InvalidArgs")
            a, b = socket.socketpair()
            pid, p_uid = _sender_pid_uid(sender)
            rec = {"what": what, "who": who, "why": why, "mode": mode,
                   "uid": int(p_uid), "pid": int(pid), "sock": b}
            with inh_lock:
                inhibitors.append(rec)
            t = threading.Thread(target=_watch_inhibitor, args=(rec,), daemon=True)
            t.start()
            u = dbus.types.UnixFd(a.fileno())
            a.close()
            def _close_dup():
                try:
                    fd = u.take()
                    if fd is not None:
                        try:
                            os.close(fd)
                        except OSError:
                            pass
                except Exception:
                    pass
                return False
            GLib.timeout_add(250, _close_dup)
            self._log(f"Inhibit {mode} what={what} who={who} why={why} pid={pid}")
            return u

        @dbus.service.method("org.freedesktop.login1.Manager", in_signature="",
                             out_signature="a(ssssuu)")
        def ListInhibitors(self):
            with inh_lock:
                rows = []
                for r in list(inhibitors):
                    rows.append((dbus.String(r["what"]), dbus.String(r["who"]),
                                 dbus.String(r["why"]), dbus.String(r["mode"]),
                                 dbus.UInt32(r["uid"]), dbus.UInt32(r["pid"])))
            return dbus.Array(rows, signature="(ssssuu)")

        @dbus.service.method("org.freedesktop.login1.Manager", in_signature="s",
                             out_signature="o")
        def GetSession(self, sid):
            if str(sid) in ("", "1", "auto", "self", "c1"):
                return dbus.ObjectPath(SESSION_PATH)
            raise dbus.exceptions.DBusException(f"No session '{sid}' known",
                                                name="org.freedesktop.login1.NoSuchSession")

        @dbus.service.method("org.freedesktop.login1.Manager", in_signature="u",
                             out_signature="o")
        def GetSessionByPID(self, pid):
            return dbus.ObjectPath(SESSION_PATH)

        @dbus.service.method("org.freedesktop.login1.Manager", in_signature="u",
                             out_signature="o")
        def GetUser(self, u):
            if int(u) == uid:
                return dbus.ObjectPath(USER_PATH)
            raise dbus.exceptions.DBusException(f"No user '{u}' known",
                                                name="org.freedesktop.login1.NoSuchUser")

        @dbus.service.method("org.freedesktop.login1.Manager", in_signature="u",
                             out_signature="o")
        def GetUserByPID(self, pid):
            return dbus.ObjectPath(USER_PATH)

        @dbus.service.method("org.freedesktop.login1.Manager", in_signature="s",
                             out_signature="o")
        def GetSeat(self, seat):
            if str(seat) in ("", "seat0", "auto"):
                return dbus.ObjectPath(SEAT_PATH)
            raise dbus.exceptions.DBusException(f"No seat '{seat}' known",
                                                name="org.freedesktop.login1.NoSuchSeat")

        @dbus.service.method("org.freedesktop.login1.Manager", in_signature="",
                             out_signature="a(susso)")
        def ListSessions(self):
            return dbus.Array([
                dbus.Struct((dbus.String(SESSION_ID), dbus.UInt32(uid),
                             dbus.String(name), dbus.String("seat0"),
                             dbus.ObjectPath(SESSION_PATH)), signature="susso"),
            ], signature="(susso)")

        @dbus.service.method("org.freedesktop.login1.Manager", in_signature="",
                             out_signature="a(uso)")
        def ListUsers(self):
            return dbus.Array([
                dbus.Struct((dbus.UInt32(uid), dbus.String(name),
                             dbus.ObjectPath(USER_PATH)), signature="uso"),
            ], signature="(uso)")

        @dbus.service.method("org.freedesktop.login1.Manager", in_signature="",
                             out_signature="a(so)")
        def ListSeats(self):
            return dbus.Array([
                dbus.Struct((dbus.String("seat0"), dbus.ObjectPath(SEAT_PATH)),
                            signature="so"),
            ], signature="(so)")

        @dbus.service.method("org.freedesktop.login1.Manager", in_signature="s",
                             out_signature="")
        def LockSession(self, sid):
            self._do_lock()

        @dbus.service.method("org.freedesktop.login1.Manager", in_signature="",
                             out_signature="")
        def LockSessions(self):
            self._do_lock()

        @dbus.service.method("org.freedesktop.login1.Manager", in_signature="s",
                             out_signature="")
        def UnlockSession(self, sid):
            pass

        @dbus.service.method("org.freedesktop.login1.Manager", in_signature="",
                             out_signature="")
        def UnlockSessions(self):
            pass

        @dbus.service.method("org.freedesktop.login1.Manager", in_signature="s",
                             out_signature="")
        def ActivateSession(self, sid):
            pass

        @dbus.service.method("org.freedesktop.login1.Manager", in_signature="ss",
                             out_signature="")
        def ActivateSessionOnSeat(self, sid, seat):
            pass

        @dbus.service.method("org.freedesktop.login1.Manager", in_signature="b",
                             out_signature="")
        def Suspend(self, interactive):
            self._do_suspend()

        @dbus.service.method("org.freedesktop.login1.Manager", in_signature="b",
                             out_signature="")
        def Hibernate(self, interactive):
            raise dbus.exceptions.DBusException("Hibernate is not supported on this tablet",
                                                name="org.freedesktop.login1.NotSupported")

        @dbus.service.method("org.freedesktop.login1.Manager", in_signature="b",
                             out_signature="")
        def HybridSleep(self, interactive):
            raise dbus.exceptions.DBusException("HybridSleep is not supported on this tablet",
                                                name="org.freedesktop.login1.NotSupported")

        @dbus.service.method("org.freedesktop.login1.Manager", in_signature="b",
                             out_signature="")
        def PowerOff(self, interactive):
            self._refuse("PowerOff")

        @dbus.service.method("org.freedesktop.login1.Manager", in_signature="b",
                             out_signature="")
        def Reboot(self, interactive):
            self._refuse("Reboot")

        @dbus.service.method("org.freedesktop.login1.Manager", in_signature="b",
                             out_signature="")
        def Halt(self, interactive):
            self._refuse("Halt")

        @dbus.service.method("org.freedesktop.login1.Manager", in_signature="",
                             out_signature="s")
        def CanPowerOff(self):
            return "no"

        @dbus.service.method("org.freedesktop.login1.Manager", in_signature="",
                             out_signature="s")
        def CanReboot(self):
            return "no"

        @dbus.service.method("org.freedesktop.login1.Manager", in_signature="",
                             out_signature="s")
        def CanHalt(self):
            return "no"

        @dbus.service.method("org.freedesktop.login1.Manager", in_signature="",
                             out_signature="s")
        def CanSuspend(self):
            return "yes"

        @dbus.service.method("org.freedesktop.login1.Manager", in_signature="",
                             out_signature="s")
        def CanHibernate(self):
            return "no"

        @dbus.service.method("org.freedesktop.login1.Manager", in_signature="",
                             out_signature="s")
        def CanHybridSleep(self):
            return "no"

        @dbus.service.method("org.freedesktop.login1.Manager", in_signature="",
                             out_signature="s")
        def CanRebootToFirmwareSetup(self):
            return "no"

        @dbus.service.method("org.freedesktop.login1.Manager", in_signature="",
                             out_signature="s")
        def CanRebootToBootLoaderMenu(self):
            return "no"

        @dbus.service.method("org.freedesktop.login1.Manager", in_signature="",
                             out_signature="s")
        def CanRebootToBootLoaderEntry(self):
            return "no"

        @dbus.service.method("org.freedesktop.login1.Manager", in_signature="ubb",
                             out_signature="")
        def SetUserLinger(self, u, enable, interactive):
            pass

        @dbus.service.method("org.freedesktop.login1.Manager", in_signature="ss",
                             out_signature="")
        def SetWallMessage(self, msg, interactive):
            pass

        @dbus.service.method("org.freedesktop.login1.Manager", in_signature="s",
                             out_signature="s")
        def GetSessionByPID2(self, pid):
            return SESSION_PATH

        # Additional non-critical manager methods

        def _log(self, msg):
            try:
                sys.stderr.write(f"[o3-logind] {msg}\n")
                sys.stderr.flush()
            except Exception:
                pass

        def _refuse(self, action):
            self._log(f"refused {action}: temporary root would be lost; use o3-exit")
            raise dbus.exceptions.DBusException(
                "重启/关机已禁用：会丢失临时 root。请用 o3-exit 回到 Android",
                name="org.freedesktop.login1.NotSupported")

        def _do_lock(self):
            def run():
                try:
                    env = get_manager_env("user", uid)
                    env["XDG_RUNTIME_DIR"] = runtime
                    cmd = ["/usr/bin/omarchy-shell", "lock", "lock"]
                    if not os.path.exists(cmd[0]):
                        cmd = ["/usr/bin/omarchy-system-lock"]
                    if not os.path.exists(cmd[0]):
                        return
                    kwargs = {"env": env, "stdout": subprocess.DEVNULL, "stderr": subprocess.DEVNULL}
                    if os.geteuid() == 0:
                        kwargs["preexec_fn"] = _drop_priv_fn(uid, gid)
                    subprocess.Popen(cmd, **kwargs)
                except Exception as e:
                    self._log(f"lock failed: {e}")
            threading.Thread(target=run, daemon=True).start()

        def _do_suspend(self):
            def run():
                self._log("Suspend requested via login1; delegating to o3-suspend")
                threading.Thread(target=self._emit_sleep, args=(True,), daemon=True).start()
                try:
                    env = get_manager_env("user", uid)
                    env["XDG_RUNTIME_DIR"] = runtime
                    kwargs = {"env": env, "stdout": subprocess.DEVNULL, "stderr": subprocess.DEVNULL}
                    if os.geteuid() == 0:
                        kwargs["preexec_fn"] = _drop_priv_fn(uid, gid)
                    subprocess.Popen(["/usr/local/bin/o3-suspend"], **kwargs)
                except Exception as e:
                    self._log(f"suspend launch failed: {e}")
                    threading.Thread(target=self._emit_sleep, args=(False,), daemon=True).start()
            threading.Thread(target=run, daemon=True).start()

        def _emit_sleep(self, val):
            def do():
                self.PrepareForSleep(bool(val))
                return False
            GLib.idle_add(do)

        @dbus.service.method("org.freedesktop.login1.Manager", in_signature="b",
                             out_signature="")
        def EmitSleepSignal(self, value):
            self.PrepareForSleep(bool(value))

        def _poll_sleep_signal(self):
            p = _sleep_signal_path(uid)
            last = None
            try:
                last = open(p, "r", encoding="utf-8").read().strip()
            except OSError:
                last = None
            def check():
                nonlocal last
                try:
                    cur = open(p, "r", encoding="utf-8").read().strip()
                except OSError:
                    cur = None
                if cur != last:
                    last = cur
                    if cur == "1":
                        self.PrepareForSleep(True)
                    elif cur == "0":
                        self.PrepareForSleep(False)
                return True
            GLib.timeout_add(200, check)

    class Seat(PropsMixin, dbus.service.Object):
        _which = "seat"

        def __init__(self, bus):
            super().__init__(bus, SEAT_PATH)

        @dbus.service.method("org.freedesktop.login1.Seat", in_signature="", out_signature="")
        def Terminate(self):
            raise dbus.exceptions.DBusException("Cannot terminate the tablet seat",
                                                name="org.freedesktop.login1.NotSupported")

        @dbus.service.method("org.freedesktop.login1.Seat", in_signature="s", out_signature="")
        def ActivateSession(self, sid):
            pass

        @dbus.service.method("org.freedesktop.login1.Seat", in_signature="b", out_signature="")
        def SetIdleHint(self, idle):
            pass

    class Session(PropsMixin, dbus.service.Object):
        _which = "session"

        def __init__(self, bus):
            super().__init__(bus, SESSION_PATH)

        @dbus.service.method("org.freedesktop.login1.Session", in_signature="", out_signature="")
        def Activate(self):
            pass

        @dbus.service.method("org.freedesktop.login1.Session", in_signature="", out_signature="")
        def Lock(self):
            mgr._do_lock()

        @dbus.service.method("org.freedesktop.login1.Session", in_signature="", out_signature="")
        def Unlock(self):
            pass

        @dbus.service.method("org.freedesktop.login1.Session", in_signature="", out_signature="")
        def Terminate(self):
            raise dbus.exceptions.DBusException("Cannot terminate the live tablet session",
                                                name="org.freedesktop.login1.NotSupported")

        @dbus.service.method("org.freedesktop.login1.Session", in_signature="b", out_signature="")
        def SetIdleHint(self, idle):
            pass

        @dbus.service.method("org.freedesktop.login1.Session", in_signature="ss", out_signature="")
        def Kill(self, whom, sig):
            pass

    class User(PropsMixin, dbus.service.Object):
        _which = "user"

        def __init__(self, bus):
            super().__init__(bus, USER_PATH)

        @dbus.service.method("org.freedesktop.login1.User", in_signature="", out_signature="")
        def Terminate(self):
            raise dbus.exceptions.DBusException("Cannot terminate the live tablet user",
                                                name="org.freedesktop.login1.NotSupported")

        @dbus.service.method("org.freedesktop.login1.User", in_signature="b", out_signature="")
        def SetIdleHint(self, idle):
            pass

        @dbus.service.method("org.freedesktop.login1.User", in_signature="ss", out_signature="")
        def Kill(self, whom, sig):
            pass

    try:
        bus_name = dbus.service.BusName("org.freedesktop.login1", bus=bus, allow_replacement=False,
                                        replace_existing=False, do_not_queue=True)
    except Exception as e:
        eprint(f"o3-logind: cannot own org.freedesktop.login1: {e}")
        return 1
    mgr = Manager(bus)
    seat = Seat(bus)
    sess = Session(bus)
    user = User(bus)
    mgr._poll_sleep_signal()
    # Keep a reference so the service stays alive.
    service_conn = (bus, bus_name, mgr, seat, sess, user, inhibitors)
    print("o3 login1 ready", flush=True)
    try:
        GLib.MainLoop().run()
    except KeyboardInterrupt:
        pass
    return 0


def cmd_o3_patch_dbus_services():
    """Patch /usr/share/dbus-1/system-services Exec=/bin/false entries.
    Called by o3-patch-omarchy (idempotent, root only)."""
    svc_dir = "/usr/share/dbus-1/system-services"
    if not os.path.isdir(svc_dir):
        return 0
    changed = 0
    for fname in sorted(os.listdir(svc_dir)):
        if not fname.endswith(".service"):
            continue
        p = os.path.join(svc_dir, fname)
        try:
            with open(p, "r", encoding="utf-8", errors="replace") as f:
                text = f.read()
        except OSError:
            continue
        if fname not in PATCHABLE_DBUS_SERVICES:
            # Restore any previously patched unsupported D-Bus service files.
            bak = p + ".o3-orig"
            if os.path.exists(bak) and "o3-dbus-activate" in text:
                try:
                    shutil.copy2(bak, p)
                except OSError:
                    pass
            continue
        if "Exec=/bin/false" not in text and "Exec = /bin/false" not in text:
            continue
        sysd = None
        for line in text.splitlines():
            if line.strip().startswith("SystemdService="):
                sysd = line.split("=", 1)[1].strip()
                break
        if not sysd:
            continue
        if fname == "org.freedesktop.login1.service":
            new_exec = "/usr/local/bin/o3-logind-daemon"
        elif fname == "org.freedesktop.systemd1.service":
            continue
        else:
            new_exec = f"/usr/local/bin/o3-dbus-activate {sysd}"
        if f"Exec={new_exec}" in text:
            continue
        bak = p + ".o3-orig"
        if not os.path.exists(bak):
            try:
                shutil.copy2(p, bak)
            except OSError:
                pass
        out_lines = []
        for line in text.splitlines(keepends=True):
            if line.strip().startswith("Exec=") and "/bin/false" in line:
                out_lines.append(f"Exec={new_exec}\n")
            else:
                out_lines.append(line)
        tmp = p + ".o3tmp"
        try:
            with open(tmp, "w", encoding="utf-8") as f:
                f.writelines(out_lines)
            shutil.copymode(p, tmp)
            os.replace(tmp, p)
            changed += 1
        except OSError as e:
            eprint(f"o3-patch-dbus: {p}: {e}")
            try:
                os.unlink(tmp)
            except OSError:
                pass
    if changed:
        print(f"o3-patch-dbus: patched {changed} D-Bus system service file(s)")
    return 0


USR_BIN_WRAPPERS = (
    "systemctl", "journalctl", "loginctl", "timedatectl", "hostnamectl",
    "localectl", "systemd-run", "systemd-inhibit", "systemd-cat",
    "systemd-notify", "pkexec", "busctl",
)

PATCHABLE_DBUS_SERVICES = {
    "io.github.t4t5.Owly.service",
    "org.bluez.service",
    "org.freedesktop.login1.service",
}


def cmd_install_usr_bin_wrappers():
    """Install /usr/bin absolute-path wrappers for the unified fake systemd
    tools so scripts invoking /usr/bin/systemctl, /usr/bin/systemd-run,
    /usr/bin/pkexec, /usr/bin/systemd-inhibit, /usr/bin/busctl etc. also
    route through o3-systemd. Original binaries are preserved as .o3-real."""
    if os.geteuid() != 0:
        eprint("o3-patch-usr-bin: must run as root")
        return 1
    changed = 0
    for tool in USR_BIN_WRAPPERS:
        local = "/usr/local/bin/" + tool
        target = "/usr/bin/" + tool
        if not os.path.exists(local):
            continue
        wrapper = (
            "#!/bin/sh\n"
            "# o3-systemd wrapper: route /usr/bin/%s to the unified fake-systemd layer.\n"
            "exec /usr/local/bin/%s \"$@\"\n" % (tool, tool)
        )
        is_wrapper = False
        if os.path.lexists(target):
            try:
                if os.path.islink(target):
                    if os.path.realpath(target) == local:
                        is_wrapper = True
                else:
                    with open(target, "rb") as f:
                        cur = f.read(4096)
                    if b"o3-systemd wrapper" in cur:
                        is_wrapper = True
            except OSError:
                pass
        real = target + ".o3-real"
        if not is_wrapper and not os.path.exists(real):
            if os.path.lexists(target):
                try:
                    os.rename(target, real)
                except OSError as e:
                    eprint(f"o3-patch-usr-bin: cannot preserve {target}: {e}")
                    continue
        if is_wrapper:
            continue
        tmp = target + ".o3tmp"
        try:
            with open(tmp, "w", encoding="utf-8") as f:
                f.write(wrapper)
            os.chmod(tmp, 0o755)
            os.replace(tmp, target)
            changed += 1
        except OSError as e:
            eprint(f"o3-patch-usr-bin: cannot write {target}: {e}")
            try:
                os.unlink(tmp)
            except OSError:
                pass
    if changed:
        print(f"o3-patch-usr-bin: installed/updated {changed} /usr/bin wrapper(s)")
    return 0


# -------------------- main dispatch --------------------

def cmd_dbus_activate(args):
    """Fallback launcher for system-scope D-Bus .service files whose Exec was
    /bin/false (they only declared SystemdService=).  Runs a known daemon
    directly with the same minimal environment as dbus-daemon would."""
    if not args:
        return 1
    svc = args[0]
    table = {
        "owlyd.service": "/usr/lib/owly/owlyd",
        "dbus-org.freedesktop.login1.service": "/usr/local/bin/o3-logind-daemon",
        "org.freedesktop.login1.service": "/usr/local/bin/o3-logind-daemon",
        "dbus-org.bluez.service": ("/opt/o3-bt-venv/bin/python -u /usr/local/bin/o3-bluez-shim"
                                  if os.path.exists("/opt/o3-bt-venv/bin/python")
                                  else "/usr/lib/bluetooth/bluetoothd"),
        "wpa_supplicant.service": "/usr/bin/wpa_supplicant -u -s -O /run/wpa_supplicant",
        "systemd-logind.service": "/usr/local/bin/o3-logind-daemon",
    }
    if svc in table:
        cmd = shlex.split(table[svc])
    else:
        unit = svc if svc.endswith(".service") else svc + ".service"
        ud = load_unit(unit, "system", 0)
        starts = ud.get("exec_start") or []
        if not starts:
            eprint(f"o3-dbus-activate: no launcher for {svc}")
            return 1
        pc = parse_command_spec(starts[0], "system", 0, unit)
        if not pc or not pc.get("argv"):
            return 1
        cmd = pc["argv"]
    env = get_manager_env("system", 0)
    try:
        os.execvpe(cmd[0], cmd, env)
    except OSError as e:
        eprint(f"o3-dbus-activate: {cmd[0]}: {e}")
        return 127


def main(argv):
    if not argv:
        eprint("o3-systemd: missing mode")
        return 2
    mode = argv[0]
    rest = argv[1:]
    try:
        if mode in ("systemctl", "reboot", "poweroff", "halt", "shutdown", "telinit"):
            if mode in ("reboot", "poweroff", "halt"):
                rest = [mode] + rest
            elif mode == "shutdown":
                # shutdown [-r|-h|-P|-H] ... -> block as reboot/poweroff
                sub = "poweroff"
                for a in rest:
                    if a.startswith("-") and "r" in a:
                        sub = "reboot"
                    if a in ("-h", "-P"):
                        sub = "poweroff"
                rest = [sub] + rest
            elif mode == "telinit":
                sub = "reboot" if rest and rest[0] in ("6",) else "poweroff"
                rest = [sub] + rest[1:]
            return cmd_systemctl(rest)
        if mode == "systemd-run":
            return cmd_systemd_run_entry(rest, "systemd-run")
        if mode in ("uwsm-app", "uwsm-terminal", "uwsm-terminal-scope", "uwsm-terminal-service"):
            return cmd_uwsm_app(rest, mode)
        if mode == "uwsm":
            return cmd_uwsm(rest)
        if mode == "systemd-inhibit":
            return cmd_systemd_inhibit(rest)
        if mode in ("journalctl",):
            return cmd_journalctl(rest)
        if mode == "systemd-cat":
            return cmd_systemd_cat(rest)
        if mode == "systemd-notify":
            return cmd_systemd_notify(rest)
        if mode == "loginctl":
            return cmd_loginctl(rest)
        if mode == "timedatectl":
            return cmd_timedatectl(rest)
        if mode == "hostnamectl":
            return cmd_hostnamectl(rest)
        if mode == "localectl":
            return cmd_localectl(rest)
        if mode == "pkexec":
            return cmd_pkexec(rest)
        if mode == "busctl":
            return cmd_busctl(rest)
        if mode == "session-bus":
            return cmd_session_bus(rest)
        if mode == "_service-exec":
            if not rest:
                return 1
            return run_service_exec(rest[0])
        if mode == "_timer-daemon":
            if len(rest) != 4:
                return 1
            return timer_daemon(rest[0], rest[1], rest[2], rest[3])
        if mode in ("_login1-daemon", "login1-daemon"):
            return cmd_login1_daemon(rest)
        if mode == "_patch-dbus-services":
            return cmd_o3_patch_dbus_services()
        if mode == "_install-usr-bin-wrappers":
            return cmd_install_usr_bin_wrappers()
        if mode == "_dbus-activate":
            return cmd_dbus_activate(rest)
        if mode == "--version":
            print(f"o3-systemd {VERSION}")
            return 0
        eprint(f"o3-systemd: unknown mode {mode}")
        return 2
    except BrokenPipeError:
        return 0
    except KeyboardInterrupt:
        return 130
    except Exception:
        traceback.print_exc()
        return 1


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
