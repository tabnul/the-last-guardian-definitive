# SPDX-License-Identifier: GPL-2.0-or-later
"""Where the launcher finds libSceNgs2.sprx (issue 359): the folder of Settings, else the install's own system_lib
folder. A settings.json of an older install in another folder keeps that install's path; the module in the new
install's system_lib must still be found. Empty stand-in files only, never the console module."""
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

from paths import ROOT
sys.path.insert(0, str(ROOT / 'launcher'))
import tlg_run  # noqa: E402


class Ngs2ModuleTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        base = Path(self.tmp.name)
        self.install_lib = base / 'new-install' / 'system_lib'
        self.old_lib = base / 'old-install' / 'system_lib'     # never made: the old install was deleted
        self.other_lib = base / 'my-modules'
        self.install_lib.mkdir(parents=True)
        self.other_lib.mkdir()
        defaults = dict(tlg_run.DEFAULT_SETTINGS, system_lib_dir=str(self.install_lib))
        patcher = mock.patch.object(tlg_run, 'DEFAULT_SETTINGS', defaults)
        patcher.start()
        self.addCleanup(patcher.stop)
        self.addCleanup(self.tmp.cleanup)

    def put(self, folder):
        (folder / 'libSceNgs2.sprx').write_bytes(b'stand-in')
        return folder / 'libSceNgs2.sprx'

    def test_old_install_path_falls_back_to_this_install(self):
        found = self.put(self.install_lib)
        self.assertEqual(tlg_run.ngs2_module({'system_lib_dir': str(self.old_lib)}), found)

    def test_chosen_folder_wins(self):
        self.put(self.install_lib)
        chosen = self.put(self.other_lib)
        self.assertEqual(tlg_run.ngs2_module({'system_lib_dir': str(self.other_lib)}), chosen)

    def test_native_audio_off_and_missing_everywhere(self):
        self.put(self.install_lib)
        self.assertIsNone(tlg_run.ngs2_module({'system_lib_dir': str(self.install_lib), 'native_audio': False}))
        (self.install_lib / 'libSceNgs2.sprx').unlink()
        self.assertIsNone(tlg_run.ngs2_module({'system_lib_dir': str(self.old_lib)}))
        self.assertIsNone(tlg_run.ngs2_module({'system_lib_dir': ''}))

    def test_chosen_folder_without_the_file_falls_back(self):
        found = self.put(self.install_lib)
        self.assertEqual(tlg_run.ngs2_module({'system_lib_dir': str(self.other_lib)}), found)

    def test_stored_folder_is_never_rewritten(self):
        self.put(self.install_lib)
        saved = Path(self.tmp.name) / 'settings.json'
        saved.write_text('{"system_lib_dir": "%s"}' % self.old_lib.as_posix(), encoding='utf-8')
        with mock.patch.object(tlg_run, 'config_path', return_value=saved):
            tlg_run.save_settings(tlg_run.load_settings())
            self.assertEqual(Path(tlg_run.load_settings()['system_lib_dir']), self.old_lib)

if __name__ == '__main__':
    unittest.main()
