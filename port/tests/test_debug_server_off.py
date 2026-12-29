# SPDX-License-Identifier: GPL-2.0-or-later
"""The game's debug server (TLG_DEBUG_SERVER_PORT) is off when the launcher starts the game, and on only when the switch is set outside.
The counter files and the crash folder do not wait for it (what they write: test_counter_files.cpp)."""
import os
import re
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
        os.environ.pop(PORT, None)

    def test_a_normal_start_sets_no_port(self):
        for changed in ({}, {'debug_logging': True}, {'auto_continue': True}):
            with self.subTest(settings=changed):
                self.assertNotIn(PORT, tlg_run.build_env({**tlg_run.DEFAULT_SETTINGS, **changed}))

    def test_the_benchmark_sets_no_port(self):
        self.assertNotIn(PORT, tlg_run.build_env(dict(tlg_run.DEFAULT_SETTINGS), benchmark.BENCH_ENV))

    def test_a_port_set_outside_is_kept(self):
        for value in ('7777', '8790', '0'):
            with self.subTest(value=value):
                os.environ[PORT] = value
                self.assertEqual(tlg_run.build_env(dict(tlg_run.DEFAULT_SETTINGS))[PORT], value)


class FilesWithoutTheServer(unittest.TestCase):
    def test_the_game_starts_the_files_whatever_the_port_is(self):
        source = (ROOT / 'app/tlggpu.cpp').read_text(encoding='utf-8')
        start = source[source.index('int tlggpu_init('):]
        # at the first level of the function, so under no condition, and before the server
        files = re.search(r'^    Core::DebugServer::StartFiles\(\);', start, re.M)
        self.assertIsNotNone(files)
        self.assertLess(files.start(), start.index(PORT))


if __name__ == '__main__':
    unittest.main()
