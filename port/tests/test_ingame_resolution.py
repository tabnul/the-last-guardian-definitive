# SPDX-License-Identifier: GPL-2.0-or-later
"""Issue 368: the in-game menu's Resolution row. Its list is the launcher's list, and its pick
(tlg.ini resolution=WxH) becomes the launcher's setting at the next start, once."""
import json
import os
import re
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

from paths import ROOT
sys.path.insert(0, str(ROOT / 'launcher'))
import tlg_run  # noqa: E402


class IngameResolutionTests(unittest.TestCase):
    def test_menu_list_is_the_launcher_list(self):
        header = (ROOT / 'platform' / 'settings' / 'tlg_graphics.h').read_text(encoding='utf-8')
        block = re.search(r'OutputSizes = \{(.*?)\};', header, re.S).group(1)
        self.assertEqual(re.findall(r'"(\d+x\d+)"', block), tlg_run.RESOLUTIONS)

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

    def test_pick_is_taken_once(self):
        self.config.write_text(json.dumps({'resolution': '1920x1080'}), encoding='utf-8')
        self.ini.write_text('# tlg settings\npreset=0\nresolution=1280x720\nhdr=1\n', encoding='utf-8')
        settings = tlg_run.load_settings()
        self.assertEqual(settings['resolution'], '1280x720')
        self.assertEqual(json.loads(self.config.read_text(encoding='utf-8'))['resolution'], '1280x720')
        self.assertEqual(self.ini.read_text(encoding='utf-8'), '# tlg settings\npreset=0\nhdr=1\n')
        # A later launcher choice is not overridden: the pick is gone.
        settings['resolution'] = '2560x1440'
        tlg_run.save_settings(settings)
        self.assertEqual(tlg_run.load_settings()['resolution'], '2560x1440')

    def test_unknown_pick_is_dropped(self):
        self.config.write_text(json.dumps({'resolution': '2560x1440'}), encoding='utf-8')
        self.ini.write_text('resolution=1440p\n', encoding='utf-8')
        self.assertEqual(tlg_run.load_settings()['resolution'], '2560x1440')
        self.assertEqual(self.ini.read_text(encoding='utf-8'), '')

    def test_custom_size(self):
        """Public issue 234: the player's own width and height."""
        for text, size in {'2556x1179': '2556x1178', '2556 x 1179': '2556x1178', '2048 × 1536': '2048x1536',
                           '1280x1024': '1280x1024', '7680x2160': '7680x2160', '1080x1920': None, '7680x4320': None,
                           '320x240': None, '1440p': None, '': None, '1920x': None, '4000x1000': None}.items():
            self.assertEqual(tlg_run.custom_size(text), size, text)
        for size in tlg_run.RESOLUTIONS:
            self.assertEqual(tlg_run.custom_size(size), size)

    def test_custom_pick_is_taken(self):
        self.ini.write_text('resolution=2556x1178\n', encoding='utf-8')
        self.assertEqual(tlg_run.load_settings()['resolution'], '2556x1178')
        self.assertEqual(self.ini.read_text(encoding='utf-8'), '')

    def test_pick_after_the_launcher_loaded(self):
        # The launcher window stayed open while the game ran: its settings predate the pick.
        settings = tlg_run.load_settings()
        self.assertEqual(settings['resolution'], '1920x1080')
        self.ini.write_text('resolution=1280x800\n', encoding='utf-8')
        tlg_run.take_menu_resolution(settings, tlg_run.read_ini(self.ini))
        self.assertEqual(settings['resolution'], '1280x800')
        with mock.patch.dict(os.environ, {}, clear=False):
            os.environ.pop('TLG_RESOLUTION', None)
            self.assertEqual(tlg_run.resolution(settings), '1280x800')
        self.assertNotIn('resolution', tlg_run.read_ini(self.ini))


if __name__ == '__main__':
    unittest.main()
