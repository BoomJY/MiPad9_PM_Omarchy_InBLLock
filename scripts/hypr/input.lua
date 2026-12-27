-- Xiaomi Pad 9 Pro Max — Floating Keyboard & Multi-Touch Trackpad Ergonomics
hl.config({
  input = {
    kb_layout = "us",
    kb_options = "omarchy:shift_caps_compose",
    repeat_rate = 40,
    repeat_delay = 250,
    sensitivity = 0.25,
    touchpad = {
      natural_scroll = true,
      clickfinger_behavior = true,
      tap_and_drag = true,
      scroll_factor = 1.0,
      disable_while_typing = false,
    },
    touchdevice = {
      -- The digitizer reports portrait axes (2272 x 3408) while the panel is landscape
      -- (3408 x 2272): rotate 270° so a touch lands under the finger (x' = y, y' = 1 - x).
      transform = 3,
    },
  },
})
