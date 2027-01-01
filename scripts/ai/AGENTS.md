# Xiaomi Pad 9 Pro Max (XRING O3) — Omarchy Container

You are in an **ArchLinuxARM (`aarch64`) chroot** on **Android 17 (locked BL, temp KernelSU root)** — no real `systemd`, no PID namespace, no CUDA/NVIDIA. A unified **fake-systemd compatibility layer** (`o3-systemd` at `/usr/local/libexec/o3-systemd.py`, fronted by `/usr/local/bin/{systemctl,journalctl,loginctl,timedatectl,hostnamectl,localectl,systemd-run,systemd-inhibit,systemd-cat,systemd-notify,busctl,uwsm,uwsm-app,pkexec}` and `/usr/bin` wrappers) provides unit state/journal/loginctl/timers/login1 D-Bus emulation. Logs: `/run/o3-logs/`. Storage: `~/Games`, `~/HyperOS`.

## Hard Safety Rules
1. **NEVER toggle DPMS** (`hyprctl dispatch dpms off`, `wlopm`) — leaves DSI black until reboot. Use `/home/droid/.local/bin/o3-screen-toggle` or `/sys/class/backlight/panel0-backlight/brightness`.
2. **NEVER reboot/poweroff** unless asked (loses temp root).
3. **NEVER kill host bridges** (`virgl_test_server`, `o3_aidl_*`, `o3_cam_bridge`, `o3_sensor_bridge`).
4. **Watch RAM** (~15 GiB shared with Android): cap builds (`-j4`) to avoid OOM reboot.
5. **GUI/GPU env**: source `/etc/profile.d/o3-venus.sh` (`VTEST_SOCKET_NAME`, `GALLIUM_DRIVER=zink`). **NEVER** run Chromium with ANGLE-Vulkan on PanVK (`GPU_S_BUS_FAULT`).
6. **Hyprland 0.57+ Lua**: config in `~/.config/hypr/*.lua`; restart Quickshell only via `/usr/local/bin/o3-shell-restart` (auto-enters Hyprland's mount namespace; run directly from session/SSH — never launch raw `quickshell` or `o3-launch-shell` outside it); exit via `/usr/local/bin/o3-exit`. Never disable `mi_thermald`.

## On-Demand Skills (`~/.agents/skills/`)
- `o3-tablet-ops`: Display, `o3-powerd`, audio/Dolby (`o3-dolby`), BT, camera, Wi-Fi/FlClash, `nsenter` rules.
- `o3-gpu-compute`: Venus/Zink/PanVK isolation, Chromium flags, Vulkan/SME2/`llama.cpp`.
