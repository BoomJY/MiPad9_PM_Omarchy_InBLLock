#!/usr/bin/env bash
# One-click deploy script (Linux / macOS) for MiPad9_PM_Omarchy_InBLLock Release v1.1.4
# Usage: ./scripts/install.sh [ADB_SERIAL] [--rootfs <local.img|.img.zst>] [--skip-rootfs]
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
SERIAL="${ADB_SERIAL:-}"
ROOTFS_IMG=""
SKIP_ROOTFS=0
while [ $# -gt 0 ]; do
  case "$1" in
    --rootfs) ROOTFS_IMG="${2:-}"; shift 2 ;;
    --skip-rootfs) SKIP_ROOTFS=1; shift ;;
    -*) echo "unknown option: $1" >&2; exit 2 ;;
    *) SERIAL="$1"; shift ;;
  esac
done
ADB=(adb)
[ -n "$SERIAL" ] && ADB+=(-s "$SERIAL")

echo "=== [1/6] Checking ADB device & root ==="
"${ADB[@]}" get-state >/dev/null
"${ADB[@]}" shell "su -c 'id'" | grep -q "uid=0" || { echo "ERROR: temporary root (su) required!"; exit 1; }

echo "=== [2/6] Pushing host control & LLM launcher scripts ==="
"${ADB[@]}" shell "su -c 'mkdir -p /data/local/tmp/o3_llm/models /data/local/omarchy/logs && chown shell:shell /data/local/tmp/o3_llm /data/local/tmp/o3_llm/models && chmod 755 /data/local/tmp/o3_llm /data/local/tmp/o3_llm/models'"
"${ADB[@]}" push "$ROOT/scripts/o3-native" /data/local/tmp/o3-native.new
"${ADB[@]}" push "$ROOT/llm_deploy/start_llama_server.sh" /data/local/tmp/o3_llm/start_llama_server.sh
for lf in start_small_models.sh stop_llama_server.sh; do
  [ -f "$ROOT/llm_deploy/$lf" ] && "${ADB[@]}" push "$ROOT/llm_deploy/$lf" "/data/local/tmp/o3_llm/$lf"
done
"${ADB[@]}" shell "su -c 'cp /data/local/omarchy/o3-native /data/local/omarchy/o3-native.bak-release 2>/dev/null || true; mv /data/local/tmp/o3-native.new /data/local/omarchy/o3-native; chmod 755 /data/local/omarchy/o3-native /data/local/tmp/o3_llm/start_llama_server.sh /data/local/tmp/o3_llm/start_small_models.sh /data/local/tmp/o3_llm/stop_llama_server.sh 2>/dev/null || true'"

echo "=== [3/6] Ensuring rootfs.img (auto-builds locally on tablet if missing) ==="
if ! "${ADB[@]}" shell "su -c 'test -f /data/local/omarchy/rootfs.img'"; then
  if [ "$SKIP_ROOTFS" = "1" ]; then
    echo "ERROR: /data/local/omarchy/rootfs.img is missing and --skip-rootfs was given." >&2
    echo "Run ./scripts/build-rootfs.sh to build it locally on the tablet, or pass --rootfs <local.img>." >&2
    exit 1
  fi
  if [ -z "$ROOTFS_IMG" ]; then
    for c in "$ROOT/rootfs.img" "$ROOT/rootfs-clean.img"; do
      if [ -f "$c" ]; then ROOTFS_IMG="$c"; break; fi
    done
  fi
  if [ -n "$ROOTFS_IMG" ] && [ -f "$ROOTFS_IMG" ]; then
    if [ "${ROOTFS_IMG##*.}" = "zst" ]; then
      if ! command -v zstd >/dev/null 2>&1; then
        echo "ERROR: zstd is required on the host to decompress $ROOTFS_IMG, or omit --rootfs to build locally." >&2
        exit 1
      fi
      echo "Decompressing $ROOTFS_IMG locally and pushing to /data/local/omarchy/rootfs.img ..."
      TMP_IMG="$(mktemp "${TMPDIR:-/tmp}/o3-rootfs.XXXXXX.img")"
      trap 'rm -f "$TMP_IMG"' EXIT
      zstd -d -f --sparse "$ROOTFS_IMG" -o "$TMP_IMG"
      "${ADB[@]}" shell "su -c 'mkdir -p /data/local/omarchy'"
      "${ADB[@]}" push "$TMP_IMG" /data/local/omarchy/rootfs.img
      rm -f "$TMP_IMG"
    else
      echo "Pushing $ROOTFS_IMG to /data/local/omarchy/rootfs.img ..."
      "${ADB[@]}" shell "su -c 'mkdir -p /data/local/omarchy'"
      "${ADB[@]}" push "$ROOTFS_IMG" /data/local/omarchy/rootfs.img
    fi
    "${ADB[@]}" shell "su -c 'chmod 644 /data/local/omarchy/rootfs.img'"
  else
    echo "No rootfs.img found on tablet. Building a clean rootfs locally via scripts/build-rootfs.sh ..."
    if [ -n "$SERIAL" ]; then "$ROOT/scripts/build-rootfs.sh" --serial "$SERIAL"; else "$ROOT/scripts/build-rootfs.sh"; fi
    "${ADB[@]}" shell "su -c 'test -f /data/local/omarchy/rootfs.img'" || { echo "ERROR: on-device rootfs build did not produce /data/local/omarchy/rootfs.img. Run scripts/build-rootfs.sh manually." >&2; exit 1; }
  fi
fi
"${ADB[@]}" shell "su -c '/data/local/omarchy/o3-native start'" >/dev/null || true
"${ADB[@]}" shell "su -c 'test -d /data/local/omarchy/rootfs/home/droid'" || {
  echo "WARN: /data/local/omarchy/rootfs not mounted yet. Mount your rootfs.img via: su -c \"/data/local/omarchy/o3-native start\" and re-run."
  exit 0
}

echo "=== [4/6] Installing session, power, proxy, Hyprland & Omarchy plugins ==="
"${ADB[@]}" push "$ROOT/scripts/o3-hypr-launch" /data/local/tmp/o3-hypr-launch
"${ADB[@]}" push "$ROOT/scripts/o3-exit" /data/local/tmp/o3-exit
"${ADB[@]}" push "$ROOT/scripts/o3-switch-android.desktop" /data/local/tmp/o3-switch-android.desktop
"${ADB[@]}" push "$ROOT/scripts/o3-drm-session" /data/local/tmp/o3-drm-session
"${ADB[@]}" push "$ROOT/scripts/o3-powerd" /data/local/tmp/o3-powerd
"${ADB[@]}" push "$ROOT/scripts/o3-dolby" /data/local/tmp/o3-dolby
"${ADB[@]}" push "$ROOT/scripts/powerprofilesctl" /data/local/tmp/powerprofilesctl
"${ADB[@]}" push "$ROOT/scripts/o3-screen-toggle" /data/local/tmp/o3-screen-toggle
"${ADB[@]}" push "$ROOT/scripts/o3-lid-watch" /data/local/tmp/o3-lid-watch
"${ADB[@]}" push "$ROOT/scripts/o3-idle-guard" /data/local/tmp/o3-idle-guard
"${ADB[@]}" push "$ROOT/scripts/o3-mem-guard" /data/local/tmp/o3-mem-guard
"${ADB[@]}" push "$ROOT/scripts/o3-auto-brightness" /data/local/tmp/o3-auto-brightness
"${ADB[@]}" push "$ROOT/scripts/o3-fast-charge" /data/local/tmp/o3-fast-charge
"${ADB[@]}" push "$ROOT/scripts/o3-start-owed" /data/local/tmp/o3-start-owed
"${ADB[@]}" push "$ROOT/scripts/o3-kbd-backlight" /data/local/tmp/o3-kbd-backlight
"${ADB[@]}" push "$ROOT/scripts/omarchy-brightness-keyboard" /data/local/tmp/omarchy-brightness-keyboard
"${ADB[@]}" push "$ROOT/scripts/omarchy-brightness-display" /data/local/tmp/omarchy-brightness-display
"${ADB[@]}" push "$ROOT/scripts/o3-patch-omarchy" /data/local/tmp/o3-patch-omarchy
"${ADB[@]}" push "$ROOT/scripts/o3-launch-shell" /data/local/tmp/o3-launch-shell
"${ADB[@]}" push "$ROOT/scripts/o3-shell-restart" /data/local/tmp/o3-shell-restart
"${ADB[@]}" push "$ROOT/scripts/o3-venus.sh" /data/local/tmp/o3-venus.sh
"${ADB[@]}" push "$ROOT/scripts/flclash" /data/local/tmp/flclash

# Prebuilt host bridge binaries (optional if checkout carries prebuilt/)
for rel in audio/o3_aidl_audio_sink audio/o3_aidl_audio_source bluetooth/o3_aidl_bt_bridge camera/o3_cam_bridge fingerprint/o3_aidl_fp_bridge sensors/o3_sensor_bridge npu/o3_npu_sidecar; do
  [ -f "$ROOT/prebuilt/host/$rel" ] && "${ADB[@]}" push "$ROOT/prebuilt/host/$rel" "/data/local/tmp/${rel##*/}"
done
if [ -d "$ROOT/prebuilt/rootfs" ]; then
  "${ADB[@]}" shell "su -c 'rm -rf /data/local/tmp/o3_prebuilt_rootfs && mkdir -p /data/local/tmp/o3_prebuilt_rootfs && chown shell:shell /data/local/tmp/o3_prebuilt_rootfs && chmod 755 /data/local/tmp/o3_prebuilt_rootfs'"
  "${ADB[@]}" push "$ROOT/prebuilt/rootfs/." /data/local/tmp/o3_prebuilt_rootfs/ >/dev/null
fi
if [ -f "$ROOT/prebuilt/archives/o3-bt-venv.tar.gz" ]; then
  "${ADB[@]}" push "$ROOT/prebuilt/archives/o3-bt-venv.tar.gz" /data/local/tmp/o3-bt-venv.tar.gz >/dev/null
fi
if [ -f "$ROOT/prebuilt/archives/panvk-g2-preview4.tar.gz" ]; then
  "${ADB[@]}" push "$ROOT/prebuilt/archives/panvk-g2-preview4.tar.gz" /data/local/tmp/panvk-g2-preview4.tar.gz >/dev/null
fi

"${ADB[@]}" shell "su -c '
  R=/data/local/omarchy/rootfs
  B=/data/local/omarchy
  if [ -d /data/local/tmp/o3_prebuilt_rootfs ]; then
    cp -a /data/local/tmp/o3_prebuilt_rootfs/. \"\$R/\"
    chmod 755 \"\$R/home/droid/.local/bin/\"* \"\$R/usr/local/bin/\"* \"\$R/home/droid/Projects/MiPad-omarchy-dive/bin/\"* \"\$R/usr/local/lib/\"*.so \"\$R/usr/local/libexec/\"*.py 2>/dev/null || true
    chown -R 1000:982 \"\$R/home/droid/.local\" \"\$R/home/droid/Projects\" 2>/dev/null || true
    rm -rf /data/local/tmp/o3_prebuilt_rootfs
  fi
  mkdir -p \"\$R/home/droid/.local/bin\"
  if [ -x \"\$R/home/droid/Projects/MiPad-omarchy-dive/bin/mipad-dive\" ]; then
    ln -sfn /home/droid/Projects/MiPad-omarchy-dive/bin/mipad-dive \"\$R/home/droid/.local/bin/mipad-dive\"
    ln -sfn /home/droid/Projects/MiPad-omarchy-dive/bin/mipad-dive-talk \"\$R/home/droid/.local/bin/mipad-dive-talk\"
    chown -h 1000:982 \"\$R/home/droid/.local/bin/mipad-dive\" \"\$R/home/droid/.local/bin/mipad-dive-talk\" 2>/dev/null || true
  fi
  if [ -f /data/local/tmp/o3-bt-venv.tar.gz ]; then
    if [ ! -x \"\$R/opt/o3-bt-venv/bin/python\" ]; then
      mkdir -p \"\$R/opt\"
      tar -xzf /data/local/tmp/o3-bt-venv.tar.gz -C \"\$R/opt\" 2>/dev/null || true
    fi
    rm -f /data/local/tmp/o3-bt-venv.tar.gz
  fi
  if [ -f /data/local/tmp/panvk-g2-preview4.tar.gz ]; then
    mkdir -p \"\$R/usr/local/lib\"
    tar -xzf /data/local/tmp/panvk-g2-preview4.tar.gz -C \"\$R/usr/local/lib\" 2>/dev/null || true
    chmod 755 \"\$R/usr/local/lib/libvulkan_panfrost_g2.so\" 2>/dev/null || true
    rm -f /data/local/tmp/panvk-g2-preview4.tar.gz
  fi
  mv /data/local/tmp/o3-hypr-launch \"\$R/usr/local/bin/o3-hypr-launch\"
  mv /data/local/tmp/o3-exit \"\$R/usr/local/bin/o3-exit\"
  mv /data/local/tmp/o3-drm-session \"\$R/usr/local/bin/o3-drm-session\"
  mv /data/local/tmp/o3-powerd \"\$R/usr/local/bin/o3-powerd\"
  mv /data/local/tmp/o3-dolby \"\$R/usr/local/bin/o3-dolby\"
  chmod 755 \"\$R/usr/local/bin/o3-dolby\"
  mv /data/local/tmp/powerprofilesctl \"\$R/usr/local/bin/powerprofilesctl\"
  mv /data/local/tmp/flclash \"\$R/usr/local/bin/flclash\"
  chmod 755 \"\$R/usr/local/bin/o3-hypr-launch\" \"\$R/usr/local/bin/o3-exit\" \"\$R/usr/local/bin/o3-drm-session\" \"\$R/usr/local/bin/o3-powerd\" \"\$R/usr/local/bin/powerprofilesctl\" \"\$R/usr/local/bin/flclash\"
  mkdir -p \"\$R/var/lib/o3-power\" \"\$R/home/droid/.local/bin\" \"\$R/home/droid/.local/share/applications\" \"\$R/home/droid/.config/omarchy/plugins\" \"\$R/home/droid/.local/share/o3-gaze\"
  mv /data/local/tmp/o3-screen-toggle \"\$R/home/droid/.local/bin/o3-screen-toggle\"
  mv /data/local/tmp/o3-lid-watch \"\$R/home/droid/.local/bin/o3-lid-watch\"
  mv /data/local/tmp/o3-idle-guard \"\$R/home/droid/.local/bin/o3-idle-guard\"
  mv /data/local/tmp/o3-mem-guard \"\$R/usr/local/bin/o3-mem-guard\"
  mv /data/local/tmp/o3-auto-brightness \"\$R/usr/local/bin/o3-auto-brightness\"
  mv /data/local/tmp/o3-fast-charge \"\$R/usr/local/bin/o3-fast-charge\"
  mv /data/local/tmp/o3-start-owed \"\$R/home/droid/.local/bin/o3-start-owed\"
  mv /data/local/tmp/o3-kbd-backlight \"\$R/usr/local/bin/o3-kbd-backlight\"
  if [ -f \"\$R/usr/bin/omarchy-brightness-keyboard\" ] && [ ! -f \"\$R/usr/bin/omarchy-brightness-keyboard.o3-orig\" ]; then
    cp -p \"\$R/usr/bin/omarchy-brightness-keyboard\" \"\$R/usr/bin/omarchy-brightness-keyboard.o3-orig\" 2>/dev/null || true
  fi
  mv /data/local/tmp/omarchy-brightness-keyboard \"\$R/usr/bin/omarchy-brightness-keyboard\"
  if [ -f \"\$R/usr/bin/omarchy-brightness-display\" ] && [ ! -f \"\$R/usr/bin/omarchy-brightness-display.o3-orig\" ]; then
    cp -p \"\$R/usr/bin/omarchy-brightness-display\" \"\$R/usr/bin/omarchy-brightness-display.o3-orig\" 2>/dev/null || true
  fi
  mv /data/local/tmp/omarchy-brightness-display \"\$R/usr/bin/omarchy-brightness-display\"
  mv /data/local/tmp/o3-patch-omarchy \"\$R/usr/local/bin/o3-patch-omarchy\"
  mv /data/local/tmp/o3-launch-shell \"\$R/usr/local/bin/o3-launch-shell\"
  mv /data/local/tmp/o3-shell-restart \"\$R/usr/local/bin/o3-shell-restart\"
  mkdir -p \"\$R/etc/profile.d\"
  mv /data/local/tmp/o3-venus.sh \"\$R/etc/profile.d/o3-venus.sh\"
  chmod 755 \"\$R/usr/local/bin/o3-patch-omarchy\" \"\$R/usr/local/bin/o3-launch-shell\" \"\$R/usr/local/bin/o3-shell-restart\" \"\$R/usr/bin/omarchy-brightness-display\" \"\$R/usr/local/bin/o3-kbd-backlight\" \"\$R/usr/bin/omarchy-brightness-keyboard\" \"\$R/home/droid/.local/bin/o3-screen-toggle\" \"\$R/home/droid/.local/bin/o3-lid-watch\" \"\$R/home/droid/.local/bin/o3-idle-guard\" \"\$R/home/droid/.local/bin/o3-start-owed\" \"\$R/usr/local/bin/o3-auto-brightness\" \"\$R/usr/local/bin/o3-fast-charge\" \"\$R/usr/local/bin/o3-mem-guard\"
  chmod 644 \"\$R/etc/profile.d/o3-venus.sh\"
  chown 1000:982 \"\$R/home/droid/.local/bin/o3-screen-toggle\" \"\$R/home/droid/.local/bin/o3-lid-watch\" \"\$R/home/droid/.local/bin/o3-idle-guard\" \"\$R/home/droid/.local/bin/o3-start-owed\"
  mv /data/local/tmp/o3-switch-android.desktop \"\$R/home/droid/.local/share/applications/o3-switch-android.desktop\"
  rm -rf \"\$R/home/droid/.config/omarchy/plugins/o3.proxy\"
  touch /data/local/omarchy/logs/o3-exit.log
  chown system:982 /data/local/omarchy/logs/o3-exit.log
  chmod 666 /data/local/omarchy/logs/o3-exit.log
  chroot \"\$R\" /usr/bin/pacman -S --needed --noconfirm iw >/dev/null 2>&1 || true
  for _bin in o3_aidl_audio_sink o3_aidl_audio_source o3_aidl_bt_bridge o3_cam_bridge o3_aidl_fp_bridge o3_sensor_bridge o3_npu_sidecar; do
    case \"\$_bin\" in
      o3_aidl_audio_sink|o3_aidl_audio_source) d=\"\$B/audio\" ;;
      o3_aidl_bt_bridge) d=\"\$B/bluetooth\" ;;
      o3_cam_bridge) d=\"\$B/camera\" ;;
      o3_aidl_fp_bridge) d=\"\$B/fingerprint\" ;;
      o3_sensor_bridge) d=\"\$B/sensors\" ;;
      o3_npu_sidecar) d=\"\$B\" ;;
    esac
    if [ -f \"/data/local/tmp/\$_bin\" ]; then mkdir -p \"\$d\"; mv \"/data/local/tmp/\$_bin\" \"\$d/\$_bin\"; chmod 755 \"\$d/\$_bin\"; fi
  done
'"

for p in o3.android o3.camera o3.dolby o3.osk o3.hub o3.llm o3.power o3.steam o3.dive; do
  pd="$ROOT/scripts/plugins/$p"
  [ -d "$pd" ] || continue
  "${ADB[@]}" shell "su -c 'mkdir -p /data/local/omarchy/rootfs/home/droid/.config/omarchy/plugins/$p'"
  while IFS= read -r -d '' pf; do
    rel="${pf#$pd/}"
    rdir="/data/local/omarchy/rootfs/home/droid/.config/omarchy/plugins/$p/$(dirname "$rel")"
    "${ADB[@]}" shell "su -c 'mkdir -p $rdir'"
    "${ADB[@]}" push "$pf" "/data/local/tmp/${p}_$(basename "$rel")"
    "${ADB[@]}" shell "su -c 'mv /data/local/tmp/${p}_$(basename "$rel") $rdir/$(basename "$rel")'"
  done < <(find "$pd" -type f -print0)
  "${ADB[@]}" shell "su -c 'chown -R system:982 /data/local/omarchy/rootfs/home/droid/.config/omarchy/plugins/$p'"
done
"${ADB[@]}" shell "su -c 'mkdir -p /data/local/omarchy/rootfs/home/droid/.config/hypr'"
for h in monitors.lua looknfeel.lua input.lua autostart.lua bindings.lua; do
  [ -f "$ROOT/scripts/hypr/$h" ] || continue
  "${ADB[@]}" push "$ROOT/scripts/hypr/$h" "/data/local/tmp/o3_hypr_$h"
  "${ADB[@]}" shell "su -c 'DST=/data/local/omarchy/rootfs/home/droid/.config/hypr/$h; [ -f \"\$DST\" ] && cp -p \"\$DST\" \"\$DST.bak-release\" || true; mv /data/local/tmp/o3_hypr_$h \"\$DST\"; chown system:982 \"\$DST\"; chmod 644 \"\$DST\"'"
done
# Built-in AI global AGENTS.md and default skills (OpenCode & ~/.agents/skills)
if [ -f "$ROOT/scripts/ai/AGENTS.md" ]; then
  "${ADB[@]}" push "$ROOT/scripts/ai/AGENTS.md" /data/local/tmp/o3_AGENTS.md
  "${ADB[@]}" shell "su -c 'DIR=/data/local/omarchy/rootfs/home/droid/.config/opencode; mkdir -p \"\$DIR\"; DST=\"\$DIR/AGENTS.md\"; [ -f \"\$DST\" ] && [ ! -f \"\$DST.bak-release\" ] && cp -p \"\$DST\" \"\$DST.bak-release\" || true; rm -f \"\$DST\"; mv /data/local/tmp/o3_AGENTS.md \"\$DST\"; chown -R system:982 \"\$DIR\"; chmod 644 \"\$DST\"'"
fi
for sk in o3-gpu-compute o3-tablet-ops; do
  [ -f "$ROOT/scripts/ai/skills/$sk/SKILL.md" ] || continue
  "${ADB[@]}" push "$ROOT/scripts/ai/skills/$sk/SKILL.md" "/data/local/tmp/o3_skill_${sk}.md"
  "${ADB[@]}" shell "su -c 'DIR=/data/local/omarchy/rootfs/home/droid/.agents/skills/$sk; mkdir -p \"\$DIR\"; mv /data/local/tmp/o3_skill_${sk}.md \"\$DIR/SKILL.md\"; chown -R system:982 /data/local/omarchy/rootfs/home/droid/.agents; chmod 644 \"\$DIR/SKILL.md\"'"
done

echo "=== [5/6] Patching shell.json (o3.android, remove o3.proxy) ==="
"${ADB[@]}" shell "su -c '
  R=/data/local/omarchy/rootfs
  CFG=\"\$R/home/droid/.config/omarchy/shell.json\"
  if [ -f \"\$CFG\" ]; then
    cp -a \"\$CFG\" \"\${CFG}.bak-release\" 2>/dev/null || true
    chroot \"\$R\" /usr/bin/python3 -c \"import json; p=\\\"/home/droid/.config/omarchy/shell.json\\\"; d=json.load(open(p,encoding=\\\"utf-8\\\")); r=d[\\\"bar\\\"][\\\"layout\\\"][\\\"right\\\"]; drop={\\\"o3.proxy\\\",\\\"o3.osk\\\",\\\"o3.dolby\\\",\\\"o3.camera\\\",\\\"o3.android\\\",\\\"o3.hub\\\",\\\"o3.steam\\\",\\\"o3.llm\\\",\\\"o3.dive\\\",\\\"o3.power\\\",\\\"omarchy.keyboard-layout\\\",\\\"omarchy.microphone\\\",\\\"omarchy.monitor\\\"}; r=[x for x in r if x.get(\\\"id\\\") not in drop]; idx=next((i for i,x in enumerate(r) if x.get(\\\"id\\\")==\\\"omarchy.agents\\\"), len(r)); r[idx+1:idx+1]=[{\\\"id\\\":\\\"o3.steam\\\"},{\\\"id\\\":\\\"o3.llm\\\"},{\\\"id\\\":\\\"o3.dive\\\"}]; idx2=next((i for i,x in enumerate(r) if x.get(\\\"id\\\")==\\\"omarchy.power\\\"), len(r)); r[idx2:idx2]=[{\\\"id\\\":\\\"o3.hub\\\"},{\\\"id\\\":\\\"o3.power\\\"}]; d[\\\"bar\\\"][\\\"layout\\\"][\\\"right\\\"]=r; d.setdefault(\\\"idle\\\", {})[\\\"screensaver\\\"]=0; json.dump(d, open(p,\\\"w\\\",encoding=\\\"utf-8\\\"), indent=2, ensure_ascii=False)\"
    chown system:982 \"\$CFG\"
    chmod 600 \"\$CFG\"
  fi
  chroot \"\$R\" /usr/local/bin/o3-patch-omarchy >/dev/null 2>&1 || true
  chroot \"\$R\" /bin/sh -c 'getent group aid_input >/dev/null 2>&1 || groupadd -g 1004 aid_input || true; usermod -aG aid_input droid || true; chmod 1777 /dev/shm || true; mkdir -p /etc/omarchy && echo global > /etc/omarchy/region' 2>/dev/null || true
'"

echo "=== [6/6] Installing OmarchySwitch.apk (if Android is active) ==="
if [ -f "$ROOT/OmarchySwitch.apk" ]; then
  "${ADB[@]}" push "$ROOT/OmarchySwitch.apk" /data/local/tmp/OmarchySwitch.apk
  if "${ADB[@]}" shell "pm install -r /data/local/tmp/OmarchySwitch.apk" 2>&1 | grep -q "Success"; then
    echo "SUCCESS: OmarchySwitch.apk installed! Remember to enable root for 'Omarchy' in KernelSU Manager."
  else
    echo "NOTE: Omarchy desktop is likely active (Android PackageManager paused)."
    echo "Switch back to Android first, then run: adb shell \"pm install -r /data/local/tmp/OmarchySwitch.apk\""
  fi
else
  echo "OmarchySwitch.apk not found in release folder; download it from Releases and place next to scripts/."
fi

echo "=== DONE! ==="
echo "Default login inside Omarchy: droid / droid (root: root)"
echo "Next: download models with: python llm_deploy/deploy_models.py --models qwen35-4b-q4 --push"
