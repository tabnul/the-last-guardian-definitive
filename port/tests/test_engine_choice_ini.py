# SPDX-License-Identifier: GPL-2.0-or-later
"""The engine choice is also readable from tlg.ini (issue 188, owner 12-03): renderer=vulkan there picks the new engine as the
launcher's picker does (tlg_run.backend_on); TLG_VKB set outside wins both ways; a file without the line changes nothing."""
import os
import sys
import unittest
from unittest import mock

from paths import ROOT
sys.path.insert(0, str(ROOT / 'launcher'))
import tlg_run  # noqa: E402


class EngineChoiceIni(unittest.TestCase):
    def run_with(self, ini_lines, renderer='default', env=None):
        ini = tlg_run.user_dir() / 'tlg.ini'
        ini.parent.mkdir(parents=True, exist_ok=True)
        ini.write_text(''.join(line + '\n' for line in ['# tlg settings', *ini_lines]), encoding='utf-8')
        settings = {**tlg_run.DEFAULT_SETTINGS, 'renderer': renderer}
        with mock.patch.dict(os.environ, env or {}, clear=False):
            if env is None:
                os.environ.pop('TLG_VKB', None)
            return tlg_run.backend_on(settings), tlg_run.build_env(settings).get('TLG_VKB')

    def test_ini_picks_the_new_engine(self):
        self.assertEqual(self.run_with(['renderer=vulkan']), (True, '1'))

    def test_no_line_is_the_old_behaviour(self):
        self.assertEqual(self.run_with([]), (False, None))
        self.assertEqual(self.run_with([], renderer='vulkan'), (True, '1'))

    def test_default_or_unknown_value_does_not_pick_it(self):
        self.assertEqual(self.run_with(['renderer=default']), (False, None))
        self.assertEqual(self.run_with(['renderer=Vulkan']), (False, None))
        self.assertEqual(self.run_with(['renderer=default'], renderer='vulkan'), (True, '1'))  # either of the two picks it

    def test_environment_wins(self):
        self.assertEqual(self.run_with(['renderer=vulkan'], env={'TLG_VKB': '0'}), (False, '0'))
        self.assertEqual(self.run_with([], env={'TLG_VKB': '1'}), (True, '1'))


if __name__ == '__main__':
    unittest.main()
