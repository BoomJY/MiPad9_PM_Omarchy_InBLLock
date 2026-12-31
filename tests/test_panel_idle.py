"""Exercise the panel helper without changing the running display."""
import json
from pathlib import Path
import runpy
import subprocess
import tempfile
import unittest
from unittest.mock import patch


class PanelIdleTest(unittest.TestCase):
    def setUp(self):
        helper = Path(__file__).resolve().parents[1] / "scripts/o3-panel-idle"
        self.update = runpy.run_path(str(helper))["update"]
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        root = Path(temporary.name)
        self.marker = root / "restore"
        self.opt = root / "opt-in"
        self.opt.touch()
        self.light = root / "brightness"
        self.light.write_text("0\n")
        self.monitor = dict(name="DSI-1", width=3408, height=2272, scale=2,
                            transform=0, x=0, y=0, refreshRate=120,
                            availableModes=["3408x2272@30.00Hz", "3408x2272@120.00Hz"])
        self.outputs = [self.monitor]
        self.calls = []
        mock = patch.dict(self.update.__globals__, OPT_IN=self.opt,
                          BACKLIGHT=self.light, ctl=self.ctl)
        mock.start()
        self.addCleanup(mock.stop)

    def ctl(self, *args):
        if args == ("-j", "monitors"):
            return json.dumps(self.outputs)
        self.assertEqual(args[:2], ("-r", "eval"))
        rate = 30 if "@30" in args[2] else 120
        self.calls.append(rate)
        self.monitor["refreshRate"] = rate

    def test_wake_restores_even_after_opt_out(self):
        self.update("off", self.marker)
        self.update("off", self.marker)
        self.assertTrue(self.marker.exists())
        self.opt.unlink()
        self.update("on", self.marker)
        self.update("on", self.marker)
        self.assertEqual(self.calls, [30, 120])
        self.assertFalse(self.marker.exists())

    def test_no_opt_in_or_still_lit(self):
        self.opt.unlink()
        self.update("off", self.marker)
        self.opt.touch()
        self.light.write_text("1")
        self.update("off", self.marker)
        self.assertFalse(self.calls)

    def test_skip_unsupported_layouts_and_modes(self):
        for change in [dict(scale=1), dict(refreshRate=60), dict(transform=1),
                       dict(name="HDMI-A-1"), dict(availableModes=[])]:
            self.outputs = [dict(self.monitor, **change)]
            self.update("off", self.marker)
        self.outputs = [self.monitor, self.monitor]
        self.update("off", self.marker)
        self.assertFalse(self.calls)
        self.assertFalse(self.marker.exists())

    def test_preserve_manual_change(self):
        self.update("off", self.marker)
        self.monitor["refreshRate"] = 60
        self.update("on", self.marker)
        self.assertEqual(self.calls, [30])

    def test_failed_restore_can_retry_on_next_wake(self):
        self.update("off", self.marker)
        with patch.dict(self.update.__globals__, switch=lambda hz: False):
            self.update("on", self.marker)
        self.assertTrue(self.marker.exists())
        self.update("on", self.marker)
        self.assertEqual(self.calls, [30, 120])
        self.assertFalse(self.marker.exists())

    def test_lost_reply_after_mode_change(self):
        def timeout(*args):
            result = self.ctl(*args)
            if args[0] == "-r" and len(self.calls) == 1:
                raise subprocess.TimeoutExpired("hyprctl", 1)
            return result

        with patch.dict(self.update.__globals__, ctl=timeout):
            self.update("off", self.marker)
        self.assertEqual(self.calls, [30, 120])
        self.assertFalse(self.marker.exists())


if __name__ == "__main__":
    unittest.main()
