-- Xiaomi Pad 9 Pro Max (Route C3, DRM direct on the panel): the panel is the only output.
-- The VM route's OMARCHY / Virtual-1 entries made Hyprland create headless outputs that took the
-- focus, while DSI-1 was never rendered. 3408x2272 at scale 2 = 1704x1136 logical.
hl.monitor({ output = "DSI-1", mode = "3408x2272@120", position = "0x0", scale = 2 })
hl.monitor({ output = "", mode = "preferred", position = "auto", scale = 1 })
