# SPDX-License-Identifier: GPL-2.0-or-later
"""#179: the Arico Engine must accept every disc the project lists as supported (v0.99.0 refused the three Asian ones, which then
restarted forever), and a game it cannot run with must end up in the Classic Engine instead of in that restart loop."""
import json
import os
import re
import sys
import unittest
from unittest import mock

from paths import ROOT
sys.path.insert(0, str(ROOT / 'launcher'))
import savemanager  # noqa: E402
import tlg_run  # noqa: E402

DISC = re.compile(r'CUSA\d{5}')


def read(path):
    return path.read_text(encoding='utf-8')


class SupportedDiscs(unittest.TestCase):
    supported = set(tlg_run.LANGUAGES_BY_TITLE)

    def test_arico_accepts_every_supported_disc(self):
        source = read(ROOT / 'gpu/native/native_builtin_data.cpp')
        accepted = set(re.findall(r'serial != "(CUSA\d{5})"', source))
        self.assertEqual(accepted, self.supported)

    def test_player_texts_and_saves_list_the_same_discs(self):
        readme = re.search(r'Supported discs:(.*?)\*\*Update', read(ROOT.parent / 'README.md'), re.S).group(1)
        template = re.search(r'Supported discs:(.*?)The full file list', read(ROOT.parent / '.github/release-template.md'), re.S).group(1)
        self.assertEqual(set(DISC.findall(readme)), self.supported)
        self.assertEqual(set(DISC.findall(template)), self.supported)
        self.assertEqual(set(savemanager.TITLES), self.supported)


class ClassicFallback(unittest.TestCase):
    """The game restarts itself with TLG_ARICO_FALLBACK=1; the new launch inherits the environment of the Arico run."""
    settings = {**tlg_run.DEFAULT_SETTINGS, 'renderer': 'vulkan'}

    def test_restarted_run_uses_the_classic_engine(self):
        with mock.patch.dict(os.environ):
            os.environ.pop('TLG_VKB', None)
            os.environ.pop('TLG_ARICO_FALLBACK', None)
            first = tlg_run.build_env(self.settings)
        self.assertEqual(first['TLG_VKB'], '1')
        with mock.patch.dict(os.environ, {**first, 'TLG_ARICO_FALLBACK': '1'}, clear=True):
            self.assertFalse(tlg_run.backend_on(self.settings))
            second = tlg_run.build_env(self.settings)
        self.assertEqual(second['TLG_VKB'], '0')
        self.assertEqual([key for key in second if key.startswith('TLG_VKB_')], [])
        # nothing of the Arico run may be left: the same variables as a player who picked the Classic Engine
        with mock.patch.dict(os.environ):
            os.environ.pop('TLG_VKB', None)
            os.environ.pop('TLG_ARICO_FALLBACK', None)
            classic = tlg_run.build_env({**self.settings, 'renderer': 'default'})
        ignore = {'TLG_VKB', 'TLG_ARICO_FALLBACK', 'PATH', 'Path'}
        self.assertEqual({k: v for k, v in second.items() if k not in ignore}, {k: v for k, v in classic.items() if k not in ignore})

    def test_without_the_marker_arico_stays(self):
        with mock.patch.dict(os.environ):
            os.environ.pop('TLG_VKB', None)
            os.environ.pop('TLG_ARICO_FALLBACK', None)
            self.assertTrue(tlg_run.backend_on(self.settings))


class QuestionButtons(unittest.TestCase):
    def test_button_texts_fit(self):
        # SDL's buttons have a fixed width and cut off a longer text ("Use Classic Engine" lost its first and last letter)
        source = read(ROOT / 'gpu/shim/tlg_gamecheck.cpp')
        block = source[source.index('buttons[] = {'):]
        texts = re.findall(r'TR\("([^"]+)"\)', block[:block.index('};')])
        self.assertEqual(len(texts), 3)
        for text in texts:
            self.assertLessEqual(len(text), 16, text)
        for path in sorted((ROOT / 'launcher/lang').glob('*.json')):
            if path.name == 'menu-texts.json':
                continue
            menu = json.loads(read(path))['menu']
            for text in texts:
                with self.subTest(language=path.stem, text=text):
                    self.assertLessEqual(len(menu[text]), 16, menu[text])


if __name__ == '__main__':
    unittest.main()
