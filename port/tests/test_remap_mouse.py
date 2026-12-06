"""Remap dialog: mouse buttons and the wheel get the SDL names the game reads (issue #136)."""
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / 'launcher'))
import paths  # noqa: E402,F401  (a throwaway launcher settings folder)
import tlg_launcher  # noqa: E402


class RemapMouseNames(unittest.TestCase):
    def test_main_buttons_on_every_system(self):
        for windowing in ('win32', 'x11', 'aqua'):
            for version in (8.6, 9.0):
                with self.subTest(windowing=windowing, version=version):
                    self.assertEqual(tlg_launcher.sdl_mouse_name(1, windowing, version), 'Mouse Left')
                    self.assertEqual(tlg_launcher.sdl_mouse_name(2, windowing, version), 'Mouse Middle')
                    self.assertEqual(tlg_launcher.sdl_mouse_name(3, windowing, version), 'Mouse Right')

    def test_side_buttons(self):
        # Tk 8.6 on Windows: 4/5; X11 and Tk 9: 8/9.
        self.assertEqual(tlg_launcher.sdl_mouse_name(4, 'win32', 8.6), 'Mouse X1')
        self.assertEqual(tlg_launcher.sdl_mouse_name(5, 'win32', 8.6), 'Mouse X2')
        for windowing, version in (('x11', 8.6), ('x11', 9.0), ('win32', 9.0)):
            self.assertEqual(tlg_launcher.sdl_mouse_name(8, windowing, version), 'Mouse X1')
            self.assertEqual(tlg_launcher.sdl_mouse_name(9, windowing, version), 'Mouse X2')

    def test_wheel(self):
        self.assertEqual(tlg_launcher.sdl_mouse_name(4, 'x11', 8.6), 'Wheel Up')
        self.assertEqual(tlg_launcher.sdl_mouse_name(5, 'x11', 8.6), 'Wheel Down')
        self.assertEqual(tlg_launcher.sdl_mouse_name(6, 'x11', 8.6), 'Wheel Left')
        self.assertEqual(tlg_launcher.sdl_mouse_name(7, 'x11', 8.6), 'Wheel Right')
        self.assertEqual(tlg_launcher.sdl_wheel_name(120, False), 'Wheel Up')
        self.assertEqual(tlg_launcher.sdl_wheel_name(-120, False), 'Wheel Down')
        self.assertEqual(tlg_launcher.sdl_wheel_name(120, True), 'Wheel Left')
        self.assertEqual(tlg_launcher.sdl_wheel_name(-1, True), 'Wheel Right')
        self.assertIsNone(tlg_launcher.sdl_wheel_name(0, False))

    def test_names_are_known_to_the_game(self):
        # Every name the dialog can write must be in src/runtime_pad.c's mouse table.
        source = (Path(__file__).resolve().parent.parent / 'src' / 'runtime_pad.c').read_text(encoding='utf-8')
        names = set(tlg_launcher.TK_MOUSE.values()) | {
            tlg_launcher.sdl_wheel_name(d, h) for d in (1, -1) for h in (False, True)}
        for name in names:
            self.assertIn(f'"{name}"', source)


if __name__ == '__main__':
    unittest.main()
