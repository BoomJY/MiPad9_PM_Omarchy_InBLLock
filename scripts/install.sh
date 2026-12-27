#!/usr/bin/env bash
# One-click deploy script (Linux / macOS) for MiPad9_PM_Omarchy_InBLLock Release v1.0.2
# Usage: ./install.sh [ADB_SERIAL]
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
SERIAL="${1:-${ADB_SERIAL:-}}"
ADB=(adb)
[ -n "$SERIAL" ] && ADB+=(-s "$SERIAL")

echo "=== [1/5] Checking ADB device & root ==="
"${ADB[@]}" get-state >/dev/null
"${ADB[@]}" shell "su -c 'id'" | grep -q "uid=0" || { echo "ERROR: temporary root (su) required!"; exit 1; }

echo "=== [2/5] Pushing host control & LLM launcher scripts ==="
"${ADB[@]}" shell "su -c 'mkdir -p /data/local/tmp/o3_llm/models /data/local/omarchy/logs'"
"${ADB[@]}" push "$ROOT/scripts/o3-native" /data/local/tmp/o3-native.new
"${ADB[@]}" push "$ROOT/llm_deploy/start_llama_server.sh" /data/local/tmp/o3_llm/start_llama_server.sh
"${ADB[@]}" shell "su -c 'cp /data/local/omarchy/o3-native /data/local/omarchy/o3-native.bak-release 2>/dev/null || true; mv /data/local/tmp/o3-native.new /data/local/omarchy/o3-native; chmod 755 /data/local/omarchy/o3-native /data/local/tmp/o3_llm/start_llama_server.sh'"

echo "=== [3/5] Installing session, power, proxy, Hyprland & Omarchy plugins ==="
"${ADB[@]}" shell "su -c 'test -d /data/local/omarchy/rootfs/home/droid'" || {
  echo "WARN: /data/local/omarchy/rootfs not mounted yet. Mount your rootfs.img via: su -c \"/data/local/omarchy/o3-native start\" and re-run."
  exit 0
}
"${ADB[@]}" push "$ROOT/scripts/o3-hypr-launch" /data/local/tmp/o3-hypr-launch
"${ADB[@]}" push "$ROOT/scripts/o3-exit" /data/local/tmp/o3-exit
"${ADB[@]}" push "$ROOT/scripts/o3-switch-android.desktop" /data/local/tmp/o3-switch-android.desktop
"${ADB[@]}" push "$ROOT/scripts/o3-drm-session" /data/local/tmp/o3-drm-session
"${ADB[@]}" push "$ROOT/scripts/o3-powerd" /data/local/tmp/o3-powerd
"${ADB[@]}" push "$ROOT/scripts/powerprofilesctl" /data/local/tmp/powerprofilesctl
"${ADB[@]}" push "$ROOT/scripts/o3-screen-toggle" /data/local/tmp/o3-screen-toggle
"${ADB[@]}" push "$ROOT/scripts/o3-lid-watch" /data/local/tmp/o3-lid-watch
"${ADB[@]}" push "$ROOT/scripts/o3-idle-guard" /data/local/tmp/o3-idle-guard
"${ADB[@]}" push "$ROOT/scripts/o3-auto-brightness" /data/local/tmp/o3-auto-brightness
"${ADB[@]}" push "$ROOT/scripts/flclash" /data/local/tmp/flclash
"${ADB[@]}" shell "su -c '
  R=/data/local/omarchy/rootfs
  mv /data/local/tmp/o3-hypr-launch \"\$R/usr/local/bin/o3-hypr-launch\"
  mv /data/local/tmp/o3-exit \"\$R/usr/local/bin/o3-exit\"
  mv /data/local/tmp/o3-drm-session \"\$R/usr/local/bin/o3-drm-session\"
  mv /data/local/tmp/o3-powerd \"\$R/usr/local/bin/o3-powerd\"
  mv /data/local/tmp/powerprofilesctl \"\$R/usr/local/bin/powerprofilesctl\"
  mv /data/local/tmp/flclash \"\$R/usr/local/bin/flclash\"
  chmod 755 \"\$R/usr/local/bin/o3-hypr-launch\" \"\$R/usr/local/bin/o3-exit\" \"\$R/usr/local/bin/o3-drm-session\" \"\$R/usr/local/bin/o3-powerd\" \"\$R/usr/local/bin/powerprofilesctl\" \"\$R/usr/local/bin/flclash\"
  mkdir -p \"\$R/var/lib/o3-power\" \"\$R/home/droid/.local/bin\" \"\$R/home/droid/.local/share/applications\" \"\$R/home/droid/.config/omarchy/plugins\" \"\$R/home/droid/.local/share/o3-gaze\"
  mv /data/local/tmp/o3-screen-toggle \"\$R/home/droid/.local/bin/o3-screen-toggle\"
  mv /data/local/tmp/o3-lid-watch \"\$R/home/droid/.local/bin/o3-lid-watch\"
  mv /data/local/tmp/o3-idle-guard \"\$R/home/droid/.local/bin/o3-idle-guard\"
  mv /data/local/tmp/o3-auto-brightness \"\$R/usr/local/bin/o3-auto-brightness\"
  chmod 755 \"\$R/home/droid/.local/bin/o3-screen-toggle\" \"\$R/home/droid/.local/bin/o3-lid-watch\" \"\$R/home/droid/.local/bin/o3-idle-guard\" \"\$R/usr/local/bin/o3-auto-brightness\"
  chown 1000:982 \"\$R/home/droid/.local/bin/o3-screen-toggle\" \"\$R/home/droid/.local/bin/o3-lid-watch\" \"\$R/home/droid/.local/bin/o3-idle-guard\"
  mv /data/local/tmp/o3-switch-android.desktop \"\$R/home/droid/.local/share/applications/o3-switch-android.desktop\"
  rm -rf \"\$R/home/droid/.config/omarchy/plugins/o3.proxy\"
  touch /data/local/omarchy/logs/o3-exit.log
  chown system:982 /data/local/omarchy/logs/o3-exit.log
  chmod 666 /data/local/omarchy/logs/o3-exit.log
  if command -v pacman >/dev/null 2>&1; then chroot \"\$R\" /usr/bin/pacman -S --needed --noconfirm iw >/dev/null 2>&1 || true; fi
'"
for p in o3.android o3.camera; do
  "${ADB[@]}" shell "su -c 'mkdir -p /data/local/omarchy/rootfs/home/droid/.config/omarchy/plugins/$p'"
  "${ADB[@]}" push "$ROOT/scripts/plugins/$p/manifest.json" "/data/local/tmp/${p}_manifest.json"
  "${ADB[@]}" push "$ROOT/scripts/plugins/$p/BarWidget.qml" "/data/local/tmp/${p}_BarWidget.qml"
  "${ADB[@]}" shell "su -c 'mv /data/local/tmp/${p}_manifest.json /data/local/omarchy/rootfs/home/droid/.config/omarchy/plugins/$p/manifest.json; mv /data/local/tmp/${p}_BarWidget.qml /data/local/omarchy/rootfs/home/droid/.config/omarchy/plugins/$p/BarWidget.qml; chown -R system:982 /data/local/omarchy/rootfs/home/droid/.config/omarchy/plugins/$p'"
done
"${ADB[@]}" shell "su -c 'mkdir -p /data/local/omarchy/rootfs/home/droid/.config/hypr'"
for h in looknfeel.lua input.lua autostart.lua; do
  "${ADB[@]}" push "$ROOT/scripts/hypr/$h" "/data/local/tmp/o3_hypr_$h"
  "${ADB[@]}" shell "su -c 'DST=/data/local/omarchy/rootfs/home/droid/.config/hypr/$h; [ -f \"\$DST\" ] && cp -p \"\$DST\" \"\$DST.bak-release\" || true; mv /data/local/tmp/o3_hypr_$h \"\$DST\"; chown system:system \"\$DST\"; chmod 644 \"\$DST\"'"
done

echo "=== [4/5] Patching shell.json (o3.android, FlClash tray pin, remove o3.proxy) ==="
"${ADB[@]}" shell "su -c '
  R=/data/local/omarchy/rootfs
  CFG=\"\$R/home/droid/.config/omarchy/shell.json\"
  if [ -f \"\$CFG\" ]; then
    cp -a \"\$CFG\" \"\${CFG}.bak-release\" 2>/dev/null || true
    chroot \"\$R\" /usr/bin/python3 -c \"import json; p=\\\"/home/droid/.config/omarchy/shell.json\\\"; d=json.load(open(p,encoding=\\\"utf-8\\\")); r=d[\\\"bar\\\"][\\\"layout\\\"][\\\"right\\\"]; r=[x for x in r if x.get(\\\"id\\\")!=\\\"o3.proxy\\\"]; any(x.get(\\\"id\\\")==\\\"o3.android\\\" for x in r) or r.insert(next((i for i,x in enumerate(r) if x.get(\\\"id\\\")==\\\"omarchy.power\\\"), len(r)), {\\\"id\\\":\\\"o3.android\\\"}); d[\\\"bar\\\"][\\\"layout\\\"][\\\"right\\\"]=r; [x.setdefault(\\\"pinned\\\",[]).append(\\\"FlClash\\\") if x.get(\\\"id\\\")==\\\"omarchy.tray\\\" and \\\"FlClash\\\" not in x.get(\\\"pinned\\\",[]) else None for x in r]; json.dump(d, open(p,\\\"w\\\",encoding=\\\"utf-8\\\"), indent=2, ensure_ascii=False)\"
    chown system:982 \"\$CFG\"
    chmod 600 \"\$CFG\"
  fi
'"

echo "=== [5/5] Installing OmarchySwitch.apk (if Android is active) ==="
if [ -f "$ROOT/OmarchySwitch.apk" ]; then
  "${ADB[@]}" push "$ROOT/OmarchySwitch.apk" /data/local/tmp/OmarchySwitch.apk
  if "${ADB[@]}" shell "pm install -r /data/local/tmp/OmarchySwitch.apk" 2>&1 | grep -q "Success"; then
    echo "SUCCESS: OmarchySwitch.apk installed! Remember to enable root for 'Omarchy' in KernelSU Manager."
  else
    echo "NOTE: Omarchy desktop is likely active (Android PackageManager paused)."
    echo "Switch back to Android first, then run: adb shell \"pm install -r /data/local/tmp/OmarchySwitch.apk\""
  fi
fi

echo "=== DONE! ==="
echo "Next: download models with: python llm_deploy/deploy_models.py --models qwen35-4b-q4 --push"
