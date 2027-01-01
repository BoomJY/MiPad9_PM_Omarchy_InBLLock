#!/usr/bin/python3
"""Compatibility entry point for o3-logind.

The real implementation now lives in the unified /usr/local/libexec/o3-systemd.py
(login1-daemon mode), started by /usr/local/bin/o3-logind-daemon and by
o3-rustdesk-service when needed.
"""
import os
import sys

UNIFIED = "/usr/local/libexec/o3-systemd.py"
if os.path.exists(UNIFIED):
    os.execv("/usr/bin/python3", ["/usr/bin/python3", UNIFIED, "_login1-daemon"] + sys.argv[1:])

print("fake o3 login1 failed: unified o3-systemd.py not installed", file=sys.stderr)
sys.exit(1)
