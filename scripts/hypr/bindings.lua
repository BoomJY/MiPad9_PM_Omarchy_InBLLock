-- Xiaomi Pad 9 Pro Max (Route C3, DRM direct on the panel) Keybindings
-- Use o.rebind for chords that would otherwise conflict with Omarchy defaults
-- (for example the default XF86PowerOff -> system menu binding).
o.rebind("SUPER + K", "Toggle tablet on-screen keyboard", "omarchy-osk-toggle")
o.rebind("SUPER + SHIFT + A", "Open O3 Local AI (Host Mali GPU)", "omarchy-launch-terminal --title 'O3 Local AI' o3-ai")
o.rebind("SUPER + SHIFT + T", "Switch Omarchy theme", "omarchy-theme-switcher")
o.rebind("SUPER + SHIFT + W", "Next wallpaper", "omarchy-theme-bg-next")
o.rebind("XF86PowerOff", "Lock and toggle screen (backlight-only)", "/home/droid/.local/bin/o3-screen-toggle", { locked = true })
o.rebind("SUPER + SHIFT + L", "Lock and toggle screen (backlight-only)", "/home/droid/.local/bin/o3-screen-toggle", { locked = true })
o.rebind("SUPER + D", "MiPad Omarchy Dive voice/text", "/home/droid/.local/bin/mipad-dive-talk")
