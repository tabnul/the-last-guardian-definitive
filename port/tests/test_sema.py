from paths import ROOT, host_env
from pathlib import Path
import subprocess
import sys
import unittest

EXE = ROOT / ('out/sema-test' + ('.exe' if sys.platform == 'win32' else ''))

@unittest.skipUnless(EXE.exists(),'run bash build.sh --test first')
class SemaphoreTests(unittest.TestCase):
    def run_case(self,*args):
        return subprocess.run([str(EXE.resolve()),*args],capture_output=True,text=True,timeout=10,env=host_env())

    def test_counts_errors_timeout_and_stale_ids(self):
        r=self.run_case()
        self.assertEqual(r.returncode,0,r.stdout+r.stderr)

    def test_fifo_wakeup_and_token_reservation(self):
        r=self.run_case('--concurrency')
        self.assertEqual(r.returncode,0,r.stdout+r.stderr)

    def test_delete_wakes_all_waiters(self):
        r=self.run_case('--delete')
        self.assertEqual(r.returncode,0,r.stdout+r.stderr)

    def test_priority_wait_blocks_until_signal(self):
        r=self.run_case('--priority')
        self.assertEqual(r.returncode,0,r.stdout+r.stderr)
