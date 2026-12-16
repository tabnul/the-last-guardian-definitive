# SPDX-License-Identifier: GPL-2.0-or-later
"""The launcher's XIM choice (launcher/input_method.py): on only when an input-method engine is set
up, so ibus behind XWayland no longer holds the window back for a minute for layout-only users."""
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / 'launcher'))
import input_method  # noqa: E402

GNOME = {'XMODIFIERS': '@im=ibus', 'XDG_CURRENT_DESKTOP': 'ubuntu:GNOME', 'WAYLAND_DISPLAY': 'wayland-0'}


def gsettings(sources=None, preload=None):
    """A stand-in for running gsettings: values per schema, None = schema missing."""
    def run(cmd):
        if cmd[:2] != ['gsettings', 'get']:
            return None
        return {'org.gnome.desktop.input-sources': sources,
                'org.freedesktop.ibus.general': preload}.get(cmd[2])
    return run


class UseXim(unittest.TestCase):
    def test_gnome_layouts_only_is_off(self):
        run = gsettings("[('xkb', 'us'), ('xkb', 'ru')]\n", '@as []\n')
        self.assertEqual(input_method.use_xim(GNOME, run), (False, 'keyboard layouts only'))

    def test_gnome_with_an_engine_is_on(self):
        run = gsettings("[('xkb', 'us'), ('ibus', 'mozc-jp')]\n", '@as []\n')
        on, why = input_method.use_xim(GNOME, run)
        self.assertTrue(on)
        self.assertIn('mozc-jp', why)

    def test_ibus_preload_engines_outside_gnome(self):
        env = dict(GNOME, XDG_CURRENT_DESKTOP='KDE')
        self.assertFalse(input_method.use_xim(env, gsettings(None, "['xkb:us::eng', 'xkb:ru::rus']"))[0])
        self.assertTrue(input_method.use_xim(env, gsettings(None, "['xkb:us::eng', 'libpinyin']"))[0])

    def test_unknown_follows_the_session(self):
        none = gsettings(None, None)
        self.assertFalse(input_method.use_xim(GNOME, none)[0])
        x11 = {'XMODIFIERS': '@im=ibus', 'XDG_SESSION_TYPE': 'x11'}
        self.assertTrue(input_method.use_xim(x11, none)[0])
        self.assertTrue(input_method.use_xim({'XMODIFIERS': '@im=kime', 'XDG_SESSION_TYPE': 'x11'}, none)[0])

    def test_no_input_method_is_off(self):
        for value in ('', '@im=none'):
            self.assertFalse(input_method.use_xim({'XMODIFIERS': value}, gsettings())[0])

    def test_switch_wins(self):
        run = gsettings("[('xkb', 'us')]", '@as []')
        self.assertTrue(input_method.use_xim(dict(GNOME, TLG_LAUNCHER_XIM='1'), run)[0])
        engine = gsettings("[('ibus', 'hangul')]", '@as []')
        self.assertFalse(input_method.use_xim(dict(GNOME, TLG_LAUNCHER_XIM='0'), engine)[0])

    def test_fcitx_profiles(self):
        with tempfile.TemporaryDirectory() as home:
            env = {'XMODIFIERS': '@im=fcitx', 'WAYLAND_DISPLAY': 'w'}
            self.assertFalse(input_method.use_xim(env, gsettings(), home)[0])   # no profile: unknown, Wayland
            profile = Path(home) / '.config' / 'fcitx5' / 'profile'
            profile.parent.mkdir(parents=True)
            profile.write_text('[Groups/0/Items/0]\nName=keyboard-us\n[Groups/0/Items/1]\nName=keyboard-ru\n')
            self.assertEqual(input_method.use_xim(env, gsettings(), home), (False, 'keyboard layouts only'))
            profile.write_text('[Groups/0/Items/0]\nName=keyboard-us\n[Groups/0/Items/1]\nName=pinyin\n')
            self.assertTrue(input_method.use_xim(env, gsettings(), home)[0])
            old = Path(home) / '.config' / 'fcitx' / 'profile'
            old.parent.mkdir(parents=True)
            profile.unlink()
            old.write_text('EnabledIMList=fcitx-keyboard-us:True,mozc:True,sunpinyin:False\n')
            on, why = input_method.use_xim(env, gsettings(), home)
            self.assertTrue(on)
            self.assertIn('mozc', why)
            self.assertNotIn('sunpinyin', why)


if __name__ == '__main__':
    unittest.main()
