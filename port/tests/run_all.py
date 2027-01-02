#!/usr/bin/env python3
"""The whole Python suite, four test files at a time: python tests/run_all.py [--jobs N]

Every tests/test_*.py runs in a Python of its own, so no test sees what another file left behind.
The files in ALONE come after the others, one by one.
Ends with exit code 1 when a file fails, runs no test at all, or does not finish.
"""
import argparse
import re
import subprocess
import sys
import time
from concurrent.futures import ThreadPoolExecutor, as_completed
from pathlib import Path

TESTS = Path(__file__).resolve().parent
# The files that take longest start first, so that none of them is left running alone at the end.
# Only the order: a file that is not named here runs all the same.
SLOW = ('test_boundaries.py', 'test_guards_run.py', 'test_raw_offsets.py', 'test_update_check.py',
        'test_game_call_args.py', 'test_startup_check.py', 'test_tk_launcher_builds.py')
# These start a built program that has to answer within seconds. On a build machine with four processors the
# load test in test_sema.py needs more than its 10 s while other files run beside it, so these get the machine
# to themselves.
ALONE = ('test_content.py', 'test_runtime.py', 'test_sema.py', 'test_windows_fault_recovery.py')
TIMEOUT = 15 * 60   # seconds for one file


def test_files(folder=TESTS):
    """Every test file of the folder, the slow ones first."""
    names = sorted(path.name for path in Path(folder).glob('test*.py'))
    return sorted(names, key=lambda name: SLOW.index(name) if name in SLOW else len(SLOW))


def verdict(code, output):
    """(passed, tests run, tests skipped) of one file. A file that ran no test has not passed."""
    ran = re.findall(r'^Ran (\d+) tests?', output, re.M)
    skipped = re.findall(r'^OK \(.*?skipped=(\d+)', output, re.M)
    count = int(ran[-1]) if ran else 0
    return code == 0 and count > 0, count, int(skipped[-1]) if skipped else 0


def run_file(name, folder=TESTS):
    start = time.monotonic()
    command = [sys.executable, '-m', 'unittest', 'discover', '-s', str(folder), '-p', name]
    try:
        done = subprocess.run(command, cwd=Path(folder).parent, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                              stderr=subprocess.STDOUT, timeout=TIMEOUT)
        code, output = done.returncode, done.stdout
    except subprocess.TimeoutExpired as error:
        code, output = 1, (error.stdout or b'') + f'\nNot finished after {TIMEOUT} s'.encode()
    return name, code, output.decode('utf-8', 'replace').replace('\r\n', '\n'), time.monotonic() - start


def results(files, jobs, folder):
    """The result of every file as it finishes: first the files that may run together, then those in ALONE."""
    with ThreadPoolExecutor(jobs) as pool:
        for future in as_completed([pool.submit(run_file, name, folder) for name in files if name not in ALONE]):
            yield future.result()
    for name in files:
        if name in ALONE:
            yield run_file(name, folder)


def main(argv=None, folder=TESTS):
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument('--jobs', type=int, default=4, help='test files at a time (default 4)')
    jobs = max(1, parser.parse_args(argv).jobs)
    if hasattr(sys.stdout, 'reconfigure'):
        sys.stdout.reconfigure(errors='replace')
    files, failed, total, skips, start = test_files(folder), [], 0, 0, time.monotonic()
    for name, code, output, seconds in results(files, jobs, folder):
        passed, count, skipped = verdict(code, output)
        total, skips = total + count, skips + skipped
        print(f'{"ok    " if passed else "FAILED"} {name}: {count} tests, {skipped} skipped, {seconds:.1f} s', flush=True)
        if not passed:
            failed.append(name)
            print(output, flush=True)
    print(f'{len(files)} files, {total} tests, {skips} skipped, {time.monotonic() - start:.0f} s')
    print('FAILED: ' + ', '.join(sorted(failed)) if failed or not files else 'OK')
    return 1 if failed or not files else 0


if __name__ == '__main__':
    sys.exit(main())
