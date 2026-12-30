# SPDX-License-Identifier: GPL-2.0-or-later
"""The Arico Engine is the only engine of the port. A player whose settings still say Classic Engine is told so once, when the
launcher opens; nothing else of the settings changes, and the stored choice stays for an older release started again."""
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


class Folder(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.user = Path(folder.name)
        self.config = self.user / 'settings.json'
        for patch in (mock.patch.object(tlg_run, 'user_dir', lambda: self.user),
                      mock.patch.object(tlg_run, 'config_path', lambda: self.config), mock.patch.dict(os.environ)):
            patch.start()
            self.addCleanup(patch.stop)
        os.environ.pop('TLG_LAUNCHER_NOTICE', None)

    def stored(self, values):
        self.config.write_text(json.dumps(values), encoding='utf-8')


class PendingTests(Folder):
    def test_new_player_and_arico_player_get_no_notice(self):
        self.assertFalse(tlg_run.classic_notice_pending(tlg_run.load_settings()))
        self.stored({'renderer': 'vulkan', 'renderer_arico_2026_12': True})
        self.assertFalse(tlg_run.classic_notice_pending(tlg_run.load_settings()))

    def test_classic_player_moves_and_keeps_the_rest(self):
        self.stored({'renderer': 'default', 'renderer_arico_2026_12': True, 'resolution': '2560x1440', 'frame_rate': '60'})
        settings = tlg_run.load_settings()
        self.assertTrue(tlg_run.classic_notice_pending(settings))
        self.assertEqual((settings['resolution'], settings['frame_rate']), ('2560x1440', '60'))
        settings['classic_notice_shown'] = True
        tlg_run.save_settings(settings)
        again = tlg_run.load_settings()
        self.assertFalse(tlg_run.classic_notice_pending(again))
        self.assertEqual(again['renderer'], 'default')   # an older release still finds the choice

    def test_ini_with_the_arico_engine_wins_over_the_stored_choice(self):
        (self.user / 'tlg.ini').write_text('renderer=vulkan\n', encoding='utf-8')
        self.assertFalse(tlg_run.classic_notice_pending({'renderer': 'default'}))


class NoticeTests(Folder):
    """Launcher.classic_notice without a window: a stand-in for the launcher and a fake message box."""

    def setUp(self):
        super().setUp()
        try:
            import tlg_launcher
        except Exception as error:   # no tkinter
            self.skipTest(f'no tkinter: {error}')
        self.launcher = tlg_launcher
        self.shown = []
        patch = mock.patch.object(tlg_launcher.messagebox, 'showinfo', lambda *a, **k: self.shown.append(a))
        patch.start()
        self.addCleanup(patch.stop)

    def notice(self, settings):
        app = types.SimpleNamespace(settings=settings, root=None,
                                    t=lambda key, **fmt: self.launcher.TEXT[key].format(**fmt))
        self.launcher.Launcher.classic_notice(app)

    def test_shows_once(self):
        settings = {'renderer': 'default'}
        self.notice(settings)
        self.assertEqual(len(self.shown), 1)
        self.assertIn(tlg_run.LAST_CLASSIC_RELEASE, self.shown[0][1])
        self.assertTrue(json.loads(self.config.read_text(encoding='utf-8'))['classic_notice_shown'])
        self.notice(settings)
        self.assertEqual(len(self.shown), 1)

    def test_not_for_an_arico_player(self):
        self.notice({'renderer': 'vulkan'})
        self.notice({})
        self.assertEqual(self.shown, [])

    def test_switch_off_for_tests(self):
        os.environ['TLG_LAUNCHER_NOTICE'] = '0'
        settings = {'renderer': 'default'}
        self.notice(settings)
        self.assertEqual(self.shown, [])
        self.assertNotIn('classic_notice_shown', settings)


if __name__ == '__main__':
    unittest.main()
