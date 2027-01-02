# SPDX-License-Identifier: GPL-2.0-or-later
"""NVIDIA Reflex: one setting, tlg.ini nvidia_reflex, shared by the launcher and the in-game
menu, with the same choices and default everywhere. An older launcher's settings.json reflex row moves
into it once. While DLSS frame generation runs it stays on; on a card without NVIDIA Reflex the rows say
it is not available."""
import json
import re
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

from paths import ROOT
sys.path.insert(0, str(ROOT / 'launcher'))
import backports_table  # noqa: E402
import tlg_run  # noqa: E402
from tlg_launcher import NVIDIA_REFLEX_KEYS, TEXT, nvidia_reflex_held, nvidia_reflex_of, nvidia_reflex_unsupported  # noqa: E402

SETTINGS_H = (ROOT / 'platform' / 'settings' / 'tlg_settings.h').read_text(encoding='utf-8')
SETTINGS_CPP = (ROOT / 'platform' / 'settings' / 'tlg_settings.cpp').read_text(encoding='utf-8')
OVERLAY = (ROOT / 'ui' / 'tlg_overlay.cpp').read_text(encoding='utf-8')
QML_BACKEND = (ROOT / 'launcher-qml' / 'backend.py').read_text(encoding='utf-8')


class SameEverywhere(unittest.TestCase):
    def test_one_default_and_three_choices(self):
        self.assertIn('std::atomic<int> nvidia_reflex{0};', SETTINGS_H)
        item = next(i for i in backports_table.MENU if i.key == 'nvidia_reflex')
        self.assertEqual(item.default, '0')
        self.assertEqual([value for value, _ in item.choices], list(tlg_run.NVIDIA_REFLEX))
        self.assertEqual([label for _, label in item.choices], [TEXT[key] for key in NVIDIA_REFLEX_KEYS])
        self.assertIn('NVIDIA_REFLEX = [("0", "Off"), ("1", "On"), ("2", "On + Boost")]', QML_BACKEND)
        self.assertIn('{TR("Off"), TR("On"), TR("On + Boost")}', OVERLAY)

    def test_the_game_reads_and_writes_it(self):
        self.assertIn('key == "nvidia_reflex"', SETTINGS_CPP)
        self.assertIn('"nvidia_reflex=%d\\n"', SETTINGS_CPP)
        self.assertIn('{switch_raw(TLG_REFLEX), "nvidia_reflex"}', SETTINGS_CPP)   # the switch sets the same value

    def test_no_second_launcher_value(self):
        self.assertNotIn('reflex', tlg_run.DEFAULT_SETTINGS)
        self.assertFalse(hasattr(tlg_run, 'reflex_env'))
        self.assertNotIn('"reflex"', QML_BACKEND)


class LauncherRow(unittest.TestCase):
    def test_value_of_the_file(self):
        self.assertEqual(nvidia_reflex_of({}), 0)
        self.assertEqual(nvidia_reflex_of({'nvidia_reflex': '2'}), 2)
        self.assertEqual(nvidia_reflex_of({'nvidia_reflex': '7'}), 0)

    def test_held_on_by_dlss_frame_generation(self):
        self.assertTrue(nvidia_reflex_held({}, {'frame_generation': '1'}))
        self.assertFalse(nvidia_reflex_held({}, {'frame_generation': '1', 'nvidia_reflex': '1'}))   # on anyway
        self.assertFalse(nvidia_reflex_held({}, {'frame_generation': '2'}))                       # FSR: no Reflex
        self.assertFalse(nvidia_reflex_held({'frame_rate': '30'}, {'frame_generation': '1'}))     # FG off at 30 FPS
        self.assertFalse(nvidia_reflex_held({}, {'frame_generation': '1', 'dlss_fg_supported': '0'}))

    def test_not_available_once_the_game_found_no_reflex(self):
        self.assertFalse(nvidia_reflex_unsupported({}))                      # not checked yet: offered
        self.assertFalse(nvidia_reflex_unsupported({'nvidia_reflex_supported': '1'}))
        self.assertTrue(nvidia_reflex_unsupported({'nvidia_reflex_supported': '0'}))


class OlderLauncherRow(unittest.TestCase):
    def setUp(self):
        self.folder = tempfile.TemporaryDirectory()
        self.user = Path(self.folder.name)
        self.ini = self.user / 'tlg.ini'
        self.config = self.user / 'settings.json'
        self.patches = [mock.patch.object(tlg_run, 'user_dir', lambda: self.user),
                        mock.patch.object(tlg_run, 'config_path', lambda: self.config)]
        for patch in self.patches:
            patch.start()

    def tearDown(self):
        for patch in self.patches:
            patch.stop()
        self.folder.cleanup()

    def load(self, saved, ini=None):
        self.config.write_text(json.dumps(saved), encoding='utf-8')
        if ini is not None:
            self.ini.write_text(ini, encoding='utf-8')
        settings = tlg_run.load_settings()
        return settings, tlg_run.read_ini(self.ini), json.loads(self.config.read_text(encoding='utf-8'))

    def test_on_and_boost_move_once(self):
        for old, new in (('on', '1'), ('boost', '2')):
            with self.subTest(old=old):
                self.ini.unlink(missing_ok=True)
                settings, ini, saved = self.load({'reflex': old})
                self.assertEqual(ini.get('nvidia_reflex'), new)
                self.assertNotIn('reflex', settings)
                self.assertNotIn('reflex', saved)

    def test_auto_and_off_are_the_default(self):
        for old in ('auto', 'off'):
            with self.subTest(old=old):
                self.ini.unlink(missing_ok=True)
                settings, ini, saved = self.load({'reflex': old})
                self.assertNotIn('nvidia_reflex', ini)
                self.assertNotIn('reflex', saved)

    def test_the_in_game_choice_wins(self):
        _settings, ini, _saved = self.load({'reflex': 'boost'}, 'nvidia_reflex=0\n')
        self.assertEqual(ini.get('nvidia_reflex'), '0')

    def test_nothing_to_move(self):
        _settings, ini, _saved = self.load({}, 'vsync=1\n')
        self.assertNotIn('nvidia_reflex', ini)


class InGameRow(unittest.TestCase):
    def test_row_says_what_runs(self):
        body = OVERLAY[OVERLAY.index('void NvidiaReflexRow() {'):]
        body = body[:body.index('\n}\n')]
        self.assertIn('nvidia_reflex_supported == 0', body)         # Not available, with the reason
        self.assertIn('nvidia_reflex_running > 0', body)            # held on by frame generation
        self.assertTrue(re.search(r'NvidiaReflexRow\(\);\s*ImGui::EndTable\(\);', OVERLAY))


if __name__ == '__main__':
    unittest.main()
