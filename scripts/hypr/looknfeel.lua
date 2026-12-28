-- Xiaomi Pad 9 Pro Max (Direct-DRM + Mali-G2-Ultra-NX MC16 via Venus/Zink, locked 120Hz)
-- Tuned for low-latency responsiveness: no multi-frame animations, no full-screen alpha/dim blending.
hl.config({
  general = {
    gaps_in = 6,
    gaps_out = 12,
    border_size = 2,
  },
  cursor = {
    no_hardware_cursors = true,
  },
  animations = {
    enabled = false,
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
    disable_hyprland_logo = true,
    disable_splash_rendering = true,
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
    enable_stdout_logs = false,
  },
})
