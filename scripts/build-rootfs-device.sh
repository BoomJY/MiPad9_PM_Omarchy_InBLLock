#!/bin/sh
# build-rootfs-device.sh - runs on the Xiaomi Pad 9 Pro Max (Android root shell)
# as part of scripts/build-rootfs.sh / build-rootfs.ps1.
#
# It unpacks the ArchLinuxARM base tarball into a staging directory, runs the
# inner builder inside a chroot (installs Omarchy 4.6.3 + tablet stack from
# official mirrors), then packs the result into a 48 GB sparse ext4 image.
#
# Required on device: /data/local/tmp/o3-build/ with
#   ArchLinuxARM-aarch64-latest.tar.gz
#   scripts/ (release scripts + build-rootfs-inner.sh)
#   prebuilt/ (host + rootfs prebuilt helpers + archives/o3-bt-venv.tar.gz)
#
# Usage:
#   sh build-rootfs-device.sh [--replace] [--compress] [--keep-stage]
set -u

BASE=/data/local/omarchy
STAGE=$BASE/rootfs-build
OUT=$BASE/rootfs-clean.img
OUT_NEW=$BASE/rootfs.img.new
PAYLOAD=/data/local/tmp/o3-build
TARBALL=$PAYLOAD/ArchLinuxARM-aarch64-latest.tar.gz

REPLACE=0
COMPRESS=0
KEEP=0
for a in "$@"; do
  case "$a" in
    --replace) REPLACE=1 ;;
    --compress) COMPRESS=1 ;;
    --keep-stage) KEEP=1 ;;
    *) echo "unknown option: $a" >&2; exit 2 ;;
  esac
done

say() { printf '[build-rootfs-device] %s\n' "$*"; }
die() { printf 'ERROR: %s\n' "$*" >&2; exit 1; }

cleanup_mounts() {
  for m in "$STAGE/mnt/o3-build" "$STAGE/mnt/out" "$STAGE/proc" "$STAGE/sys" "$STAGE/dev"; do
    if grep -q " $m " /proc/self/mountinfo 2>/dev/null; then
      umount "$m" 2>/dev/null || umount -l "$m" 2>/dev/null || true
    fi
  done
}
trap cleanup_mounts EXIT INT TERM

[ "$(id -u)" = "0" ] || die "must run as root (su -c ...)"
[ -f "$TARBALL" ] || die "missing $TARBALL"
[ -d "$PAYLOAD/scripts" ] || die "missing $PAYLOAD/scripts"
[ -d "$PAYLOAD/prebuilt" ] || die "missing $PAYLOAD/prebuilt"

# Need ~12 GB free (base unpack ~1.2 GB, download cache ~2.5 GB, image ~7 GB).
AVAIL_KB=$(df -k /data/local 2>/dev/null | tail -n 1 | awk '{print $4}')
[ -n "$AVAIL_KB" ] && [ "$AVAIL_KB" -lt 12582912 ] && die "/data needs at least 12 GB free (have $((AVAIL_KB/1024)) MB)"

if mount | grep -q " /data/local/omarchy/rootfs "; then
  say "live /data/local/omarchy/rootfs is mounted; building a separate image is safe."
fi

say "cleaning stage $STAGE"
cleanup_mounts
if grep -q " $STAGE/" /proc/self/mountinfo 2>/dev/null; then
  die "stale bind mount still active under $STAGE; refusing rm -rf"
fi
rm -rf "$STAGE"
mkdir -p "$STAGE" "$PAYLOAD"

say "unpacking base ArchLinuxARM tarball (this takes 1-2 min)"
tar -xzf "$TARBALL" -C "$STAGE" || die "tar extract failed"

# Stock ArchLinuxARM ships /etc/resolv.conf as a dangling symlink to /run/systemd/resolve/resolv.conf.
rm -f "$STAGE/etc/resolv.conf"
printf 'nameserver 223.5.5.5\nnameserver 1.1.1.1\n' > "$STAGE/etc/resolv.conf"
mkdir -p "$STAGE/mnt/o3-build" "$STAGE/dev" "$STAGE/proc" "$STAGE/sys"

# Strip stray CRLF on pushed inner/helper scripts if the host checkout had core.autocrlf=true.
sed -i 's/\r$//' "$PAYLOAD/scripts/build-rootfs-inner.sh" 2>/dev/null || true

say "mounting pseudo filesystems for chroot"
mount -o bind /dev "$STAGE/dev" || die "cannot bind /dev"
mount -t proc proc "$STAGE/proc" || die "cannot mount /proc"
mount -o bind /sys "$STAGE/sys" || die "cannot bind /sys"
mount -o remount,bind,ro "$STAGE/sys" 2>/dev/null || true
mount -o bind "$PAYLOAD" "$STAGE/mnt/o3-build" || die "cannot bind payload into chroot"

say "running inner builder (downloads Omarchy 4.6.3 + tablet stack, long step)"
chroot "$STAGE" /usr/bin/env -i HOME=/root PATH=/usr/local/sbin:/usr/local/bin:/usr/bin:/bin \
  LC_ALL=C LANG=en_US.UTF-8 \
  O3_SCRIPTS_DIR=/mnt/o3-build/scripts O3_PREBUILT_DIR=/mnt/o3-build/prebuilt \
  /usr/bin/bash /mnt/o3-build/scripts/build-rootfs-inner.sh
RC=$?
cleanup_mounts
if [ "$RC" != "0" ]; then
  say "inner builder failed rc=$RC (stage kept cleanly unmounted at $STAGE for debugging)"
  exit "$RC"
fi

say "packing sparse 48G ext4 image"
rm -f "$OUT"
truncate -s 48G "$OUT" || die "truncate failed"
mke2fs -q -t ext4 -F -L omarchy-clean -d "$STAGE" "$OUT" || die "mke2fs -d failed"
e2fsck -fn "$OUT" >/dev/null 2>&1 || die "e2fsck failed"
chmod 644 "$OUT"
ls -lh "$OUT" | awk '{print "image:",$5,$NF}'

if [ "$COMPRESS" = "1" ]; then
  say "compressing image with zstd (inside built rootfs)"
  rm -f "$OUT.zst"
  mkdir -p "$STAGE/mnt/out"
  mount -o bind "$BASE" "$STAGE/mnt/out" || die "cannot bind $BASE for compression"
  chroot "$STAGE" /usr/bin/env -i PATH=/usr/bin:/bin LC_ALL=C \
    /usr/bin/zstd -T0 -12 --long=27 -f /mnt/out/rootfs-clean.img -o /mnt/out/rootfs-clean.img.zst || true
  cleanup_mounts
  rmdir "$STAGE/mnt/out" 2>/dev/null || true
  if [ -f "$OUT.zst" ]; then
    chmod 644 "$OUT.zst"
    sha256sum "$OUT.zst" > "$OUT.zst.sha256" 2>/dev/null || true
    ls -lh "$OUT.zst" | awk '{print "compressed:",$5,$NF}'
  fi
fi

# Install into the standard path only if none exists, or when --replace was passed.
if [ ! -f "$BASE/rootfs.img" ] || [ "$REPLACE" = "1" ]; then
  if mount | grep -q " /data/local/omarchy/rootfs "; then
    say "live rootfs is mounted; saving new image to $OUT_NEW instead of replacing"
    mv -f "$OUT" "$OUT_NEW" || die "failed to stage $OUT_NEW"
    say "stop desktop and run: o3-native stop; mv $OUT_NEW $BASE/rootfs.img"
  else
    mv -f "$OUT" "$BASE/rootfs.img" || die "failed to move $OUT to $BASE/rootfs.img"
    say "installed clean rootfs to $BASE/rootfs.img"
  fi
else
  say "existing $BASE/rootfs.img kept; new image is at $OUT"
  say "to switch later: o3-native stop; mv $OUT $BASE/rootfs.img"
fi

if [ "$KEEP" = "0" ] && ! grep -q " $STAGE/" /proc/self/mountinfo 2>/dev/null; then
  say "removing build stage $STAGE and temp payload $PAYLOAD to save space"
  rm -rf "$STAGE" "$PAYLOAD"
fi
say "done"
