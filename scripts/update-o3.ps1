# Incremental o3-only updater (Windows PowerShell) for MiPad9_PM_Omarchy_InBLLock Release v1.1.5
# Updates ONLY o3-* scripts, plugins, audio/mic bridges, built-in AI AGENTS.md & skills, and host controller.
# Preserves rootfs.img, personal files, themes, Wi-Fi, FlClash, opencode.json, and ~/.config/hypr/*.lua (unless -IncludeHypr).
# Works both when the tablet is in Android AND while Omarchy desktop is actively running (hot-restarts o3-* daemons).
#
# Usage: .\scripts\update-o3.ps1 [-Serial <ADB_SERIAL>] [-IncludeHypr] [-DisableScreensaver]
param(
  [string]$Serial = $env:ADB_SERIAL,
  [switch]$IncludeHypr,
  [switch]$DisableScreensaver
)
$ErrorActionPreference = "Stop"

$ROOT = Split-Path -Parent (Split-Path -Parent $MyInvocation.MyCommand.Path)
$ADB_ARGS = @()
if ($Serial) { $ADB_ARGS += @("-s", $Serial) }

function Invoke-Adb {
  param([Parameter(ValueFromRemainingArguments=$true)][string[]]$Rest)
  & adb @ADB_ARGS @Rest
  if ($LASTEXITCODE -ne 0) { throw "adb failed: $($Rest -join ' ')" }
}

Write-Host "=== [1/4] Checking ADB device & root ===" -ForegroundColor Cyan
Invoke-Adb get-state | Out-Null
$idOut = (& adb @ADB_ARGS shell "su -c 'id'") -join ""
if ($idOut -notmatch "uid=0") { throw "Temporary root (su) required! Activate KernelSU first." }

Write-Host "=== [2/4] Pushing updated o3-* scripts, plugins & AI skills ===" -ForegroundColor Cyan
$STAGE = "/data/local/tmp/o3_upd"
Invoke-Adb shell "su -c 'rm -rf $STAGE && mkdir -p $STAGE/scripts $STAGE/plugins $STAGE/ai/skills/o3-gpu-compute $STAGE/ai/skills/o3-tablet-ops $STAGE/hypr $STAGE/host && chown -R shell:shell $STAGE && chmod -R 755 $STAGE'"

$scriptFiles = @(
  "o3-native", "o3-hypr-launch", "o3-exit", "o3-drm-session",
  "o3-powerd", "o3-dolby", "powerprofilesctl", "flclash",
  "o3-screen-toggle", "o3-lid-watch", "o3-idle-guard", "o3-mem-guard",
  "o3-auto-brightness", "o3-fast-charge", "o3-start-owed",
  "o3-kbd-backlight", "omarchy-brightness-keyboard", "omarchy-brightness-display",
  "o3-patch-omarchy", "o3-launch-shell", "o3-shell-restart",
  "o3-venus.sh", "o3-switch-android.desktop"
)
foreach ($f in $scriptFiles) {
  $p = Join-Path $ROOT "scripts\$f"
  if (Test-Path $p) { Invoke-Adb push $p "$STAGE/scripts/$f" | Out-Null }
}

# On-demand audio/mic bridges from prebuilt/rootfs
foreach ($b in @("o3-audio-bridge", "o3-mic-bridge", "o3-gaze-detect")) {
  $p = Join-Path $ROOT "prebuilt\rootfs\home\droid\.local\bin\$b"
  if (Test-Path $p) { Invoke-Adb push $p "$STAGE/scripts/$b" | Out-Null }
}

# Host LLM launcher
$llmLauncher = Join-Path $ROOT "llm_deploy\start_llama_server.sh"
if (Test-Path $llmLauncher) { Invoke-Adb push $llmLauncher "$STAGE/start_llama_server.sh" | Out-Null }
foreach ($lf in @("start_small_models.sh", "stop_llama_server.sh")) {
  $lp = Join-Path $ROOT "llm_deploy\$lf"
  if (Test-Path $lp) { Invoke-Adb push $lp "$STAGE/$lf" | Out-Null }
}

# Optional host bridge binaries (updated only when idle/not busy)
$preHost = @(
  @{ src = "prebuilt\host\audio\o3_aidl_audio_sink";      name = "o3_aidl_audio_sink" },
  @{ src = "prebuilt\host\audio\o3_aidl_audio_source";    name = "o3_aidl_audio_source" },
  @{ src = "prebuilt\host\bluetooth\o3_aidl_bt_bridge";   name = "o3_aidl_bt_bridge" },
  @{ src = "prebuilt\host\camera\o3_cam_bridge";          name = "o3_cam_bridge" },
  @{ src = "prebuilt\host\fingerprint\o3_aidl_fp_bridge"; name = "o3_aidl_fp_bridge" },
  @{ src = "prebuilt\host\sensors\o3_sensor_bridge";      name = "o3_sensor_bridge" },
  @{ src = "prebuilt\host\npu\o3_npu_sidecar";            name = "o3_npu_sidecar" }
)
foreach ($item in $preHost) {
  $p = Join-Path $ROOT $item.src
  if (Test-Path $p) { Invoke-Adb push $p "$STAGE/host/$($item.name)" | Out-Null }
}

# Plugins (push full directory tree so assets such as DiveOverlay.qml / assets/*.png are included)
foreach ($pl in @("o3.android", "o3.camera", "o3.dolby", "o3.osk", "o3.hub", "o3.llm", "o3.power", "o3.steam", "o3.dive")) {
  $pd = Join-Path $ROOT "scripts\plugins\$pl"
  if (Test-Path $pd) {
    Invoke-Adb shell "su -c 'mkdir -p $STAGE/plugins/$pl && chown shell:shell $STAGE/plugins/$pl'" | Out-Null
    foreach ($pf in (Get-ChildItem -LiteralPath $pd -Recurse -File)) {
      $rel = $pf.FullName.Substring($pd.Length + 1).Replace('\', '/')
      $rdir = "$STAGE/plugins/$pl/" + (Split-Path $rel -Parent).Replace('\', '/')
      if ((Split-Path $rel -Parent)) {
        Invoke-Adb shell "su -c 'mkdir -p $rdir && chown shell:shell $rdir'" | Out-Null
      }
      Invoke-Adb push $pf.FullName "$STAGE/plugins/$pl/$rel" | Out-Null
    }
  }
}

# Prebuilt rootfs Bluetooth v2 + Floating OSK + Touch Gestures + PanVK Steam Gaming Stack + Local AI
foreach ($b in @("o3-bluez-shim", "o3-vkbd", "o3-osk", "o3-osk-watch", "wvkbd-mobintl", "o3-llm", "o3-small-ctl.py", "o3-small-models", "omarchy-osk-toggle", "o3-hub", "o3-game-boost", "o3-steam", "o3-steam-setup", "panvk-run", "panvk-linux-steam", "venus-rt-run", "o3-gamescope-1080p", "systemctl", "journalctl", "loginctl", "timedatectl", "hostnamectl", "localectl", "systemd-run", "systemd-inhibit", "systemd-cat", "systemd-notify", "uwsm", "uwsm-app", "pkexec", "fakeroot", "busctl", "o3-logind-daemon", "o3-dbus-activate", "o3-rustdesk-service", "rustdesk")) {
  $bp = Join-Path $ROOT "prebuilt\rootfs\usr\local\bin\$b"
  if (Test-Path $bp) { Invoke-Adb push $bp "$STAGE/scripts/$b" | Out-Null }
}
$sysEngine = Join-Path $ROOT "prebuilt\rootfs\usr\local\libexec\o3-systemd.py"
if (Test-Path $sysEngine) { Invoke-Adb push $sysEngine "$STAGE/scripts/o3-systemd.py" | Out-Null }
$omdropEngine = Join-Path $ROOT "prebuilt\rootfs\usr\local\libexec\o3-omdrop-systemd.py"
if (Test-Path $omdropEngine) { Invoke-Adb push $omdropEngine "$STAGE/scripts/o3-omdrop-systemd.py" | Out-Null }
$fakeLogind = Join-Path $ROOT "prebuilt\rootfs\usr\local\lib\rustdesk-o3\fake-o3-logind.py"
if (Test-Path $fakeLogind) { Invoke-Adb push $fakeLogind "$STAGE/scripts/fake-o3-logind.py" | Out-Null }
# Dive assistant project (daemon, CLI wrappers, input tool source & prebuilt binary)
$diveDir = Join-Path $ROOT "prebuilt\rootfs\home\droid\Projects\MiPad-omarchy-dive"
if (Test-Path $diveDir) {
  Invoke-Adb shell "su -c 'mkdir -p $STAGE/dive/bin $STAGE/dive/daemon $STAGE/dive/input-tool/src && chown -R shell:shell $STAGE/dive'" | Out-Null
  foreach ($df in (Get-ChildItem -LiteralPath $diveDir -Recurse -File)) {
    $rel = $df.FullName.Substring($diveDir.Length + 1).Replace('\', '/')
    $rdir = "$STAGE/dive/" + (Split-Path $rel -Parent).Replace('\', '/')
    if ((Split-Path $rel -Parent)) {
      Invoke-Adb shell "su -c 'mkdir -p $rdir && chown shell:shell $rdir'" | Out-Null
    }
    Invoke-Adb push $df.FullName "$STAGE/dive/$rel" | Out-Null
  }
}
$tg = Join-Path $ROOT "prebuilt\rootfs\usr\local\lib\o3-tablet\touch-gestures.py"
if (Test-Path $tg) { Invoke-Adb push $tg "$STAGE/scripts/touch-gestures.py" | Out-Null }
foreach ($lib in @("libo3_panvk_dxvk_compat.so", "libo3_sysvipc.so", "libo3_vk_divisor_compat.so", "o3-aq-drm-shim.so")) {
  $lp = Join-Path $ROOT "prebuilt\rootfs\usr\local\lib\$lib"
  if (Test-Path $lp) { Invoke-Adb push $lp "$STAGE/scripts/$lib" | Out-Null }
}
$icd = Join-Path $ROOT "prebuilt\rootfs\usr\local\lib\panvk-g2\panfrost_g2_icd.aarch64.json"
if (Test-Path $icd) { Invoke-Adb push $icd "$STAGE/scripts/panfrost_g2_icd.aarch64.json" | Out-Null }
$lay = Join-Path $ROOT "prebuilt\rootfs\usr\share\vulkan\implicit_layer.d\o3_panvk_dxvk_compat.json"
if (Test-Path $lay) { Invoke-Adb push $lay "$STAGE/scripts/o3_panvk_dxvk_compat.json" | Out-Null }
$layDiv = Join-Path $ROOT "prebuilt\rootfs\usr\share\vulkan\implicit_layer.d\o3_vk_divisor_compat.json"
if (Test-Path $layDiv) { Invoke-Adb push $layDiv "$STAGE/scripts/o3_vk_divisor_compat.json" | Out-Null }
$ptar = Join-Path $ROOT "prebuilt\archives\panvk-g2-preview4.tar.gz"
if (Test-Path $ptar) { Invoke-Adb push $ptar "$STAGE/scripts/panvk-g2-preview4.tar.gz" | Out-Null }

# Built-in AI AGENTS.md & default skills
$aiAgents = Join-Path $ROOT "scripts\ai\AGENTS.md"
if (Test-Path $aiAgents) { Invoke-Adb push $aiAgents "$STAGE/ai/AGENTS.md" | Out-Null }
foreach ($sk in @("o3-gpu-compute", "o3-tablet-ops")) {
  $skFile = Join-Path $ROOT "scripts\ai\skills\$sk\SKILL.md"
  if (Test-Path $skFile) { Invoke-Adb push $skFile "$STAGE/ai/skills/$sk/SKILL.md" | Out-Null }
}

# Optional Hyprland configs
if ($IncludeHypr) {
  foreach ($h in @("monitors.lua", "looknfeel.lua", "input.lua", "autostart.lua", "bindings.lua")) {
    $hp = Join-Path $ROOT "scripts\hypr\$h"
    if (Test-Path $hp) { Invoke-Adb push $hp "$STAGE/hypr/$h" | Out-Null }
  }
}

Write-Host "=== [3/4] Applying incremental update on device ===" -ForegroundColor Cyan
$flagHypr = if ($IncludeHypr) { "1" } else { "0" }
$flagNoSs = if ($DisableScreensaver) { "1" } else { "0" }

$remote = @'
#!/system/bin/sh
set -e
STAGE=/data/local/tmp/o3_upd
B=/data/local/omarchy
INC_HYPR=__INC_HYPR__
DIS_SS=__DIS_SS__

# 1. Host controller & LLM launcher
mkdir -p "$B/logs" /data/local/tmp/o3_llm/models
if [ -f "$STAGE/scripts/o3-native" ]; then
  [ -f "$B/o3-native" ] && cp -p "$B/o3-native" "$B/o3-native.bak-update" 2>/dev/null || true
  cp "$STAGE/scripts/o3-native" "$B/o3-native"
  chmod 755 "$B/o3-native"
fi
if [ -f "$STAGE/start_llama_server.sh" ]; then
  cp "$STAGE/start_llama_server.sh" /data/local/tmp/o3_llm/start_llama_server.sh
  chmod 755 /data/local/tmp/o3_llm/start_llama_server.sh
  echo "[update-o3] updated host llama.cpp launcher"
fi
for sf in start_small_models.sh stop_llama_server.sh; do
  if [ -f "$STAGE/$sf" ]; then
    cp "$STAGE/$sf" "/data/local/tmp/o3_llm/$sf"
    chmod 755 "/data/local/tmp/o3_llm/$sf"
  fi
done

# 2. Detect live Omarchy vs Android offline rootfs
HPID=$(pidof Hyprland 2>/dev/null | awk '{print $1}')
LIVE=0
if [ -n "$HPID" ] && [ -d "/proc/$HPID/root/home/droid" ]; then
  R="/proc/$HPID/root"
  LIVE=1
  echo "[update-o3] live Omarchy detected (Hyprland pid=$HPID); updating in place"
else
  [ -f "$B/rootfs.img" ] || { echo "ERROR: $B/rootfs.img not found. Run scripts/install.ps1 first."; exit 1; }
  "$B/o3-native" start >/dev/null 2>&1 || true
  R="$B/rootfs"
  [ -d "$R/home/droid" ] || { echo "ERROR: failed to mount $R"; exit 1; }
  echo "[update-o3] Android mode detected; updating mounted rootfs at $R"
fi

# Update host bridges only when not live (avoids ETXTBSY on running host binaries)
if [ "$LIVE" = "0" ]; then
  for pair in \
    "o3_aidl_audio_sink:$B/audio/o3_aidl_audio_sink" \
    "o3_aidl_audio_source:$B/audio/o3_aidl_audio_source" \
    "o3_aidl_bt_bridge:$B/bluetooth/o3_aidl_bt_bridge" \
    "o3_cam_bridge:$B/camera/o3_cam_bridge" \
    "o3_aidl_fp_bridge:$B/fingerprint/o3_aidl_fp_bridge" \
    "o3_sensor_bridge:$B/sensors/o3_sensor_bridge"; do
    name="${pair%%:*}"; dst="${pair#*:}"
    if [ -f "$STAGE/host/$name" ]; then
      mkdir -p "$(dirname "$dst")"
      cp "$STAGE/host/$name" "$dst" && chmod 755 "$dst"
    fi
  done
fi

# Update / restart resident NPU sidecar (host namespace) even while Omarchy is live
if [ -f "$STAGE/host/o3_npu_sidecar" ]; then
  pkill -x o3_npu_sidecar 2>/dev/null || true
  sleep 0.3
  cp "$STAGE/host/o3_npu_sidecar" "$B/o3_npu_sidecar"
  chmod 755 "$B/o3_npu_sidecar"
  if [ -f "$B/games/models/lfm25-vl-450m/lfm_mmproj_o3npu.bin" ]; then
    LD_LIBRARY_PATH=/vendor/lib64:/vendor/lib64/hw setsid "$B/o3_npu_sidecar" "$B/games/models/lfm25-vl-450m/lfm_mmproj_o3npu.bin" >> "$B/logs/o3_npu_sidecar.log" 2>&1 < /dev/null &
  fi
fi

inst() {
  src="$1"; dst="$2"; mode="$3"; owner="$4"
  [ -f "$src" ] || return 0
  mkdir -p "$(dirname "$dst")"
  rm -f "$dst"
  cp "$src" "$dst"
  chmod "$mode" "$dst"
  [ -n "$owner" ] && chown "$owner" "$dst"
}

# 3. Rootfs o3-* scripts & bridges
for f in o3-hypr-launch o3-exit o3-drm-session o3-powerd o3-dolby powerprofilesctl flclash \
         o3-auto-brightness o3-fast-charge o3-kbd-backlight o3-patch-omarchy \
         o3-launch-shell o3-shell-restart o3-mem-guard \
         o3-bluez-shim o3-vkbd o3-osk o3-osk-watch wvkbd-mobintl \
         o3-llm o3-small-ctl.py o3-small-models \
         omarchy-osk-toggle o3-hub \
         o3-game-boost o3-steam o3-steam-setup panvk-run panvk-linux-steam venus-rt-run o3-gamescope-1080p; do
  inst "$STAGE/scripts/$f" "$R/usr/local/bin/$f" 755 "0:0"
done
for f in systemctl journalctl loginctl timedatectl hostnamectl localectl systemd-run systemd-inhibit \
         systemd-cat systemd-notify uwsm uwsm-app pkexec fakeroot busctl \
         o3-logind-daemon o3-dbus-activate o3-rustdesk-service rustdesk; do
  inst "$STAGE/scripts/$f" "$R/usr/local/bin/$f" 755 "0:0"
done
inst "$STAGE/scripts/o3-systemd.py" "$R/usr/local/libexec/o3-systemd.py" 755 "0:0"
inst "$STAGE/scripts/o3-omdrop-systemd.py" "$R/usr/local/libexec/o3-omdrop-systemd.py" 755 "0:0"
inst "$STAGE/scripts/fake-o3-logind.py" "$R/usr/local/lib/rustdesk-o3/fake-o3-logind.py" 755 "0:0"
inst "$STAGE/scripts/touch-gestures.py" "$R/usr/local/lib/o3-tablet/touch-gestures.py" 755 "0:0"
inst "$STAGE/scripts/libo3_panvk_dxvk_compat.so" "$R/usr/local/lib/libo3_panvk_dxvk_compat.so" 755 "0:0"
inst "$STAGE/scripts/libo3_sysvipc.so" "$R/usr/local/lib/libo3_sysvipc.so" 755 "0:0"
inst "$STAGE/scripts/libo3_vk_divisor_compat.so" "$R/usr/local/lib/libo3_vk_divisor_compat.so" 755 "0:0"
inst "$STAGE/scripts/o3-aq-drm-shim.so" "$R/usr/local/lib/o3-aq-drm-shim.so" 755 "0:0"
inst "$STAGE/scripts/panfrost_g2_icd.aarch64.json" "$R/usr/local/lib/panvk-g2/panfrost_g2_icd.aarch64.json" 644 "0:0"
inst "$STAGE/scripts/o3_panvk_dxvk_compat.json" "$R/usr/share/vulkan/implicit_layer.d/o3_panvk_dxvk_compat.json" 644 "0:0"
inst "$STAGE/scripts/o3_vk_divisor_compat.json" "$R/usr/share/vulkan/implicit_layer.d/o3_vk_divisor_compat.json" 644 "0:0"
if [ -f "$STAGE/scripts/panvk-g2-preview4.tar.gz" ]; then
  mkdir -p "$R/usr/local/lib"
  tar -xzf "$STAGE/scripts/panvk-g2-preview4.tar.gz" -C "$R/usr/local/lib" 2>/dev/null || true
  chmod 755 "$R/usr/local/lib/libvulkan_panfrost_g2.so" 2>/dev/null || true
fi
inst "$STAGE/scripts/o3-venus.sh" "$R/etc/profile.d/o3-venus.sh" 644 "0:0"

# Dive assistant project (daemon + CLI + input tool)
if [ -d "$STAGE/dive" ]; then
  DIVE="$R/home/droid/Projects/MiPad-omarchy-dive"
  mkdir -p "$DIVE/bin" "$DIVE/daemon" "$DIVE/input-tool/src"
  for df in config.toml daemon/dive_core.py daemon/dive_daemon.py; do
    inst "$STAGE/dive/$df" "$DIVE/$df" 644 "1000:982"
  done
  for df in bin/mipad-dive bin/mipad-dive-talk bin/dive-input; do
    inst "$STAGE/dive/$df" "$DIVE/$df" 755 "1000:982"
  done
  for df in input-tool/Cargo.toml input-tool/Cargo.lock input-tool/src/keymap.rs input-tool/src/keys.rs input-tool/src/main.rs; do
    inst "$STAGE/dive/$df" "$DIVE/$df" 644 "1000:982"
  done
  mkdir -p "$R/home/droid/.local/bin"
  rm -f "$R/home/droid/.local/bin/mipad-dive" "$R/home/droid/.local/bin/mipad-dive-talk"
  ln -sfn "$DIVE/bin/mipad-dive" "$R/home/droid/.local/bin/mipad-dive"
  ln -sfn "$DIVE/bin/mipad-dive-talk" "$R/home/droid/.local/bin/mipad-dive-talk"
  chown -h 1000:982 "$R/home/droid/.local/bin/mipad-dive" "$R/home/droid/.local/bin/mipad-dive-talk" 2>/dev/null || true
fi

for f in omarchy-brightness-keyboard omarchy-brightness-display; do
  if [ -f "$STAGE/scripts/$f" ]; then
    [ -f "$R/usr/bin/$f" ] && [ ! -f "$R/usr/bin/$f.o3-orig" ] && cp -p "$R/usr/bin/$f" "$R/usr/bin/$f.o3-orig" 2>/dev/null || true
    inst "$STAGE/scripts/$f" "$R/usr/bin/$f" 755 "0:0"
  fi
done

for f in o3-screen-toggle o3-lid-watch o3-idle-guard o3-start-owed o3-audio-bridge o3-mic-bridge o3-gaze-detect; do
  inst "$STAGE/scripts/$f" "$R/home/droid/.local/bin/$f" 755 "1000:982"
done
inst "$STAGE/scripts/o3-switch-android.desktop" "$R/home/droid/.local/share/applications/o3-switch-android.desktop" 644 "1000:982"

# 4. Omarchy o3.* bar plugins (recursive: includes assets and extra QML)
for pl in o3.android o3.camera o3.dolby o3.osk o3.hub o3.llm o3.power o3.steam o3.dive; do
  if [ -d "$STAGE/plugins/$pl" ]; then
    mkdir -p "$R/home/droid/.config/omarchy/plugins/$pl"
    (cd "$STAGE/plugins/$pl" && find . -type f) | while IFS= read -r rel; do
      rel="${rel#./}"
      inst "$STAGE/plugins/$pl/$rel" "$R/home/droid/.config/omarchy/plugins/$pl/$rel" 644 "1000:982"
    done
  fi
done
if [ -f "$R/home/droid/.config/omarchy/shell.json" ]; then
  chroot "$R" /usr/bin/python3 -c '
import json
p = "/home/droid/.config/omarchy/shell.json"
d = json.load(open(p, encoding="utf-8"))
r = d.setdefault("bar", {}).setdefault("layout", {}).setdefault("right", [])
drop = {"o3.hub", "o3.steam", "o3.llm", "o3.dive", "o3.power"}
r = [x for x in r if not (isinstance(x, dict) and x.get("id") in drop)]
def insert_before(lst, anchor_id, items):
    idx = next((i for i, x in enumerate(lst) if isinstance(x, dict) and x.get("id") == anchor_id), len(lst))
    lst[idx:idx] = items
insert_before(r, "omarchy.audio", [{"id": "o3.steam"}, {"id": "o3.llm"}, {"id": "o3.dive"}])
insert_before(r, "omarchy.power", [{"id": "o3.hub"}, {"id": "o3.power"}])
d["bar"]["layout"]["right"] = r
json.dump(d, open(p, "w", encoding="utf-8"), indent=2, ensure_ascii=False)
' 2>/dev/null || true
  chown 1000:982 "$R/home/droid/.config/omarchy/shell.json"
  chmod 600 "$R/home/droid/.config/omarchy/shell.json"
fi
# Ensure Android AID_INPUT (1004), /dev/shm 1777, and region=global (full AI provider list; keeps CN mirrors/zh-CN)
chroot "$R" /bin/sh -c 'getent group aid_input >/dev/null 2>&1 || groupadd -g 1004 aid_input || true; usermod -aG aid_input droid || true; chmod 1777 /dev/shm || true; mkdir -p /etc/omarchy && printf "global\n" > /etc/omarchy/region' 2>/dev/null || true

# 5. Built-in AI AGENTS.md & default skills (preserve backup if user customized AGENTS.md)
if [ -f "$STAGE/ai/AGENTS.md" ]; then
  DST="$R/home/droid/.config/opencode/AGENTS.md"
  mkdir -p "$(dirname "$DST")"
  [ -f "$DST" ] && [ ! -L "$DST" ] && [ ! -f "$DST.bak-update" ] && cp -p "$DST" "$DST.bak-update" 2>/dev/null || true
  inst "$STAGE/ai/AGENTS.md" "$DST" 644 "1000:982"
  chown 1000:982 "$R/home/droid/.config/opencode" 2>/dev/null || true
fi
for sk in o3-gpu-compute o3-tablet-ops; do
  inst "$STAGE/ai/skills/$sk/SKILL.md" "$R/home/droid/.agents/skills/$sk/SKILL.md" 644 "1000:982"
done
chown -R 1000:982 "$R/home/droid/.agents" 2>/dev/null || true

# 6. Optional Hyprland configs (off by default to preserve user customizations)
if [ "$INC_HYPR" = "1" ]; then
  for h in monitors.lua looknfeel.lua input.lua autostart.lua bindings.lua; do
    if [ -f "$STAGE/hypr/$h" ]; then
      DST="$R/home/droid/.config/hypr/$h"
      [ -f "$DST" ] && cp -p "$DST" "$DST.bak-update" 2>/dev/null || true
      inst "$STAGE/hypr/$h" "$DST" 644 "1000:982"
    fi
  done
  echo "[update-o3] updated ~/.config/hypr/*.lua (backups saved as *.bak-update)"
fi

# 7. Optional disable idle screensaver
if [ "$DIS_SS" = "1" ] && [ -f "$R/home/droid/.config/omarchy/shell.json" ]; then
  chroot "$R" /usr/bin/python3 -c '
import json
p = "/home/droid/.config/omarchy/shell.json"
d = json.load(open(p, encoding="utf-8"))
d.setdefault("idle", {})["screensaver"] = 0
json.dump(d, open(p, "w", encoding="utf-8"), indent=2, ensure_ascii=False)
'
  chown 1000:982 "$R/home/droid/.config/omarchy/shell.json"
  chmod 600 "$R/home/droid/.config/omarchy/shell.json"
  pkill -f 'omarchy-screensaver' 2>/dev/null || true
  echo "[update-o3] disabled idle screensaver (screensaver=0)"
fi

# 8. Idempotent shell/lock patch
chroot "$R" /usr/local/bin/o3-patch-omarchy >/dev/null 2>&1 || true

# 9. Hot-restart updated o3-* daemons if Omarchy is currently running
if [ "$LIVE" = "1" ]; then
  echo "[update-o3] hot-restarting o3-powerd, o3-lid-watch, o3-auto-brightness, o3-audio-bridge, o3-mic-bridge"
  pkill -f '[o]3-powerd' 2>/dev/null || true
  pkill -f '[o]3-lid-watch' 2>/dev/null || true
  pkill -f '[o]3-auto-brightness' 2>/dev/null || true
  pkill -f '[o]3-audio-bridge' 2>/dev/null || true
  pkill -f '[o]3-mic-bridge' 2>/dev/null || true
  pkill -f '[o]3-gaze-detect' 2>/dev/null || true
  pkill -f '[o]3-mem-guard' 2>/dev/null || true
  pkill -f '[o]3-bluez-shim' 2>/dev/null || true
  pkill -f '[o]3-osk-watch' 2>/dev/null || true
  pkill -f '[d]ive_daemon.py' 2>/dev/null || true
  pkill -f '[t]ouch-gestures.py' 2>/dev/null || true
  pkill -x parec 2>/dev/null || true
  pkill -x pacat 2>/dev/null || true
  pkill -f 'socat.*127\.0\.0\.1:471[45]' 2>/dev/null || true
  sleep 0.6
  nsenter -t "$HPID" -m -- chroot "$R" /usr/bin/env PATH=/usr/local/sbin:/usr/local/bin:/usr/bin:/bin /bin/bash -c '
    if [ -x /usr/local/bin/o3-powerd ]; then
      setsid /usr/local/bin/o3-powerd >>/run/o3-logs/powerd.log 2>&1 </dev/null &
    fi
    if [ -x /usr/local/bin/o3-mem-guard ]; then
      setsid /usr/local/bin/o3-mem-guard >>/run/o3-logs/mem-guard.err 2>&1 < /dev/null &
    fi
    if [ -x /home/droid/.local/bin/o3-gaze-detect ]; then
      setsid /home/droid/.local/bin/o3-gaze-detect --face /home/droid/.local/share/o3-gaze/haarcascade_frontalface_default.xml --eye /home/droid/.local/share/o3-gaze/haarcascade_eye.xml --socket /run/o3-cam/cam.sock --state /run/o3-cam/gaze_state.json --size 320x240 --interval-ms 1500 --slow-interval-ms 2500 --pace-ms 900 --idle-sleep 30 --daemon >>/run/o3-logs/gaze.log 2>&1 < /dev/null &
    fi
    if [ -x /home/droid/.local/bin/o3-lid-watch ]; then
      setsid env -i HOME=/home/droid USER=droid LOGNAME=droid XDG_RUNTIME_DIR=/run/user/1000 OMARCHY_PATH=/usr/share/omarchy PATH=/usr/share/omarchy/bin:/home/droid/.local/bin:/usr/local/bin:/usr/bin:/bin /home/droid/.local/bin/o3-lid-watch >>/run/o3-logs/lid-watch.log 2>&1 </dev/null &
    fi
    if [ -x /usr/local/bin/o3-auto-brightness ]; then
      setsid setpriv --reuid=1000 --regid=982 --init-groups env -i HOME=/home/droid USER=droid LOGNAME=droid XDG_RUNTIME_DIR=/run/user/1000 PATH=/usr/local/bin:/usr/bin:/bin /usr/local/bin/o3-auto-brightness >>/run/o3-logs/auto-brightness.log 2>&1 </dev/null &
    fi
    if [ -x /home/droid/.local/bin/o3-audio-bridge ]; then
      setsid setpriv --reuid=1000 --regid=982 --init-groups env -i HOME=/home/droid XDG_RUNTIME_DIR=/run/user/1000 PATH=/usr/local/bin:/usr/bin:/bin /home/droid/.local/bin/o3-audio-bridge >>/run/o3-logs/audio-bridge.log 2>&1 </dev/null &
    fi
    if [ -x /home/droid/.local/bin/o3-mic-bridge ]; then
      setsid setpriv --reuid=1000 --regid=982 --init-groups env -i HOME=/home/droid XDG_RUNTIME_DIR=/run/user/1000 PATH=/usr/local/bin:/usr/bin:/bin /home/droid/.local/bin/o3-mic-bridge >>/run/o3-logs/mic-bridge.log 2>&1 </dev/null &
    fi
    if [ -x /usr/local/bin/o3-bluez-shim ]; then
      setsid /usr/local/bin/o3-bluez-shim >>/run/o3-logs/bluez-shim.log 2>&1 </dev/null &
    fi
    if [ -x /usr/local/bin/o3-osk-watch ]; then
      setsid setpriv --reuid=1000 --regid=982 --init-groups env -i HOME=/home/droid USER=droid LOGNAME=droid XDG_RUNTIME_DIR=/run/user/1000 PATH=/usr/local/bin:/usr/bin:/bin /usr/local/bin/o3-osk-watch >>/tmp/o3-osk-watch.log 2>&1 </dev/null &
    fi
    if [ -f /usr/local/lib/o3-tablet/touch-gestures.py ]; then
      setsid setpriv --reuid=1000 --regid=982 --init-groups env -i HOME=/home/droid USER=droid LOGNAME=droid XDG_RUNTIME_DIR=/run/user/1000 PATH=/usr/local/bin:/usr/bin:/bin /usr/bin/python3 /usr/local/lib/o3-tablet/touch-gestures.py >>/tmp/o3-touch-gestures.log 2>&1 </dev/null &
    fi
    if [ -x /home/droid/.local/bin/mipad-dive ]; then
      setsid setpriv --reuid=1000 --regid=982 --init-groups env -i HOME=/home/droid USER=droid LOGNAME=droid XDG_RUNTIME_DIR=/run/user/1000 PATH=/home/droid/.local/bin:/usr/local/bin:/usr/bin:/bin /home/droid/.local/bin/mipad-dive ping >/dev/null 2>&1 < /dev/null &
    fi
  ' >/dev/null 2>&1 </dev/null
  if [ "$DIS_SS" = "1" ]; then
    nsenter -t "$HPID" -m -- chroot "$R" /usr/bin/setpriv --reuid=1000 --regid=982 --init-groups /usr/bin/env HOME=/home/droid USER=droid LOGNAME=droid XDG_RUNTIME_DIR=/run/user/1000 OMARCHY_PATH=/usr/share/omarchy PATH=/usr/share/omarchy/bin:/home/droid/.local/bin:/usr/local/bin:/usr/bin:/bin /usr/local/bin/o3-shell-restart </dev/null >/dev/null 2>&1 || true
  fi
  sleep 1
  echo "[update-o3] live daemons verified:"
  ps -A -o PID,ARGS | grep -E 'o3-powerd|o3-lid-watch|o3-auto-brightness|o3-audio-bridge|o3-mic-bridge' | grep -v grep || true
fi

rm -rf "$STAGE"
echo "[update-o3] DONE (personal data, themes, Wi-Fi, FlClash, opencode.json preserved)"
'@
$remote = ($remote -replace "__INC_HYPR__", $flagHypr -replace "__DIS_SS__", $flagNoSs) -replace "`r`n", "`n"
$tmpSh = Join-Path $env:TEMP ("o3_update_" + [Guid]::NewGuid().ToString("N") + ".sh")
try {
  [System.IO.File]::WriteAllText($tmpSh, $remote, (New-Object System.Text.UTF8Encoding($false)))
  Invoke-Adb push $tmpSh /data/local/tmp/_o3_update.sh | Out-Null
  Invoke-Adb shell "su -c 'sh /data/local/tmp/_o3_update.sh && rm -f /data/local/tmp/_o3_update.sh'"
} finally {
  Remove-Item -Force -ErrorAction SilentlyContinue $tmpSh
}

Write-Host "=== [4/4] o3 incremental update complete! ===" -ForegroundColor Green
