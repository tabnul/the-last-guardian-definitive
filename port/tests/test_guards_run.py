"""A fix that is installed but whose place in the game's code never runs is no fix.

Four times a fix was there, said "ready" and did nothing, because the renderer does that part of the game's work itself:
  R7 (d98dc82a2)  the instance buffer guard: LabelInstancesWait called the game's function directly, past the guarded call
  R8 (ee6eb6e1f)  the re-init lock: 7 of the 15 places in the instance loop had no lock
  R9 (f2c21644c)  the pool lookups: the guard had five of the eight places
  R50 (9aa7edf5e) the environment scroll: the game time hook sits in a function the renderer replaces
So: a fix in code that the renderer leaves out or replaces must be in the lists below, with the place in our own code that does the same.
No game is needed; the tests in GameTests read the game's program (out/eboot.elf) when it is there.

After a change made on purpose: python port/tools/migration/guards.py --write, and look at the difference in git.
"""
import functools
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

from paths import ROOT

# TLG_GUARD_PORT: another port folder to judge (used to prove that the guard sees the faults of the past)
PORT = Path(os.environ.get('TLG_GUARD_PORT') or ROOT)
ELF = ROOT / 'out/eboot.elf'
sys.path.insert(0, str(ROOT / 'tools/migration'))
import cppscan  # noqa: E402
import game_calls  # noqa: E402
import guards  # noqa: E402

BASE = cppscan.IMAGE_BASE
RECORDING = 'the lookups of the recording (RecordingLookupTests)'
# (mid hook that leaves game code out, fix in there): (own function, text that must be in it), or where it is judged
LEFT_OUT = {
    ('RenderFrameLabelInstancesWait', 'install_bind_guard'): ('LabelInstancesWait', r'\(\s*InstanceBufferTarget\(\)\s*\)\s*\('),
    ('BeginRecordingB2', 'install_async_guard_more'): RECORDING,
    ('BeginRecordingB3', 'install_async_guard_more'): RECORDING,
    ('BeginRecordingB3End', 'install_async_guard_more'): RECORDING,
}
# (fix, replaced function it is in or right behind): the same
REPLACED = {
    ('FrameCountBreakDelay', 'ScriptSearchName'): 'in another function',
    ('FrameCountGrassFade', 'ReadbackFur'): 'in another function',
    ('FrameCountGrassSwayA', 'ReadbackFur'): 'in another function',
    ('FrameCountGrassSwayB', 'ReadbackFur'): 'in another function',
    ('FrameCountLightVolume', 'ShaderCacheLoad1'): 'in another function',
    ('GameTimeContinuousStep', 'SndMgrTick'): 'in another function',
    ('GameTimeEnvPhase', 'SceneCullBody'): ('EnvScroll', r'\bFrameFactor\(\)'),
    ('install_async_guard', 'ReadbackReader'): 'test_every_lookup_of_the_reader_is_tested',
    ('install_async_guard_more', 'ReadbackReader'): 'test_every_lookup_of_the_reader_is_tested',
    ('install_async_guard_more', 'RecordingWrites'): ('RecordingWrites', r'reinterpret_cast<GuestFunction6>\(original\)\('),
    ('install_bind_guard', 'InstanceLoop'): 'the target of the call it wraps, and two places it only reads',
    ('install_pause_quit', 'NameIntern'): 'calls the function, writes nothing there',
    ('install_pc_door', 'NameIntern'): 'calls the function, writes nothing there',
    ('install_pc_door', 'WorldNodeUnparent'): 'in another function',
    ('install_physics_carry', 'BloomResourceSetup'): 'in another function',
    # (our own version of the loop never creates or publishes: it leaves a frame in which that is needed to the game's loop)
    ('install_reinit_lock', 'InstanceLoop'): ('ScanInst', r"render object is not ready \(the loop creates or rebuilds it\)"),
    ('install_reinit_lock', 'RenderDataCreate'): 'only the target of the calls the lock wraps',
    ('install_title_quit', 'NameIntern'): 'calls the function, writes nothing there',
    ('install_trico_guard', 'SceneSnapshotBody'): 'TricoPartTests',
    ('install_trico_guard', 'SysAllocatorOwns'): 'only the target of the call the guard wraps',
}
# Own code that calls the target of a guard itself, past the guard, and tests the answer or does not need the guard
OWN_CALLS = {
    (0x01ee5130, 'HandleInst'): 'the hook of that function hands its own call on',
    (0x01c45170, 'RenderDataCreateGuard'): 'the hook of that function hands its own call on',
    (0x01c45170, 'ParticleSetup'): 'a render object of the particles, none of the places of the lock',
}
SITES = ['0xc4cdc4', '0xc4d62f', '0xc4d8a9', '0xc4a3b5', '0xc4afc5', '0xc4c6a4', '0xc4db7a', '0xc497ee']


@functools.lru_cache
def port_guards():
    return guards.Guards(PORT)


class GuardTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.guards = port_guards()
        cls.committed = json.loads(cppscan.read(guards.BASELINE))
        cls.probe = cppscan.Source(PORT / 'src/probe.c')

    def judge(self, found, reviewed):
        self.assertEqual(sorted(found), sorted(reviewed), 'a fix sits in game code the renderer does not run (or no longer does): '
                         'does our own code do the same? Then add it to the list with the place')
        for key, counterpart in reviewed.items():
            if isinstance(counterpart, tuple):
                name, pattern = counterpart
                self.assertRegex(self.guards.body(name), pattern, f'{key}: {name} no longer does what the fix does')

    def test_the_fixes_of_the_loader_touch_the_committed_places(self):
        """A place that disappears from a fix (or a fix from the start) shows up here."""
        self.assertEqual(self.guards.baseline()['fixes'], self.committed['fixes'])

    def test_no_other_hook_is_left_out(self):
        """The hooks in code another hook leaves out, as they were when this was written (not judged one by one)."""
        self.assertEqual(self.guards.baseline()['hooks_left_out'], self.committed['hooks_left_out'])

    def test_every_fix_in_left_out_code_has_its_counterpart(self):
        self.assertGreater(len(self.guards.left_out()), 40)
        self.judge(self.guards.in_left_out()[1], LEFT_OUT)

    def test_every_fix_in_a_replaced_function_has_its_counterpart(self):
        self.judge([(fix, h) for fix, hooks in self.guards.behind_replaced().items() for h in hooks], REPLACED)

    def test_no_name_of_a_decompiler_is_left(self):
        """Names, report keys and comments are in our own words."""
        self.assertEqual(guards.map_names(), [])

    def test_what_counts_as_a_name_made_up_from_an_address(self):
        """(Written in two parts, or this file would be found itself.)"""
        for start, end in (('FUN_', '01234567'), ('PTR_DAT_', '02345678'), ('sub_', '1a2b3c'), ('goto L_', '0b2f;'), ('loc_', '1a2b3c4d:'), ('Controller', '01234567(a, b)'),
                           ('"Dispatch_', '0234abcd"'), ('Fn', '234abcd'), ('B0_Create_', '0234ABCD'), ('&At::Run', '01ab23cd')):
            self.assertTrue(guards.MAP_NAME.search(start + end), start + end)
        for text in ('0x01234567', 'u64 Run = 0x01ab23cd;', 'flag_0x2000000', 'R11fG11fB10f', 'CUSA03627', 'unused_12f38', 'saved_1510', 'L_BUTTON', 'lowend_1024', '01ab23cd',
                     'deadbeef01ab23cd', 'day_20260102', 'Number0_0012345', 'pso_deadbeef01ab23cd'):
            self.assertFalse(guards.MAP_NAME.search(text), text)

    def test_no_own_code_calls_past_a_guard(self):
        """R7: the guard is at the game's call, so an own direct call of the same function goes past it."""
        lock, _ = guards.reinit_lock(PORT)
        targets = {0x01ee5130} | {target + BASE for _, target, _ in lock}
        found = {(t, c.function) for c in game_calls.Scan(PORT).calls for t in c.targets if t in targets}
        self.assertEqual({f'{t:#x} in {name}' for t, name in found - set(OWN_CALLS)}, set())

    def test_every_lookup_of_the_reader_is_tested(self):
        """R9: the five lookups of the readback reader, which the renderer does itself (a lookup without a group is skipped)."""
        body = self.guards.body('ReaderBody')
        lookups = list(re.finditer(r'const u64 (\w+) = (?:group_at|item_group)\([^;]*;', body))
        self.assertGreaterEqual(len(lookups), 5)
        for m in lookups:
            self.assertRegex(body[m.end():], r'\A\s*if \(' + m.group(1) + r' == 0\)', m.group(0))
        self.assertEqual(len(re.findall(r'\b(?:group_at|item_group)\(\s*[^)c]', body)), len(lookups))

    def test_the_pool_lookup_guard_has_all_its_places(self):
        code = self.probe.code
        names = re.search(r'async_guard_sites\[(\d+)\]\s*=\s*\{(.*?)\};', code, re.S)
        self.assertEqual((names.group(1), re.findall(r'"(0x\w+)"', names.group(2))), ('8', SITES))
        self.assertRegex(code, r'async_guard_skips\[8\]')
        places = {a for name in ('install_async_guard', 'install_async_guard_more') for a in self.guards.baseline()['fixes'][name]}
        self.assertEqual([s for s in SITES if f'{int(s, 16) + BASE:#010x}' not in places], [])

    def test_the_reinit_lock_is_released_as_often_as_taken(self):
        """R8. The stub that takes the lock wraps a create call, the one that releases it the call after the publish."""
        calls, restores = guards.reinit_lock(PORT)
        kinds = [stub for _, _, stub in calls]
        self.assertEqual(kinds.count(1), kinds.count(2), 'takes and releases in the instance loop')
        self.assertEqual(kinds.count(0), len(restores), 'takes and releases in the rebuild')
        self.assertEqual(len({site for site, _, _ in calls}), len(calls))


class ScriptTests(unittest.TestCase):
    """The check itself: its exit code is 1 when a fix or what the hooks leave out changed, or for a made-up name."""

    def run_on(self, port):
        r = subprocess.run([sys.executable, str(ROOT / 'tools/migration/guards.py'), '--port', str(port)], capture_output=True, text=True)
        self.assertEqual(r.stderr, '')
        return r.returncode, r.stdout

    def test_its_exit_code(self):
        with tempfile.TemporaryDirectory() as tmp:
            port = Path(tmp) / 'port'
            shutil.copytree(ROOT / 'arico', port / 'arico')
            (port / 'src').mkdir()
            for name in ('probe.c', 'input_timing.h'):
                shutil.copy(ROOT / 'src' / name, port / 'src' / name)
            self.assertEqual(self.run_on(port)[0], 0)

            probe = cppscan.read(ROOT / 'src/probe.c')
            (port / 'src/probe.c').write_text(probe.replace(SITES[0], '0xc4cdc8'), encoding='utf-8')
            code, said = self.run_on(port)
            self.assertEqual(code, 1)
            self.assertIn('fixes install_async_guard', said)

            (port / 'src/probe.c').write_text(probe, encoding='utf-8')
            for made_up in ('void FUN_' + '01234567(void);', 'L_' + '0b2f:', 'void Controller' + '01234567(void);'):
                (port / 'src/new.c').write_text(made_up + '\n', encoding='utf-8')
                code, said = self.run_on(port)
                self.assertEqual(code, 1, made_up)
                self.assertIn('src/new.c:1: a name made up from an address', said)


class RecordingLookupTests(unittest.TestCase):
    """KNOWN FAULT: the pool lookups of the recording (0xc497ee, 0xc4a3b5, 0xc4afc5) are done by RayGroup, BoxGroup and ItemGroup of
    native_begin_recording.cpp, which read through the entry without a test for "none". The guard of probe.c (#94, #170) sits in the
    game code they leave out, so an entry that is none crashes the renderer. Take the mark away when they test it."""

    @unittest.expectedFailure
    def test_known_fault_every_lookup_of_the_recording_is_tested(self):
        g = port_guards()
        for name in ('RayGroup', 'BoxGroup', 'ItemGroup'):
            body = g.body(name)
            lookups = list(re.finditer(r'const u64 entry = R<u64>\(R<u64>\([^;]*;', body))
            for m in lookups[:1 if name == 'ItemGroup' else None]:  # (its second one comes from its own job list)
                self.assertRegex(body[m.end():], r'\A\s*if \(entry (?:==|!=) 0\b', name)

    def test_the_lookups_are_where_the_known_fault_says(self):
        """So that the expected failure cannot fail for another reason."""
        g = port_guards()
        for name, count in (('RayGroup', 1), ('BoxGroup', 2), ('ItemGroup', 1)):
            self.assertEqual(len(re.findall(r'const u64 entry = R<u64>\(R<u64>\([^;]*;', g.body(name))), count, name)


class TricoPartTests(unittest.TestCase):
    """KNOWN FAULT: the renderer copies the scene itself (SceneSnapshotBody replaces 0x01e15db0), so the Trico guard of probe.c (#37: a
    Trico whose model part is not there yet) never runs, and CondorPins of native_scene_draw.cpp reads + 0x478 of the part without a
    test: the crash of #37 again. Take the mark away when it tests the part."""
    CALL = re.compile(r'const u64 (\w+) = CallA\(0x01d73040, condor\);')

    @unittest.expectedFailure
    def test_known_fault_the_scene_copy_tests_the_part_of_trico(self):
        body = port_guards().body('CondorPins')
        m = self.CALL.search(body)
        first = re.search(r'R<u32>\(' + m.group(1) + r' \+', body[m.end():])
        self.assertRegex(body[m.end():m.end() + first.start()], m.group(1) + r' (?:==|!=) 0\b')

    def test_the_call_is_where_the_known_fault_says(self):
        self.assertEqual(len(self.CALL.findall(port_guards().body('CondorPins'))), 1)


@unittest.skipUnless(ELF.exists(), 'needs the game program (out/eboot.elf)')
class GameTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.game = guards.Game(ELF)
        cls.guards = port_guards()

    def test_every_hook_finds_the_bytes_it_expects(self):
        """One mismatch and no hook at all is installed."""
        wrong = [h.name for h in self.guards.table.hooks if self.game.read(h.address - BASE, len(h.expect) // 2) != bytes.fromhex(h.expect)]
        self.assertEqual(wrong, [])

    def test_the_replaced_functions_with_a_fix_inside_are_reviewed(self):
        inside = {(fix, h) for fix, hooks in self.guards.in_replaced(self.game).items() for h in hooks}
        self.assertGreater(len(inside), 5)
        reviewed = {k for k, why in REPLACED.items() if isinstance(why, tuple) or why.startswith(('test_', 'Trico', 'the target'))}
        self.assertEqual(inside, reviewed)

    def test_every_release_in_the_instance_loop_has_the_lock(self):
        """R8: every call of 0xe44c50 (publish) in the loop and the refresh is wrapped."""
        calls, _ = guards.reinit_lock(PORT)
        wrapped = {site for site, _, stub in calls if stub == 2}
        found = set(self.game.callers(0xe44c50, 0xee5130, 0xee9ac8))
        self.assertEqual(len(found), 15)
        self.assertEqual({hex(a) for a in found - wrapped}, set())

    def test_the_instance_buffer_has_one_caller_and_it_is_guarded(self):
        self.assertEqual([hex(a) for a in self.game.callers(0xee5130)], ['0xc577f4'])


if __name__ == '__main__':
    unittest.main()
