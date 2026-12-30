# SPDX-License-Identifier: GPL-2.0-or-later
"""The trophy key survives a new version in a new folder, and the key box takes a paste (issue #205)."""
import os
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / 'launcher'))
import paths  # noqa: E402,F401  (a throwaway launcher settings folder)
import tlg_run  # noqa: E402

KEY = '0123456789ABCDEF' * 2


class Kept(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        env = mock.patch.dict(os.environ, {'APPDATA': str(self.root / 'config'),
                                           'XDG_CONFIG_HOME': str(self.root / 'config')})
        env.start()
        self.addCleanup(env.stop)

    def version(self, name):
        """The launcher of the version in this folder starts: its tlg.ini."""
        os.environ['TLG_USER_DIR'] = str(self.root / name)
        (self.root / name).mkdir(exist_ok=True)
        return self.root / name / 'tlg.ini'

    def key(self, ini):
        return tlg_run.read_ini(ini).get('trophy_key', '')

    def test_new_folder_gets_the_key(self):
        tlg_run.update_ini(self.version('old'), {'trophy_key': KEY})
        tlg_run.load_settings()
        new = self.version('new')
        tlg_run.load_settings()
        self.assertEqual(self.key(new), KEY)
        started = self.version('started')   # the game already wrote its file, with an empty key
        tlg_run.update_ini(started, {'trophy_key': '', 'vsync': 1})
        tlg_run.load_settings()
        self.assertEqual(self.key(started), KEY)
        self.assertEqual(tlg_run.read_ini(started)['vsync'], '1')

    def test_no_key_writes_nothing(self):
        ini = self.version('fresh')
        self.assertEqual(tlg_run.load_settings()['trophy_key'], '')
        self.assertFalse(ini.exists())

    def test_box_pastes_saves_and_removes(self):
        try:
            import tkinter as tk
            from tkinter import ttk
            root = tk.Tk()
        except Exception as error:
            self.skipTest(f'no Tk display: {error}')
        try:
            import tlg_launcher
            ini = self.version('box')
            app = tlg_launcher.Launcher(root)
            frame = ttk.Frame(root)
            app.build_trophy_key(frame)
            box = frame.winfo_children()[0]
            entry = next(w for w in box.winfo_children() if w.winfo_class() == 'TEntry')
            button = {w.cget('text'): w for w in box.winfo_children() if w.winfo_class() == 'TButton'}
            with mock.patch.object(root, 'clipboard_get', return_value=f' {KEY}\n'):
                entry.event_generate('<<Paste>>')
                self.assertEqual(entry.get(), KEY)
                entry.delete(0, 'end')
                button[app.t('trophy_key_paste')].invoke()
                self.assertEqual(entry.get(), KEY)
                button[app.t('trophy_key_paste')].invoke()   # replaces, never doubles
                self.assertEqual(entry.get(), KEY)
            with mock.patch.object(tlg_launcher.trophy_key, 'check', return_value=('ok', 1)):
                button[app.t('trophy_key_save')].invoke()
            self.assertEqual((self.key(ini), tlg_run.load_settings()['trophy_key']), (KEY, KEY))
            entry.delete(0, 'end')
            button[app.t('trophy_key_save')].invoke()
            self.assertEqual((tlg_run.load_settings()['trophy_key'], self.key(ini)), ('', ''))
        finally:
            root.destroy()


if __name__ == '__main__':
    unittest.main()
