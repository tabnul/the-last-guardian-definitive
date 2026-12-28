# SPDX-License-Identifier: GPL-2.0-or-later
"""Owner 2026-12-25: the Arico Engine (the engine-to-Vulkan backend, TLG_VKB=1) is the default renderer, for new
players and for players who had the old renderer stored. The move happens once (marker renderer_arico_2026_12);
a later switch back to the Classic Engine stays. The launcher's notice about it shows once."""
import json
import os
import sys
import tempfile
import types
import unittest
from pathlib import Path
from unittest import mock

from paths import ROOT
sys.path.insert(0, str(ROOT / 'launcher'))
import tlg_run  # noqa: E402


class AricoDefaultTests(unittest.TestCase):
    def setUp(self):
        self.folder = tempfile.TemporaryDirectory()
        self.user = Path(self.folder.name)
        self.config = self.user / 'settings.json'
        self.patches = [mock.patch.object(tlg_run, 'user_dir', lambda: self.user),
                        mock.patch.object(tlg_run, 'config_path', lambda: self.config),
                        mock.patch.dict(os.environ)]
        for patch in self.patches:
            patch.start()
        os.environ.pop('TLG_VKB', None)

    def tearDown(self):
        for patch in reversed(self.patches):
            patch.stop()
        self.folder.cleanup()

    def stored(self, values):
        self.config.write_text(json.dumps(values), encoding='utf-8')

    def test_new_player_gets_arico(self):
        settings = tlg_run.load_settings()
        self.assertEqual(settings['renderer'], 'vulkan')
        self.assertTrue(tlg_run.backend_on(settings))

    def test_old_classic_pick_moves_to_arico(self):
        # A settings.json from an older release keeps every key, the old default included.
        self.stored({'renderer': 'default', 'resolution': '2560x1440', 'frame_rate': '60'})
        settings = tlg_run.load_settings()
        self.assertEqual(settings['renderer'], 'vulkan')
        self.assertTrue(settings['renderer_arico_2026_12'])
        self.assertTrue(tlg_run.backend_on(settings))
        # Nothing else changes.
        self.assertEqual(settings['resolution'], '2560x1440')
        self.assertEqual(settings['frame_rate'], '60')

    def test_switch_back_stays(self):
        self.stored({'renderer': 'default'})
        settings = tlg_run.load_settings()
        tlg_run.save_settings(settings)
        settings['renderer'] = 'default'   # the player picks the Classic Engine again
        tlg_run.save_settings(settings)
        settings = tlg_run.load_settings()
        self.assertEqual(settings['renderer'], 'default')
        self.assertFalse(tlg_run.backend_on(settings))
        self.assertEqual(tlg_run.load_settings()['renderer'], 'default')

    def test_environment_still_wins(self):
        settings = tlg_run.load_settings()
        os.environ['TLG_VKB'] = '0'
        self.assertFalse(tlg_run.backend_on(settings))
        os.environ['TLG_VKB'] = '1'
        self.stored({'renderer': 'default', 'renderer_arico_2026_12': True})
        self.assertTrue(tlg_run.backend_on(tlg_run.load_settings()))


class AricoNoticeTests(unittest.TestCase):
    """Launcher.arico_notice without a window: a stand-in for the launcher and a fake message box."""

    def setUp(self):
        try:
            import tlg_launcher
        except Exception as error:   # no tkinter
            self.skipTest(f'no tkinter: {error}')
        self.launcher = tlg_launcher
        self.saved = []
        self.shown = []
        self.patches = [mock.patch.object(tlg_run, 'save_settings', lambda s: self.saved.append(dict(s))),
                        mock.patch.object(tlg_launcher.messagebox, 'showinfo', lambda *a, **k: self.shown.append(a)),
                        mock.patch.dict(os.environ)]
        for patch in self.patches:
            patch.start()
        os.environ.pop('TLG_LAUNCHER_NOTICE', None)

    def tearDown(self):
        for patch in reversed(self.patches):
            patch.stop()

    def notice(self, settings):
        app = types.SimpleNamespace(settings=settings, root=None, t=lambda key, **fmt: key)
        self.launcher.Launcher.arico_notice(app)
        return app

    def test_shows_once(self):
        settings = {'renderer': 'vulkan'}
        self.notice(settings)
        self.assertEqual(len(self.shown), 1)
        self.assertTrue(settings['arico_notice_shown'])
        self.assertTrue(self.saved and self.saved[-1]['arico_notice_shown'])   # saved before it opens
        self.notice(settings)
        self.assertEqual(len(self.shown), 1)

    def test_not_shown_on_classic(self):
        settings = {'renderer': 'default'}
        self.notice(settings)
        self.assertEqual(self.shown, [])
        self.assertTrue(settings['arico_notice_shown'])

    def test_switch_off_for_tests(self):
        os.environ['TLG_LAUNCHER_NOTICE'] = '0'
        settings = {'renderer': 'vulkan'}
        self.notice(settings)
        self.assertEqual(self.shown, [])
        self.assertNotIn('arico_notice_shown', settings)


if __name__ == '__main__':
    unittest.main()
