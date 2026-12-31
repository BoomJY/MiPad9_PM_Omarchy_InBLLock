-- Xiaomi Pad 9 Pro Max (Direct-DRM + Mali-G2-Ultra-NX MC16 via Venus/Zink, locked 120Hz)
-- High-refresh-friendly animations: key motion is transform/opacity driven so the
-- 120Hz panel has enough frames to show it, while blur/shadow and full-screen
-- dim blending stay off to keep latency and GPU load low.
hl.config({
  general = {
    gaps_in = 6,
    gaps_out = 12,
    border_size = 2,
  },
  xwayland = {
    force_zero_scaling = true,
  },
  cursor = {
    no_hardware_cursors = true,
  },
  animations = {
    enabled = true,
  },
  decoration = {
    rounding = 12,
    active_opacity = 1.0,
    inactive_opacity = 1.0,
    dim_inactive = false,
    dim_strength = 0.0,
    blur = { enabled = false },
    shadow = { enabled = false },
  },
  misc = {
    -- Let Hyprland draw its startup splash/logo before the shell covers the screen.
    disable_hyprland_logo = false,
    disable_splash_rendering = false,
    vrr = 0,
  },
  render = {
    direct_scanout = 0,
    commit_timing_enabled = false,
    use_fp16 = 0,
  },
  debug = {
    damage_tracking = 2,
    disable_logs = true,
  },
})

-- High-refresh showcase animations. Speed is in tenths of a second (4.5 = 450ms),
-- which is about 54 frames at 120Hz instead of a 1-2 frame snap.
hl.curve("o3Out", { type = "bezier", points = { { 0.16, 1 }, { 0.3, 1 } } })
hl.curve("o3InOut", { type = "bezier", points = { { 0.65, 0.05 }, { 0.36, 1 } } })

-- Window launch / close pop-in.
hl.animation({ leaf = "windows", enabled = true, speed = 3.2, bezier = "o3Out" })
hl.animation({ leaf = "windowsIn", enabled = true, speed = 4.5, bezier = "o3Out", style = "popin 90%" })
hl.animation({ leaf = "windowsOut", enabled = true, speed = 2.4, bezier = "o3Out", style = "popin 90%" })

-- Workspace switch slide.
hl.animation({ leaf = "workspaces", enabled = true, speed = 4.0, bezier = "o3Out", style = "slide" })
hl.animation({ leaf = "workspacesIn", enabled = true, speed = 4.0, bezier = "o3Out", style = "slide" })
hl.animation({ leaf = "workspacesOut", enabled = true, speed = 4.0, bezier = "o3Out", style = "slide" })

-- Fades, layers and borders.
hl.animation({ leaf = "fadeIn", enabled = true, speed = 2.0, bezier = "o3InOut" })
hl.animation({ leaf = "fadeOut", enabled = true, speed = 1.8, bezier = "o3InOut" })
hl.animation({ leaf = "fade", enabled = true, speed = 2.5, bezier = "o3InOut" })
hl.animation({ leaf = "layers", enabled = true, speed = 3.0, bezier = "o3Out" })
hl.animation({ leaf = "layersIn", enabled = true, speed = 3.5, bezier = "o3Out", style = "fade" })
hl.animation({ leaf = "layersOut", enabled = true, speed = 2.0, bezier = "o3Out", style = "fade" })
hl.animation({ leaf = "border", enabled = true, speed = 4.0, bezier = "o3Out" })
