# One-click deploy script (Windows PowerShell) for MiPad9_PM_Omarchy_InBLLock Release v1.0.3
# Usage: .\scripts\install.ps1 [-Serial <ADB_SERIAL>]
param([string]$Serial = $env:ADB_SERIAL)
$ErrorActionPreference = "Stop"

$ROOT = Split-Path -Parent (Split-Path -Parent $MyInvocation.MyCommand.Path)
$ADB_ARGS = @()
if ($Serial) { $ADB_ARGS += @("-s", $Serial) }

function Invoke-Adb {
  param([Parameter(ValueFromRemainingArguments=$true)][string[]]$Rest)
  & adb @ADB_ARGS @Rest
  if ($LASTEXITCODE -ne 0) { throw "adb failed: $($Rest -join ' ')" }
}

Write-Host "=== [1/5] Checking ADB device & root ===" -ForegroundColor Cyan
Invoke-Adb get-state | Out-Null
$idOut = (& adb @ADB_ARGS shell "su -c 'id'") -join ""
if ($idOut -notmatch "uid=0") { throw "Temporary root (su) required! Activate KernelSU first." }

Write-Host "=== [2/5] Pushing host control & LLM launcher scripts ===" -ForegroundColor Cyan
Invoke-Adb shell "su -c 'mkdir -p /data/local/tmp/o3_llm/models /data/local/omarchy/logs'"
Invoke-Adb push "$ROOT\scripts\o3-native" /data/local/tmp/o3-native.new
Invoke-Adb push "$ROOT\llm_deploy\start_llama_server.sh" /data/local/tmp/o3_llm/start_llama_server.sh
Invoke-Adb shell "su -c 'cp /data/local/omarchy/o3-native /data/local/omarchy/o3-native.bak-release 2>/dev/null || true; mv /data/local/tmp/o3-native.new /data/local/omarchy/o3-native; chmod 755 /data/local/omarchy/o3-native /data/local/tmp/o3_llm/start_llama_server.sh'"

Write-Host "=== [3/5] Installing session, power, proxy, Hyprland & Omarchy plugins ===" -ForegroundColor Cyan
& adb @ADB_ARGS shell "su -c 'test -d /data/local/omarchy/rootfs/home/droid'"
if ($LASTEXITCODE -ne 0) {
  Write-Warning "/data/local/omarchy/rootfs is not mounted yet. Mount your rootfs.img with: su -c '/data/local/omarchy/o3-native start' then re-run."
  exit 0
}
Invoke-Adb push "$ROOT\scripts\o3-hypr-launch" /data/local/tmp/o3-hypr-launch
Invoke-Adb push "$ROOT\scripts\o3-exit" /data/local/tmp/o3-exit
Invoke-Adb push "$ROOT\scripts\o3-switch-android.desktop" /data/local/tmp/o3-switch-android.desktop
Invoke-Adb push "$ROOT\scripts\o3-drm-session" /data/local/tmp/o3-drm-session
Invoke-Adb push "$ROOT\scripts\o3-powerd" /data/local/tmp/o3-powerd
Invoke-Adb push "$ROOT\scripts\powerprofilesctl" /data/local/tmp/powerprofilesctl
Invoke-Adb push "$ROOT\scripts\o3-screen-toggle" /data/local/tmp/o3-screen-toggle
Invoke-Adb push "$ROOT\scripts\o3-lid-watch" /data/local/tmp/o3-lid-watch
Invoke-Adb push "$ROOT\scripts\o3-idle-guard" /data/local/tmp/o3-idle-guard
Invoke-Adb push "$ROOT\scripts\o3-auto-brightness" /data/local/tmp/o3-auto-brightness
Invoke-Adb push "$ROOT\scripts\o3-fast-charge" /data/local/tmp/o3-fast-charge
Invoke-Adb push "$ROOT\scripts\o3-start-owed" /data/local/tmp/o3-start-owed
Invoke-Adb push "$ROOT\scripts\o3-kbd-backlight" /data/local/tmp/o3-kbd-backlight
Invoke-Adb push "$ROOT\scripts\omarchy-brightness-keyboard" /data/local/tmp/omarchy-brightness-keyboard
Invoke-Adb push "$ROOT\scripts\omarchy-brightness-display" /data/local/tmp/omarchy-brightness-display
Invoke-Adb push "$ROOT\scripts\o3-patch-omarchy" /data/local/tmp/o3-patch-omarchy
Invoke-Adb push "$ROOT\scripts\o3-launch-shell" /data/local/tmp/o3-launch-shell
Invoke-Adb push "$ROOT\scripts\o3-shell-restart" /data/local/tmp/o3-shell-restart
Invoke-Adb push "$ROOT\scripts\o3-venus.sh" /data/local/tmp/o3-venus.sh
Invoke-Adb push "$ROOT\scripts\flclash" /data/local/tmp/flclash

$remoteSetup = @'
R=/data/local/omarchy/rootfs
mv /data/local/tmp/o3-hypr-launch "$R/usr/local/bin/o3-hypr-launch"
mv /data/local/tmp/o3-exit "$R/usr/local/bin/o3-exit"
mv /data/local/tmp/o3-drm-session "$R/usr/local/bin/o3-drm-session"
mv /data/local/tmp/o3-powerd "$R/usr/local/bin/o3-powerd"
mv /data/local/tmp/powerprofilesctl "$R/usr/local/bin/powerprofilesctl"
mv /data/local/tmp/flclash "$R/usr/local/bin/flclash"
chmod 755 "$R/usr/local/bin/o3-hypr-launch" "$R/usr/local/bin/o3-exit" "$R/usr/local/bin/o3-drm-session" "$R/usr/local/bin/o3-powerd" "$R/usr/local/bin/powerprofilesctl" "$R/usr/local/bin/flclash"
mkdir -p "$R/var/lib/o3-power" "$R/home/droid/.local/bin" "$R/home/droid/.local/share/applications" "$R/home/droid/.config/omarchy/plugins" "$R/home/droid/.local/share/o3-gaze"
mv /data/local/tmp/o3-screen-toggle "$R/home/droid/.local/bin/o3-screen-toggle"
mv /data/local/tmp/o3-lid-watch "$R/home/droid/.local/bin/o3-lid-watch"
mv /data/local/tmp/o3-idle-guard "$R/home/droid/.local/bin/o3-idle-guard"
mv /data/local/tmp/o3-auto-brightness "$R/usr/local/bin/o3-auto-brightness"
mv /data/local/tmp/o3-fast-charge "$R/usr/local/bin/o3-fast-charge"
mv /data/local/tmp/o3-start-owed "$R/home/droid/.local/bin/o3-start-owed"
mv /data/local/tmp/o3-kbd-backlight "$R/usr/local/bin/o3-kbd-backlight"
if [ -f "$R/usr/bin/omarchy-brightness-keyboard" ] && [ ! -f "$R/usr/bin/omarchy-brightness-keyboard.o3-orig" ]; then
  cp -p "$R/usr/bin/omarchy-brightness-keyboard" "$R/usr/bin/omarchy-brightness-keyboard.o3-orig" 2>/dev/null || true
fi
mv /data/local/tmp/omarchy-brightness-keyboard "$R/usr/bin/omarchy-brightness-keyboard"
if [ -f "$R/usr/bin/omarchy-brightness-display" ] && [ ! -f "$R/usr/bin/omarchy-brightness-display.o3-orig" ]; then
  cp -p "$R/usr/bin/omarchy-brightness-display" "$R/usr/bin/omarchy-brightness-display.o3-orig" 2>/dev/null || true
fi
mv /data/local/tmp/omarchy-brightness-display "$R/usr/bin/omarchy-brightness-display"
mv /data/local/tmp/o3-patch-omarchy "$R/usr/local/bin/o3-patch-omarchy"
mv /data/local/tmp/o3-launch-shell "$R/usr/local/bin/o3-launch-shell"
mv /data/local/tmp/o3-shell-restart "$R/usr/local/bin/o3-shell-restart"
mkdir -p "$R/etc/profile.d"
mv /data/local/tmp/o3-venus.sh "$R/etc/profile.d/o3-venus.sh"
chmod 755 "$R/usr/local/bin/o3-patch-omarchy" "$R/usr/local/bin/o3-launch-shell" "$R/usr/local/bin/o3-shell-restart" "$R/usr/bin/omarchy-brightness-display" "$R/usr/local/bin/o3-kbd-backlight" "$R/usr/bin/omarchy-brightness-keyboard" "$R/home/droid/.local/bin/o3-screen-toggle" "$R/home/droid/.local/bin/o3-lid-watch" "$R/home/droid/.local/bin/o3-idle-guard" "$R/home/droid/.local/bin/o3-start-owed" "$R/usr/local/bin/o3-auto-brightness" "$R/usr/local/bin/o3-fast-charge"
chmod 644 "$R/etc/profile.d/o3-venus.sh"
chown 1000:982 "$R/home/droid/.local/bin/o3-screen-toggle" "$R/home/droid/.local/bin/o3-lid-watch" "$R/home/droid/.local/bin/o3-idle-guard" "$R/home/droid/.local/bin/o3-start-owed"
mv /data/local/tmp/o3-switch-android.desktop "$R/home/droid/.local/share/applications/o3-switch-android.desktop"
rm -rf "$R/home/droid/.config/omarchy/plugins/o3.proxy"
touch /data/local/omarchy/logs/o3-exit.log
chown system:982 /data/local/omarchy/logs/o3-exit.log
chmod 666 /data/local/omarchy/logs/o3-exit.log
chroot "$R" /usr/bin/pacman -S --needed --noconfirm iw >/dev/null 2>&1 || true
CFG="$R/home/droid/.config/omarchy/shell.json"
if [ -f "$CFG" ]; then
  cp -a "$CFG" "${CFG}.bak-release" 2>/dev/null || true
  chroot "$R" /usr/bin/python3 -c 'import json; p="/home/droid/.config/omarchy/shell.json"; d=json.load(open(p,encoding="utf-8")); r=d["bar"]["layout"]["right"]; r=[x for x in r if x.get("id")!="o3.proxy"]; any(x.get("id")=="o3.android" for x in r) or r.insert(next((i for i,x in enumerate(r) if x.get("id")=="omarchy.power"), len(r)), {"id":"o3.android"}); d["bar"]["layout"]["right"]=r; [x.setdefault("pinned",[]).append("FlClash") if x.get("id")=="omarchy.tray" and "FlClash" not in x.get("pinned",[]) else None for x in r]; json.dump(d, open(p,"w",encoding="utf-8"), indent=2, ensure_ascii=False)'
  chown system:982 "$CFG"
  chmod 600 "$CFG"
fi
chroot "$R" /usr/local/bin/o3-patch-omarchy >/dev/null 2>&1 || true
# Install prebuilt aarch64 bridges (gaze detector, ALS sensor, camera, PipeWire camera) & cascades if present
for _bin in o3_cam_bridge; do
  if [ -f "/data/local/tmp/$_bin" ]; then mkdir -p /data/local/omarchy/camera; mv "/data/local/tmp/$_bin" "/data/local/omarchy/camera/$_bin"; chmod 755 "/data/local/omarchy/camera/$_bin"; fi
done
if [ -f /data/local/tmp/o3_sensor_bridge ]; then mkdir -p /data/local/omarchy/sensors; mv /data/local/tmp/o3_sensor_bridge /data/local/omarchy/sensors/o3_sensor_bridge; chmod 755 /data/local/omarchy/sensors/o3_sensor_bridge; fi
if [ -f /data/local/tmp/o3-gaze-detect ]; then mv /data/local/tmp/o3-gaze-detect "$R/home/droid/.local/bin/o3-gaze-detect"; chmod 755 "$R/home/droid/.local/bin/o3-gaze-detect"; chown 1000:982 "$R/home/droid/.local/bin/o3-gaze-detect"; fi
if [ -f /data/local/tmp/o3-pw-camera ]; then mv /data/local/tmp/o3-pw-camera "$R/usr/local/bin/o3-pw-camera"; chmod 755 "$R/usr/local/bin/o3-pw-camera"; fi
if [ -f /data/local/tmp/haarcascade_frontalface_default.xml ]; then mkdir -p "$R/home/droid/.local/share/o3-gaze"; mv /data/local/tmp/haarcascade_frontalface_default.xml "$R/home/droid/.local/share/o3-gaze/haarcascade_frontalface_default.xml"; chown -R 1000:982 "$R/home/droid/.local/share/o3-gaze"; fi
if [ -f /data/local/tmp/haarcascade_eye.xml ]; then mkdir -p "$R/home/droid/.local/share/o3-gaze"; mv /data/local/tmp/haarcascade_eye.xml "$R/home/droid/.local/share/o3-gaze/haarcascade_eye.xml"; chown -R 1000:982 "$R/home/droid/.local/share/o3-gaze"; fi
rm -f /data/local/tmp/_o3_setup.sh
'@ -replace "`r`n", "`n"
$tmpSh = "$env:TEMP\_o3_setup.sh"
[IO.File]::WriteAllText($tmpSh, $remoteSetup, [Text.Encoding]::ASCII)

foreach ($p in @("o3.android", "o3.camera")) {
  Invoke-Adb shell "su -c 'mkdir -p /data/local/omarchy/rootfs/home/droid/.config/omarchy/plugins/$p'"
  Invoke-Adb push "$ROOT\scripts\plugins\$p\manifest.json" "/data/local/tmp/${p}_manifest.json"
  Invoke-Adb push "$ROOT\scripts\plugins\$p\BarWidget.qml" "/data/local/tmp/${p}_BarWidget.qml"
  Invoke-Adb shell "su -c 'mv /data/local/tmp/${p}_manifest.json /data/local/omarchy/rootfs/home/droid/.config/omarchy/plugins/$p/manifest.json; mv /data/local/tmp/${p}_BarWidget.qml /data/local/omarchy/rootfs/home/droid/.config/omarchy/plugins/$p/BarWidget.qml; chown -R system:982 /data/local/omarchy/rootfs/home/droid/.config/omarchy/plugins/$p'"
}
Invoke-Adb shell "su -c 'mkdir -p /data/local/omarchy/rootfs/home/droid/.config/hypr'"
foreach ($h in @("looknfeel.lua", "input.lua", "autostart.lua", "bindings.lua")) {
  Invoke-Adb push "$ROOT\scripts\hypr\$h" "/data/local/tmp/o3_hypr_$h"
  Invoke-Adb shell "su -c 'DST=/data/local/omarchy/rootfs/home/droid/.config/hypr/$h; [ -f `$DST ] && cp -p `$DST `$DST.bak-release || true; mv /data/local/tmp/o3_hypr_$h `$DST; chown system:system `$DST; chmod 644 `$DST'"
}

Write-Host "=== [4/5] Applying remote setup & shell.json patch ===" -ForegroundColor Cyan
Invoke-Adb push $tmpSh /data/local/tmp/_o3_setup.sh
Invoke-Adb shell "su -c 'sh /data/local/tmp/_o3_setup.sh'"
Remove-Item -Force -ErrorAction SilentlyContinue $tmpSh

Write-Host "=== [5/5] Installing OmarchySwitch.apk (if Android active) ===" -ForegroundColor Cyan
$apk = "$ROOT\OmarchySwitch.apk"
if (Test-Path $apk) {
  Invoke-Adb push $apk /data/local/tmp/OmarchySwitch.apk
  $pmOut = (& adb @ADB_ARGS shell "pm install -r /data/local/tmp/OmarchySwitch.apk") -join "`n"
  if ($pmOut -match "Success") {
    Write-Host "SUCCESS: OmarchySwitch.apk installed! Open KernelSU -> Superuser -> enable 'Omarchy'." -ForegroundColor Green
  } else {
    Write-Warning "Android PackageManager is paused (Omarchy desktop may be running). Switch to Android and run: adb shell `"pm install -r /data/local/tmp/OmarchySwitch.apk`""
  }
}

Write-Host "=== DONE! ===" -ForegroundColor Green
Write-Host "Next: python llm_deploy\deploy_models.py --models qwen35-4b-q4 --push"
