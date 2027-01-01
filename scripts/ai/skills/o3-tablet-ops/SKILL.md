---
name: o3-tablet-ops
description: Operate, configure, and troubleshoot Xiaomi Pad 9 Pro Max (XRING O3) tablet subsystems inside Omarchy — display backlight, lid cover, power profiles, audio/mic/camera/Bluetooth/sensors, Wi-Fi/NetworkManager, FlClash proxy, Hyprland/Quickshell, and /run/o3-logs diagnostics.
---

# Xiaomi Pad 9 Pro Max — Omarchy Tablet Operations Runbook

Use this skill when inspecting or controlling tablet hardware, diagnosing desktop/session issues, or modifying Omarchy settings safely inside the container.

---

## 1. Session & Desktop Control (No `systemd` — unified fake-systemd layer)

- **Session entry**: `/usr/local/bin/o3-drm-session` runs inside `unshare -m` (private mount namespace) and launches `udevd`, `seatd`, system `dbus-daemon`, `upowerd`, `o3-logind-daemon` (unified `org.freedesktop.login1` D-Bus daemon), `o3-powerd`, `o3-fast-charge`, `o3-bluez-shim`, `wpa_supplicant`, `NetworkManager`, `owlyd`, `pipewire`, `pipewire-pulse`, `wireplumber`, `o3-audio-bridge`, `o3-mic-bridge`, `o3-lid-watch`, `o3-pw-camera`, and Hyprland (`o3-hypr-launch` -> `start-hyprland`).
- **Unified fake-systemd layer (`o3-systemd`)**: `/usr/local/libexec/o3-systemd.py` backs `systemctl`, `journalctl`, `loginctl`, `timedatectl`, `hostnamectl`, `localectl`, `systemd-run`, `systemd-inhibit`, `systemd-cat`, `systemd-notify`, `busctl`, `uwsm`, `uwsm-app`, `pkexec` (both `/usr/local/bin` and `/usr/bin` wrappers; originals kept as `/usr/bin/*.o3-real`). Real unit lifecycle/state (`/run/user/1000/o3-systemd/state.json`, `/run/o3-systemd/state.json`), JSONL journal (`journal.jsonl`, `journalctl -u/-t/-f/-o short|json|cat`, `MESSAGE_ID=` filters), transient services and `--on-active`/`--on-calendar`/`--on-calendar=@epoch` timers, `systemd-inhibit` locks verified by `loginctl`/login1 `ListInhibitors`, logind synthetic session/user/seat (`list-users`, `show-user`, `list-sessions`, `show-session`, `show-seat`), and D-Bus activation for `Exec=/bin/false` services (`org.freedesktop.login1`, `owlyd`, `org.bluez`). `o3-omdrop-systemd.py` is preserved as backend for `airdrop-receiver.service`/`omdrop-*` units and Omdrop detached app launching. Safety preserved: `reboot|poweroff|halt` refused, `suspend` -> `o3-suspend`; core session plumbing (`pipewire*`, `wireplumber`, system daemons) is never restarted/stopped by systemctl; `/run/systemd/system` is never created.
- **pkexec / fakeroot**: `pkexec` runs Omdrop's root helpers and passwordless-sudo-authorized commands directly via `sudo -n env -i`, otherwise falls back to `/usr/bin/pkexec.o3-real`; `fakeroot` delegates `makepkg` packaging to root so package archives get root:root ownership without SysV IPC.
- **Logs**: All key logs are in `/run/o3-logs/` (`hyprland.log`, `seatd.log`, `pipewire.log`, `wireplumber.log`, `aidl-sink.log`, `aidl-source.log`, `audio-bridge.log`, `mic-bridge.log`, `bluez-shim.log`, `bt-aidl.log`, `cam-bridge.log`, `pw-camera.log`, `sensor-bridge.log`, `auto-brightness.log`, `gaze.log`, `lid-watch.log`, `idle-guard.log`, `powerd.log`, `fast-charge.log`, `o3-exit.log`, `shell-restart.log`).
- **Restart Quickshell safely**:
  ```bash
  /usr/local/bin/o3-shell-restart
  ```
  (Never spawn raw `quickshell` without Venus env; `/usr/local/bin/o3-launch-shell` enforces a `flock` singleton lock and refuses to launch outside Hyprland's private mount namespace. `/usr/local/bin/o3-shell-restart` is safe from inside the session, over SSH, or as root — it automatically re-execs via `nsenter -t $(pidof Hyprland) -m -r` into Hyprland's mount namespace and verifies `/dev/shm` is writable, so screenshot (`omasnap`) and Electron/VSCode launch from the shell don't hit the host namespace's root-only `/dev/shm`.)
- **Reload Hyprland**:
  ```bash
  hyprctl reload
  hyprctl configerrors
  ```
- **Exit Omarchy back to Android cleanly**:
  ```bash
  /usr/local/bin/o3-exit
  ```
  Uses Hyprland 0.57+ Lua dispatcher `hyprctl dispatch 'hl.dsp.exit()'`. On exit, `o3-drm-session` and host `o3-native` reap session daemons and the private mount namespace, then restore Android `HWC`, `SurfaceFlinger`, and `zygote`.

---

## 2. Display, Backlight, Lid Cover & Power

- **NEVER use DPMS off/on** — `xring_drm` DSI panel stays permanently dark after DPMS off.
- **Screen blank / wake**:
  ```bash
  /home/droid/.local/bin/o3-screen-toggle off|on|toggle
  ```
  Backlight sysfs: `/sys/class/backlight/panel0-backlight/brightness` (`0..4095`).
  Shared state files: `/tmp/o3_screen_state`, `/tmp/o3_blank_brightness`, `/tmp/o3_saved_brightness`, `/tmp/o3_screen_off_ts`, `/tmp/o3_lid_closed`, `/tmp/o3_lid_slept`.
- **Official Xiaomi floating keyboard lid cover (`o3-lid-watch`)**:
  - Watches `xiaomi-hall` `SW_LID` (`disable_algo=1` direct GPIO IRQ mode).
  - Check status: `/home/droid/.local/bin/o3-lid-watch --status` and `/run/o3-logs/lid-watch.log`.
  - When `/tmp/o3_lid_closed` is present, `omarchy-brightness-display on` and `o3-auto-brightness` suppress lockscreen wake/relight.
- **Keyboard backlight**:
  ```bash
  /usr/local/bin/o3-kbd-backlight status|set <0-100>|up|down|off|restore
  ```
- **Auto-brightness & Gaze (`o3-auto-brightness`, `o3-gaze-detect`)**:
  ```bash
  /usr/local/bin/o3-auto-brightness --status   # --enable | --disable | --once
  ```
- **Idle / Screensaver Guard (`o3-idle-guard`)**:
  - Automatically holds `org.freedesktop.ScreenSaver.Inhibit` during active AI agent work, builds, downloads, or high CPU/network activity.
  ```bash
  /home/droid/.local/bin/o3-idle-guard --status
  /home/droid/.local/bin/o3-idle-guard --hold 600   # manual 10-min hold
  /home/droid/.local/bin/o3-idle-guard --release
  ```
- **Power Profiles (`o3-powerd` + `powerprofilesctl`)**:
  ```bash
  powerprofilesctl get
  powerprofilesctl set power-saver|balanced|performance
  ```
- **120W Fast Charge (`o3-fast-charge`)**:
  ```bash
  /usr/local/bin/o3-fast-charge status
  ```
  Keep `mi_thermald` and hardware JEITA thermal protections intact.

---

## 3. Audio, Mic, Camera, Bluetooth & Fingerprint

- **Speakers (with Dolby Atmos & 10-band EQ)**: PipeWire default sink `o3_aaudio_speakers` -> `/home/droid/.local/bin/o3-audio-bridge` (`parec` 60ms/20ms -> `socat -b 7680` -> host `127.0.0.1:4714` `o3_aidl_audio_sink --frames 1920`, `NI=-16`, 40ms HAL double-buffer). Routes through native Xiaomi/Dolby Atmos `DAX3_3.14.0.8_r1` (`libswdapaidl.so`, `ioHandle=1`, native `dvle=0` via `IDms SLOT 103`, `speaker_landscape` 8-speaker tuning) and enters `dolby.STOP` + `HAL STANDBY` after 5s idle.
  - Control live via `/usr/local/bin/o3-dolby [get|preset <flat|bass|vocal|cinema|night|rock>|reset|set ...]` (`127.0.0.1:4717`) or top-bar `o3.dolby` panel.
  - Check: `pactl info`, `o3-dolby get`, and `tail -n 20 /run/o3-logs/aidl-sink.log`. If `openOutputStream` fails with `ex=-5` after a hard kill, restart `vendor.audio-hal-aidl` first.
- **Microphone**: Host `o3_aidl_audio_source` (`127.0.0.1:4715`) -> `/home/droid/.local/bin/o3-mic-bridge` -> PipeWire `o3_builtin_mic`.
- **Camera**: Host `o3_cam_bridge` (`/run/o3-cam/cam.sock`) -> `/usr/local/bin/o3-pw-camera` (PipeWire virtual camera; yields cleanly between `o3-gaze-detect` and apps).
- **Bluetooth**: Host `o3_aidl_bt_bridge` (`127.0.0.1:4716`) -> `/opt/o3-bt-venv/bin/python /usr/local/bin/o3-bluez-shim` (exposes `org.bluez` on system D-Bus).
- **Fingerprint**: Host `o3_aidl_fp_bridge` (`/run/o3-fp/fp.sock`) -> `/usr/local/bin/o3-fp-verify` (wired into `/etc/pam.d/omarchy-lock-fingerprint`).

---

## 4. Networking & Proxy

- **Wi-Fi**: Managed by chroot `NetworkManager` + `/usr/bin/wpa_supplicant` (`nmcli general status`, `nmcli dev status`).
- **Android `netd` routing quirk**: Android sets up per-interface routing tables; `/etc/NetworkManager/dispatcher.d/99-o3-android-route` ensures `ip rule pref 9000 lookup main` and a default route on `wlan0` in `main`. If `wlan0` has an IP but no internet, check `ip rule show` and `ip route show`.
- **Proxy**: `FlClash` runs locally (`127.0.0.1:7890`, controller `:9090`); check with `/usr/local/bin/flclash` or `ss -tnlp | grep 7890`.

---

## 5. Theme & Omarchy Shell Notes

- Custom themes live in `~/.config/omarchy/themes/<name>/`; apply via `OMARCHY_PATH=/usr/share/omarchy omarchy-theme-set <name>`.
- Custom Quickshell bar/lock plugins live in `~/.config/omarchy/plugins/`.
- If modifying lockscreen QML (`Service.qml` / `LockView.qml`), keep `/usr/local/bin/o3-patch-omarchy`'s tablet patches (`idleMs: 30000` and press-only wake without hover bounce).
