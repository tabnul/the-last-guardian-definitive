"""What makes the build on GitHub quick may not make it check less (tests/run_all.py, .github/workflows/build.yml)."""
import contextlib
import io
import re
import tempfile
import threading
import time
import unittest
from pathlib import Path
from unittest import mock

from paths import ROOT
import run_all

FLOW = (ROOT.parent / '.github' / 'workflows' / 'build.yml').read_text(encoding='utf-8')
LINUX, WINDOWS = FLOW[FLOW.index('\n  linux:\n'):FLOW.index('\n  windows:\n')], \
    FLOW[FLOW.index('\n  windows:\n'):FLOW.index('\n  release:\n')]


class RunAllTests(unittest.TestCase):
    def suite(self, **files):
        with tempfile.TemporaryDirectory() as folder:
            tests = Path(folder) / 'tests'
            tests.mkdir()
            for name, body in files.items():
                (tests / f'{name}.py').write_text('import unittest\nclass T(unittest.TestCase):\n    ' + body + '\n',
                                                  encoding='utf-8')
            out = io.StringIO()
            with contextlib.redirect_stdout(out):
                code = run_all.main([], tests)
            return code, out.getvalue()

    def test_every_test_file_is_in_the_run(self):
        self.assertEqual(sorted(run_all.test_files()), sorted(p.name for p in (ROOT / 'tests').glob('test*.py')))
        self.assertLessEqual(set(run_all.SLOW), set(run_all.test_files()))

    def test_a_program_with_a_short_time_limit_runs_alone(self):
        """Next to other files it is slowed down and can miss a limit it normally keeps with ease."""
        short = {p.name for p in (ROOT / 'tests').glob('test*.py')
                 if any(float(s) <= 15 for s in re.findall(r'subprocess\.run\([^\n]*timeout=([0-9.]+)',
                                                           p.read_text(encoding='utf-8')))}
        self.assertEqual(short, set(run_all.ALONE))

    def test_the_files_that_run_alone_come_last_and_one_by_one(self):
        running, most, order, lock = set(), {}, [], threading.Lock()

        def run_file(name, _folder):
            with lock:
                running.add(name)
                order.append(name)
            time.sleep(0.02)
            with lock:
                most[name] = len(running)
                running.discard(name)
            return name, 0, 'Ran 1 test in 0.0s\n\nOK\n', 0.0
        with mock.patch.object(run_all, 'run_file', run_file):
            done = [r[0] for r in run_all.results(run_all.test_files(), 4, run_all.TESTS)]
        self.assertEqual(sorted(done), sorted(run_all.test_files()))
        self.assertEqual(set(order[-len(run_all.ALONE):]), set(run_all.ALONE))
        self.assertEqual({most[name] for name in run_all.ALONE}, {1})

    def test_passes_when_every_file_passes(self):
        code, out = self.suite(test_a='def test_x(self): pass', test_b='def test_x(self): self.skipTest("no")')
        self.assertEqual(code, 0, out)
        self.assertIn('2 files, 2 tests, 1 skipped', out)

    def test_one_failure_fails_the_run_and_is_shown(self):
        code, out = self.suite(test_a='def test_x(self): pass', test_b='def test_x(self): self.fail("broken here")')
        self.assertEqual(code, 1)
        self.assertIn('broken here', out)
        self.assertIn('FAILED: test_b.py', out)

    def test_a_file_without_tests_or_that_cannot_load_fails(self):
        for body in ('pass', 'import no_such_module'):
            code, out = self.suite(test_a=body)
            self.assertEqual(code, 1, out)

    def test_no_files_at_all_fails(self):
        self.assertEqual(self.suite()[0], 1)


class WorkflowTests(unittest.TestCase):
    def test_both_systems_run_the_whole_suite_and_the_window_tests_may_not_skip(self):
        for job in (LINUX, WINDOWS):
            step = job[job.index('- name: Tests - Python'):].split('- name: DLSS')[0]
            self.assertIn('tests/run_all.py', step)
            self.assertIn("TLG_REQUIRE_TK: '1'", step)

    def test_a_new_compiler_or_speed_profile_compiles_everything_again(self):
        for job, packages in ((LINUX, 'dpkg-query -W'), (WINDOWS, 'pacman -Q')):
            step = job[job.index('- name: Compiler cache settings'):].split('\n      - ')[0]
            self.assertIn(packages, step)
            self.assertIn('pgo/tlggpu.profdata', step)
            self.assertIn('CCACHE_COMPILERCHECK=string:', step)

    def test_a_pull_request_or_tag_never_writes_the_compiler_cache(self):
        saves = re.findall(r'if: (.*)\n\s+uses: actions/cache/save@', FLOW)
        self.assertEqual(len(saves), 2)
        for condition in saves:
            self.assertIn("github.event_name != 'pull_request'", condition)
            self.assertIn("github.ref_type == 'branch'", condition)

    def test_the_kept_dlss_part_is_built_again_when_any_of_its_files_changes(self):
        """Every file of this repository the bridge is compiled from is part of the cache key."""
        port, todo, seen = ROOT, [ROOT / 'gpu/dlss_bridge/tlg_dlss_bridge.cpp', ROOT / 'arico/diag/switch_reader.cpp'], set()
        while todo:
            file = todo.pop()
            if file in seen:
                continue
            seen.add(file)
            for name in re.findall(r'^\s*#\s*include\s+["<]([^">]+)[">]', file.read_text(encoding='utf-8'), re.M):
                for folder in (file.parent, port / 'gpu', port):   # the include folders of its CMakeLists.txt
                    if (folder / name).is_file():
                        todo.append((folder / name).resolve())
                        break
        self.assertGreater(len(seen), 3)
        for job, script in ((LINUX, 'linux'), (WINDOWS, 'windows')):
            key = re.search(r'key: dlss-.*', job).group(0)
            globs = re.findall(r"'port/([^']+)'", key)
            covered = {p.resolve() for glob in globs for p in port.glob(glob + '/*' if glob.endswith('**') else glob)}
            self.assertEqual([p for p in seen if p not in covered], [])
            self.assertIn((port / f'packaging/{script}/build_dlss.sh').resolve(), covered)
            sdk = re.search(r'repository: NVIDIA/DLSS\n\s+ref: (\S+)', job).group(1)
            self.assertIn(sdk, key)


if __name__ == '__main__':
    unittest.main()
