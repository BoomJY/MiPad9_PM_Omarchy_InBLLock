-- Xiaomi Pad 9 Pro Max (Route C3, DRM direct on the panel) Autostart
-- No systemd in this container: Omarchy's shell (Quickshell) is started directly by
-- /usr/local/bin/o3-launch-shell with the environment omarchy-launch-shell would set.
hl.env("QT_IM_MODULE", "fcitx")
hl.env("XMODIFIERS", "@im=fcitx")
hl.env("OPENAI_BASE_URL", "http://127.0.0.1:8080/v1")
hl.env("OPENAI_API_KEY", "local")
hl.env("XDG_DATA_DIRS", "/usr/share/omarchy:/usr/local/share:/usr/share")

hl.on("hyprland.start", function()
  hl.exec_cmd("omarchy-provision-first-run")
  hl.exec_cmd("omarchy-provision-next-boot")
  hl.exec_cmd("/usr/local/bin/o3-launch-shell")
  hl.exec_cmd("bash -c '/home/droid/.local/bin/o3-start-owed --ensure >>/tmp/o3-owed.log 2>&1 &'")
  hl.exec_cmd("fcitx5 -d")
  hl.exec_cmd("bash -c '[ -x /usr/local/bin/o3-kbd-backlight ] && /usr/local/bin/o3-kbd-backlight --no-osd restore || true'")
  hl.exec_cmd("bash -c 'pgrep -f [o]3-audio-bridge >/dev/null || /home/droid/.local/bin/o3-audio-bridge >/tmp/o3-audio-bridge.log 2>&1 &'")
  hl.exec_cmd("bash -c 'pgrep -f [t]ouch-gestures.py >/dev/null || python3 /usr/local/lib/o3-tablet/touch-gestures.py'")
  hl.exec_cmd("bash -c 'pgrep -f [o]3-osk-watch >/dev/null || /usr/local/bin/o3-osk-watch >/tmp/o3-osk-watch.log 2>&1 &'")
  hl.exec_cmd("bash -c 'sleep 8; AI=$(o3-ai --status 2>/dev/null || echo OFFLINE); notify-send -t 5000 \"Omarchy v4.6.3\" \"XRING O3 · Mali G2 via Venus · Local AI: $AI\"; alacritty'")
end)
