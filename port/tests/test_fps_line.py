# SPDX-License-Identifier: GPL-2.0-or-later
"""The per-second "Frame stats:" line is read by the benchmark and by the scene check. It ends in "new engine" and has no
compile count (None, never 0). The line of the older releases, which ends in the shader/pipeline compile count, is still
read: saved results of those releases are compared with new ones."""
import importlib.util
import sys
import unittest

from paths import ROOT

NORMAL = "Frame stats: 59.8 FPS, worst frame 21.3 ms (vblank 60 Hz); 3 shader/pipeline compiles"
NEW = "Frame stats: 31.0 FPS, worst frame 48.2 ms (vblank 60 Hz); new engine"
OTHER = "Frame stats: 31.0 FPS, worst frame 48.2 ms (vblank 60 Hz)"


def pattern(rel, name):
    """The regex out of the source text (the modules import Windows-only parts)."""
    import re
    text = (ROOT / rel).read_text()
    m = re.search(r'^' + name + r' = re\.compile\((r".*")\)$', text, re.M)
    return re.compile(eval(m.group(1)))


class FpsLine(unittest.TestCase):
    def check(self, rx):
        m = rx.search(NORMAL)
        self.assertEqual((m[1], m[2], m[3]), ("59.8", "21.3", "3"))
        m = rx.search(NEW)
        self.assertEqual((m[1], m[2], m[3]), ("31.0", "48.2", None))
        self.assertIsNone(rx.search(OTHER))

    def test_benchmark(self):
        self.check(pattern("launcher/benchmark.py", "FPS_LINE"))

    def test_scene_check(self):
        self.check(pattern("tools/scene-check/scene_check.py", "FPS"))

    def test_benchmark_frame_generation_off_for_both(self):
        text = (ROOT / "launcher/benchmark.py").read_text()
        self.assertIn('"TLG_FG": "0"', text)
        self.assertIn('"TLG_VKB_FG": "0"', text)


if __name__ == "__main__":
    unittest.main()
