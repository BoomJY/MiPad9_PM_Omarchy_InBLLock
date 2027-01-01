#!/usr/bin/env python3
"""o3-small-ctl — manage host-side compact local models:
Qwen3.5-0.8B router :8083 + LFM2.5-VL-450M vision :8082 + MiniCPM5-1B chat :8084.
"""
import json
import os
import subprocess
import sys
import urllib.request

SCRIPT = "/data/local/tmp/o3_llm/start_small_models.sh"
ROUTER = "http://127.0.0.1:8083"
VISION = "http://127.0.0.1:8082"
CPM = "http://127.0.0.1:8084"


def run_host(*args):
    cmd = ["sudo", "-n", "chroot", "/proc/1/root", "/system/bin/sh", SCRIPT, *args]
    try:
        p = subprocess.run(cmd, capture_output=True, text=True, timeout=20, stdin=subprocess.DEVNULL)
        return p.returncode, p.stdout, p.stderr
    except Exception as e:
        return 1, "", str(e)


def online(base):
    try:
        with urllib.request.urlopen(base + "/v1/models", timeout=0.6) as r:
            return r.status == 200
    except Exception:
        return False


def sidecar_ready():
    return os.path.exists("/run/o3-logs/o3_npu_sidecar.sock")


def main():
    arg = sys.argv[1] if len(sys.argv) > 1 else "status"
    if arg in ("start", "stop", "restart", "router", "vision", "cpm",
               "start-router", "start-vision", "start-cpm",
               "stop-router", "stop-vision", "stop-cpm", "npu", "start-npu", "stop-npu"):
        rc, out, err = run_host(arg)
        print(json.dumps({
            "ok": rc == 0,
            "action": arg,
            "router": online(ROUTER),
            "vision": online(VISION),
            "cpm": online(CPM),
            "npu_sidecar": sidecar_ready(),
            "out": (out or "").strip()[-300:],
            "err": (err or "").strip()[-200:],
        }, ensure_ascii=False))
        return 0 if rc == 0 else 1
    print(json.dumps({
        "router": online(ROUTER),
        "vision": online(VISION),
        "cpm": online(CPM),
        "npu_sidecar": sidecar_ready(),
    }, ensure_ascii=False))
    return 0


if __name__ == "__main__":
    sys.exit(main())
