# SPDX-License-Identifier: GPL-2.0-or-later
"""tools/startup-check without the game: the settings table is complete, and the checks fail on the logs they exist for."""
import argparse
import json
import os
import re
import shutil
import sys
import tempfile
import time
import unittest
from pathlib import Path
from unittest import mock

from paths import ROOT

sys.path.insert(0, str(ROOT / 'tools' / 'startup-check'))
sys.path.insert(0, str(ROOT / 'launcher'))
import startup_asserts as asserts  # noqa: E402
import startup_check as runner  # noqa: E402
import startup_game as game  # noqa: E402
import startup_table as table  # noqa: E402
import tlg_run  # noqa: E402

PICTURE = 'Picture: 3840x1600 on screen, rendered at 2560x1066; anti-aliasing dlss Quality; frame generation off; new engine'
GOOD = ['guest hooks: 412 installed, 0 failed (12 off)', 'Re-init lock: ready', 'Bind guard: ready (fix)', 'Renderer: engine-to-Vulkan backend (Arico Engine)', PICTURE, 'GPU memory: 1 MB', 'RAM stats: 1 MB',
        'CPU stats: 1 %', 'Frame stats: 60.0 FPS, worst frame 17.1 ms (x); new engine', '[Render] dark frame monitor on (TLG_DARK_FRAMES=1)',
        'Quit: requested (window)', 'Lua: quit: config saved true, perpetual saved true']

NOT_IN_FRONT = 'not in front: Windows keeps another window before the game'


def failing(checks):
    return {c['check'] for c in checks if not c['ok']}


class Table(unittest.TestCase):
    def test_every_line_once(self):
        self.assertEqual(sorted(line['n'] for line in table.LINES), list(range(1, 65)))

    def test_short_set(self):
        self.assertEqual({line['n'] for line in table.LINES if line['short']}, set(table.SHORT))
        self.assertTrue(all(table.by_number()[n]['how'] == 'auto' for n in table.SHORT))

    def test_a_line_runs_or_says_why_not(self):
        for line in table.LINES:
            with self.subTest(line['n']):
                self.assertIn(line['how'], ('auto', 'static', 'owner'))
                self.assertTrue(line['runs'] if line['how'] == 'auto' else line['why'])
                if line['how'] == 'static':
                    self.assertIn(line['static'], runner.STATIC)

    def test_wants_are_well_formed(self):
        for line in table.LINES:
            for run in line.get('runs', ()):
                for want in (run['want'], *(s['want'] for s in run['steps'])):
                    with self.subTest(line['n']):
                        self.assertLessEqual(set(want), {'picture', 'lines', 'not_lines', 'counters', 'fps'})
                        self.assertLessEqual(set(want.get('picture', ())), {'screen', 'render', 'aa', 'fg'})
                        for pattern in (*want.get('lines', ()), *want.get('not_lines', ())):
                            re.compile(pattern)
                        self.assertTrue(all(op in ('==', '>', 'same as', 'still', 'grows') for _, op, _ in want.get('counters', ())))
                for s in run['steps']:
                    self.assertEqual(sum(k in s for k in ('ini', 'lua', 'jump')), 1)

    def test_a_line_cannot_unmute(self):
        for line in table.LINES:
            for run in line.get('runs', ()):
                self.assertFalse(any('audio_mute' in (run['ini'], *(s.get('ini', ()) for s in run['steps']))[i] for i in range(1 + len(run['steps']))))

    def test_the_lines_that_upscale(self):
        self.assertEqual({line['n'] for line in table.LINES for run in line.get('runs', ()) if table.upscales(run)},
                         {2, 3, 5, 7, 9, 14, 17, 20, 25, 26, 28})

    def test_render_sizes(self):
        self.assertEqual((table.size(3840, 1600, 1), table.size(3840, 1600, 4), table.size(1280, 800, 0)), ('2560x1066', '1280x534', '1280x800'))
        for preset in (1, 2, 3, 4):
            for w, h in ((3840, 1600), (2560, 1440), (1920, 1200)):
                self.assertEqual(table.size(w, h, preset), tlg_run.render_resolution(f'{w}x{h}', preset))

    def test_every_run_is_at_this_pcs_own_size(self):
        native = game.native_size()
        self.assertEqual((f'{table.W}x{table.H}', game.BASE_SETTINGS['resolution'], game.BASE_SETTINGS['display_mode']), (native, native, 'Fullscreen'))
        other = {line['n'] for line in table.LINES for run in line.get('runs', ()) if table.other_size(run)}
        self.assertEqual(other, {28, 29, 30, 31, 33})          # held back unless --other-sizes
        for line in table.LINES:
            for run in line.get('runs', ()):
                if line['n'] not in other:
                    screen, render = table.sizes(run)
                    self.assertEqual((line['n'], screen, render != native), (line['n'], native, table.upscales(run)))

    def test_the_size_is_the_picture_gates(self):
        with mock.patch.dict(os.environ, {'GATE_SIZE': '1920x1080'}):
            self.assertEqual(game.native_size(), '1920x1080')

    def test_scenes_are_known(self):
        for point in (table.GARDEN, table.TAIL_PINCH):
            self.assertTrue(game.scene_point(*point))
        self.assertIn('STAGE', game.warp_lua()['WARP_LUA'])
        self.assertTrue(callable(game.shot_windows(set)['win_picture']))


class Checks(unittest.TestCase):
    def every(self, lines, code=0, steady=()):
        return failing(asserts.check_every_run(lines, steady, code, 412))

    def test_a_good_log_passes(self):
        self.assertEqual(self.every(GOOD), set())

    def test_each_break_is_seen(self):
        swap = lambda old, new: [line.replace(old, new) for line in GOOD]  # noqa: E731
        self.assertEqual(self.every(swap(' 0 failed', ' 3 failed')), {'hooks', 'no fault words'})
        self.assertEqual(self.every(swap('412 installed', '411 installed')), {'hooks'})
        self.assertEqual(self.every([line for line in GOOD if 'Re-init' not in line]), {'guards'})
        self.assertEqual(self.every(swap('(fix)', '(log only)')), {'guards'})
        for line in ('Trico guard: unavailable (code signature mismatch)', 'Async guard: pool lookup at 0x1 left out (code signature mismatch)'):
            self.assertEqual(self.every(GOOD + [line]), {'guards'})
        self.assertEqual(self.every(swap('; new engine', '')), {'engine is Arico'})
        self.assertEqual(self.every([line for line in GOOD if not line.startswith('RAM')]), {'stat lines'})
        self.assertEqual(self.every([line for line in GOOD if 'monitor' not in line]), {'no dark or bright frames'})
        self.assertEqual(self.every(GOOD, steady=['[Render] bright frame 1: monitor frame 5 (one frame), brightness 9.0']), {'no dark or bright frames'})
        self.assertEqual(self.every(GOOD, steady=['blocking overlay started']), {'no reload while standing still'})
        self.assertEqual(self.every(GOOD, code=None), {'clean quit'})
        self.assertEqual(self.every(GOOD + ['Quit: the game did not finish in 10 s, closing']), {'clean quit'})

    def test_fault_words(self):
        for line in ('vkb aa: upscale inputs unusable (x)', 'FSR 3.1 dispatch rejected (0x1)', 'the picture could not be made', 'Lua: fun error: x', 'Fault: exception'):
            self.assertEqual(asserts.bad_lines([line]), [line])
        self.assertEqual(asserts.bad_lines(['guest hooks: 4 installed, 0 failed', 'x: 3 done, failed=0', 'nothing wrong']), [])
        self.assertEqual(asserts.bad_lines(['known failed text'], [r'^known']), [])

    def test_picture_line(self):
        self.assertTrue(asserts.check_picture(GOOD, table.picture('dlss', 1))['ok'])
        for want in (table.picture('dlss', 0), table.picture('fsr4', 1), table.picture('dlss', 1, 'DLSS')):
            self.assertFalse(asserts.check_picture(GOOD, want)['ok'])
        self.assertFalse(asserts.check_picture([], {})['ok'])

    def test_a_wrong_size_fails(self):
        self.assertTrue(asserts.check_sizes(GOOD, '3840x1600', '2560x1066')['ok'])
        small = PICTURE.replace('3840x1600', '2560x1440')
        for lines in ([small], GOOD + [small], []):
            self.assertFalse(asserts.check_sizes(lines, '3840x1600', '2560x1066')['ok'])
        self.assertFalse(asserts.check_sizes(GOOD, '3840x1600', '3840x1600')['ok'])
        self.assertFalse(asserts.check_picture([small], table.picture('dlss', 1))['ok'])

    def test_counters(self):
        tree = {'level3': [{'aa': {'upscale': {'unusable': 0, 'runs': 9}}}]}
        self.assertTrue(asserts.check_counter(tree, 'upscale.unusable', '==', 0)['ok'])
        self.assertTrue(asserts.check_counter(tree, 'upscale.runs', '>', 0)['ok'])
        self.assertFalse(asserts.check_counter(tree, 'upscale.gone', '==', 0)['ok'])        # a counter that vanished is no zero
        self.assertFalse(asserts.check_counter({}, 'upscale.unusable', '==', 0)['ok'])
        self.assertTrue(asserts.check_counter({'refused': {'a': 0, 'b': 0}}, 'refused', '==', 0)['ok'])
        self.assertFalse(asserts.check_counter({'refused': {'a': 0, 'b': 1}}, 'refused', '==', 0)['ok'])
        for was, still, grows in ((5, True, False), (4, False, True), (None, False, False)):
            before = {} if was is None else {'n': was}
            self.assertEqual([asserts.check_counter({'n': 5}, 'n', op, None, before)['ok'] for op in ('still', 'grows')], [still, grows])

    def test_fps(self):
        self.assertTrue(asserts.check_fps(['Frame stats: 119.0 FPS'], 120)['ok'])
        self.assertFalse(asserts.check_fps(['Frame stats: 60.0 FPS'], 30)['ok'])
        self.assertFalse(asserts.check_fps([], 30)['ok'])

    def test_mute(self):
        self.assertTrue(asserts.check_mute(True, {'audio_mute': '1'}, [0.0, None], 'x')['ok'])
        for own, ini, peaks in ((False, {'audio_mute': '1'}, [0.0]), (True, {}, [0.0]), (True, {'audio_mute': '1'}, [0.0, 0.01])):
            self.assertFalse(asserts.check_mute(own, ini, peaks, 'x')['ok'])

    def test_known_fault(self):
        fault = {'check': 'picture', 'detail': 'got fsr411', 'text': 'known'}
        hit, other = asserts.check('picture', False, 'aa: got fsr411'), asserts.check('hooks', False)
        self.assertEqual(asserts.judge([hit], [fault]), 'known fault')
        self.assertEqual(asserts.judge([dict(hit), other], [fault]), 'fail')
        self.assertEqual(asserts.judge([asserts.check('picture', True)], [fault]), 'fail')   # healed: the mark must go
        self.assertEqual(asserts.judge([asserts.check('picture', True)]), 'pass')

    def test_a_window_before_the_game_is_no_fault_and_no_pass(self):
        covered, broken = asserts.check('start: picture', False, NOT_IN_FRONT + ', brightness None'), asserts.check('hooks', False)
        self.assertEqual(asserts.judge([covered]), 'not judged')
        self.assertEqual(asserts.judge([covered, broken]), 'fail')
        self.assertEqual(asserts.judge([asserts.check('scene', False, NOT_IN_FRONT), asserts.check('stat lines', False)]), 'not judged')
        self.assertEqual(runner.exit_code([{'verdict': 'not judged'}]), 1)

    def test_exit_code(self):
        def code(*verdicts, known_ok=False):
            return runner.exit_code([{'verdict': v} for v in verdicts], known_ok)
        self.assertEqual((code('pass', 'owner'), code('pass', 'fail'), code('known fault'), code('known fault', known_ok=True), code('owner'), code(), code('pass', 'held back'), code('held back')),
                         (0, 1, 1, 0, 1, 1, 0, 1))


class Private(unittest.TestCase):
    def test_a_run_is_muted_and_leaves_the_players_files(self):
        with tempfile.TemporaryDirectory() as t:
            data, config = Path(t) / 'data', Path(t) / 'config'
            game.write_private(data, config, {'game_dir': 'G:/game'}, {'frame_rate': '30'}, {**game.BASE_INI, 'audio_mute': '0'})
            self.assertEqual(game.read_ini(data / 'tlg.ini')['audio_mute'], '1')
            settings = json.loads((config / 'tlg-launcher' / 'settings.json').read_text(encoding='utf-8'))
            self.assertEqual((settings['game_dir'], settings['frame_rate'], settings['display_mode']),
                             ('G:/game', '30', 'Fullscreen'))
            self.assertTrue(any((data / 'savedata' / '1' / game.SAVE_NAME).iterdir()))


class Scripted(game.Game):
    """A game whose log writes its next line each time it is read."""

    def __init__(self, *lines):
        self.coming, self.seen, self.started = list(lines), [], 0

    def poll(self):
        self.seen += [(0, self.coming.pop(0))] if self.coming else []
        return self.seen

    def alive(self):
        return True

    def front(self):
        return ''

    def run_lua(self, text):
        pass


class Base(unittest.TestCase):
    def test_only_the_engine_of_that_commit_counts_as_the_base(self):
        with tempfile.TemporaryDirectory() as folder:
            old, new = Path(folder, 'old.cpp'), Path(folder, 'new.cpp')
            for path, when in ((old, 100), (new, 300)):
                path.write_text('')
                os.utime(path, (when, when))
            self.assertIsNone(runner.not_the_base(200, [], []))
            self.assertIsNone(runner.not_the_base(200, [str(new)], [new]))
            self.assertIn('a source of that commit', runner.not_the_base(200, [str(new)], []))
            self.assertIn('may be in it', runner.not_the_base(200, [], [old]))
            self.assertIn('may be in it', runner.not_the_base(200, [], [Path(folder, 'deleted.cpp')]))


@mock.patch.object(game.time, 'sleep', lambda _: None)
class Enter(unittest.TestCase):
    LOADED = ('opA_010 titleScreen', 'Lua: warp retarget', 'blocking overlay started', 'blocking overlay ended')

    def enter(self, *after):
        g = Scripted(*self.LOADED, *after)
        with mock.patch.object(game, 'LANDED_S', 0.2):
            return g.enter(*table.GARDEN, 5, 5)

    def test_the_scene_name_written_after_the_load_is_waited_for(self):
        stage = table.GARDEN[0]
        scene = f'Lua: mission {stage} {game.scene_point(*table.GARDEN)}'
        self.assertEqual(self.enter('x', 'Lua: mission _Worker GuideSystem', f'Lua: mission {stage} sub_a', scene)[1], None)
        self.assertIn('landed in s09_Other a', self.enter('Lua: mission s09_Other a', scene)[1])

    def test_the_title_is_known_when_its_own_line_is_garbled(self):
        """Two writers sometimes mix their text in the log (run-20261227-132355.log)."""
        g = Scripted('Exit row: shown in the start menu', 'opA_010 GPtitleU [RendScreen', *self.LOADED[1:], 'Lua: mission s09_Other a')
        self.assertIn('landed in s09_Other a', g.enter(*table.GARDEN, 0.2, 5)[1])

    def test_no_scene_name_ends_the_wait(self):
        self.assertIn('landed in None', self.enter()[1])


class Family(unittest.TestCase):
    def test_the_short_start_before_the_game_is_not_kept(self):
        """The launcher runs the same program for a moment (--cpu-features) before the game."""
        g = Scripted()
        g.pid, g.launcher, alive = None, mock.Mock(pid=10), {12}
        with mock.patch.object(game, 'processes', lambda: [(10, 1, 'python.exe'), *((pid, 10, 'tlg-probe.exe') for pid in alive)]), \
                mock.patch.object(game, 'process_path', lambda pid: str(game.PROBE) if pid in alive else None):
            self.assertEqual(g.pids(), {12})
            alive.clear()
            self.assertEqual((g.pids(), g.pid), (set(), 12))
            alive.add(13)
            self.assertEqual((g.pids(), g.pid), ({13}, 13))
            alive.clear()
            self.assertEqual((g.pids(), g.find()), (set(), 13))     # after the end the game's own process stays known

    def test_the_game_is_found_behind_a_python_stub(self):
        table_ = [(10, 1, 'python.exe'), (11, 10, 'python.exe'), (12, 11, 'tlg-probe.exe'), (20, 1, 'python.exe'), (21, 20, 'tlg-probe.exe')]
        self.assertEqual(game.family(10, table_), {10, 11, 12})


@unittest.skipUnless(sys.platform == 'win32', 'Windows processes')
class AlwaysClosed(unittest.TestCase):
    """A stand-in for launcher and game: python starts a copy of ping.exe named tlg-probe.exe, two levels down like the real one."""

    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        folder = Path(self.temp.name).resolve()
        program = folder / 'tlg-probe.exe'
        shutil.copy2(Path(os.environ['SystemRoot']) / 'System32' / 'ping.exe', program)
        script = f"import subprocess; print('(log: {(folder / 'x.log').as_posix()})', flush=True); subprocess.run([r'{program}', '-n', '120', '127.0.0.1'])"
        for name, value in (('COMMAND', (sys.executable, '-c', script)), ('PROGRAM', program)):
            patch = mock.patch.object(game.Game, name, value)
            patch.start()
            self.addCleanup(patch.stop)
        patch = mock.patch.object(game, 'game_pids', lambda: [])
        patch.start()
        self.addCleanup(patch.stop)
        self.folder, self.program = folder, program

    def running(self):
        return [pid for pid, _, name in game.processes() if name == 'tlg-probe.exe' and (game.process_path(pid) or '').lower() == str(self.program).lower()]

    def start(self):
        g = game.Game(self.folder, self.folder, self.folder, {})
        end = time.monotonic() + 20
        while not g.find() and time.monotonic() < end:
            time.sleep(0.1)
        self.assertEqual(self.running(), [g.pid])
        return g

    def test_an_error_closes_the_game_before_the_lock_goes_back(self):
        lock = self.folder / 'lock'
        for error in (RuntimeError, KeyboardInterrupt):
            with self.subTest(error.__name__), self.assertRaises(error), game.GameLock(lock, 'a', 0, lambda _: None):
                try:
                    with self.start() as g:
                        raise error
                finally:
                    self.assertEqual((self.running(), g.alive(), lock.exists()), ([], False, True))
            self.assertFalse(lock.exists())

    def test_a_run_that_fails_leaves_nothing(self):
        """The whole way of a table line, with a game that never opens a window or a log."""
        args = argparse.Namespace(lock=self.folder / 'lock', lock_wait=0, steady=1)
        proof = {'mtime': 1, 'built': 'x'}
        for how in ('no window', 'an error'):
            broken = mock.Mock(return_value=(None, 'no window')) if how == 'no window' else mock.Mock(side_effect=OSError('x'))
            with self.subTest(how), mock.patch.object(runner, 'build_proof', lambda: (proof, None)), mock.patch.object(runner, 'say', lambda _: None), \
                    mock.patch.object(runner.traceback, 'print_exc'), mock.patch.object(game.Game, 'enter', broken):
                result = runner.do_line(table.by_number()[1], args, self.folder / how, self.folder / how / 'run', {}, dict(proof))
            self.assertEqual((result[0]['verdict'], self.running(), args.lock.exists()), ('fail', [], False))

    def test_a_game_that_cannot_be_closed_keeps_the_lock(self):
        lock = self.folder / 'lock'
        with self.assertRaises(game.StillRunning), game.GameLock(lock, 'a', 0, lambda _: None):
            raise game.StillRunning('x')
        self.assertTrue(lock.exists())


@unittest.skipUnless(sys.platform == 'win32', 'the lock looks at Windows processes')
class Lock(unittest.TestCase):
    def setUp(self):
        self.pids, game.game_pids = game.game_pids, lambda: []

    def tearDown(self):
        game.game_pids = self.pids

    def test_held_then_free(self):
        with tempfile.TemporaryDirectory() as t:
            path = Path(t) / 'lock'
            with game.GameLock(path, 'a', 0, lambda _: None):
                self.assertIn('a', (path / 'owner.txt').read_text())
                with self.assertRaises(TimeoutError), game.GameLock(path, 'b', 0, lambda _: None):
                    pass
                self.assertTrue(path.exists())      # the one that did not get it must not remove it
            self.assertFalse(path.exists())

    def test_only_an_old_lock_is_taken_over(self):
        with tempfile.TemporaryDirectory() as t:
            path = Path(t) / 'lock'
            path.mkdir()
            old = time.time() - game.STALE_LOCK_S - 60
            os.utime(path, (old, old))
            with game.GameLock(path, 'a', 5, lambda _: None):
                self.assertTrue((path / 'owner.txt').exists())


if __name__ == '__main__':
    unittest.main()
