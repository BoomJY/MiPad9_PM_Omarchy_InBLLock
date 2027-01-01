# One-click deploy script (Windows PowerShell) for MiPad9_PM_Omarchy_InBLLock Release v1.1.4
# Usage: .\scripts\install.ps1 [-Serial <ADB_SERIAL>] [-Rootfs <local.img|.img.zst>] [-SkipRootfs]
param(
  [string]$Serial = $env:ADB_SERIAL,
  [string]$Rootfs = "",
  [switch]$SkipRootfs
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

Write-Host "=== [1/6] Checking ADB device & root ===" -ForegroundColor Cyan
Invoke-Adb get-state | Out-Null
$idOut = (& adb @ADB_ARGS shell "su -c 'id'") -join ""
if ($idOut -notmatch "uid=0") { throw "Temporary root (su) required! Activate KernelSU first." }

Write-Host "=== [2/6] Pushing host control & LLM launcher scripts ===" -ForegroundColor Cyan
Invoke-Adb shell "su -c 'mkdir -p /data/local/tmp/o3_llm/models /data/local/omarchy/logs && chown shell:shell /data/local/tmp/o3_llm /data/local/tmp/o3_llm/models && chmod 755 /data/local/tmp/o3_llm /data/local/tmp/o3_llm/models'"
Invoke-Adb push "$ROOT\scripts\o3-native" /data/local/tmp/o3-native.new
Invoke-Adb push "$ROOT\llm_deploy\start_llama_server.sh" /data/local/tmp/o3_llm/start_llama_server.sh
foreach ($lf in @("start_small_models.sh", "stop_llama_server.sh")) {
  $lp = Join-Path $ROOT "llm_deploy\$lf"
  if (Test-Path $lp) { Invoke-Adb push $lp "/data/local/tmp/o3_llm/$lf" }
}
Invoke-Adb shell "su -c 'cp /data/local/omarchy/o3-native /data/local/omarchy/o3-native.bak-release 2>/dev/null || true; mv /data/local/tmp/o3-native.new /data/local/omarchy/o3-native; chmod 755 /data/local/omarchy/o3-native /data/local/tmp/o3_llm/start_llama_server.sh /data/local/tmp/o3_llm/start_small_models.sh /data/local/tmp/o3_llm/stop_llama_server.sh 2>/dev/null || true'"

Write-Host "=== [3/6] Ensuring rootfs.img (auto-builds locally on tablet if missing) ===" -ForegroundColor Cyan
$hasRootfs = $false
& adb @ADB_ARGS shell "su -c 'test -f /data/local/omarchy/rootfs.img'" | Out-Null
if ($LASTEXITCODE -eq 0) { $hasRootfs = $true }
if (-not $hasRootfs) {
  if ($SkipRootfs) {
    throw "/data/local/omarchy/rootfs.img is missing and -SkipRootfs was given. Run .\scripts\build-rootfs.ps1 to build it locally on the tablet, or pass -Rootfs <local.img>."
  }
  $img = $Rootfs
  if (-not $img) {
    $candidates = @(
      (Join-Path $ROOT "rootfs.img"),
      (Join-Path $ROOT "rootfs-clean.img")
    )
    foreach ($c in $candidates) {
      if (Test-Path $c) { $img = $c; break }
    }
  }
  if ($img -and (Test-Path $img)) {
    if ($img.EndsWith(".zst")) {
      $zstdCmd = Get-Command zstd -ErrorAction SilentlyContinue
      if (-not $zstdCmd) { throw "zstd is required on PC to decompress $img, or omit -Rootfs to build locally on the tablet." }
      Write-Host "Decompressing $img locally and pushing to /data/local/omarchy/rootfs.img ..." -ForegroundColor Yellow
      $tmpImg = Join-Path $env:TEMP ("o3-rootfs-" + [Guid]::NewGuid().ToString("N") + ".img")
      try {
        & $zstdCmd.Source -d -f --sparse $img -o $tmpImg
        if ($LASTEXITCODE -ne 0) { throw "zstd decompression failed" }
        Invoke-Adb shell "su -c 'mkdir -p /data/local/omarchy'"
        Invoke-Adb push $tmpImg /data/local/omarchy/rootfs.img
      } finally {
        Remove-Item -Force -ErrorAction SilentlyContinue $tmpImg
      }
    } else {
      Write-Host "Pushing $img to /data/local/omarchy/rootfs.img ..." -ForegroundColor Yellow
      Invoke-Adb shell "su -c 'mkdir -p /data/local/omarchy'"
      Invoke-Adb push $img /data/local/omarchy/rootfs.img
    }
    Invoke-Adb shell "su -c 'chmod 644 /data/local/omarchy/rootfs.img'"
  } else {
    Write-Host "No rootfs.img found on tablet. Building a clean rootfs locally via scripts/build-rootfs.ps1 ..." -ForegroundColor Yellow
    $brParams = @{}
    if ($Serial) { $brParams['Serial'] = $Serial }
    & (Join-Path $ROOT "scripts\build-rootfs.ps1") @brParams
    if ($LASTEXITCODE -ne 0) { throw "Automatic rootfs build failed; run scripts/build-rootfs.ps1 manually and re-run install.ps1." }
  }
}

& adb @ADB_ARGS shell "su -c '/data/local/omarchy/o3-native start'" | Out-Null
& adb @ADB_ARGS shell "su -c 'test -d /data/local/omarchy/rootfs/home/droid'"
if ($LASTEXITCODE -ne 0) {
  Write-Warning "/data/local/omarchy/rootfs is not mounted. Try: su -c '/data/local/omarchy/o3-native start' then re-run."
  exit 0
}

Write-Host "=== [4/6] Installing session, power, proxy, Hyprland & Omarchy plugins ===" -ForegroundColor Cyan
Invoke-Adb push "$ROOT\scripts\o3-hypr-launch" /data/local/tmp/o3-hypr-launch
Invoke-Adb push "$ROOT\scripts\o3-exit" /data/local/tmp/o3-exit
Invoke-Adb push "$ROOT\scripts\o3-switch-android.desktop" /data/local/tmp/o3-switch-android.desktop
Invoke-Adb push "$ROOT\scripts\o3-drm-session" /data/local/tmp/o3-drm-session
Invoke-Adb push "$ROOT\scripts\o3-powerd" /data/local/tmp/o3-powerd
Invoke-Adb push "$ROOT\scripts\o3-dolby" /data/local/tmp/o3-dolby
Invoke-Adb push "$ROOT\scripts\powerprofilesctl" /data/local/tmp/powerprofilesctl
Invoke-Adb push "$ROOT\scripts\o3-screen-toggle" /data/local/tmp/o3-screen-toggle
Invoke-Adb push "$ROOT\scripts\o3-lid-watch" /data/local/tmp/o3-lid-watch
Invoke-Adb push "$ROOT\scripts\o3-idle-guard" /data/local/tmp/o3-idle-guard
Invoke-Adb push "$ROOT\scripts\o3-mem-guard" /data/local/tmp/o3-mem-guard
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

# Prebuilt bridge binaries (silently skip if not present in this checkout)
$preHost = @(
  @{ src = "prebuilt\host\audio\o3_aidl_audio_sink";      dst = "/data/local/tmp/o3_aidl_audio_sink" },
  @{ src = "prebuilt\host\audio\o3_aidl_audio_source";    dst = "/data/local/tmp/o3_aidl_audio_source" },
  @{ src = "prebuilt\host\bluetooth\o3_aidl_bt_bridge";   dst = "/data/local/tmp/o3_aidl_bt_bridge" },
  @{ src = "prebuilt\host\camera\o3_cam_bridge";          dst = "/data/local/tmp/o3_cam_bridge" },
  @{ src = "prebuilt\host\fingerprint\o3_aidl_fp_bridge"; dst = "/data/local/tmp/o3_aidl_fp_bridge" },
  @{ src = "prebuilt\host\sensors\o3_sensor_bridge";      dst = "/data/local/tmp/o3_sensor_bridge" },
  @{ src = "prebuilt\host\npu\o3_npu_sidecar";            dst = "/data/local/tmp/o3_npu_sidecar" }
)
foreach ($item in $preHost) {
  $p = Join-Path $ROOT $item.src
  if (Test-Path $p) { Invoke-Adb push $p $item.dst }
}
if (Test-Path (Join-Path $ROOT "prebuilt\rootfs")) {
  Invoke-Adb shell "su -c 'rm -rf /data/local/tmp/o3_prebuilt_rootfs && mkdir -p /data/local/tmp/o3_prebuilt_rootfs && chown shell:shell /data/local/tmp/o3_prebuilt_rootfs && chmod 755 /data/local/tmp/o3_prebuilt_rootfs'"
  & adb @ADB_ARGS push (Join-Path $ROOT "prebuilt\rootfs\.") /data/local/tmp/o3_prebuilt_rootfs/ | Out-Null
}
$btTar = Join-Path $ROOT "prebuilt\archives\o3-bt-venv.tar.gz"
if (Test-Path $btTar) {
  Invoke-Adb push $btTar /data/local/tmp/o3-bt-venv.tar.gz | Out-Null
}
$panvkTar = Join-Path $ROOT "prebuilt\archives\panvk-g2-preview4.tar.gz"
if (Test-Path $panvkTar) {
  Invoke-Adb push $panvkTar /data/local/tmp/panvk-g2-preview4.tar.gz | Out-Null
}

$remoteSetup = @'
R=/data/local/omarchy/rootfs
B=/data/local/omarchy
if [ -d /data/local/tmp/o3_prebuilt_rootfs ]; then
  cp -a /data/local/tmp/o3_prebuilt_rootfs/. "$R/"
  chmod 755 "$R/home/droid/.local/bin/"* "$R/usr/local/bin/"* "$R/home/droid/Projects/MiPad-omarchy-dive/bin/"* "$R/usr/local/lib/"*.so "$R/usr/local/libexec/"*.py 2>/dev/null || true
  chown -R 1000:982 "$R/home/droid/.local" "$R/home/droid/Projects" 2>/dev/null || true
  rm -rf /data/local/tmp/o3_prebuilt_rootfs
fi
mkdir -p "$R/home/droid/.local/bin"
if [ -x "$R/home/droid/Projects/MiPad-omarchy-dive/bin/mipad-dive" ]; then
  ln -sfn /home/droid/Projects/MiPad-omarchy-dive/bin/mipad-dive "$R/home/droid/.local/bin/mipad-dive"
  ln -sfn /home/droid/Projects/MiPad-omarchy-dive/bin/mipad-dive-talk "$R/home/droid/.local/bin/mipad-dive-talk"
  chown -h 1000:982 "$R/home/droid/.local/bin/mipad-dive" "$R/home/droid/.local/bin/mipad-dive-talk" 2>/dev/null || true
fi
if [ -f /data/local/tmp/o3-bt-venv.tar.gz ]; then
  if [ ! -x "$R/opt/o3-bt-venv/bin/python" ]; then
    mkdir -p "$R/opt"
    tar -xzf /data/local/tmp/o3-bt-venv.tar.gz -C "$R/opt" 2>/dev/null || true
  fi
  rm -f /data/local/tmp/o3-bt-venv.tar.gz
fi
if [ -f /data/local/tmp/panvk-g2-preview4.tar.gz ]; then
  mkdir -p "$R/usr/local/lib"
  tar -xzf /data/local/tmp/panvk-g2-preview4.tar.gz -C "$R/usr/local/lib" 2>/dev/null || true
  chmod 755 "$R/usr/local/lib/libvulkan_panfrost_g2.so" 2>/dev/null || true
  rm -f /data/local/tmp/panvk-g2-preview4.tar.gz
fi
mv /data/local/tmp/o3-hypr-launch "$R/usr/local/bin/o3-hypr-launch"
mv /data/local/tmp/o3-exit "$R/usr/local/bin/o3-exit"
mv /data/local/tmp/o3-drm-session "$R/usr/local/bin/o3-drm-session"
mv /data/local/tmp/o3-powerd "$R/usr/local/bin/o3-powerd"
mv /data/local/tmp/o3-dolby "$R/usr/local/bin/o3-dolby"
chmod 755 "$R/usr/local/bin/o3-dolby"
mv /data/local/tmp/powerprofilesctl "$R/usr/local/bin/powerprofilesctl"
mv /data/local/tmp/flclash "$R/usr/local/bin/flclash"
chmod 755 "$R/usr/local/bin/o3-hypr-launch" "$R/usr/local/bin/o3-exit" "$R/usr/local/bin/o3-drm-session" "$R/usr/local/bin/o3-powerd" "$R/usr/local/bin/powerprofilesctl" "$R/usr/local/bin/flclash"
mkdir -p "$R/var/lib/o3-power" "$R/home/droid/.local/bin" "$R/home/droid/.local/share/applications" "$R/home/droid/.config/omarchy/plugins" "$R/home/droid/.local/share/o3-gaze"
mv /data/local/tmp/o3-screen-toggle "$R/home/droid/.local/bin/o3-screen-toggle"
mv /data/local/tmp/o3-lid-watch "$R/home/droid/.local/bin/o3-lid-watch"
mv /data/local/tmp/o3-idle-guard "$R/home/droid/.local/bin/o3-idle-guard"
mv /data/local/tmp/o3-mem-guard "$R/usr/local/bin/o3-mem-guard"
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
chmod 755 "$R/usr/local/bin/o3-patch-omarchy" "$R/usr/local/bin/o3-launch-shell" "$R/usr/local/bin/o3-shell-restart" "$R/usr/bin/omarchy-brightness-display" "$R/usr/local/bin/o3-kbd-backlight" "$R/usr/bin/omarchy-brightness-keyboard" "$R/home/droid/.local/bin/o3-screen-toggle" "$R/home/droid/.local/bin/o3-lid-watch" "$R/home/droid/.local/bin/o3-idle-guard" "$R/home/droid/.local/bin/o3-start-owed" "$R/usr/local/bin/o3-auto-brightness" "$R/usr/local/bin/o3-fast-charge" "$R/usr/local/bin/o3-mem-guard"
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
  chroot "$R" /usr/bin/python3 -c 'import json; p="/home/droid/.config/omarchy/shell.json"; d=json.load(open(p,encoding="utf-8")); r=d["bar"]["layout"]["right"]; drop={"o3.proxy","o3.osk","o3.dolby","o3.camera","o3.android","o3.hub","o3.steam","o3.llm","o3.dive","o3.power","omarchy.keyboard-layout","omarchy.microphone","omarchy.monitor"}; r=[x for x in r if x.get("id") not in drop]; idx=next((i for i,x in enumerate(r) if x.get("id")=="omarchy.agents"), len(r)); add=[{"id":"o3.steam"},{"id":"o3.llm"},{"id":"o3.dive"}]; r[idx+1:idx+1]=add; idx2=next((i for i,x in enumerate(r) if x.get("id")=="omarchy.power"), len(r)); r[idx2:idx2]=[{"id":"o3.hub"},{"id":"o3.power"}]; d["bar"]["layout"]["right"]=r; d.setdefault("idle", {})["screensaver"]=0; json.dump(d, open(p,"w",encoding="utf-8"), indent=2, ensure_ascii=False)'
  chown system:982 "$CFG"
  chmod 600 "$CFG"
fi
chroot "$R" /usr/local/bin/o3-patch-omarchy >/dev/null 2>&1 || true
chroot "$R" /bin/sh -c 'getent group aid_input >/dev/null 2>&1 || groupadd -g 1004 aid_input || true; usermod -aG aid_input droid || true; chmod 1777 /dev/shm || true; mkdir -p /etc/omarchy && printf "global\n" > /etc/omarchy/region' 2>/dev/null || true

# Host-side prebuilt bridge binaries
mkdir -p "$B/audio" "$B/bluetooth" "$B/camera" "$B/fingerprint" "$B/sensors"
for pair in \
  "o3_aidl_audio_sink:$B/audio/o3_aidl_audio_sink" \
  "o3_aidl_audio_source:$B/audio/o3_aidl_audio_source" \
  "o3_aidl_bt_bridge:$B/bluetooth/o3_aidl_bt_bridge" \
  "o3_cam_bridge:$B/camera/o3_cam_bridge" \
  "o3_aidl_fp_bridge:$B/fingerprint/o3_aidl_fp_bridge" \
  "o3_sensor_bridge:$B/sensors/o3_sensor_bridge" \
  "o3_npu_sidecar:$B/o3_npu_sidecar"; do
  src="/data/local/tmp/${pair%%:*}"; dst="${pair#*:}"
  [ -f "$src" ] && mv "$src" "$dst" && chmod 755 "$dst"
done
'@ -replace "`r`n", "`n"
$tmpSh = "$env:TEMP\_o3_setup.sh"
[IO.File]::WriteAllText($tmpSh, $remoteSetup, [Text.Encoding]::ASCII)

foreach ($p in @("o3.android", "o3.camera", "o3.dolby", "o3.osk", "o3.hub", "o3.llm", "o3.power", "o3.steam", "o3.dive")) {
  $pd = Join-Path $ROOT "scripts\plugins\$p"
  if (-not (Test-Path $pd)) { continue }
  Invoke-Adb shell "su -c 'mkdir -p /data/local/omarchy/rootfs/home/droid/.config/omarchy/plugins/$p'"
  foreach ($pf in (Get-ChildItem -LiteralPath $pd -Recurse -File)) {
    $rel = $pf.FullName.Substring($pd.Length + 1).Replace('\', '/')
    $rdir = "/data/local/omarchy/rootfs/home/droid/.config/omarchy/plugins/$p/" + (Split-Path $rel -Parent).Replace('\', '/')
    if ((Split-Path $rel -Parent)) { Invoke-Adb shell "su -c 'mkdir -p $rdir'" }
    Invoke-Adb push $pf.FullName "/data/local/tmp/${p}_$([IO.Path]::GetFileName($rel))"
    Invoke-Adb shell "su -c 'mv /data/local/tmp/${p}_$([IO.Path]::GetFileName($rel)) $rdir/$([IO.Path]::GetFileName($rel))'"
  }
  Invoke-Adb shell "su -c 'chown -R system:982 /data/local/omarchy/rootfs/home/droid/.config/omarchy/plugins/$p'"
}
Invoke-Adb shell "su -c 'mkdir -p /data/local/omarchy/rootfs/home/droid/.config/hypr'"
foreach ($h in @("monitors.lua", "looknfeel.lua", "input.lua", "autostart.lua", "bindings.lua")) {
  $hp = Join-Path $ROOT "scripts\hypr\$h"
  if (-not (Test-Path $hp)) { continue }
  Invoke-Adb push $hp "/data/local/tmp/o3_hypr_$h"
  Invoke-Adb shell "su -c 'DST=/data/local/omarchy/rootfs/home/droid/.config/hypr/$h; [ -f `$DST ] && cp -p `$DST `$DST.bak-release || true; mv /data/local/tmp/o3_hypr_$h `$DST; chown system:982 `$DST; chmod 644 `$DST'"
}
# Built-in AI global AGENTS.md and default skills (OpenCode & ~/.agents/skills)
$aiAgents = Join-Path $ROOT "scripts\ai\AGENTS.md"
if (Test-Path $aiAgents) {
  Invoke-Adb push $aiAgents /data/local/tmp/o3_AGENTS.md
  Invoke-Adb shell "su -c 'DIR=/data/local/omarchy/rootfs/home/droid/.config/opencode; mkdir -p `$DIR; DST=`$DIR/AGENTS.md; [ -f `$DST ] && [ ! -f `$DST.bak-release ] && cp -p `$DST `$DST.bak-release || true; rm -f `$DST; mv /data/local/tmp/o3_AGENTS.md `$DST; chown -R system:982 `$DIR; chmod 644 `$DST'"
}
foreach ($sk in @("o3-gpu-compute", "o3-tablet-ops")) {
  $skFile = Join-Path $ROOT "scripts\ai\skills\$sk\SKILL.md"
  if (-not (Test-Path $skFile)) { continue }
  Invoke-Adb push $skFile "/data/local/tmp/o3_skill_${sk}.md"
  Invoke-Adb shell "su -c 'DIR=/data/local/omarchy/rootfs/home/droid/.agents/skills/$sk; mkdir -p `$DIR; mv /data/local/tmp/o3_skill_${sk}.md `$DIR/SKILL.md; chown -R system:982 /data/local/omarchy/rootfs/home/droid/.agents; chmod 644 `$DIR/SKILL.md'"
}

Write-Host "=== [5/6] Applying remote setup & shell.json patch ===" -ForegroundColor Cyan
Invoke-Adb push $tmpSh /data/local/tmp/_o3_setup.sh
Invoke-Adb shell "su -c 'sh /data/local/tmp/_o3_setup.sh'"
Remove-Item -Force -ErrorAction SilentlyContinue $tmpSh

Write-Host "=== [6/6] Installing OmarchySwitch.apk (if Android active) ===" -ForegroundColor Cyan
$apk = Join-Path $ROOT "OmarchySwitch.apk"
if (Test-Path $apk) {
  Invoke-Adb push $apk /data/local/tmp/OmarchySwitch.apk
  $pmOut = (& adb @ADB_ARGS shell "pm install -r /data/local/tmp/OmarchySwitch.apk") -join "`n"
  if ($pmOut -match "Success") {
    Write-Host "SUCCESS: OmarchySwitch.apk installed! Open KernelSU -> Superuser -> enable 'Omarchy'." -ForegroundColor Green
  } else {
    Write-Warning "Android PackageManager is paused (Omarchy desktop may be running). Switch to Android and run: adb shell `"pm install -r /data/local/tmp/OmarchySwitch.apk`""
  }
} else {
  Write-Host "OmarchySwitch.apk not found in release folder; download it from the Releases page and place next to scripts/." -ForegroundColor Yellow
}

Write-Host "=== DONE! ===" -ForegroundColor Green
Write-Host "Default login inside Omarchy: droid / droid (root: root)"
Write-Host "Next: python llm_deploy\deploy_models.py --models qwen35-4b-q4 --push"
