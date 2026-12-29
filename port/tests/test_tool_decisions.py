# SPDX-License-Identifier: GPL-2.0-or-later
"""The owner's decisions about the tools (first of all the picture tool, tools/vkb-sweep), one test each. A test that fails here means the tool was changed
against a decision: ask the owner first, then change the tool and the test together. No game is started: the scripts are loaded with
a made-up install folder, and every step that would start something is replaced."""
import argparse
import ast
import contextlib
import importlib.util
import io
import itertools
import json
import os
import re
import subprocess
import sys
import tempfile
import time
import types
import unittest
from pathlib import Path
from unittest import mock

import paths

TOOLS = paths.ROOT / 'tools'
SWEEP = TOOLS / 'vkb-sweep'
SKY, DARK = ('s07_Alone', 'AL_a01_SkyAthletics_01'), ('s07_Alone', 'AL_d01_DarkPlace_01')
DOOR = ('s02_TricosCave', 's02_07_Destroy_Door_001')


class ToolDecisions(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.tmp = Path(tmp.name)
        self.install = self.tmp / 'install'
        (self.install / 'out' / 'logs').mkdir(parents=True)
        (self.install / 'Play The Last Guardian.exe').write_bytes(b'')
        # nothing in this file may start a program, whatever a changed script does
        for name in ('Popen', 'run'):
            patch = mock.patch.object(subprocess, name, side_effect=AssertionError('a test tried to start a program'))
            patch.start()
            self.addCleanup(patch.stop)

    def load(self, name, **env):
        """A fresh copy of a script, loaded with only these SHOT_ and GATE_ settings. Empty stand-ins take the place of
        numpy and Pillow, which not every PC has: nothing tested here calculates with pictures."""
        clean = {k: v for k, v in os.environ.items() if not k.startswith(('SHOT_', 'GATE_'))}
        clean.update({'SHOT_INSTALL': str(self.install)} if name == 'shot' else {'GATE_HOME': str(self.tmp / 'gate')}, **env)
        spec = importlib.util.spec_from_file_location(f'decision_{name}', SWEEP / f'{name}.py')
        module = importlib.util.module_from_spec(spec)
        with mock.patch.dict(sys.modules), mock.patch.object(sys, 'path', [str(SWEEP), *sys.path]), \
                mock.patch.dict(os.environ, clean, clear=True):
            sys.modules['numpy'], sys.modules['PIL'] = types.ModuleType('numpy'), types.ModuleType('PIL')
            sys.modules['PIL'].Image = sys.modules['PIL'].ImageDraw = None
            spec.loader.exec_module(module)
        return module

    def refusal(self, call, *args):
        """What the script says when it stops; fails when it does not stop."""
        said = io.StringIO()
        with contextlib.redirect_stdout(said), self.assertRaises(SystemExit) as end:
            call(*args)
        self.assertNotIn(end.exception.code, (None, 0))
        return f'{said.getvalue()}{end.exception.code}'

    def shot_main(self, **env):
        shot = self.load('shot', **env)
        shot.gone = lambda *a, **k: False     # "the game is running": the end of the road if a setting is not refused
        with mock.patch.object(sys, 'argv', ['shot.py', str(self.tmp / 'pictures'), *DARK, '1', '1']):
            return self.refusal(shot.main)

    # --- the freeze ---------------------------------------------------------------------------------------------------

    def test_photo_freezes_with_the_games_own_pause(self):
        """2026-12-08: the photo stands still through the game's own pause, as in the game's photo mode, not through a game speed
        near zero (that breaks the water)."""
        shot = self.load('shot')
        self.assertEqual(shot.FREEZE_MODE, 'pause')
        self.assertIn("luaCommand('trico pause')", shot.STEPS['freeze'])
        for name, text in vars(shot).items():
            if isinstance(text, str) and name != '__doc__':
                self.assertNotIn('SetGameSpeed', text, f'{name} changes the game speed in a normal run')
        self.assertNotIn('SetGameSpeed', ''.join(shot.STEPS.values()))

    def test_near_zero_game_speed_only_when_asked_for(self):
        """2026-12-08: game speed 0.001 stays for measurements only, behind SHOT_FREEZE=speed, and stands in one place."""
        self.assertIn('MS.SetGameSpeed(0.001', self.load('shot', SHOT_FREEZE='speed').STEPS['freeze'])
        found = [(path.name, node.value) for path in sorted(SWEEP.glob('*.py')) for node in ast.walk(ast.parse(path.read_text('utf-8')))
                 if isinstance(node, ast.Constant) and isinstance(node.value, str) and 'SetGameSpeed(' in node.value]
        self.assertEqual(found, [('shot.py', '  MS.SetGameSpeed(0.001, 0)')])

    def test_near_zero_game_speed_with_the_games_own_step(self):
        """2026-12-29 (issue 409): speed 0.001 stands the world still only with the game's own step; the continuous step of
        unlocked mode lets it creep and puts the torch flames out. The pause needs nothing; a NAME=VALUE still wins."""
        speed = self.load('shot', SHOT_FREEZE='speed')
        self.assertEqual(speed.freeze_env({'TLG_VKB': '1'}), {'TLG_GAME_STEP': 'game', 'TLG_VKB': '1'})
        self.assertEqual(speed.freeze_env({'TLG_GAME_STEP': 'raw'}), {'TLG_GAME_STEP': 'raw'})
        self.assertEqual(self.load('shot').freeze_env({'TLG_VKB': '1'}), {'TLG_VKB': '1'})

    def test_other_freeze_settings_are_refused(self):
        """2026-12-08: a mistyped SHOT_FREEZE stops the tool, it never quietly gives a photo of a moving game."""
        for value in ('slow', '', 'Pause'):
            self.assertIn('SHOT_FREEZE', self.shot_main(SHOT_FREEZE=value))
        for value in ('pause', 'speed'):
            self.assertIn('the game is running', self.shot_main(SHOT_FREEZE=value))

    # --- the gate -----------------------------------------------------------------------------------------------------

    def gate(self):
        gate = self.load('gate')
        gate.open_run = gate.tried_take = gate.one_take = mock.Mock(side_effect=AssertionError('went on to photograph'))
        return gate

    def test_gate_refuses_a_baseline_with_another_freeze(self):
        """2026-12-27: pictures made with another freeze are not comparable, so the check asks for a new baseline."""
        gate = self.gate()
        self.assertEqual(gate.SHOT_ENV['SHOT_FREEZE'], 'pause')
        base = self.tmp / 'base'
        base.mkdir()
        gate.takes_of, gate.scenes_in = (lambda root, scene: [{}]), (lambda root: [DARK])
        args = argparse.Namespace(base=str(base), out=str(self.tmp / 'out'), scenes=None, takes=1, margin=5.0, allow_stale=True,
                                  keep_bursts=False)
        old = {k: v for k, v in gate.SHOT_ENV.items() if k != 'SHOT_FREEZE'}     # from before the pause: no freeze noted
        for shot in (old, dict(old, SHOT_FREEZE='speed')):
            (base / 'gate.json').write_text(json.dumps({'size': gate.SIZE, 'shot': shot, 'extra': []}))
            self.assertIn('make a new baseline', self.refusal(gate.check, args, [], True))
        (base / 'gate.json').write_text(json.dumps({'size': gate.SIZE, 'shot': gate.SHOT_ENV, 'extra': []}))
        with self.assertRaisesRegex(AssertionError, 'went on'):
            gate.check(args, [], True)

    def test_baseline_needs_two_takes(self):
        """2026-12-27: one take does not show how much a scene differs from itself, so a baseline has 2 takes or more."""
        gate = self.gate()
        args = argparse.Namespace(base=str(self.tmp / 'base'), scenes='fast', takes=1, allow_stale=True, keep_bursts=False)
        self.assertIn('2 takes or more', self.refusal(gate.baseline, args, []))
        args.takes = 2
        with self.assertRaisesRegex(AssertionError, 'went on'):
            gate.baseline(args, [])

    def test_gate_runs_are_muted(self):
        """2026-12-27: the game makes no sound in the gate's runs, and a take that was not muted does not count."""
        gate = self.gate()
        player = self.tmp / 'player' / 'tlg-launcher'
        player.mkdir(parents=True)
        (player / 'settings.json').write_text(json.dumps({'game_dir': str(self.tmp)}))
        gate.INSTALL = str(self.install)
        with mock.patch.dict(os.environ, GATE_APPDATA=str(player.parent)):
            user, _ = gate.private_home()
        ini = gate.read_ini(os.path.join(user, 'tlg.ini'))
        self.assertEqual(ini['audio_mute'], '1')
        log = self.tmp / 'game.log'
        log.write_text('Renderer: engine-to-Vulkan backend\n')
        muted, loud = gate.proofs(str(log), ini), gate.proofs(str(log), dict(ini, audio_mute='0'))
        self.assertGreater(len(loud[1]), len(muted[1]), 'a take with sound is accepted')

    # --- one take -----------------------------------------------------------------------------------------------------

    def test_never_takes_the_previous_takes_log(self):
        """2026-12-09: a log that was there before the start is never this take's log, also when it is written to later."""
        shot = self.load('shot')
        logs = self.install / 'out' / 'logs'
        old, new = logs / 'run-1.log', logs / 'run-2.log'
        old.write_text('previous take\n')
        game = shot.Game.__new__(shot.Game)
        game.seen = []
        with mock.patch.object(shot.subprocess, 'Popen'):
            game.win_start({}, str(self.tmp / 'exec.lua'))
        later = time.time() + 60
        os.utime(old, (later, later))
        self.assertEqual(game.win_lines(), [])
        new.write_text('this take\n')
        self.assertEqual(game.win_lines(), ['this take'])

    def test_never_two_games_at_once(self):
        """2026-12-29: two games ran on the AMD PC at the end of a sweep. The last scene restarts the game, and the tool did
        not know the new one. Test starts never restart; a restart is no crash; a take next to a second game does not count."""
        shot = self.load('shot')
        for windows in (True, False):
            shot.WIN = windows
            with mock.patch.object(shot.subprocess, 'Popen') as start:
                game = shot.Game({'TLG_RESTART_COMMAND': 'again'}, str(self.tmp / 'game.log'), str(self.tmp / 'exec.lua'))
            if game.log:
                game.log.close()
            self.assertEqual(start.call_args.kwargs['env']['TLG_RESTART_COMMAND'], '')
        for tool in ('tools/scene-check/scene_check.py', 'launcher/benchmark.py'):
            self.assertRegex((paths.ROOT / tool).read_text(encoding='utf-8'), r'TLG_RESTART_COMMAND"?(=|: )""', tool)

        def take(running, log, code):
            game = mock.Mock()
            game.ended.return_value = code
            game.find = lambda text: next((line for line in log if text in line), '')
            shot.Game, shot.games = mock.Mock(return_value=game), lambda: running
            shot.steps = lambda *a: 'ok 1x1' if code is None else 'crash during photo (before the picture)'
            guard = mock.Mock(fired='')
            guard.before.return_value = ''
            said = io.StringIO()
            with contextlib.redirect_stdout(said):
                status = shot.take(guard, str(self.tmp), 'vkb1_take1', *DARK, {}, '', None)
            game.close.assert_called_once()
            return status, said.getvalue()
        self.assertEqual(take(['game'], [], None)[0], 'ok 1x1')
        self.assertIn('two games', take(['game', 'game'], [], None)[0])
        self.assertTrue(take([], [], 'unknown')[0].startswith('crash during photo'))
        status, said = take([], ['Runtime: sceSystemServiceLoadExec(/app0/main ...) -> restart'], 'unknown')
        self.assertIn('restarted the game', status)
        self.assertNotIn('ended by itself', said)     # sweep.py and gate.py count that line as a crash

    def test_game_window_comes_to_the_front_before_the_photo(self):
        """2026-12-09: on Windows the tool itself brings the game to the front; a take whose game stays behind stops at once."""
        shot = self.load('shot')
        shot.WIN = True
        game, send = mock.Mock(seen=['Frame stats: 60; new engine']), mock.Mock()
        for answers in (['not in front'], ['', 'not in front']):     # at the start, and again before the scene is loaded
            shot.win_front = mock.Mock(side_effect=answers)
            self.assertEqual(shot.steps(game, send, '', '', *DARK, {'TLG_VKB': '1'}, '', None), 'picture failed: not in front')
            send.assert_not_called()
        # and once more right before the screen is read
        source = (SWEEP / 'shot.py').read_text('utf-8')
        body = next(n for n in ast.parse(source).body if isinstance(n, ast.FunctionDef) and n.name == 'win_picture')
        calls = {}
        for node in ast.walk(body):
            if isinstance(node, ast.Call):
                calls.setdefault(ast.unparse(node.func), node.lineno)
        self.assertLess(calls['win_raise'], calls['ImageGrab.grab'])

    def test_trico_can_be_sent_away(self):
        """2026-12-07: SHOT_TRICO=away hides Trico and moves him far away, so his shadow is not in the photo either; the gate uses it."""
        self.assertEqual(self.load('shot').TRICO, 'hide')
        self.assertIn('the game is running', self.shot_main(SHOT_TRICO='away'))
        self.assertIn('SHOT_TRICO', self.shot_main(SHOT_TRICO='gone'))
        shot = self.load('shot', SHOT_TRICO='away')
        self.assertRegex(shot.AWAY, r'MS\.CondorSetPosition, Vector\([-\d.]+, 1000,')
        self.assertIn('AWAY if TRICO == "away"', (SWEEP / 'shot.py').read_text('utf-8'))
        self.assertEqual(self.load('gate').SHOT_ENV['SHOT_TRICO'], 'away')

    def test_exposure_can_settle_before_the_photo(self):
        """2026-12-08 and 2026-12-09: SHOT_EXPOSURE_S lets the exposure settle first, for N seconds or until it is steady."""
        self.assertEqual((self.load('shot').EXPOSURE_S, self.load('shot').EXPOSURE_STEADY), (0.0, False))
        shot = self.load('shot', SHOT_EXPOSURE_S='4')
        self.assertEqual((shot.EXPOSURE_S, shot.EXPOSURE_STEADY), (4.0, False))
        self.assertTrue(self.load('shot', SHOT_EXPOSURE_S='steady').EXPOSURE_STEADY)
        self.assertIn('shot exposure steady', shot.STEADY)
        for value in ('soon', '-1'):
            self.assertIn('SHOT_EXPOSURE_S', self.refusal(lambda: self.load('shot', SHOT_EXPOSURE_S=value)))
        self.assertGreater(float(self.load('gate').SHOT_ENV['SHOT_EXPOSURE_S']), 0)

    # --- the scene lists ----------------------------------------------------------------------------------------------

    def test_dark_place_is_judged_by_its_log_only(self):
        """2026-12-07: the owner took this dark scene out of the picture comparison; it still runs and its log is judged."""
        status, reason = self.load('verdict').load_list()[DARK]
        self.assertEqual(status, 'confirmed')
        self.assertIn('owner 2026-12-07', reason)
        self.assertIn(DARK, self.load('sweep').default_scenes())

    def test_sky_athletics_is_not_photographed(self):
        """2026-12-10: the photo camera of this scene ends inside a wall, so no comparison of it is fair. The scene check runs it."""
        scenes = json.loads((TOOLS / 'scene-check' / 'scenes.json').read_text('utf-8'))
        self.assertIn(SKY, [(p['stage'], p['scene']) for p in scenes])
        self.assertNotIn(SKY, self.load('sweep').default_scenes())
        self.assertNotIn(' '.join(SKY), (SWEEP / 'gate-fast.txt').read_text('utf-8'))

    def test_destroy_door_is_compared_outside_its_mist(self):
        """2026-12-06: this scene is compared by picture again, with its moving parts left out and its own noise as the limit."""
        line = next(l for l in (SWEEP / 'noise-ignore.txt').read_text('utf-8').splitlines() if ' '.join(DOOR) in l)
        self.assertRegex(line, re.compile(r'^confirmed .*\bmist\b.*\bown-limit\b.*owner decision 2026-12-06'))
        self.assertNotIn(DOOR, self.load('verdict').load_list())

    @staticmethod
    def table():
        """The ONE TOOL PER JOB table of tools/README.md: one list of cells per row"""
        text = (TOOLS / 'README.md').read_text('utf-8')
        lines = text[text.index('| Job | The one tool |'):].splitlines()
        rows = list(itertools.takewhile(lambda l: l.startswith('|'), lines))[2:]
        return [[cell.strip() for cell in row.strip('|').split('|')] for row in rows]

    def test_every_tool_folder_has_one_job_in_the_table(self):
        """2026-12-28: one tool per job, and every folder says its job. A new folder needs a row, not an exception here."""
        rows = self.table()
        folders = {f.name for f in TOOLS.iterdir() if f.is_dir() and f.name != '__pycache__' and any(f.iterdir())}
        named = [re.match(r'`([^`]+)`', row[1]) for row in rows]
        named = [m.group(1) for m in named if m]
        for folder in sorted(folders):
            self.assertIn(folder, named, f'port/tools/{folder} has no row in the table of port/tools/README.md')
        self.assertEqual(sorted(set(named) - folders), [], 'rows for folders that are not there')
        jobs = [' '.join(row[0].lower().split()) for row in rows]
        self.assertEqual([j for j in sorted(set(jobs)) if jobs.count(j) > 1], [], 'two rows with the same job')

    def test_only_the_replay_tool_compares_recorded_frames(self):
        """2026-12-28: the replay tool proves that a code change did not alter drawing. It judges no looks and starts no game."""
        rows = [row for row in self.table() if row[1].startswith('`replay`')]
        self.assertEqual([row[0] for row in rows], ['redraw one recorded frame without the game and compare it pixel for pixel with what the game drew; proves a code change did not alter drawing'])
        self.assertIn('tlg-replay', rows[0][1])
        self.assertIn('Looks, scenes and sweeps are judged only with `vkb-sweep`/`gate.py`; the replay tool is never used for that and never starts the game', rows[0][3])
        kinds = {'.py', '.ps1', '.sh', '.c', '.cpp', '.h'}
        for file in sorted(f for f in TOOLS.rglob('*') if f.suffix in kinds):
            text = file.read_text('utf-8', errors='replace')
            if (TOOLS / 'replay') in file.parents:
                self.assertNotRegex(text, r'tlg-probe|Play The Last Guardian|CreateProcess|ShellExecute|\bsystem\(|\bpopen\(|\bexecv', f'{file} starts a program')
            else:
                self.assertNotRegex(text, r'tlg-replay|arico_frame_|ARICOTRC|\.trace\b', f'{file} works on recorded frames: that is the job of port/tools/replay')

    def test_the_rule_about_new_picture_tools_stands_above_the_table(self):
        """2026-12-28: no new screenshot tool without the owner's specific permission."""
        text = (TOOLS / 'README.md').read_text('utf-8')
        self.assertIn("no new screenshot tool is created or introduced without the owner's specific permission", text[:text.index('| Job | The one tool |')])

    # "one tool per job, every script that starts the game is on the approved list" is test_game_launchers.py


if __name__ == '__main__':
    unittest.main()
