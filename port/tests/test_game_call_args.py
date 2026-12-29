"""Calls into the game's own code must pass every argument the game function reads.

A short call compiles without a word; the function then reads what the register happens to hold, so it works or crashes depending on
the compile (commits 68f1cd3d7 and 6901bee45). No game is needed here: port/tools/migration/game_calls.py reads the sources.

After a change made on purpose: python port/tools/migration/game_calls.py --write, and look at the difference in git.
"""
import contextlib
import io
import subprocess
import sys
import tempfile
import unittest
from collections import Counter
from pathlib import Path
from unittest import mock

from paths import ROOT

sys.path.insert(0, str(ROOT / 'tools/migration'))
import game_calls  # noqa: E402

# {game function: ({arguments: call sites allowed, None = any}, why this is right)}
DIFFERENT_ON_PURPOSE = {
    '0x0120d030': ({'1': None, '2': 1}, 'reader count: one call copies a second argument from the engine\'s call site, one too many is harmless'),
    '0x01d4cc10': ({'2': None, '3': None}, 'the engine\'s log: a printf, any number of arguments'),
    '0x01e4baf0': ({'2': None, '3': None}, 'run a job: it reads two (see JobRun, our own version of it), the third is harmless'),
    '0x012703c0': ({'3+3f': None, '6': None}, '6 is 3 and 3 floats through CallA, which does not say which are floats'),
}
# {game function: call sites allowed} of hooks that hand on their call without a float or a seventh argument the function reads;
# only right with the complete call beside it
LOST_ON_PURPOSE = {}


def scan_of(**files):
    """The scanner's result on a small made-up renderer; __ in a name is a dot."""
    with tempfile.TemporaryDirectory() as tmp:
        (Path(tmp) / 'arico').mkdir()
        for name, text in files.items():
            (Path(tmp) / 'arico' / name.replace('__', '.')).write_text(text, encoding='utf-8')
        return game_calls.Scan(tmp)


class ScannerTests(unittest.TestCase):
    """The faults of the past, in small: the scanner must see them."""

    def test_short_call_next_to_a_right_one(self):
        scan = scan_of(a__cpp='''
constexpr u64 ResetPalettes = 0x01e28690;
void A(u64 o, u64 s) { CallG(ResetPalettes, o + 0x48); }
void B(u64 o, u64 s) { // CallG(ResetPalettes, o, s, s);
    CallA(0x01e28690, R<u32, 4>(o), Pair(o, s)); }''')
        self.assertEqual(set(scan.different_counts()['0x01e28690']), {'1', '2'})

    def test_call_through_an_alias_and_a_direct_one(self):
        scan = scan_of(a__cpp='''
using Draw = void(PS4_SYSV_ABI*)(u64, u32, float);
void A(u64 c) { reinterpret_cast<Draw>(Global(0x01c44560))(c, 1, 2.f); }
void B(u64 c) { const u64 fn = Global(0x01c44560); reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32)>(fn)(c, 1); }''')
        self.assertEqual(set(scan.different_counts()['0x01c44560']), {'2+1f', '2'})

    def test_call_through_an_alias_of_a_header(self):
        scan = scan_of(a__h='using Draw = void(PS4_SYSV_ABI*)(u64, u32, float);', b__cpp='''
void A(u64 c) { reinterpret_cast<Draw>(Global(0x01c44560))(c, 1, 2.f); }''')
        self.assertEqual([(t, a) for t, a, _ in scan.rows()], [('0x01c44560', '2+1f')])

    def test_float_lost_by_a_hook_that_hands_on(self):
        scan = scan_of(a__cpp='''
using Six = u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64, u64);
bool Run(const char* name, u64 a) { const u64 original = Core::GuestHooks::OriginalEntry(name);
    reinterpret_cast<Six>(original)(a, a, a, a, a, a); return true; }
u64 PS4_SYSV_ABI Slot(u64 a) { return Run("SceneSlotWrites", a) ? 1 : 0; }
void Other(u64 a) { reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, float)>(Global(0x01e05330))(a, a, 1.f); }''')
        self.assertEqual(list(scan.by_address(handed_on=True)), [])  # without the hook table the name has no address
        scan.hooks = {'SceneSlotWrites': 0x01e05330}
        scan.calls.clear()
        scan._file(scan.sources[0])
        self.assertEqual(list(scan.lost_by_handing_on()), ['0x01e05330'])

    def test_virtual_calls_are_listed_by_their_slot(self):
        scan = scan_of(a__cpp='''
void A(u64 s) { reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Vcall(s, 0xa0))(s); }
void B(u64 s) { reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32)>(R<u64>(R<u64>(s) + 0xa0))(s, 1); }''')
        self.assertEqual(sorted(scan.rows()), [('slot:0xa0', '1', 'arico/a.cpp'), ('slot:0xa0', '2', 'arico/a.cpp')])


class ScriptTests(unittest.TestCase):
    """The check itself: its exit code is 1 when a call changed or is not understood."""

    def judge(self, code, committed):
        """(answer of main, what it said) for a small renderer against this committed list."""
        with tempfile.TemporaryDirectory() as tmp:
            (Path(tmp) / 'arico').mkdir()
            (Path(tmp) / 'arico/a.cpp').write_text(code, encoding='utf-8')
            (Path(tmp) / 'list.tsv').write_text(committed, encoding='utf-8')
            said = io.StringIO()
            with mock.patch.object(game_calls, 'BASELINE', Path(tmp) / 'list.tsv'), contextlib.redirect_stderr(said):
                return game_calls.main(['--port', tmp]), said.getvalue()

    def test_what_it_refuses(self):
        call, line = 'void A(u64 o, u64 s) { CallG(0x01e28690, o, s); }', '0x01e28690\t2\t1\tarico/a.cpp\n'
        self.assertFalse(self.judge(call, line)[0])
        for code, committed in ((call.replace('o, s)', 'o)'), line), (call * 2, line), ('', line), (call, '')):
            wrong, said = self.judge(code, committed)
            self.assertTrue(wrong, (code, committed))
            self.assertIn('0x01e28690 with', said)

    def test_its_exit_code(self):
        """A renderer without any call: every committed one is gone."""
        with tempfile.TemporaryDirectory() as tmp:
            (Path(tmp) / 'arico').mkdir()
            r = subprocess.run([sys.executable, str(ROOT / 'tools/migration/game_calls.py'), '--port', tmp], capture_output=True, text=True)
        self.assertEqual(r.returncode, 1, r.stderr)
        self.assertIn(' differences from the committed list', r.stderr)


class GameCallTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.scan = game_calls.Scan(ROOT)

    def test_every_kind_of_call_is_understood(self):
        self.assertEqual(self.scan.unclassified, [], 'a new way to call a game function: teach port/tools/migration/game_calls.py to read it')

    def test_the_same_function_gets_the_same_number_of_arguments(self):
        wrong = {}
        for address, sites in self.scan.different_counts().items():
            allowed, _ = DIFFERENT_ON_PURPOSE.get(address, ({}, ''))
            if any(a not in allowed or (allowed[a] is not None and len(s) > allowed[a]) for a, s in sites.items()):
                wrong[address] = sites
        self.assertEqual(wrong, {}, 'called with different argument counts')

    def test_no_hook_loses_an_argument_when_it_hands_its_call_on(self):
        whole = self.scan.by_address(handed_on=True)
        lost = {}
        for address, sites in self.scan.lost_by_handing_on().items():
            if len(sites) == len(whole[address]) or sum(map(len, sites.values())) > LOST_ON_PURPOSE.get(address, 0):
                lost[address] = sites  # no complete call beside it, or more short ones than the kept old one
        self.assertEqual(lost, {}, 'a float or a seventh argument that another call of this function passes is not handed on')

    def test_the_counts_are_the_committed_ones(self):
        def counts(rows):
            out = Counter()
            for (target, args, _), sites in rows.items():
                out[target, args] += sites
            return out

        now, committed = self.scan.rows(), game_calls.from_text(game_calls.BASELINE.read_text(encoding='utf-8'))
        new, gone = counts(now) - counts(committed), counts(committed) - counts(now)
        lines = [f'  {sign} {t} with {a} arguments, {n} call(s)' for sign, c in (('+', new), ('-', gone)) for (t, a), n in sorted(c.items())]
        self.assertFalse(lines, 'calls into the game changed. If on purpose: python port/tools/migration/game_calls.py --write\n' + '\n'.join(lines))
        self.assertEqual(now, committed, 'the same calls stand in other files now: python port/tools/migration/game_calls.py --write')


if __name__ == '__main__':
    unittest.main()
