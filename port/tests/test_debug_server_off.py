# SPDX-License-Identifier: GPL-2.0-or-later
"""The game's debug server (TLG_DEBUG_SERVER_PORT) is off when the launcher starts the game, and on only when the switch is set outside."""
import os
import sys
import unittest
from unittest import mock

from paths import ROOT
sys.path.insert(0, str(ROOT / 'launcher'))
import benchmark  # noqa: E402
import tlg_run  # noqa: E402

PORT = 'TLG_DEBUG_SERVER_PORT'


class DebugServerOff(unittest.TestCase):
    def setUp(self):
        patcher = mock.patch.dict(os.environ)
        patcher.start()
        self.addCleanup(patcher.stop)
        for name in (PORT, 'TLG_VKB', 'TLG_ARICO_FALLBACK'):
            os.environ.pop(name, None)

    def test_a_normal_start_sets_no_port(self):
        for changed in ({'renderer': 'vulkan'}, {'renderer': 'default'}, {'debug_logging': True}, {'auto_continue': True}):
            with self.subTest(settings=changed):
                self.assertNotIn(PORT, tlg_run.build_env({**tlg_run.DEFAULT_SETTINGS, **changed}))

    def test_the_benchmark_sets_no_port(self):
        self.assertNotIn(PORT, tlg_run.build_env(dict(tlg_run.DEFAULT_SETTINGS), benchmark.BENCH_ENV))

    def test_a_port_set_outside_is_kept(self):
        for fallback in ('0', '1'):   # 1: the restart in the Classic Engine
            for value in ('7777', '8790', '0'):
                with self.subTest(value=value, fallback=fallback):
                    os.environ.update({PORT: value, 'TLG_ARICO_FALLBACK': fallback})
                    self.assertEqual(tlg_run.build_env(dict(tlg_run.DEFAULT_SETTINGS))[PORT], value)


if __name__ == '__main__':
    unittest.main()
