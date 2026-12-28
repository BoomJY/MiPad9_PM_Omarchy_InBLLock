#!/usr/bin/env bash
# build-rootfs.sh - build a clean, sanitized Omarchy 4.6.3 rootfs.img for Xiaomi
# Pad 9 Pro Max directly on the tablet, using the tablet itself as the build
# host. No 48 GB image is downloaded; it pulls the official packages from
# ArchLinuxARM + Omarchy mirrors and assembles a 48 GB sparse ext4 image on-device.
#
# Usage:
#   ./scripts/build-rootfs.sh [--serial SERIAL] [--tarball PATH] [--replace] [--compress] [--keep-stage]
#
# Requirements:
#   - adb on PATH, device connected with temporary root active (`su -c id` = uid=0)
#   - ~14 GB free on /data (tarball + package cache + image staging)
#   - ArchLinuxARM-aarch64-latest.tar.gz (auto-download ~791 MB if --tarball omitted)
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
ADB=(adb)
SERIAL="${ADB_SERIAL:-}"
TARBALL=""
REPLACE=""
COMPRESS=""
KEEP=""
BASE_URL="${O3_ALARM_MIRROR:-https://mirrors.tuna.tsinghua.edu.cn/archlinuxarm}"
TAR_NAME="ArchLinuxARM-aarch64-latest.tar.gz"
TAR_URL="${BASE_URL}/os/${TAR_NAME}"
CACHE_DIR="${XDG_CACHE_HOME:-$HOME/.cache}/o3-rootfs"

while [ $# -gt 0 ]; do
  case "$1" in
    --serial) SERIAL="${2:-}"; shift 2 ;;
    --tarball) TARBALL="${2:-}"; shift 2 ;;
    --replace) REPLACE="--replace" ;;
    --compress) COMPRESS="--compress" ;;
    --keep-stage) KEEP="--keep-stage" ;;
    -h|--help) sed -n '2,18p' "$0"; exit 0 ;;
    *) echo "unknown option: $1" >&2; exit 2 ;;
  esac
done
[ -n "$SERIAL" ] && ADB+=(-s "$SERIAL")

say() { printf '[build-rootfs] %s\n' "$*"; }
die() { printf 'ERROR: %s\n' "$*" >&2; exit 1; }

md5_of() {
  if command -v md5sum >/dev/null 2>&1; then
    md5sum "$1" | awk '{print $1}'
  elif command -v md5 >/dev/null 2>&1; then
    md5 -q "$1"
  else
    echo ""
  fi
}

command -v adb >/dev/null 2>&1 || die "adb not found in PATH"
[ "$("${ADB[@]}" get-state 2>/dev/null | tr -d '\r')" = "device" ] || die "adb device not found"
IDOUT="$("${ADB[@]}" shell "su -c id" 2>/dev/null | tr -d '\r')"
case "$IDOUT" in *uid=0*) ;; *) die "temporary root required (su -c id -> uid=0). Activate KernelSU first." ;; esac

# Prepare base tarball on host (download + verify against mirror .md5 if not supplied)
if [ -z "$TARBALL" ]; then
  mkdir -p "$CACHE_DIR"
  TARBALL="$CACHE_DIR/$TAR_NAME"
  EXP_MD5="$(curl -fsSL --retry 2 "${TAR_URL}.md5" 2>/dev/null | awk '{print $1}' || true)"
  NEED_DL=0
  if [ ! -f "$TARBALL" ]; then
    NEED_DL=1
  elif [ -n "$EXP_MD5" ]; then
    CUR_MD5="$(md5_of "$TARBALL")"
    [ -n "$CUR_MD5" ] && [ "$CUR_MD5" != "$EXP_MD5" ] && NEED_DL=1
  fi
  if [ "$NEED_DL" = "1" ]; then
    say "downloading ArchLinuxARM base tarball (~791 MB) from $TAR_URL"
    curl -fL --retry 3 -C - "$TAR_URL" -o "$TARBALL"
  fi
  if [ -n "$EXP_MD5" ]; then
    GOT_MD5="$(md5_of "$TARBALL")"
    if [ -n "$GOT_MD5" ] && [ "$GOT_MD5" != "$EXP_MD5" ]; then
      die "tarball md5 mismatch: $GOT_MD5 != $EXP_MD5 (delete $TARBALL and retry)"
    fi
  fi
fi
[ -f "$TARBALL" ] || die "base tarball not found: $TARBALL"

PAYLOAD=/data/local/tmp/o3-build
say "preparing payload on device ($PAYLOAD)"
"${ADB[@]}" shell "su -c 'rm -rf $PAYLOAD && mkdir -p $PAYLOAD /data/local/omarchy && chown shell:shell $PAYLOAD && chmod 755 $PAYLOAD'"
"${ADB[@]}" push "$ROOT/scripts" "$PAYLOAD/scripts" >/dev/null
"${ADB[@]}" push "$ROOT/prebuilt" "$PAYLOAD/prebuilt" >/dev/null
say "pushing base tarball (~791 MB, ~15-40 s over USB)"
"${ADB[@]}" push "$TARBALL" "$PAYLOAD/$TAR_NAME" >/dev/null
"${ADB[@]}" shell "su -c 'chmod -R a+rX $PAYLOAD; chmod 755 $PAYLOAD/scripts/build-rootfs-device.sh'"

ARGS=""
[ -n "$REPLACE" ] && ARGS="$ARGS $REPLACE"
[ -n "$COMPRESS" ] && ARGS="$ARGS $COMPRESS"
[ -n "$KEEP" ] && ARGS="$ARGS $KEEP"

say "starting on-device rootfs build (downloads packages from mirrors; 10-40 min on fast Wi-Fi)"
"${ADB[@]}" shell "su -c 'sh $PAYLOAD/scripts/build-rootfs-device.sh$ARGS'" | tee "$ROOT/build-rootfs.log"

say "build finished. Verify: adb shell \"su -c '/data/local/omarchy/o3-native start'\""
say "Default login inside Omarchy: droid / droid (root: root) - change if exposed."
