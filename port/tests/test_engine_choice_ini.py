# SPDX-License-Identifier: GPL-2.0-or-later
"""An engine choice an older release left behind, in tlg.ini (renderer=) or in settings.json, changes nothing: the game gets
the same settings with and without it."""
import os
import sys
import unittest
from unittest import mock

from paths import ROOT
sys.path.insert(0, str(ROOT / 'launcher'))
import tlg_run  # noqa: E402


class OldEngineChoice(unittest.TestCase):
    def test_an_old_choice_changes_nothing(self):
        ini = tlg_run.user_dir() / 'tlg.ini'
        ini.parent.mkdir(parents=True, exist_ok=True)
        ini.write_text('# tlg settings\n', encoding='utf-8')
        plain = tlg_run.build_env(dict(tlg_run.DEFAULT_SETTINGS))
        for line in ('', 'renderer=default', 'renderer=vulkan', 'renderer=other'):
            for stored in (None, 'default', 'vulkan'):
                with self.subTest(ini=line, stored=stored), mock.patch.dict(os.environ):
                    ini.write_text(f'# tlg settings\n{line}\n', encoding='utf-8')
                    settings = {**tlg_run.DEFAULT_SETTINGS, **({'renderer': stored} if stored else {})}
                    self.assertEqual(tlg_run.build_env(settings), plain)

    def test_no_new_settings_carry_the_choice(self):
        self.assertNotIn('renderer', tlg_run.DEFAULT_SETTINGS)


if __name__ == '__main__':
    unittest.main()
