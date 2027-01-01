#!/usr/bin/env python3
"""No-systemd emulation for the Omdrop receiver, watcher and timers.

Narrow on purpose: every frontend checks that the operation belongs to
Omdrop before exec'ing this helper.  All other calls keep using the
untouched stand-ins or the real tools.
"""

import fcntl
import json
import os
import pwd
import re
import shlex
import shutil
import signal
import stat
import subprocess
import sys
import tempfile
import time
import uuid

UID = os.getuid()
GID = os.getgid()


def _home():
    try:
        return pwd.getpwuid(UID).pw_dir
    except KeyError:
        return os.environ.get("HOME") or "/"


def _runtime_dir():
    r = os.environ.get("XDG_RUNTIME_DIR")
    if r:
        return r
    return f"/run/user/{UID}"


HOME = _home()
USER = pwd.getpwuid(UID).pw_name if UID else "root"
RUNTIME = _runtime_dir()
OMDROP_DIR = os.path.join(RUNTIME, "omdrop")
STATE_DIR = os.path.join(OMDROP_DIR, "systemd-shim")
STATE_FILE = os.path.join(STATE_DIR, "state.json")
LOCK_FILE = os.path.join(STATE_DIR, "lock")
RECEIVER_LOG = os.path.join(OMDROP_DIR, "airdrop-receiver.log")
WATCH_LOG = os.path.join(OMDROP_DIR, "omdrop-watch.log")
RECEIVER_UNIT = "airdrop-receiver.service"
WATCH_UNIT = "omdrop-watch.service"

VALUE_OPTS = {
    "--unit", "-u", "--property", "-p", "--description",
    "--working-directory", "-E", "-G", "-S", "-T", "-N",
    "--on-active", "--on-calendar", "--timer-property", "--slice",
    "--service-type",
}
VALID_UNIT_RE = re.compile(r"^[A-Za-z0-9_.:@-]+$")
OMDROP_UNIT_RE = re.compile(r"^(airdrop-receiver\.service|omdrop-[A-Za-z0-9_.:@-]+\.(service|timer))$")


def eprint(*a, **kw):
    print(*a, file=sys.stderr, **kw)


def ensure_state_dirs():
    os.makedirs(OMDROP_DIR, mode=0o700, exist_ok=True)
    os.makedirs(STATE_DIR, mode=0o700, exist_ok=True)


class StateLock:
    def __init__(self):
        self.fd = None

    def __enter__(self):
        ensure_state_dirs()
        self.fd = os.open(LOCK_FILE, os.O_RDWR | os.O_CREAT, 0o600)
        fcntl.flock(self.fd, fcntl.LOCK_EX)
        return self

    def __exit__(self, *exc):
        try:
            fcntl.flock(self.fd, fcntl.LOCK_UN)
        finally:
            os.close(self.fd)
            self.fd = None


def _empty_state():
    return {"receiver": {"phase": "inactive"}, "services": {}, "timers": {}, "triggered": {}}


def load_state():
    try:
        with open(STATE_FILE, "r", encoding="utf-8") as f:
            d = json.load(f)
        if not isinstance(d, dict):
            return _empty_state()
    except (OSError, ValueError):
        return _empty_state()
    base = _empty_state()
    for k in base:
        if k not in d or not isinstance(d[k], (dict,)):
            d[k] = base[k]
    return d


def save_state(d):
    ensure_state_dirs()
    tmp = f"{STATE_FILE}.tmp.{os.getpid()}"
    fd = os.open(tmp, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
    try:
        with os.fdopen(fd, "w", encoding="utf-8") as f:
            json.dump(d, f, separators=(",", ":"))
            f.flush()
            os.fsync(f.fileno())
        os.replace(tmp, STATE_FILE)
    except Exception:
        try:
            os.unlink(tmp)
        except OSError:
            pass
        raise


def open_log_append(path):
    os.makedirs(os.path.dirname(path), mode=0o700, exist_ok=True)
    fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_APPEND, 0o600)
    return os.fdopen(fd, "ab", buffering=0)


def append_log(path, data):
    if not data:
        return
    try:
        with open_log_append(path) as f:
            f.write(data)
    except OSError:
        pass


def read_proc_stat(pid):
    if not pid:
        return None
    try:
        with open(f"/proc/{int(pid)}/stat", "r", encoding="utf-8", errors="replace") as f:
            data = f.read()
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
    st = read_proc_stat(pid)
    return st["starttime"] if st else None


def proc_alive(pid, starttime):
    if not pid or starttime is None:
        return False
    st = read_proc_stat(pid)
    return bool(st and st["starttime"] == int(starttime) and st["state"] not in ("Z", "X"))


def terminate_process_group(pid, starttime, timeout=5.0):
    if not pid:
        return True
    if not proc_alive(pid, starttime):
        return True
    try:
        os.killpg(int(pid), signal.SIGTERM)
    except (ProcessLookupError, PermissionError):
        pass
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if not proc_alive(pid, starttime):
            return True
        time.sleep(0.05)
    try:
        os.killpg(int(pid), signal.SIGKILL)
    except (ProcessLookupError, PermissionError):
        pass
    deadline = time.monotonic() + 1.0
    while time.monotonic() < deadline:
        if not proc_alive(pid, starttime):
            return True
        time.sleep(0.05)
    return not proc_alive(pid, starttime)


def mono_now():
    try:
        return time.clock_gettime(time.CLOCK_MONOTONIC)
    except Exception:
        return time.monotonic()


def expand_specifiers(s):
    mapping = {"h": HOME, "t": RUNTIME, "u": USER, "U": str(UID), "%": "%"}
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
        out.append(s[i])
        i += 1
    return "".join(out)


def _config_home():
    return os.environ.get("XDG_CONFIG_HOME") or os.path.join(HOME, ".config")


def _user_unit_dirs():
    return [
        os.path.join(_config_home(), "systemd", "user"),
        "/etc/systemd/user",
        "/usr/lib/systemd/user",
    ]


def find_unit_file(unit):
    for d in _user_unit_dirs():
        p = os.path.join(d, unit)
        if os.path.isfile(p):
            return p
    return None


def unit_files_for_cat(unit):
    base = find_unit_file(unit)
    if not base:
        return []
    files = [base]
    # Drop-ins: low precedence first, same-named higher precedence replaces.
    drop = {}
    for d in reversed(_user_unit_dirs()):
        dd = os.path.join(d, unit + ".d")
        if os.path.isdir(dd):
            try:
                for name in os.listdir(dd):
                    if name.endswith(".conf") and os.path.isfile(os.path.join(dd, name)):
                        drop[name] = os.path.join(dd, name)
            except OSError:
                pass
    for name in sorted(drop):
        files.append(drop[name])
    return files


def parse_receiver_unit(unit):
    """Return parsed [Service]/[Unit] fields, expanded, or None if missing."""
    base = find_unit_file(unit)
    if not base:
        return None
    data = {
        "AssertPathExists": [],
        "ExecStartPre": [],
        "ExecStart": None,
        "WorkingDirectory": None,
        "RuntimeDirectory": [],
        "RuntimeDirectoryMode": None,
    }
    # Base then drop-ins in precedence order; the first directory is user config.
    files = [base]
    drop = {}
    for d in reversed(_user_unit_dirs()):
        dd = os.path.join(d, unit + ".d")
        if os.path.isdir(dd):
            try:
                for name in os.listdir(dd):
                    if name.endswith(".conf") and os.path.isfile(os.path.join(dd, name)):
                        drop[name] = os.path.join(dd, name)
            except OSError:
                pass
    for name in sorted(drop):
        files.append(drop[name])

    for path in files:
        try:
            with open(path, "r", encoding="utf-8", errors="replace") as f:
                lines = f.read().splitlines()
        except OSError:
            continue
        section = None
        cont = ""
        for raw in lines:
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
                section = s[1:-1]
                continue
            if "=" not in s:
                continue
            key, val = s.split("=", 1)
            key = key.strip()
            val = val.strip()
            if section == "Unit" and key == "AssertPathExists":
                if val == "":
                    data["AssertPathExists"] = []
                else:
                    data["AssertPathExists"].append(expand_specifiers(val))
            elif section == "Service":
                if key == "WorkingDirectory":
                    data["WorkingDirectory"] = expand_specifiers(val) if val else None
                elif key == "ExecStartPre":
                    if val == "":
                        data["ExecStartPre"] = []
                    else:
                        data["ExecStartPre"].append(expand_specifiers(val))
                elif key == "ExecStart":
                    data["ExecStart"] = expand_specifiers(val) if val else None
                elif key == "RuntimeDirectory":
                    if val == "":
                        data["RuntimeDirectory"] = []
                    else:
                        data["RuntimeDirectory"].append(expand_specifiers(val))
                elif key == "RuntimeDirectoryMode":
                    data["RuntimeDirectoryMode"] = expand_specifiers(val) if val else None
    return data
_sig_cancelled = False
_sig_precheck_pgid = None


def _start_signal_handler(signum, frame):
    global _sig_cancelled
    _sig_cancelled = True
    pg = _sig_precheck_pgid
    if pg:
        try:
            os.killpg(pg, signal.SIGTERM)
        except OSError:
            pass


def install_start_signals():
    for sig in (signal.SIGTERM, signal.SIGINT, signal.SIGHUP):
        try:
            signal.signal(sig, _start_signal_handler)
        except (ValueError, OSError):
            pass


def receiver_active_live(rec):
    return bool(
        rec
        and rec.get("phase") == "active"
        and proc_alive(rec.get("pid"), rec.get("starttime"))
    )


def _receiver_clear_if_token(st, token):
    rec = st.get("receiver", {})
    if rec.get("phase") == "starting" and rec.get("token") == token:
        st["receiver"] = {"phase": "inactive"}
        save_state(st)
        return True
    return False


def _receive_requests_dir():
    return os.path.join(OMDROP_DIR, "receive-requests")


def _cleanup_receive_requests():
    p = _receive_requests_dir()
    if p.startswith(OMDROP_DIR + os.sep):
        shutil.rmtree(p, ignore_errors=True)


def _check_asserts(data):
    if not data:
        return True
    for val in data.get("AssertPathExists", []):
        try:
            paths = shlex.split(val)
        except ValueError:
            paths = [val]
        if not paths:
            paths = [val]
        for p in paths:
            if not p:
                continue
            if not os.path.exists(p):
                eprint(
                    f"Assertion failed for {RECEIVER_UNIT}: Path {p} does not exist."
                )
                return False
    return True


def _run_precheck(argv, ignore_fail, cwd, token):
    """Run one ExecStartPre, allowing stop/cancel to interrupt it."""
    global _sig_precheck_pgid
    tmp = tempfile.TemporaryFile()
    try:
        try:
            child = subprocess.Popen(
                argv,
                cwd=cwd if cwd and os.path.isdir(cwd) else None,
                stdin=subprocess.DEVNULL,
                stdout=tmp,
                stderr=subprocess.STDOUT,
                start_new_session=True,
                env=os.environ.copy(),
                close_fds=True,
            )
        except OSError as e:
            tmp.seek(0)
            out = tmp.read()
            tmp.close()
            eprint(f"Failed to execute command: {e}")
            append_log(RECEIVER_LOG, out)
            return "failed", 1, out
        pgid = child.pid
        _sig_precheck_pgid = pgid
        pst = get_starttime(child.pid) or 0
        with StateLock():
            st = load_state()
            rec = st.get("receiver", {})
            if rec.get("phase") == "starting" and rec.get("token") == token:
                rec["precheck_pid"] = child.pid
                rec["precheck_starttime"] = pst
                save_state(st)
                valid = True
            else:
                valid = False
        if not valid:
            terminate_process_group(child.pid, pst, timeout=1.0)
            try:
                child.wait(timeout=1.0)
            except Exception:
                pass
            _sig_precheck_pgid = None
            tmp.seek(0)
            out = tmp.read()
            tmp.close()
            return "cancelled", 1, out

        next_check = time.monotonic() + 0.2
        status = None
        while True:
            rc = child.poll()
            if rc is not None:
                status = rc
                break
            if _sig_cancelled:
                terminate_process_group(child.pid, pst, timeout=1.0)
                try:
                    child.wait(timeout=1.0)
                except Exception:
                    pass
                status = None
                break
            if time.monotonic() >= next_check:
                next_check = time.monotonic() + 0.2
                with StateLock():
                    st = load_state()
                    rec = st.get("receiver", {})
                    ok = rec.get("phase") == "starting" and rec.get("token") == token
                if not ok:
                    terminate_process_group(child.pid, pst, timeout=1.0)
                    try:
                        child.wait(timeout=1.0)
                    except Exception:
                        pass
                    status = None
                    break
            time.sleep(0.05)
        _sig_precheck_pgid = None
        tmp.seek(0)
        out = tmp.read()
        tmp.close()
        append_log(RECEIVER_LOG, out)
        with StateLock():
            st = load_state()
            rec = st.get("receiver", {})
            if (
                rec.get("phase") == "starting"
                and rec.get("token") == token
                and rec.get("precheck_pid") == child.pid
            ):
                rec.pop("precheck_pid", None)
                rec.pop("precheck_starttime", None)
                save_state(st)
        if status is None:
            return "cancelled", 1, out
        if status != 0 and not ignore_fail:
            return "failed", status, out
        return "ok", status, out
    finally:
        try:
            tmp.close()
        except Exception:
            pass


def receiver_start():
    global _sig_cancelled
    unit_data = parse_receiver_unit(RECEIVER_UNIT)
    if not unit_data:
        eprint(f"Failed to start {RECEIVER_UNIT}: Unit {RECEIVER_UNIT} not found.")
        return 1
    if not _check_asserts(unit_data):
        return 1

    install_start_signals()
    _sig_cancelled = False
    token = uuid.uuid4().hex

    # Claim the starting state, waiting briefly if another start/stop is in flight.
    wait_until = time.monotonic() + 45.0
    while True:
        wait_needed = False
        with StateLock():
            st = load_state()
            rec = st.get("receiver", {})
            if receiver_active_live(rec):
                return 0
            phase = rec.get("phase")
            if phase == "starting":
                if proc_alive(rec.get("start_pid"), rec.get("start_starttime")):
                    wait_needed = True
                else:
                    st["receiver"] = {"phase": "inactive"}
                    save_state(st)
            elif phase == "stopping":
                stop_pid = rec.get("stop_pid")
                stop_st = rec.get("stop_starttime")
                if stop_pid and proc_alive(stop_pid, stop_st):
                    wait_needed = True
                elif not proc_alive(rec.get("pid"), rec.get("starttime")):
                    st["receiver"] = {"phase": "inactive"}
                    save_state(st)
                    _cleanup_receive_requests()
                else:
                    wait_needed = True
            if not wait_needed:
                st["receiver"] = {
                    "phase": "starting",
                    "token": token,
                    "start_pid": os.getpid(),
                    "start_starttime": get_starttime(os.getpid()) or 0,
                }
                save_state(st)
                break
        if time.monotonic() >= wait_until:
            eprint(f"Timed out waiting for {RECEIVER_UNIT}.")
            return 1
        if _sig_cancelled:
            return 1
        time.sleep(0.05)

    def cleanup_start():
        with StateLock():
            st = load_state()
            _receiver_clear_if_token(st, token)

    if _sig_cancelled:
        cleanup_start()
        return 1

    working_dir = unit_data.get("WorkingDirectory")
    if working_dir:
        if working_dir.startswith("-"):
            working_dir = working_dir[1:]
        elif not os.path.isdir(working_dir):
            eprint(f"Failed to start {RECEIVER_UNIT}: Working directory {working_dir} does not exist.")
            cleanup_start()
            return 1
    else:
        working_dir = None

    for raw in unit_data.get("ExecStartPre", []):
        if _sig_cancelled:
            cleanup_start()
            return 1
        ignore_fail = False
        spec = raw
        if spec.startswith("-"):
            ignore_fail = True
            spec = spec[1:]
        try:
            argv = shlex.split(spec)
        except ValueError as e:
            eprint(f"Failed to parse ExecStartPre: {e}")
            cleanup_start()
            return 1
        if not argv:
            continue
        state, rc, out = _run_precheck(argv, ignore_fail, working_dir, token)
        if state == "ignored":
            continue
        if state != "ok":
            if out:
                try:
                    sys.stderr.buffer.write(out)
                    if not out.endswith(b"\n"):
                        sys.stderr.buffer.write(b"\n")
                    sys.stderr.buffer.flush()
                except Exception:
                    pass
            cleanup_start()
            return 1

    if _sig_cancelled:
        cleanup_start()
        return 1

    # Create RuntimeDirectory= paths (for us: receive-requests, mode 0700).
    runtime_dirs = []
    for raw in unit_data.get("RuntimeDirectory", []):
        for one in raw.split():
            if not one:
                continue
            p = one if one.startswith("/") else os.path.join(RUNTIME, one)
            runtime_dirs.append(p)
    mode = 0o755
    m = unit_data.get("RuntimeDirectoryMode")
    if m:
        try:
            mode = int(m, 8)
        except ValueError:
            mode = 0o755
    for p in runtime_dirs:
        try:
            os.makedirs(p, mode=mode, exist_ok=True)
            os.chmod(p, mode)
        except OSError as e:
            eprint(f"Failed to create runtime directory {p}: {e}")
            cleanup_start()
            return 1

    exec_line = unit_data.get("ExecStart")
    if not exec_line:
        eprint(f"Failed to start {RECEIVER_UNIT}: Unit has no ExecStart.")
        cleanup_start()
        return 1
    try:
        argv = shlex.split(exec_line)
    except ValueError as e:
        eprint(f"Failed to parse ExecStart: {e}")
        cleanup_start()
        return 1
    if not argv:
        eprint(f"Failed to start {RECEIVER_UNIT}: Empty ExecStart.")
        cleanup_start()
        return 1

    spawned = None
    with StateLock():
        st = load_state()
        rec = st.get("receiver", {})
        if rec.get("phase") != "starting" or rec.get("token") != token:
            return 1
        if _sig_cancelled:
            _receiver_clear_if_token(st, token)
            return 1
        try:
            with open_log_append(RECEIVER_LOG) as logf:
                spawned = subprocess.Popen(
                    argv,
                    cwd=working_dir,
                    stdin=subprocess.DEVNULL,
                    stdout=logf,
                    stderr=subprocess.STDOUT,
                    start_new_session=True,
                    env=os.environ.copy(),
                    close_fds=True,
                )
        except OSError as e:
            eprint(f"Failed to start {RECEIVER_UNIT}: {e}")
            _receiver_clear_if_token(st, token)
            return 1
        except Exception as e:
            eprint(f"Failed to start {RECEIVER_UNIT}: {e}")
            _receiver_clear_if_token(st, token)
            return 1
        if _sig_cancelled:
            try:
                os.killpg(spawned.pid, signal.SIGTERM)
            except OSError:
                pass
            _receiver_clear_if_token(st, token)
            return 1
        pst = get_starttime(spawned.pid) or 0
        st["receiver"] = {
            "phase": "active",
            "pid": spawned.pid,
            "starttime": pst,
            "invocation": uuid.uuid4().hex,
        }
        save_state(st)
    return 0


def receiver_stop():
    cancel_pg = None
    term_info = None
    with StateLock():
        st = load_state()
        rec = st.get("receiver", {})
        phase = rec.get("phase")
        if phase == "starting":
            pre_pid = rec.get("precheck_pid")
            pre_st = rec.get("precheck_starttime")
            if pre_pid:
                cancel_pg = (pre_pid, pre_st)
            st["receiver"] = {"phase": "inactive"}
            save_state(st)
            _cleanup_receive_requests()
        elif phase in ("active", "stopping") or rec.get("pid"):
            pid = rec.get("pid")
            pst = rec.get("starttime")
            if pid and proc_alive(pid, pst):
                rec["phase"] = "stopping"
                rec["stop_pid"] = os.getpid()
                rec["stop_starttime"] = get_starttime(os.getpid()) or 0
                st["receiver"] = rec
                save_state(st)
                term_info = (pid, pst)
            else:
                st["receiver"] = {"phase": "inactive"}
                save_state(st)
                _cleanup_receive_requests()
        else:
            _cleanup_receive_requests()
            return 0
    if cancel_pg:
        terminate_process_group(cancel_pg[0], cancel_pg[1], timeout=1.0)
    if term_info:
        pid, pst = term_info
        ok = terminate_process_group(pid, pst, timeout=5.0)
        with StateLock():
            st = load_state()
            rec = st.get("receiver", {})
            if (
                rec.get("phase") == "stopping"
                and rec.get("pid") == pid
                and rec.get("starttime") == pst
            ):
                st["receiver"] = {"phase": "inactive"}
                save_state(st)
                _cleanup_receive_requests()
        return 0 if ok else 1
    return 0
def marker_env(base=None, set_marker=True):
    env = dict(os.environ if base is None else base)
    if set_marker:
        env["O3_OMDROP_LAUNCH"] = "1"
    else:
        env.pop("O3_OMDROP_LAUNCH", None)
    return env


def parent_is_omdrop():
    try:
        exe = os.readlink(f"/proc/{os.getppid()}/exe")
    except OSError:
        return False
    if exe.endswith(" (deleted)"):
        exe = exe[:-10]
    return exe == "/usr/bin/omdrop"


def _service_log_path(unit):
    if unit == WATCH_UNIT:
        return WATCH_LOG
    safe = re.sub(r"[^A-Za-z0-9_.:@-]", "_", unit)
    return os.path.join(STATE_DIR, f"service-{safe}.log")


def service_active_live(svc):
    return bool(
        svc
        and svc.get("phase") == "active"
        and proc_alive(svc.get("pid"), svc.get("starttime"))
    )


def named_service_start(unit, cmd):
    if not unit or not VALID_UNIT_RE.match(unit):
        eprint(f"Invalid unit name: {unit!r}")
        return 1
    log_path = _service_log_path(unit)
    with StateLock():
        st = load_state()
        svc = st.get("services", {}).get(unit)
        if service_active_live(svc):
            eprint(f"Failed to start transient service unit: Unit {unit} already exists.")
            return 1
        try:
            with open_log_append(log_path) as logf:
                proc = subprocess.Popen(
                    cmd,
                    stdin=subprocess.DEVNULL,
                    stdout=logf,
                    stderr=subprocess.STDOUT,
                    start_new_session=True,
                    env=marker_env(set_marker=True),
                    close_fds=True,
                )
        except OSError as e:
            eprint(f"Failed to start transient service unit: {e}")
            return 1
        pst = get_starttime(proc.pid) or 0
        st.setdefault("services", {})[unit] = {
            "phase": "active",
            "pid": proc.pid,
            "starttime": pst,
            "invocation": uuid.uuid4().hex,
            "args": list(cmd),
        }
        save_state(st)
    return 0


def service_stop(unit):
    with StateLock():
        st = load_state()
        svc = st.get("services", {}).get(unit)
        if not svc:
            return 0
        pid = svc.get("pid")
        pst = svc.get("starttime")
        if not proc_alive(pid, pst):
            svc["phase"] = "inactive"
            svc["pid"] = None
            svc["starttime"] = None
            save_state(st)
            return 0
        svc["phase"] = "stopping"
        save_state(st)
    ok = terminate_process_group(pid, pst, timeout=5.0)
    with StateLock():
        st = load_state()
        svc = st.get("services", {}).get(unit)
        if svc and svc.get("pid") == pid and svc.get("starttime") == pst:
            svc["phase"] = "inactive"
            svc["pid"] = None
            svc["starttime"] = None
            save_state(st)
    return 0 if ok else 1


def triggered_stop(unit):
    with StateLock():
        st = load_state()
        ent = st.get("triggered", {}).get(unit)
        if not ent:
            return 0
        pid = ent.get("pid")
        pst = ent.get("starttime")
        if not proc_alive(pid, pst):
            ent["phase"] = "inactive"
            save_state(st)
            return 0
        ent["phase"] = "stopping"
        save_state(st)
    ok = terminate_process_group(pid, pst, timeout=5.0)
    with StateLock():
        st = load_state()
        ent = st.get("triggered", {}).get(unit)
        if ent and ent.get("pid") == pid and ent.get("starttime") == pst:
            ent["phase"] = "inactive"
            save_state(st)
    return 0 if ok else 1


def start_transient_omdrop(cmd):
    log_path = os.path.join(STATE_DIR, "transient.log")
    try:
        with open_log_append(log_path) as logf:
            subprocess.Popen(
                cmd,
                stdin=subprocess.DEVNULL,
                stdout=logf,
                stderr=subprocess.STDOUT,
                start_new_session=True,
                env=marker_env(set_marker=True),
                close_fds=True,
            )
    except OSError as e:
        eprint(f"Failed to start transient service unit: {e}")
        return 1
    return 0


def launch_detached_app(cmd):
    try:
        subprocess.Popen(
            cmd,
            stdin=None,
            stdout=None,
            stderr=None,
            start_new_session=True,
            env=marker_env(set_marker=False),
            close_fds=True,
        )
    except OSError as e:
        eprint(f"Failed to launch: {e}")
        return 127 if getattr(e, "errno", None) == 2 else 1
    return 0


def _parse_timespan_us(span):
    try:
        r = subprocess.run(
            ["/usr/bin/systemd-analyze", "timespan", span],
            stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE,
            stderr=subprocess.DEVNULL,
            text=True,
            timeout=10,
        )
    except Exception:
        return None
    if r.returncode != 0:
        return None
    for line in r.stdout.splitlines()[1:]:
        if ":" in line:
            val = line.split(":", 1)[1].strip()
            if val.isdigit():
                return int(val)
    return None


def timer_arm(timer_unit, service_unit, target_args, on_active, on_calendar):
    if not timer_unit or not VALID_UNIT_RE.match(timer_unit):
        eprint(f"Invalid unit name: {timer_unit!r}")
        return 1
    if not service_unit or not VALID_UNIT_RE.match(service_unit):
        eprint(f"Invalid unit name: {service_unit!r}")
        return 1

    active_us = None
    if on_active is not None:
        active_us = _parse_timespan_us(on_active)
        if active_us is None:
            eprint(f"Failed to parse time span '{on_active}'.")
            return 1

    calendar_epoch = None
    if on_calendar is not None:
        m = re.match(r"^@(-?\d+)$", on_calendar.strip())
        if not m:
            eprint(f"Failed to parse calendar specification '{on_calendar}'.")
            return 1
        calendar_epoch = int(m.group(1))

    now_mono = mono_now()
    now_wall = time.time()
    deadlines = []
    if active_us is not None:
        deadlines.append(now_mono + active_us / 1e6)
    if calendar_epoch is not None:
        delta = calendar_epoch - now_wall
        if delta > 0:
            deadlines.append(now_mono + delta)
    deadline = min(deadlines) if deadlines else None

    token = uuid.uuid4().hex
    if deadline is None:
        # Only a past calendar trigger: systemd never fires it; create an
        # inactive timer entry and return success.
        with StateLock():
            st = load_state()
            st.setdefault("timers", {})[timer_unit] = {
                "armed": False,
                "fired": False,
                "deadline": None,
                "service_unit": service_unit,
                "target_args": list(target_args),
                "token": None,
                "daemon_pid": None,
                "daemon_starttime": None,
            }
            save_state(st)
        return 0

    env = os.environ.copy()
    env.pop("O3_OMDROP_LAUNCH", None)
    with StateLock():
        st = load_state()
        old = st.get("timers", {}).get(timer_unit)
        if (
            old
            and old.get("armed")
            and proc_alive(old.get("daemon_pid"), old.get("daemon_starttime"))
        ):
            eprint(f"Failed to start transient timer unit: Unit {timer_unit} already exists.")
            return 1
        entry = {
            "armed": True,
            "fired": False,
            "deadline": deadline,
            "service_unit": service_unit,
            "target_args": list(target_args),
            "token": token,
            "daemon_pid": None,
            "daemon_starttime": None,
        }
        st.setdefault("timers", {})[timer_unit] = entry
        save_state(st)
        log_path = os.path.join(STATE_DIR, f"timer-{timer_unit}.log")
        try:
            with open_log_append(log_path) as logf:
                proc = subprocess.Popen(
                    [sys.executable, os.path.abspath(__file__), "_timer-daemon", timer_unit, token],
                    stdin=subprocess.DEVNULL,
                    stdout=logf,
                    stderr=subprocess.STDOUT,
                    start_new_session=True,
                    env=env,
                    close_fds=True,
                )
        except OSError as e:
            st["timers"].pop(timer_unit, None)
            save_state(st)
            eprint(f"Failed to start transient timer unit: {e}")
            return 1
        pst = get_starttime(proc.pid) or 0
        entry["daemon_pid"] = proc.pid
        entry["daemon_starttime"] = pst
        save_state(st)
    return 0


def timer_stop(timer_unit):
    kill_info = None
    with StateLock():
        st = load_state()
        t = st.get("timers", {}).get(timer_unit)
        if not t:
            return 0
        pid = t.get("daemon_pid")
        pst = t.get("daemon_starttime")
        if pid and proc_alive(pid, pst):
            kill_info = (pid, pst)
        t["armed"] = False
        t["deadline"] = None
        t["token"] = None
        t["daemon_pid"] = None
        t["daemon_starttime"] = None
        save_state(st)
    if kill_info:
        terminate_process_group(kill_info[0], kill_info[1], timeout=1.0)
    return 0


def timer_live(t):
    return bool(
        t
        and t.get("armed")
        and proc_alive(t.get("daemon_pid"), t.get("daemon_starttime"))
    )


def timer_next_elapse(timer_unit):
    with StateLock():
        st = load_state()
        t = st.get("timers", {}).get(timer_unit)
        if not timer_live(t):
            return "0"
        try:
            return f"{float(t['deadline']):.6f}s"
        except (TypeError, ValueError, KeyError):
            return "0"


def _service_runner(argv_json):
    try:
        target = json.loads(argv_json)
        if not isinstance(target, list) or not target:
            return 1
    except Exception:
        return 1
    env = marker_env(set_marker=True)
    try:
        os.execvpe(target[0], target, env)
    except OSError as e:
        eprint(f"Failed to execute {target[0]}: {e}")
        return 127
    return 0


def _timer_daemon(timer_unit, token):
    with StateLock():
        st = load_state()
        t = st.get("timers", {}).get(timer_unit)
        if not t or not t.get("armed") or t.get("token") != token:
            return 0
        try:
            deadline = float(t["deadline"])
        except Exception:
            return 0
        service_unit = t.get("service_unit") or (timer_unit[:-6] + ".service")
        target = list(t.get("target_args") or [])
    while True:
        now = mono_now()
        if now >= deadline:
            break
        rem = deadline - now
        try:
            time.sleep(min(rem, 0.5))
        except InterruptedError:
            continue
    with StateLock():
        st = load_state()
        t = st.get("timers", {}).get(timer_unit)
        if not t or not t.get("armed") or t.get("token") != token:
            return 0
        t["armed"] = False
        t["fired"] = True
        t["deadline"] = None
        t["token"] = None
        t["daemon_pid"] = None
        t["daemon_starttime"] = None
        if not target:
            save_state(st)
            return 1
        log_path = _service_log_path(service_unit)
        try:
            with open_log_append(log_path) as logf:
                proc = subprocess.Popen(
                    [
                        sys.executable,
                        os.path.abspath(__file__),
                        "_service-runner",
                        json.dumps(target),
                    ],
                    stdin=subprocess.DEVNULL,
                    stdout=logf,
                    stderr=subprocess.STDOUT,
                    start_new_session=True,
                    env=os.environ.copy(),
                    close_fds=True,
                )
        except OSError as e:
            eprint(f"Failed to trigger {service_unit}: {e}")
            save_state(st)
            return 1
        pst = get_starttime(proc.pid) or 0
        st.setdefault("triggered", {})[service_unit] = {
            "phase": "active",
            "pid": proc.pid,
            "starttime": pst,
            "invocation": uuid.uuid4().hex,
            "args": list(target),
        }
        save_state(st)
    return 0
def _unit_is_omdrop(name):
    return bool(name and OMDROP_UNIT_RE.match(name))


def cmd_cat(rest):
    units = [a for a in rest if not a.startswith("-")]
    if not units:
        return 0
    rc = 0
    for unit in units:
        files = unit_files_for_cat(unit)
        if not files:
            eprint(f"No files found for '{unit}'.")
            rc = 1
            continue
        for path in files:
            print(f"# {path}")
            try:
                with open(path, "r", encoding="utf-8", errors="replace") as f:
                    data = f.read()
                sys.stdout.write(data)
                if data and not data.endswith("\n"):
                    sys.stdout.write("\n")
            except OSError as e:
                eprint(f"Failed to read {path}: {e}")
                rc = 1
    return rc


def unit_is_active(unit):
    with StateLock():
        st = load_state()
        if unit == RECEIVER_UNIT:
            return receiver_active_live(st.get("receiver", {}))
        if unit == WATCH_UNIT or unit in st.get("services", {}):
            svc = st.get("services", {}).get(unit)
            if svc and service_active_live(svc):
                return True
        if unit in st.get("triggered", {}):
            ent = st["triggered"][unit]
            if ent.get("phase") == "active" and proc_alive(ent.get("pid"), ent.get("starttime")):
                return True
        if unit.endswith(".timer"):
            if timer_live(st.get("timers", {}).get(unit)):
                return True
        return False


def cmd_is_active(rest):
    quiet = "--quiet" in rest or "-q" in rest
    units = [a for a in rest if not a.startswith("-")]
    if not units:
        return 3
    all_active = True
    for unit in units:
        active = unit_is_active(unit)
        if not active:
            all_active = False
        if not quiet:
            print("active" if active else "inactive")
    return 0 if all_active else 3


def show_property_value(unit, prop, st):
    if unit == WATCH_UNIT or unit in st.get("services", {}):
        svc = st.get("services", {}).get(unit)
        live = service_active_live(svc)
        if prop == "ExecStart":
            if live and svc.get("args"):
                return " ".join(str(x) for x in svc["args"])
            return ""
        if prop == "InvocationID":
            return str(svc.get("invocation") or "") if live else ""
        if prop == "MainPID":
            return str(svc.get("pid") or 0) if live else "0"
    if unit in st.get("triggered", {}):
        ent = st["triggered"][unit]
        live = ent.get("phase") == "active" and proc_alive(ent.get("pid"), ent.get("starttime"))
        if prop == "InvocationID":
            return str(ent.get("invocation") or "") if live else ""
        if prop == "MainPID":
            return str(ent.get("pid") or 0) if live else "0"
    if unit.endswith(".timer"):
        t = st.get("timers", {}).get(unit)
        if prop == "NextElapseUSecMonotonic":
            if timer_live(t):
                try:
                    return f"{float(t['deadline']):.6f}s"
                except (TypeError, ValueError, KeyError):
                    return "0"
            return "0"
        if prop == "ActiveState":
            return "active" if timer_live(t) else "inactive"
    if unit == RECEIVER_UNIT:
        rec = st.get("receiver", {})
        live = receiver_active_live(rec)
        if prop == "ActiveState":
            return "active" if live else "inactive"
        if prop == "MainPID":
            return str(rec.get("pid") or 0) if live else "0"
        if prop == "InvocationID":
            return str(rec.get("invocation") or "") if live else ""
    if prop == "ActiveState":
        return "active" if unit_is_active(unit) else "inactive"
    return ""


def cmd_show(rest):
    unit = None
    props = []
    value_only = False
    i = 0
    while i < len(rest):
        a = rest[i]
        if a in ("--value",):
            value_only = True
            i += 1
        elif a in ("-p", "--property"):
            if i + 1 >= len(rest):
                return 1
            props.append(rest[i + 1])
            i += 2
        elif a.startswith("--property="):
            props.append(a.split("=", 1)[1])
            i += 1
        elif a.startswith("-p") and len(a) > 2:
            props.append(a[2:])
            i += 1
        elif a.startswith("-"):
            i += 1
        else:
            if unit is None:
                unit = a
            i += 1
    if unit is None:
        return 0
    with StateLock():
        st = load_state()
        if not props:
            props = [None]
        lines = []
        for prop in props:
            if prop is None:
                continue
            val = show_property_value(unit, prop, st)
            if value_only:
                lines.append(val)
            else:
                lines.append(f"{prop}={val}")
        for line in lines:
            print(line)
    return 0


def _start_unit(unit):
    if unit == RECEIVER_UNIT:
        return receiver_start()
    if unit == WATCH_UNIT or unit in ("omdrop-watch.service",):
        with StateLock():
            st = load_state()
            svc = st.get("services", {}).get(unit)
            args = list(svc.get("args") or []) if svc else []
        if args:
            return named_service_start(unit, args)
        return 0
    return 0


def _stop_unit(unit):
    if unit == RECEIVER_UNIT:
        return receiver_stop()
    if unit.endswith(".timer"):
        return timer_stop(unit)
    if unit in ("omdrop-watch.service",) or unit.endswith(".service"):
        # A watcher/other tracked transient service.
        with StateLock():
            st = load_state()
            in_services = unit in st.get("services", {})
            in_triggered = unit in st.get("triggered", {})
        rc = 0
        if in_services or unit == WATCH_UNIT:
            rc = service_stop(unit)
        if in_triggered:
            rc = triggered_stop(unit) or rc
        return rc
    return 0


def _restart_unit(unit):
    if unit == RECEIVER_UNIT:
        rc = receiver_stop()
        if rc:
            return rc
        return receiver_start()
    rc = _stop_unit(unit)
    if rc:
        return rc
    return _start_unit(unit)


def cmd_systemctl(args):
    # The caller only routes --user calls for Omdrop units here; --user is
    # dropped as the original shim did.
    rest = [a for a in args if a != "--user"]
    if not rest:
        return 0
    cmd = rest[0]
    tail = rest[1:]
    if cmd == "daemon-reload":
        return 0
    if cmd == "reset-failed":
        return 0
    if cmd == "cat":
        return cmd_cat(tail)
    if cmd == "is-active":
        return cmd_is_active(tail)
    if cmd == "show":
        return cmd_show(tail)
    if cmd in ("enable", "disable", "mask", "unmask", "reload"):
        return 0
    if cmd in ("start", "stop", "restart", "try-restart", "reload-or-restart"):
        units = [a for a in tail if not a.startswith("-")]
        rc = 0
        for unit in units:
            if not _unit_is_omdrop(unit):
                continue
            if cmd == "start":
                r = _start_unit(unit)
            elif cmd == "stop":
                r = _stop_unit(unit)
            elif cmd in ("restart", "try-restart", "reload-or-restart"):
                r = _restart_unit(unit)
            else:
                r = 0
            if r:
                rc = r
        return rc
    # Anything else stays a silent success, matching the stand-in.
    return 0


def _normalize_timer_units(unit):
    if not unit:
        base = f"run-{os.getpid()}-{uuid.uuid4().hex[:8]}"
        return base + ".timer", base + ".service"
    if unit.endswith(".timer"):
        return unit, unit[:-6] + ".service"
    if unit.endswith(".service"):
        return unit[:-8] + ".timer", unit
    return unit + ".timer", unit + ".service"


def _parse_launcher(args):
    unit = None
    on_active = None
    on_calendar = None
    i = 0
    while i < len(args):
        a = args[i]
        if a == "--":
            i += 1
            break
        if a.startswith("--unit="):
            unit = a.split("=", 1)[1]
            i += 1
        elif a in ("--unit", "-u"):
            if i + 1 >= len(args):
                return None, f"{a} needs a value"
            unit = args[i + 1]
            i += 2
        elif a.startswith("--on-active="):
            on_active = a.split("=", 1)[1]
            i += 1
        elif a == "--on-active":
            if i + 1 >= len(args):
                return None, "--on-active needs a value"
            on_active = args[i + 1]
            i += 2
        elif a.startswith("--on-calendar="):
            on_calendar = a.split("=", 1)[1]
            i += 1
        elif a == "--on-calendar":
            if i + 1 >= len(args):
                return None, "--on-calendar needs a value"
            on_calendar = args[i + 1]
            i += 2
        elif a in VALUE_OPTS:
            if i + 1 >= len(args):
                return None, f"{a} needs a value"
            i += 2
        elif a.startswith("-"):
            i += 1
        else:
            break
    cmd = list(args[i:])
    return (unit, on_active, on_calendar, cmd), None


def cmd_launcher(shim_name, args):
    parsed, err = _parse_launcher(args)
    if err:
        eprint(f"{shim_name}: {err}")
        return 1
    unit, on_active, on_calendar, cmd = parsed
    if not cmd:
        eprint(f"{shim_name}: no command given")
        return 1
    context = bool(os.environ.get("O3_OMDROP_LAUNCH")) or parent_is_omdrop()
    is_omdrop = os.path.basename(cmd[0]) == "omdrop"
    if not is_omdrop and not context:
        env = os.environ.copy()
        try:
            os.execvpe(cmd[0], cmd, env)
        except OSError as e:
            eprint(f"{shim_name}: {cmd[0]}: {e}")
            return 127 if getattr(e, "errno", None) == 2 else 1

    if is_omdrop:
        timer_mode = on_active is not None or on_calendar is not None
        if timer_mode:
            timer_unit, service_unit = _normalize_timer_units(unit)
            return timer_arm(timer_unit, service_unit, cmd, on_active, on_calendar)
        if unit:
            if unit.endswith(".service"):
                service_unit = unit
            elif unit.endswith(".timer"):
                service_unit = unit[:-6] + ".service"
            else:
                service_unit = unit + ".service"
            return named_service_start(service_unit, cmd)
        return start_transient_omdrop(cmd)

    # A GUI app / wl-copy launched by an Omdrop process: detach it, keep stdin.
    return launch_detached_app(cmd)


def _exec_real(path, args):
    argv = [path] + list(args)
    try:
        os.execv(path, argv)
    except OSError as e:
        eprint(f"{path}: {e}")
        return 127 if getattr(e, "errno", None) == 2 else 126


def _is_watcher_journalctl(args):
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
        elif a in ("-o", "--output"):
            if i + 1 >= len(args):
                return False
            output = args[i + 1]
            i += 2
        elif a.startswith("--output="):
            output = a.split("=", 1)[1]
            i += 1
        else:
            return False
    return (
        user
        and unit == RECEIVER_UNIT
        and follow
        and lines == "0"
        and output == "cat"
    )


def _tail_receiver_log():
    try:
        import ctypes

        libc = ctypes.CDLL(None, use_errno=True)
        libc.prctl(1, signal.SIGTERM)  # PR_SET_PDEATHSIG
        if os.getppid() == 1:
            return 0
    except Exception:
        pass
    path = RECEIVER_LOG
    try:
        st = os.stat(path)
        offset = st.st_size
    except OSError:
        offset = 0
    f = None
    cur_ident = None
    ever_opened = False
    pending = b""
    while True:
        try:
            st = os.stat(path)
        except OSError:
            if f is not None:
                try:
                    f.close()
                except OSError:
                    pass
                f = None
            cur_ident = None
            offset = 0
            pending = b""
            time.sleep(0.1)
            continue
        ident = (st.st_dev, st.st_ino)
        if f is None or ident != cur_ident:
            if f is not None:
                try:
                    f.close()
                except OSError:
                    pass
                f = None
            try:
                f = open(path, "rb")
            except OSError:
                time.sleep(0.1)
                continue
            if ever_opened:
                offset = 0
            elif st.st_size < offset:
                offset = 0
            cur_ident = ident
            ever_opened = True
            pending = b""
        if st.st_size < offset:
            offset = 0
            pending = b""
        moved = False
        try:
            f.seek(offset)
            while True:
                chunk = f.read(65536)
                if not chunk:
                    break
                moved = True
                offset += len(chunk)
                data = pending + chunk
                parts = data.split(b"\n")
                pending = parts.pop()
                if parts:
                    try:
                        sys.stdout.buffer.write(b"\n".join(parts) + b"\n")
                        sys.stdout.buffer.flush()
                    except (BrokenPipeError, OSError):
                        return 0
        except OSError:
            pass
        time.sleep(0.1 if not moved else 0.01)


def cmd_journalctl(args):
    if _is_watcher_journalctl(args):
        return _tail_receiver_log()
    return _exec_real("/usr/bin/journalctl", args)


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


def cmd_pkexec(args):
    i = 0
    while i < len(args):
        a = args[i]
        if a == "--disable-internal-agent":
            i += 1
        elif a == "--":
            i += 1
            break
        elif a.startswith("-"):
            # Unknown option: leave to the real pkexec unchanged.
            break
        else:
            break
    if i >= len(args):
        return _exec_real("/usr/bin/pkexec", args)
    prog = args[i]
    rest = args[i + 1:]
    # If there was an unsupported leading option, do not claim the call.
    if i > 0 and any(a not in ("--disable-internal-agent", "--") for a in args[:i]):
        return _exec_real("/usr/bin/pkexec", args)
    if not _is_allowed_root_helper(prog):
        return _exec_real("/usr/bin/pkexec", args)
    argv = [
        "sudo",
        "-n",
        "/usr/bin/env",
        "-i",
        "PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin",
        "LANG=C.UTF-8",
        f"PKEXEC_UID={UID}",
        f"SUDO_UID={UID}",
        prog,
    ] + rest
    try:
        os.execve("/usr/bin/sudo", argv, os.environ.copy())
    except OSError as e:
        eprint(f"pkexec: {e}")
        return 127 if getattr(e, "errno", None) == 2 else 126


def main(argv):
    if not argv:
        return 1
    mode = argv[0]
    rest = argv[1:]
    if mode == "systemctl":
        return cmd_systemctl(rest)
    if mode == "launcher":
        if not rest:
            return 1
        return cmd_launcher(rest[0], rest[1:])
    if mode == "journalctl":
        return cmd_journalctl(rest)
    if mode == "pkexec":
        return cmd_pkexec(rest)
    if mode == "_timer-daemon":
        if len(rest) != 2:
            return 1
        return _timer_daemon(rest[0], rest[1])
    if mode == "_service-runner":
        if len(rest) != 1:
            return 1
        return _service_runner(rest[0])
    eprint(f"o3-omdrop-systemd: unknown mode {mode}")
    return 2


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
