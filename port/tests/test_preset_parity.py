# SPDX-License-Identifier: GPL-2.0-or-later
"""The graphics presets exist twice: in the launcher (launcher/preset_share.py GAME_STOCK,
GAME_RECOMMENDED) and in the in-game menu (gpu/shim/tlg_settings.cpp GraphicsText, StockLines,
with the defaults in tlg_settings.h as Recommended). These tests read the C++ sources and fail
when the two drift apart: a look setting missing from one side, or a Stock or default value that
differs."""
import importlib
import math
import os
import re
import sys
import unittest

from paths import ROOT
sys.path.insert(0, str(ROOT / 'launcher'))
import preset_share  # noqa: E402

CPP = (ROOT / 'gpu/shim/tlg_settings.cpp').read_text(encoding='utf-8')
HEADER = (ROOT / 'gpu/shim/tlg_settings.h').read_text(encoding='utf-8')


def graphics_text_body():
    start = CPP.index('std::string GraphicsText(const Values& v) {')
    return CPP[start:CPP.index('\n}\n', start)]


def preset_members():
    """{tlg.ini key: Values member} for every key GraphicsText writes (texture_pack: None)."""
    members = dict(re.findall(r'add(?:_float)?\("(\w+)", v\.(\w+)\)', graphics_text_body()))
    effects = CPP[CPP.index('EffectKeys[] = {'):]
    effects = effects[:effects.index('};')]
    members.update(re.findall(r'\{"(\w+)", &Values::(\w+)\}', effects))
    if 'texture_pack=' in graphics_text_body():
        members['texture_pack'] = None
    return members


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

    def test_look_is_lowend_with_ao_and_far_landscape(self):
        for ini in (preset_share.DECK_FSR4_INI,):
            look = {k: v for k, v in preset_share.GAME_LOWEND.items() if k not in ('motion_blur', 'dlaa', 'shadow_stagger')}
            self.assertTrue(preset_share.game_preset_matches(ini, look))
            self.assertEqual(ini['ssao'], '100')
        self.assertEqual(preset_share.DECK_FSR4_INI['upscaler'], 'fsr4')

    def test_deck_runs_the_arico_engine(self):
        self.assertEqual(preset_share.DECK_SETTINGS['renderer'], 'vulkan')
        import tlg_run
        self.assertIn('vulkan', tlg_run.RENDERERS)
        self.assertEqual(tlg_run.DEFAULT_SETTINGS['renderer'], 'vulkan')  # everyone: the default since owner 2026-12-25
        names = {flag[0]: flag for flag in tlg_run.DEBUG_FLAGS}
        for name in preset_share.DECK_FLAGS:
            self.assertIn(name, names)
            self.assertFalse(names[name][4])  # off by default

    def test_deck_names_reserved_in_game_too(self):
        for name in (*preset_share.DECK_NAMES, *preset_share.OLD_DECK_NAMES):
            self.assertIn('"' + name.replace('.', '') + '"', CPP)

    def test_shown_in_the_list(self):
        import tempfile
        with tempfile.TemporaryDirectory() as folder:
            presets = preset_share.launcher_presets(folder)
            for name in (*preset_share.DECK_NAMES, *preset_share.OLD_DECK_NAMES):
                self.assertIsNone(preset_share.save_game_preset(folder, name, {}))
            self.assertIsNone(preset_share.save_game_preset(folder, preset_share.LOWEND_NAME, {}))
        self.assertEqual([presets[i][0] for i in preset_share.DECK_INDEXES], list(preset_share.DECK_NAMES))
        self.assertEqual(presets[2][0], preset_share.LOWEND_NAME)
        deck, other = preset_share.DECK_SETTINGS, {'resolution': '1920x1080', 'frame_rate': '60'}
        # With the Deck's screen settings the list shows the Deck entry, without them none.
        fsr4, = preset_share.DECK_INDEXES
        self.assertEqual(len(presets), 5)  # one Deck entry (FSR 3.1 removed 2026-12-26)
        old_fsr3 = {**preset_share.DECK_FSR4_INI, 'upscaler': 'fsr3'}
        self.assertEqual(preset_share.current_preset(presets, old_fsr3, deck), -1)  # custom: pick the Deck entry again
        self.assertEqual(preset_share.current_preset(presets, preset_share.DECK_FSR4_INI, deck), fsr4)
        self.assertEqual(preset_share.current_preset(presets, preset_share.DECK_FSR4_INI, other), -1)
        self.assertEqual(preset_share.current_preset(presets, preset_share.GAME_LOWEND, other), 2)
        self.assertEqual(preset_share.current_preset(presets, preset_share.GAME_STOCK, other), 0)
        self.assertEqual(preset_share.current_preset(presets, preset_share.GAME_RECOMMENDED, deck), 1)


class LaptopPreset(unittest.TestCase):
    def test_same_on_both_sides(self):
        """In-game Laptop = the defaults with LaptopLines; the launcher's = GAME_LAPTOP (issue 88)."""
        text = CPP[CPP.index('LaptopLines = '):]
        text = ''.join(re.findall(r'"([^"]*)"', text[:text.index(';')]))
        lines = dict(line.split('=', 1) for line in text.split('\\n') if '=' in line)
        self.assertEqual(preset_share.GAME_LAPTOP, {**preset_share.GAME_RECOMMENDED, 'color_gamma': '1.00', **lines})

    def test_leaving_puts_everything_back(self):
        before = {'resolution': '1920x1080', 'frame_rate': 'unlocked', 'renderer': 'vulkan'}
        settings, ini = dict(before), {'upscaler': 'dlss', 'dof': '40', 'aa_row': '1'}
        start = dict(ini)
        ini.update(preset_share.enter_laptop(settings, ini))
        self.assertTrue(preset_share.on_laptop(settings, ini))
        self.assertIs(settings['vsync'], False)
        ini.update(preset_share.enter_laptop(settings, ini))  # picked twice: the first memory stays
        back, gone = preset_share.leave_laptop(settings, ini)
        ini = {k: v for k, v in {**ini, **back}.items() if k not in gone}
        self.assertEqual((settings, ini), (before, start))

    def test_a_change_of_the_player_stays(self):
        settings, ini = {'resolution': '1920x1080', 'frame_rate': '60', 'renderer': 'vulkan'}, {'dof': '40'}
        ini.update(preset_share.enter_laptop(settings, ini))
        settings['frame_rate'], ini['dof'] = '120', '70'
        self.assertFalse(preset_share.on_laptop(settings, ini))
        back, gone = preset_share.leave_laptop(settings, ini)
        self.assertEqual((settings['frame_rate'], settings['resolution']), ('120', '1920x1080'))
        self.assertNotIn('dof', back)
        self.assertNotIn('dof', gone)


class LowendPreset(unittest.TestCase):
    def cpp_lines(self, lowend_1024):
        """The in-game Low-end PC lines on top of Stock, as tlg_settings.cpp ReadPresets builds them."""
        start = CPP.index('{"Low-end PC", Normalized(')
        text = CPP[start:start + 300]
        extra = re.search(r'StockLines\) \+ "([^"]*)"', text).group(1)
        # issue 373: the 1024 shadow maps, left out with TLG_LEGACY_LOWEND_SHADOW=1
        shadow = re.search(r'lowend_1024 \? "([^"]*)" : ""', text).group(1)
        extra += shadow if lowend_1024 else ''
        return dict(line.split('=', 1) for line in extra.split('\\n') if '=' in line)

    def test_same_on_both_sides(self):
        """In-game Low-end PC = Stock lines + its extra lines; the launcher's = GAME_STOCK + the same."""
        self.assertEqual(preset_share.GAME_LOWEND, {**preset_share.GAME_STOCK, **self.cpp_lines(preset_share.LOWEND_SHADOW_1024)})
        self.assertEqual(preset_share.GAME_LOWEND['shadow_scale'], '0' if preset_share.LOWEND_SHADOW_1024 else '1')

    def test_legacy_switch_keeps_the_game_shadow_size(self):
        """TLG_LEGACY_LOWEND_SHADOW=1 (issue 373): both sides leave the 1024 shadow maps out."""
        saved = os.environ.get('TLG_LEGACY_LOWEND_SHADOW')
        os.environ['TLG_LEGACY_LOWEND_SHADOW'] = '1'
        try:
            legacy = importlib.reload(preset_share)
            self.assertFalse(legacy.LOWEND_SHADOW_1024)
            self.assertEqual(legacy.GAME_LOWEND['shadow_scale'], '1')
            self.assertEqual(legacy.GAME_LOWEND, {**legacy.GAME_STOCK, **self.cpp_lines(False)})
        finally:
            if saved is None:
                os.environ.pop('TLG_LEGACY_LOWEND_SHADOW', None)
            else:
                os.environ['TLG_LEGACY_LOWEND_SHADOW'] = saved
            importlib.reload(preset_share)


if __name__ == '__main__':
    unittest.main()
