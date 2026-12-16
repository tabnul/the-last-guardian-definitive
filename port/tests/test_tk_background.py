# SPDX-License-Identifier: GPL-2.0-or-later
"""The home picture without Pillow (the packaged launcher ships none): tk_background must cover the
whole window and fade it into the background colour on the left and at the bottom. Before, the
packaged launcher showed the picture at its own size in a corner of a large window. Needs a
display; skipped without one."""
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / 'launcher'))
import paths  # noqa: E402,F401  (a throwaway launcher settings folder)


class TkBackground(unittest.TestCase):
    def setUp(self):
        try:
            import tkinter as tk
            self.root = tk.Tk()
        except Exception as error:   # no tkinter or no display
            self.skipTest(f'no Tk display: {error}')
        self.addCleanup(self.root.destroy)
        import tlg_launcher
        self.launcher = tlg_launcher
        # A plain light-grey 192 x 108 picture (16:9 like the dump's pic1.png).
        picture = tk.PhotoImage(width=192, height=108)
        picture.put('#c8c8c8', to=(0, 0, 192, 108))
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.source = Path(folder.name) / 'pic.png'
        picture.write(str(self.source), format='png')

    def pixel(self, img, x, y):
        return tuple(int(v) for v in img.get(x, y))

    def test_covers_and_fades(self):
        dark = tuple(int(self.launcher.BG[i:i + 2], 16) for i in (1, 3, 5))
        for size in ((400, 300), (2400, 1490), (150, 60)):
            with self.subTest(size=size):
                img = self.launcher.tk_background(self.source, size)
                self.assertEqual((img.width(), img.height()), size)
                w, h = size
                # Right middle: the picture itself, no fade.
                self.assertEqual(self.pixel(img, w - 1, h // 2), (200, 200, 200))
                # Left edge and bottom right: mostly the background colour (the fades reach
                # 95% and 85%, as with Pillow).
                for x, y in ((0, h // 2), (w - 1, h - 1)):
                    self.assertTrue(all(a <= b + 0.3 * (200 - b) for a, b in zip(self.pixel(img, x, y), dark)),
                                    (x, y, self.pixel(img, x, y)))

    def test_faded_is_darker_and_no_picture_is_none(self):
        plain = self.launcher.tk_background(self.source, (400, 300))
        faded = self.launcher.tk_background(self.source, (400, 300), faded=True)
        self.assertLess(sum(self.pixel(faded, 399, 150)), sum(self.pixel(plain, 399, 150)))
        self.assertIsNone(self.launcher.tk_background(None, (400, 300)))
        self.assertIsNone(self.launcher.tk_background(self.source.with_name('missing.png'), (400, 300)))


if __name__ == '__main__':
    unittest.main()
