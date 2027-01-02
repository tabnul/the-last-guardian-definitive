# SPDX-License-Identifier: GPL-2.0-or-later
"""The classic (Tk) launcher must build its window. A real display is needed; the test is skipped
without one (CI has none), so run it by hand after touching launcher/tlg_launcher.py or launcher/tlg_run.py (the Qt launcher
work moved the data folder behind tlg_run.user_dir(); the Tk window still reads tlg_run.USER_DIR)."""
import os
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / 'launcher'))
import paths  # noqa: E402,F401  (a throwaway launcher settings folder)


class TkLauncherBuilds(unittest.TestCase):
    def test_window_builds_and_updates(self):
        try:
            import tkinter as tk
            root = tk.Tk()
        except Exception as error:   # no tkinter or no display
            self.skipTest(f'no Tk display: {error}')
        try:
            import tlg_launcher
            app = tlg_launcher.Launcher(root)
            root.update_idletasks()
            root.update()
            self.assertTrue(hasattr(app, 'play_button'))
            app.refresh_language_choices()    # also safe when called again after the build
            app.refresh_status()
        finally:
            root.destroy()

    def test_quality_is_free_and_anti_aliasing_greyed_with_an_upscaler(self):
        try:
            import tkinter as tk
            root = tk.Tk()
        except Exception as error:
            self.skipTest(f'no Tk display: {error}')
        try:
            from tlg_launcher import Launcher, METHODS
            app = Launcher(root)
            root.update_idletasks()
            self.assertNotIn('renderer', app.combo_boxes)   # one engine: no engine row
            self.assertFalse(app.method_box.instate(['disabled']))
            app.method_box.current([value for _, value in METHODS].index('fsr4'))
            app.method_box.event_generate('<<ComboboxSelected>>')
            root.update()
            self.assertFalse(app.quality_box.instate(['disabled']))   # quality: free once a method is picked
            self.assertTrue(app.aa_box.instate(['disabled']))         # anti-aliasing: the upscaler's own
        finally:
            root.destroy()

    def test_custom_resolution_is_typed_and_kept(self):
        """Public issue 234: Custom opens a field; every usable size typed there is stored, an unusable one is not."""
        try:
            import tkinter as tk
            root = tk.Tk()
        except Exception as error:
            self.skipTest(f'no Tk display: {error}')
        try:
            import tlg_run
            from tkinter import ttk
            from tlg_launcher import Launcher
            app = Launcher(root)
            parent = ttk.Frame(root)
            app.build_resolution(parent, 0)
            cell = parent.grid_slaves(row=0, column=1)[0]
            box = next(w for w in cell.winfo_children() if isinstance(w, ttk.Combobox))
            own = next(w for w in cell.winfo_children() if isinstance(w, ttk.Frame))
            entry = next(w for w in own.winfo_children() if w.winfo_class() == 'TEntry')
            box.current(len(tlg_run.RESOLUTIONS))
            box.event_generate('<<ComboboxSelected>>')
            root.update()
            self.assertEqual(own.winfo_manager(), 'grid')
            entry.delete(0, 'end')
            entry.insert(0, '2048 x 1536')
            self.assertEqual(tlg_run.load_settings()['resolution'], '2048x1536')
            entry.delete(0, 'end')
            entry.insert(0, 'abc')
            self.assertEqual(tlg_run.load_settings()['resolution'], '2048x1536')
            box.current(0)
            box.event_generate('<<ComboboxSelected>>')
            root.update()
            self.assertEqual(own.winfo_manager(), '')
            self.assertEqual(tlg_run.load_settings()['resolution'], tlg_run.RESOLUTIONS[0])
        finally:
            root.destroy()

    def test_auto_continue_reaches_the_game(self):
        import tlg_run
        settings = {**tlg_run.DEFAULT_SETTINGS, 'auto_continue': True}
        saved = os.environ.pop('TLG_AUTO_START', None)
        try:
            self.assertEqual(tlg_run.build_env(settings).get('TLG_AUTO_START'), '1')
            self.assertNotIn('TLG_AUTO_START', tlg_run.build_env({**settings, 'auto_continue': False}))
        finally:
            if saved is not None:
                os.environ['TLG_AUTO_START'] = saved

    def test_fast_loading_reaches_the_game(self):
        import tlg_run
        saved = os.environ.pop('TLG_FAST_LOADING', None)
        try:
            self.assertFalse(tlg_run.DEFAULT_SETTINGS['fast_loading'])   # off = the game's own loading screen
            self.assertNotIn('TLG_FAST_LOADING', tlg_run.build_env(dict(tlg_run.DEFAULT_SETTINGS)))
            env = tlg_run.build_env({**tlg_run.DEFAULT_SETTINGS, 'fast_loading': True})
            self.assertEqual(env.get('TLG_FAST_LOADING'), '1')
        finally:
            if saved is not None:
                os.environ['TLG_FAST_LOADING'] = saved


if __name__ == '__main__':
    unittest.main()
