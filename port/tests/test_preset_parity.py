# SPDX-License-Identifier: GPL-2.0-or-later
"""The graphics presets exist twice: in the launcher (launcher/preset_share.py GAME_STOCK,
GAME_RECOMMENDED) and in the in-game menu (gpu/shim/tlg_settings.cpp GraphicsText, StockLines,
with the defaults in tlg_settings.h as Recommended). These tests read the C++ sources and fail
when the two drift apart: a look setting missing from one side, or a Stock or default value that
differs."""
import math
import re
import sys
import unittest

from paths import ROOT
sys.path.insert(0, str(ROOT / 'launcher'))
import preset_share  # noqa: E402

CPP = (ROOT / 'gpu/shim/tlg_settings.cpp').read_text(encoding='utf-8')
HEADER = (ROOT / 'gpu/shim/tlg_settings.h').read_text(encoding='utf-8')


def graphics_keys():
    start = CPP.index('constexpr const char* GraphicsKeys[] = {')
    return re.findall(r'"(\w+)"', CPP[start:CPP.index('};', start)])


def key_member(name):
    """The Values member of a row in the Keys table: Int<&Values::fov>("fov", ...) or
    {"aniso", ..., Write<&Values::aniso>}."""
    found = re.search(r'<&Values::(\w+)[^\n]*>\("' + name + '"', CPP)
    if found:
        return found.group(1)
    start = CPP.index('{"' + name + '",')
    return re.search(r'&Values::(\w+)', CPP[start:]).group(1)


def preset_members():
    """{tlg.ini key: Values member} for every key GraphicsText writes (texture_pack: None)."""
    return {name: None if name == 'texture_pack' else key_member(name) for name in graphics_keys()}


def stock_lines():
    start = CPP.index('constexpr const char* StockLines =')
    text = ''.join(re.findall(r'"([^"]*)"', CPP[start:CPP.index(';', start)]))
    return dict(line.split('=', 1) for line in text.split('\\n') if '=' in line)


def same(a, b):
    try:
        return math.isclose(float(a), float(b), abs_tol=0.005)
    except ValueError:
        return a == b


class PresetParityTests(unittest.TestCase):
    def test_both_sides_cover_the_same_settings(self):
        self.assertEqual(set(preset_members()), set(preset_share.GAME_RECOMMENDED))

    def test_stock_is_the_same_on_both_sides(self):
        cpp = stock_lines()
        for key, value in cpp.items():
            with self.subTest(key=key):
                self.assertTrue(same(preset_share.GAME_STOCK[key], value),
                                f'{key}: launcher {preset_share.GAME_STOCK[key]}, in-game {value}')
        for key, value in preset_share.GAME_STOCK.items():
            if not same(value, preset_share.GAME_RECOMMENDED[key]):
                with self.subTest(key=key):
                    self.assertIn(key, cpp, f'{key}: launcher Stock sets {value}, in-game Stock keeps the default')

    def test_recommended_is_the_in_game_default(self):
        for key, member in preset_members().items():
            if member is None:
                continue
            with self.subTest(key=key):
                found = re.search(r'\b' + member + r'\{([^}]*)\}', HEADER)
                self.assertIsNotNone(found, f'no default for Values::{member}')
                value = found.group(1).rstrip('f').replace('true', '1').replace('false', '0')
                self.assertTrue(same(preset_share.GAME_RECOMMENDED[key], value),
                                f'{key}: launcher {preset_share.GAME_RECOMMENDED[key]}, in-game default {value}')


class DeckPreset(unittest.TestCase):
    def test_values_exist(self):
        import tlg_run
        self.assertIn(preset_share.DECK_SETTINGS['resolution'], tlg_run.RESOLUTIONS)
        self.assertIn(preset_share.DECK_SETTINGS['frame_rate'], tlg_run.FRAME_RATES)

    def test_look_is_lowend(self):
        self.assertTrue(preset_share.game_preset_matches(preset_share.DECK_INI, preset_share.GAME_LOWEND))

    def test_shown_in_the_list(self):
        import tempfile
        with tempfile.TemporaryDirectory() as folder:
            presets = preset_share.launcher_presets(folder)
            self.assertIsNone(preset_share.save_game_preset(folder, preset_share.DECK_NAME, {}))
            self.assertIsNone(preset_share.save_game_preset(folder, preset_share.LOWEND_NAME, {}))
        self.assertEqual(presets[preset_share.DECK_INDEX][0], preset_share.DECK_NAME)
        self.assertEqual(presets[2][0], preset_share.LOWEND_NAME)
        deck, other = preset_share.DECK_SETTINGS, {'resolution': '1920x1080', 'frame_rate': '60'}
        # With the Deck's screen settings the list shows the Deck entry, without them Low-end PC.
        self.assertEqual(preset_share.current_preset(presets, preset_share.DECK_INI, deck), preset_share.DECK_INDEX)
        self.assertEqual(preset_share.current_preset(presets, preset_share.DECK_INI, other), 2)
        self.assertEqual(preset_share.current_preset(presets, preset_share.GAME_LOWEND, other), 2)
        self.assertEqual(preset_share.current_preset(presets, preset_share.GAME_STOCK, other), 0)
        self.assertEqual(preset_share.current_preset(presets, preset_share.GAME_RECOMMENDED, deck), 1)


class LowendPreset(unittest.TestCase):
    def test_same_on_both_sides(self):
        """In-game Low-end PC = Stock lines + its extra lines; the launcher's = GAME_STOCK + the same."""
        start = CPP.index('{"Low-end PC", Normalized(')
        extra = re.search(r'StockLines\) \+ "([^"]*)"', CPP[start:start + 200]).group(1)
        lines = dict(line.split('=', 1) for line in extra.split('\\n') if '=' in line)
        self.assertEqual(preset_share.GAME_LOWEND, {**preset_share.GAME_STOCK, **lines})


if __name__ == '__main__':
    unittest.main()
