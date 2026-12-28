# Xiaomi Pad 9 Pro Max (XRING O3) — Omarchy Container Environment Guide

You are running inside an **ArchLinuxARM (`aarch64`) Omarchy Linux chroot container** hosted on **Android 17 (Locked Bootloader, temporary KernelSU root)** on a **Xiaomi Pad 9 Pro Max (`XRING O3`)**.

This is **not** a standard bare-metal systemd Linux PC. Read these rules carefully before running system commands, GPU workloads, or desktop tweaks.

---

## 1. Hardware & Runtime Architecture

- **CPU**: XRING O3 10-core ARM64 (`cpu0..3` efficiency, `cpu4..7` mid, `cpu8..9` prime 4.36 GHz), supports **SME2 / SVE2 / i8mm / bf16**.
- **GPU**: **Mali-G2-Ultra-NX MC16** (Vulkan 1.4). Exposed inside this chroot via host `virgl_test_server --venus` (`/run/venus/vtest.sock`) -> `vulkan-virtio-android` (Vulkan) + Mesa **Zink** (OpenGL/EGL over Vulkan). **There is no NVIDIA/CUDA GPU.**
- **RAM**: ~15 GiB LPDDR6 shared with Android. Keep `MemAvailable` safe — OOM causes a hard Android reboot.
- **Desktop**: Direct-DRM **Hyprland (v0.57+ Lua config)** + **Quickshell** (Omarchy Shell), launched inside a private mount namespace (`unshare -m`) by `/usr/local/bin/o3-drm-session` via Android host controller `/data/local/omarchy/o3-native`.
- **No `systemd` / No PID namespace**: Android's GKI kernel has no PID namespaces, so `systemd` PID 1 cannot run. `systemctl`, `loginctl`, `systemd-run`, and `systemd-inhibit` are lightweight shims. Do **not** rely on `systemd` services, `journalctl`, or `systemd-logind`.
- **Logs**: Session and bridge logs live in `/run/o3-logs/` (bind-mounted from host `/data/local/omarchy/logs/`).

---

## 2. Hard Safety Rules (DO NOT VIOLATE)

1. **NEVER toggle DPMS off/on** (`hyprctl dispatch dpms off`, `wlopm`, etc.).
   - On `xring_drm`, a DPMS off/on cycle leaves the DSI display panel uninitialized and permanently black until reboot.
   - Always control screen blanking via backlight only: `/home/droid/.local/bin/o3-screen-toggle [off|on|toggle]` or `/sys/class/backlight/panel0-backlight/brightness` (`0..4095`).
2. **NEVER reboot or power off the device** (`reboot`, `poweroff`, `shutdown`) unless explicitly requested.
   - Temporary KernelSU root is lost on reboot and must be re-activated manually on Android.
3. **NEVER kill Android host bridge daemons** (`virgl_test_server`, `o3_aidl_audio_sink`, `o3_aidl_audio_source`, `o3_aidl_bt_bridge`, `o3_cam_bridge`, `o3_sensor_bridge`, `o3_aidl_fp_bridge`).
   - They run on the Android host side and back GPU, speaker (`127.0.0.1:4714`), mic (`127.0.0.1:4715`), Bluetooth (`127.0.0.1:4716`), camera (`/run/o3-cam/cam.sock`), sensors (`/run/o3-sensors/sensor.sock`), and fingerprint (`/run/o3-fp/fp.sock`).
4. **Watch memory on heavy builds & AI workloads**:
   - Check `awk '/MemAvailable/{print int($2/1024) " MiB"}' /proc/meminfo` before compiling large C++/Rust projects or loading local models.
   - Cap parallel builds (e.g., `make -j4`, `ninja -j4`, `cargo build -j4`) so RAM does not spike into Android OOM.
5. **Preserve GPU environment when spawning GUI / Vulkan / OpenGL processes**:
   - Always source `/etc/profile.d/o3-venus.sh` (or use `sudo -E`) so `VTEST_SOCKET_NAME=/run/venus/vtest.sock` and `GALLIUM_DRIVER=zink` are present; without them Vulkan/EGL fails with `VK_ERROR_INITIALIZATION_FAILED` or falls back to slow software `llvmpipe`.
6. **Hyprland 0.57+ uses Lua config & Lua dispatchers**:
   - Config files are `~/.config/hypr/*.lua`.
   - Use Lua dispatch syntax when needed (e.g., `hyprctl dispatch 'hl.dsp.exit()'`, not legacy `dispatch exit`).
   - Do **not** re-enable `/usr/lib/omarchy-hyprland-titlebars/titlebars.so.o3-disabled` if `ldd` reports a missing `libhyprgraphics.so.*` SONAME.
7. **Restarting Quickshell / Exiting to Android**:
   - Never run bare `quickshell` directly; use `/usr/local/bin/o3-shell-restart` or `/usr/local/bin/o3-launch-shell` (handles Venus env and `flock` singleton guard).
   - To exit Omarchy cleanly back to Android, run `/usr/local/bin/o3-exit` (do not `kill -9 Hyprland` directly unless `o3-exit` fails).
8. **Restore frequency governors after benchmarks**:
   - Never leave CPU/GPU/DDR/NPU governors pinned to `performance` — keep `mi_thermald` and normal dynamic scaling active.

---

## 3. Quick GPU & Compute Cheat Sheet

- **Verify GPU**: `vulkaninfo --summary` (expect `Virtio-GPU Venus (Mali-G2-Ultra-NX)`) and `glxinfo -B` (expect `zink`, not `llvmpipe`).
- **Chromium / Electron**: Already configured in `~/.config/chromium-flags.conf` (`--ozone-platform=wayland`, `--use-gl=angle --use-angle=gles-egl`, `--disable-features=Vulkan`).
- **Local LLM**: Optional host `llama-server` on `http://127.0.0.1:8080/v1` (off by default to save RAM/battery; check via `o3-ai --status`). For cloud AI coding/research, prefer fast cloud APIs.

---

## 4. Built-in Skills (Load on Demand)

Load these installed skills (`~/.agents/skills/`) whenever the task touches GPU programming, ML/compute, or tablet hardware/desktop operations:

- **`o3-gpu-compute`**: Detailed Mali-G2-Ultra-NX Vulkan/Zink/EGL environment setup, troubleshooting `llvmpipe` fallback, Vulkan compute / `llama.cpp` / PyTorch / FFmpeg / Chromium GPU flags, and ARM64 SME2 CPU tips.
- **`o3-tablet-ops`**: Operational runbook for display/backlight/lid-watch, power profiles (`o3-powerd` / `powerprofilesctl`), fast-charge, audio/mic/camera/BT/sensors, NetworkManager + Android routing rule (`pref 9000`), FlClash proxy (`127.0.0.1:7890`), and `/run/o3-logs/` debugging.
