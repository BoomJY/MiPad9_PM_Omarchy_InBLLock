#!/usr/bin/env bash
# o3 build-rootfs inner script - runs INSIDE the freshly extracted ArchLinuxARM
# chroot (as root) on the tablet. Installs Omarchy 4.6.3 + the Xiaomi Pad 9 Pro
# Max tablet stack, applies the same overlay as install.sh/install.ps1, and
# leaves the root filesystem clean and sanitized (no personal data, default
# passwords, fresh machine-id).
#
# Invoked by scripts/build-rootfs-device.sh on-device.
set -euo pipefail

export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin
export LC_ALL=C
export LANG=en_US.UTF-8

SCRIPTS_DIR="${O3_SCRIPTS_DIR:-/mnt/o3-build/scripts}"
PREBUILT_DIR="${O3_PREBUILT_DIR:-/mnt/o3-build/prebuilt}"
MIRROR_ALARM="${O3_MIRROR_ALARM:-https://mirrors.tuna.tsinghua.edu.cn/archlinuxarm}"
MIRROR_OMARCHY="${O3_MIRROR_OMARCHY:-https://pkgs.omarchy.org/stable}"

say() { printf '[build-rootfs] %s\n' "$*"; }

say "1/9 users, locale, timezone"
# Drop the stock ArchLinuxARM 'alarm' user (uid 1000) and create Omarchy's 'droid' (uid 1000, gid 982/users).
if id alarm >/dev/null 2>&1; then
  userdel -r alarm >/dev/null 2>&1 || { userdel alarm >/dev/null 2>&1 || true; rm -rf /home/alarm; }
fi
for g in wheel audio input render video docker seat sudo renderer; do
  getent group "$g" >/dev/null 2>&1 || groupadd "$g"
done
if ! id droid >/dev/null 2>&1; then
  useradd -m -u 1000 -g users -G wheel,audio,input,render,video,docker,seat,sudo,renderer \
    -s /usr/bin/bash -c "Omarchy Terminal User" droid
else
  usermod -u 1000 -g users -G wheel,audio,input,render,video,docker,seat,sudo,renderer -s /usr/bin/bash droid || true
fi
DROID_GID="$(id -g droid 2>/dev/null || echo 982)"
echo 'droid:droid' | chpasswd
echo 'root:root' | chpasswd
printf 'droid:100000:65536\n' > /etc/subuid
printf 'droid:100000:65536\n' > /etc/subgid
mkdir -p /etc/sudoers.d
printf 'droid ALL=(ALL:ALL) NOPASSWD: ALL\n%%wheel ALL=(ALL:ALL) NOPASSWD: ALL\n' > /etc/sudoers.d/10-droid
chmod 440 /etc/sudoers.d/10-droid

ln -sf /usr/share/zoneinfo/Asia/Shanghai /etc/localtime
hwclock --systohc >/dev/null 2>&1 || true
sed -i 's/^#en_US.UTF-8 UTF-8/en_US.UTF-8 UTF-8/' /etc/locale.gen 2>/dev/null || true
sed -i 's/^#zh_CN.UTF-8 UTF-8/zh_CN.UTF-8 UTF-8/' /etc/locale.gen 2>/dev/null || true
locale-gen >/dev/null
printf 'LANG=en_US.UTF-8\n' > /etc/locale.conf

say "2/9 pacman mirrors + keyrings"
mkdir -p /etc/pacman.d
cat > /etc/pacman.d/mirrorlist <<EOF
Server = ${MIRROR_ALARM}/\$arch/\$repo
Server = https://mirrors.aliyun.com/archlinuxarm/\$arch/\$repo
Server = https://mirrors.ustc.edu.cn/archlinuxarm/\$arch/\$repo
Server = http://mirror.archlinuxarm.org/\$arch/\$repo
EOF

# Pure awk/sed (python3 is NOT present in the stock ArchLinuxARM base tarball).
# Strip any previous [omarchy]/[omarchy_tmp] blocks, disable CheckSpace & Landlock
# sandboxing that can trip inside Android chroots, and ensure basic options exist.
awk '
  /^\[/ {
    skip = ($0 ~ /^\[(omarchy|omarchy_tmp)\][[:space:]]*$/)
  }
  !skip { print }
' /etc/pacman.conf > /etc/pacman.conf.o3new
mv /etc/pacman.conf.o3new /etc/pacman.conf
sed -i \
  -e 's/^#Architecture = auto/Architecture = aarch64/' \
  -e 's/^#ParallelDownloads/ParallelDownloads/' \
  -e 's/^CheckSpace/#CheckSpace/' \
  -e 's/^#DisableSandboxFilesystem/DisableSandboxFilesystem/' \
  -e 's/^#DisableSandboxSyscalls/DisableSandboxSyscalls/' \
  /etc/pacman.conf
if ! grep -q '^Architecture =' /etc/pacman.conf; then
  sed -i '/^\[options\]/a Architecture = aarch64' /etc/pacman.conf
fi
if ! grep -q '^ParallelDownloads' /etc/pacman.conf; then
  sed -i '/^\[options\]/a ParallelDownloads = 5' /etc/pacman.conf
fi
if ! grep -q '^LocalFileSigLevel' /etc/pacman.conf; then
  sed -i '/^SigLevel[[:space:]]*=/i LocalFileSigLevel = Optional' /etc/pacman.conf
fi

# Base keyring ships populated in ArchLinuxARM; only populate if trustdb is missing.
if [ ! -s /etc/pacman.d/gnupg/trustdb.gpg ]; then
  pacman-key --init >/dev/null 2>&1 || true
  pacman-key --populate archlinuxarm >/dev/null 2>&1 || true
fi

# If DownloadUser = alpm fails under Android networking/sandbox rules, disable it for the build.
if ! pacman -Sy --noconfirm --needed archlinuxarm-keyring >/dev/null 2>&1; then
  say "  pacman -Sy failed with DownloadUser; retrying with root downloads"
  sed -i 's/^DownloadUser/#DownloadUser/' /etc/pacman.conf
  pacman -Sy --noconfirm --needed archlinuxarm-keyring
fi

# Bootstrap omarchy-keyring from the official pinned package.
KEYRING_URL="${MIRROR_OMARCHY}/aarch64/omarchy-keyring-20261203-2-any.pkg.tar.zst"
KEYRING_SHA="a931412ec90e676bba5c22d3a17435df47850e6e5664c23e24daec83446998ab"
KR=/tmp/omarchy-keyring.pkg.tar.zst
if ! pacman -Q omarchy-keyring >/dev/null 2>&1; then
  curl -fsSL "$KEYRING_URL" -o "$KR"
  echo "${KEYRING_SHA}  ${KR}" | sha256sum -c - >/dev/null
  sed 's/^LocalFileSigLevel.*/LocalFileSigLevel = Never/' /etc/pacman.conf > /tmp/pacman-kr.conf
  grep -q '^LocalFileSigLevel' /tmp/pacman-kr.conf || sed -i '/^\[options\]/a LocalFileSigLevel = Never' /tmp/pacman-kr.conf
  pacman -U --noconfirm --config /tmp/pacman-kr.conf "$KR" >/dev/null
  rm -f "$KR" /tmp/pacman-kr.conf
fi
pacman-key --populate omarchy >/dev/null 2>&1 || true
# [omarchy] must come AFTER [core]/[extra] so ArchLinuxARM's newer libdisplay-info / wlroots win.
if ! grep -q '^\[omarchy\]' /etc/pacman.conf; then
  printf '\n[omarchy]\nServer = %s/$arch\n' "$MIRROR_OMARCHY" >> /etc/pacman.conf
fi
# Upgrade base packages (expat, glib2, glibc, etc.) first so newly installed
# python/gtk3/fcitx5 modules never hit ABI mismatches with the older base tarball.
# Skip kernel/firmware packages because the Android host kernel boots the container.
say "  upgrading base packages (skipping kernel/firmware)"
pacman -Syu --noconfirm --ask 4 --overwrite '*' --ignore linux-aarch64,linux-firmware,linux-firmware-whence,linux-firmware-amdgpu,linux-firmware-atheros,linux-firmware-broadcom,linux-firmware-cirrus,linux-firmware-intel,linux-firmware-mediatek,linux-firmware-nvidia,linux-firmware-other,linux-firmware-radeon,linux-firmware-realtek,linux-firmware-marvell,linux-firmware-qcom

say "3/9 installing Omarchy 4.6.3 + tablet stack (long step, ~1.5-2.5 GB download)"
CORE_PKGS=(
  omarchy
  omarchy-settings
  omarchy-hyprland-titlebars
  omarchy-nvim
  omarchy-android-tools
  omarchy-themes-backgrounds
  omarchy-themes-intros
  omarchy-themes-loops
  omarchy-screensaver
  omarchy-local-ai
  omarchy-chromium-bin
  omarchy-speedtest
)
pacman -S --noconfirm --needed --ask 4 --overwrite '*' "${CORE_PKGS[@]}"

# Tablet runtime + Omarchy desktop extras. Try one fast parallel batch first;
# fall back to per-package install only if an optional package name changes upstream.
EXTRA_PKGS=(
  sudo dbus upower seatd iproute2 procps-ng util-linux shadow wpa_supplicant
  virglrenderer-android vulkan-virtio-android mesa-venus-android mesa-utils vulkan-tools vulkan-swrast
  fcitx5 fcitx5-chinese-addons fcitx5-gtk fcitx5-qt
  noto-fonts noto-fonts-cjk noto-fonts-emoji maplemono-nf-cn-basic woff2-font-awesome
  pipewire pipewire-alsa pipewire-pulse pipewire-v4l2 libpulse wireplumber gst-plugin-pipewire gst-plugins-base alsa-utils
  networkmanager iw bluez-utils dhcpcd socat openssh
  python python-dbus python-gobject python-evdev python-websockets uv
  wl-clipboard grim slurp wtype pamixer brightnessctl xorg-xrandr xorg-xwayland wayland-utils
  uwsm squeekboard jq git ffmpeg imagemagick ffmpegthumbnailer wget rsync curl zstd unzip
  alacritty foot thunar opencode starship fzf ripgrep fd bat eza btop lazygit tmux neovim
  waybar wofi mako swaybg hyprpicker hyprsunset hyprland-preview-share-picker
  xdg-desktop-portal xdg-desktop-portal-gtk xdg-terminal-exec xdg-user-dirs
  qt6-base qt6-declarative qt6-imageformats qt6-multimedia qt6-multimedia-ffmpeg qt6-svg qt6-wayland qtengine
  aether cliamp folio omacalc omacut omasnap omaview omawrite owe pinta plain herdr github-cli wayvnc wf-recorder
)
if ! pacman -S --noconfirm --needed --ask 4 --overwrite '*' "${EXTRA_PKGS[@]}"; then
  say "  batch extra install hit a missing/renamed pkg; falling back to per-package install"
  for p in "${EXTRA_PKGS[@]}"; do
    pacman -S --noconfirm --needed --ask 4 --overwrite '*' "$p" >/dev/null 2>&1 \
      || say "  (optional extra skipped: $p)"
  done
fi

# ABI compatibility shim: virtio ICD references libdisplay-info.so.3 while ALARM ships .4
if [ -e /usr/lib/libdisplay-info.so.4 ] && [ ! -e /usr/lib/libdisplay-info.so.3 ]; then
  ln -sf libdisplay-info.so.4 /usr/lib/libdisplay-info.so.3
fi
# Upstream omarchy-hyprland-titlebars may lag behind ArchLinuxARM's libhyprgraphics SONAME,
# which makes Hyprland show a startup plugin-load error popup. Disable only when a dep is missing.
if [ -f /usr/lib/omarchy-hyprland-titlebars/titlebars.so ] \
  && ldd /usr/lib/omarchy-hyprland-titlebars/titlebars.so 2>/dev/null | grep -q 'not found'; then
  say "  disabling titlebars.so due to missing shared library (upstream ABI lag)"
  mv -f /usr/lib/omarchy-hyprland-titlebars/titlebars.so /usr/lib/omarchy-hyprland-titlebars/titlebars.so.o3-disabled
fi

say "4/9 writing tablet configs (NetworkManager, PAM, SSH, Venus env)"
mkdir -p /etc/pam.d /etc/profile.d /etc/omarchy \
  /etc/NetworkManager/conf.d /etc/NetworkManager/system-connections \
  /etc/NetworkManager/dispatcher.d /etc/ssh/sshd_config.d /var/lib/o3-power /var/lib/o3-bluez \
  /home/droid/.local/bin /home/droid/.local/share/applications /home/droid/.local/share/o3-gaze \
  /home/droid/.config/omarchy/plugins /home/droid/.config/hypr /home/droid/.config/environment.d \
  /home/droid/.local/state/omarchy/done /home/droid/.local/state/omarchy/toggles/hypr

touch /etc/omarchy/skip-sleep-lock

cat > /etc/NetworkManager/conf.d/20-o3-chroot.conf <<'EOF'
[main]
dns=default
rc-manager=file

[keyfile]
unmanaged-devices=interface-name:p2p*;interface-name:dummy0;interface-name:ifb*;interface-name:tunl*;interface-name:gre*;interface-name:erspan*;interface-name:sit*

[device-wlan0-managed]
match-device=interface-name:wlan0
managed=1
EOF
cat > /etc/NetworkManager/conf.d/99-o3-no-polkit.conf <<'EOF'
[main]
auth-polkit=false
EOF
cat > /etc/NetworkManager/dispatcher.d/99-o3-android-route <<'EOF'
#!/bin/bash
IFACE="$1"
ACTION="$2"
if [ "$IFACE" = "wlan0" ] && { [ "$ACTION" = "up" ] || [ "$ACTION" = "dhcp4-change" ]; }; then
  GW="${IP4_GATEWAY:-}"
  if [ -z "$GW" ] || [ "$GW" = "--" ]; then GW=$(echo "${IP4_NAMESERVERS:-}" | awk '{print $1}'); fi
  if [ -z "$GW" ] || [ "$GW" = "--" ]; then
    GW=$(ip -4 addr show dev wlan0 | awk '/inet / {split($2,a,"."); print a[1]"."a[2]"."a[3]".1"; exit}')
  fi
  [ -n "$GW" ] && ip route replace default via "$GW" dev wlan0 metric 600 2>/dev/null || true
  ip rule show | grep -q 'pref 9000:.*lookup main' || ip rule add pref 9000 lookup main 2>/dev/null || true
fi
EOF
chmod 755 /etc/NetworkManager/dispatcher.d/99-o3-android-route

cat > /etc/pam.d/omarchy-lock-password <<'EOF'
#%PAM-1.0
auth       required   pam_unix.so
account    required   pam_unix.so
EOF
cat > /etc/pam.d/omarchy-lock-fingerprint <<'EOF'
#%PAM-1.0
auth       required   pam_exec.so stdout /usr/local/bin/o3-fp-verify
account    required   pam_permit.so
EOF

cat > /etc/ssh/sshd_config.d/99-o3-terminal.conf <<'EOF'
Port 2222
ListenAddress 0.0.0.0
PubkeyAuthentication yes
PasswordAuthentication yes
PermitRootLogin no
EOF
cat > /etc/profile.d/o3-venus.sh <<'EOF'
# Xiaomi Pad 9 Pro Max (XRING O3): enable Mali-G2-Ultra-NX via Venus + Zink when socket exists
if [ -S /run/venus/vtest.sock ]; then
  if [ ! -S "${VTEST_SOCKET_NAME:-}" ]; then
    export VTEST_SOCKET_NAME=/run/venus/vtest.sock
  fi
  export VK_ICD_FILENAMES="${VK_ICD_FILENAMES:-/usr/share/vulkan/icd.d/virtio_icd.aarch64.json}"
  export GALLIUM_DRIVER="${GALLIUM_DRIVER:-zink}"
  export MESA_LOADER_DRIVER_OVERRIDE="${MESA_LOADER_DRIVER_OVERRIDE:-zink}"
  export VN_PERF="${VN_PERF:-no_cmd_batching,no_async_present}"
  export ZINK_DEBUG="${ZINK_DEBUG:-norp}"
  export HYPRLAND_EGL_NO_MODIFIERS="${HYPRLAND_EGL_NO_MODIFIERS:-1}"
fi
EOF
chmod 644 /etc/profile.d/o3-venus.sh

# Clean identity (fresh machine-id & SSH host keys)
echo "# rootfs mounted by o3-native" > /etc/fstab
rm -f /etc/resolv.conf
printf 'nameserver 223.5.5.5\nnameserver 1.1.1.1\n' > /etc/resolv.conf
printf 'omarchy\n' > /etc/hostname
printf '127.0.0.1 localhost omarchy\n::1 localhost omarchy\n' > /etc/hosts
rm -f /etc/machine-id
: > /etc/machine-id
systemd-machine-id-setup >/dev/null 2>&1 || dbus-uuidgen > /etc/machine-id || true
chmod 444 /etc/machine-id
rm -f /etc/o3-wifi.conf /etc/NetworkManager/system-connections/* /etc/ssh/ssh_host_*
ssh-keygen -q -A >/dev/null 2>&1 || true

say "5/9 overlaying /etc/skel, prebuilt tablet helpers, BT venv & release scripts"
# Seed droid's home from official Omarchy /etc/skel first
if [ -d /etc/skel ]; then
  cp -an /etc/skel/. /home/droid/ 2>/dev/null || true
fi
mkdir -p /home/droid/{Desktop,Documents,Downloads,Music,Pictures,Public,Templates,Videos,Wallpapers}
mkdir -p /home/droid/.local/bin /home/droid/.local/share/applications /home/droid/.local/share/o3-gaze \
  /home/droid/.config/omarchy/plugins /home/droid/.config/hypr /home/droid/.config/environment.d

# Rootfs-side prebuilt helpers from prebuilt/rootfs/
if [ -d "$PREBUILT_DIR/rootfs" ]; then
  (cd "$PREBUILT_DIR/rootfs" && find . -type f -print0) | while IFS= read -r -d '' rel; do
    src="$PREBUILT_DIR/rootfs/${rel#./}"
    dst="/${rel#./}"
    mkdir -p "$(dirname "$dst")"
    case "$dst" in
      *.xml|*.c|*.lua|*.conf|*.json|*.desktop|*.toml|*.rs|*.lock) install -m 644 "$src" "$dst" ;;
      *) install -m 755 "$src" "$dst" 2>/dev/null || cp -f "$src" "$dst" ;;
    esac
  done
fi

# Bumble Bluetooth userspace venv (/opt/o3-bt-venv) for o3-bluez-shim
if [ -f "$PREBUILT_DIR/archives/o3-bt-venv.tar.gz" ]; then
  mkdir -p /opt
  rm -rf /opt/o3-bt-venv
  tar -xzf "$PREBUILT_DIR/archives/o3-bt-venv.tar.gz" -C /opt
fi
if [ ! -x /opt/o3-bt-venv/bin/python ] || ! /opt/o3-bt-venv/bin/python -c 'import bumble, dbus, gi' >/dev/null 2>&1; then
  if command -v uv >/dev/null 2>&1; then
    say "  /opt/o3-bt-venv import check failed; trying rebuild via uv"
    rm -rf /opt/o3-bt-venv.new
    if uv venv --system-site-packages /opt/o3-bt-venv.new >/dev/null 2>&1 \
      && uv pip install --python /opt/o3-bt-venv.new/bin/python bumble >/dev/null 2>&1 \
      && /opt/o3-bt-venv.new/bin/python -c 'import bumble, dbus, gi' >/dev/null 2>&1; then
      rm -rf /opt/o3-bt-venv
      mv /opt/o3-bt-venv.new /opt/o3-bt-venv
    else
      rm -rf /opt/o3-bt-venv.new
      say "  (warn: could not rebuild /opt/o3-bt-venv; keeping extracted prebuilt venv)"
    fi
  fi
fi

# Release scripts/ ALWAYS overlay last as single source of truth
if [ -d "$SCRIPTS_DIR" ]; then
  for f in o3-hypr-launch o3-exit o3-drm-session o3-powerd o3-dolby powerprofilesctl flclash \
           o3-auto-brightness o3-fast-charge o3-panel-idle o3-kbd-backlight o3-patch-omarchy \
           o3-launch-shell o3-shell-restart o3-venus.sh o3-mem-guard; do
    [ -f "$SCRIPTS_DIR/$f" ] || continue
    case "$f" in
      o3-venus.sh) install -m 644 "$SCRIPTS_DIR/$f" /etc/profile.d/o3-venus.sh; sed -i 's/\r$//' /etc/profile.d/o3-venus.sh ;;
      *) install -m 755 "$SCRIPTS_DIR/$f" "/usr/local/bin/$f"; sed -i 's/\r$//' "/usr/local/bin/$f" ;;
    esac
  done
  for f in omarchy-brightness-keyboard omarchy-brightness-display; do
    [ -f "$SCRIPTS_DIR/$f" ] || continue
    [ -f "/usr/bin/$f" ] && [ ! -f "/usr/bin/$f.o3-orig" ] && cp -p "/usr/bin/$f" "/usr/bin/$f.o3-orig" 2>/dev/null || true
    install -m 755 "$SCRIPTS_DIR/$f" "/usr/bin/$f"
    sed -i 's/\r$//' "/usr/bin/$f"
  done
  for p in o3.android o3.camera o3.dolby o3.osk o3.hub o3.llm o3.power o3.steam o3.dive; do
    if [ -d "$SCRIPTS_DIR/plugins/$p" ]; then
      mkdir -p "/home/droid/.config/omarchy/plugins/$p"
      cp -a "$SCRIPTS_DIR/plugins/$p/." "/home/droid/.config/omarchy/plugins/$p/"
    fi
  done
  for h in monitors.lua looknfeel.lua input.lua autostart.lua bindings.lua; do
    [ -f "$SCRIPTS_DIR/hypr/$h" ] || continue
    install -m 644 "$SCRIPTS_DIR/hypr/$h" "/home/droid/.config/hypr/$h"
    sed -i 's/\r$//' "/home/droid/.config/hypr/$h"
  done
  if [ -f "$SCRIPTS_DIR/o3-switch-android.desktop" ]; then
    install -m 644 "$SCRIPTS_DIR/o3-switch-android.desktop" /home/droid/.local/share/applications/o3-switch-android.desktop
    sed -i 's/\r$//' /home/droid/.local/share/applications/o3-switch-android.desktop
  fi
  for f in o3-screen-toggle o3-lid-watch o3-idle-guard o3-start-owed; do
    [ -f "$SCRIPTS_DIR/$f" ] || continue
    install -m 755 "$SCRIPTS_DIR/$f" "/home/droid/.local/bin/$f"
    sed -i 's/\r$//' "/home/droid/.local/bin/$f"
  done
  # Built-in AI global AGENTS.md and default skills (OpenCode & vendor-neutral ~/.agents/skills)
  if [ -f "$SCRIPTS_DIR/ai/AGENTS.md" ]; then
    mkdir -p /home/droid/.config/opencode
    rm -f /home/droid/.config/opencode/AGENTS.md
    install -m 644 "$SCRIPTS_DIR/ai/AGENTS.md" /home/droid/.config/opencode/AGENTS.md
    sed -i 's/\r$//' /home/droid/.config/opencode/AGENTS.md
  fi
  for sk in o3-gpu-compute o3-tablet-ops; do
    if [ -f "$SCRIPTS_DIR/ai/skills/$sk/SKILL.md" ]; then
      mkdir -p "/home/droid/.agents/skills/$sk"
      install -m 644 "$SCRIPTS_DIR/ai/skills/$sk/SKILL.md" "/home/droid/.agents/skills/$sk/SKILL.md"
      sed -i 's/\r$//' "/home/droid/.agents/skills/$sk/SKILL.md"
    fi
  done
fi

mkdir -p /home/droid/.local/bin
if [ -x /home/droid/Projects/MiPad-omarchy-dive/bin/mipad-dive ]; then
  ln -sfn /home/droid/Projects/MiPad-omarchy-dive/bin/mipad-dive /home/droid/.local/bin/mipad-dive
  ln -sfn /home/droid/Projects/MiPad-omarchy-dive/bin/mipad-dive-talk /home/droid/.local/bin/mipad-dive-talk
fi

cat > /home/droid/.config/environment.d/60-o3-llm.conf <<'EOF'
OPENAI_BASE_URL=http://127.0.0.1:8080/v1
OPENAI_API_KEY=local
EOF

cat > /home/droid/.config/chromium-flags.conf <<'EOF'
--ozone-platform=wayland
--ozone-platform-hint=wayland
--enable-wayland-ime
--wayland-text-input-version=3
--password-store=basic
--ignore-gpu-blocklist
--use-gl=angle
--use-angle=gles-egl
--disable-gpu-compositing
--disable-gpu-rasterization
--disable-features=Vulkan
--enable-smooth-scrolling
--enable-features=WebRtcPipeWireCamera
EOF

say "6/9 shell.json / theme / first-run markers"
if [ -f /etc/skel/.config/omarchy/shell.json ]; then
  cp -f /etc/skel/.config/omarchy/shell.json /home/droid/.config/omarchy/shell.json
fi
python3 - <<'PY'
import json, pathlib
p = pathlib.Path('/home/droid/.config/omarchy/shell.json')
if not p.exists():
    print('shell.json missing in skel; skipping patch'); raise SystemExit(0)
d = json.loads(p.read_text())
bar = d.setdefault('bar', {})
layout = bar.setdefault('layout', {})
right = layout.setdefault('right', [])
drop_ids = ('o3.proxy', 'o3.steam', 'o3.llm', 'o3.dive', 'o3.hub', 'o3.power')
right = [x for x in right if x.get('id') not in drop_ids]
def _insert_after(anchor, items):
    idx = next((i + 1 for i, x in enumerate(right) if x.get('id') == anchor), len(right))
    right[idx:idx] = items
def _insert_before(anchor, items):
    idx = next((i for i, x in enumerate(right) if x.get('id') == anchor), len(right))
    right[idx:idx] = items
if not any(x.get('id') == 'o3.dolby' for x in right):
    _insert_after('omarchy.audio', [{'id': 'o3.dolby'}])
if not any(x.get('id') == 'o3.android' for x in right):
    _insert_before('omarchy.power', [{'id': 'o3.android'}])
if not any(x.get('id') == 'o3.camera' for x in right):
    idx = next((i for i, x in enumerate(right) if x.get('id') == 'omarchy.camera'), None)
    if idx is not None:
        right[idx] = {'id': 'o3.camera'}
    else:
        idx = next((i for i, x in enumerate(right) if x.get('id') == 'omarchy.microphone'), len(right))
        right.insert(idx, {'id': 'o3.camera'})
_insert_before('omarchy.audio', [{'id': 'o3.steam'}, {'id': 'o3.llm'}, {'id': 'o3.dive'}])
_insert_before('omarchy.power', [{'id': 'o3.hub'}, {'id': 'o3.power'}])
layout['right'] = right
bar['background'] = 'glassy'
bar['position'] = 'top'
dock = d.setdefault('dock', {})
dock['background'] = 'glassy'
dock['position'] = 'bottom'
dock['pinned'] = ['omarchy-browser', 'omarchy-terminal', 'omacalc', 'omawrite', 'cliamp']
d['idle'] = {'screensaver': 0, 'lock': 300}
d['plugins'] = []
d['disabledPlugins'] = []
d.pop('cloneSourceRestores', None)
p.write_text(json.dumps(d, indent=2, ensure_ascii=False) + '\n')
PY
mkdir -p /home/droid/.config/omarchy/current /home/droid/.config/omarchy/defaults \
  /home/droid/.local/state/omarchy/done /home/droid/.local/state/omarchy/toggles/hypr
if [ -d /usr/share/omarchy/themes/tokyo-night ]; then
  ln -sfn /usr/share/omarchy/themes/tokyo-night /home/droid/.config/omarchy/current/theme
fi
printf 'foot.desktop\nAlacritty.desktop\n' > /home/droid/.config/xdg-terminals.list
printf 'opencode\n' > /home/droid/.config/omarchy/defaults/agent
touch /home/droid/.local/state/omarchy/done/first-run-user
touch /home/droid/.local/state/omarchy/toggles/no-animations
touch /home/droid/.local/state/omarchy/toggles/background-intros-off

chown -R "1000:${DROID_GID}" /home/droid
if [ -x /usr/bin/omarchy-theme-set ] && [ -d /usr/share/omarchy/themes/tokyo-night ]; then
  su -s /bin/bash droid -c 'HOME=/home/droid XDG_CONFIG_HOME=/home/droid/.config XDG_STATE_HOME=/home/droid/.local/state OMARCHY_PATH=/usr/share/omarchy PATH=/usr/share/omarchy/bin:/usr/local/bin:/usr/bin:/bin omarchy-theme-set tokyo-night' 2>&1 || say "  (warn: omarchy-theme-set returned non-zero)"
fi

say "7/9 patch Omarchy lock + launch scripts"
if [ -x /usr/local/bin/o3-patch-omarchy ]; then
  /usr/local/bin/o3-patch-omarchy || true
fi

chown -R "1000:${DROID_GID}" /home/droid
chmod 700 /home/droid
mkdir -p /home/droid/.ssh /home/droid/.local/state
chown "1000:${DROID_GID}" /home/droid/.ssh /home/droid/.local/state
chmod 700 /home/droid/.ssh
chmod 1777 /tmp /var/tmp
rm -rf /root/.bash_history /root/.cache /root/.config /root/.local /root/.ssh
mkdir -p /root && chmod 700 /root

say "8/9 clean caches/logs and write build marker"
rm -rf /var/cache/pacman/pkg/* /var/log/* /var/tmp/* /tmp/* /home/droid/.cache \
  /home/droid/.local/share/omarchy/test /home/droid/.local/share/omarchy/plans \
  /home/droid/.local/share/omarchy/oligarchy-tests 2>/dev/null || true
mkdir -p /var/log /var/tmp /tmp
chmod 1777 /tmp /var/tmp
cat > /etc/omarchy-clean-rootfs <<EOF
omarchy-clean-rootfs v1.0.7 generated $(date -u +%Y-%m-%d)
Default login: droid / droid   (root: root)
Change the default passwords if you expose SSH (port 2222) to untrusted networks.
EOF
sync

say "9/9 done - inner build complete"
