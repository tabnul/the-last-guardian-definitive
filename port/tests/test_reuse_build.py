#!/usr/bin/env python3
"""The same code is built once (packaging/reuse_build.py and .github/workflows/build.yml)."""
import io
import sys
import tarfile
import tempfile
import unittest
import zipfile
from pathlib import Path
from unittest import mock

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / 'packaging'))
import reuse_build  # noqa: E402

REPO = 'someone/game'
CODE = {'port': 'p1', '.github': 'g1', 'README.md': 'r1', 'docs': 'd1'}
BUILT, RELEASE = 'a' * 40, 'b' * 40


def a_run(number=1, **other):
    run = {'id': number, 'event': 'push', 'head_branch': 'integration', 'status': 'completed', 'conclusion': 'success',
           'head_repository': {'full_name': REPO}, 'head_commit': {'tree_id': 'tree'}, 'head_sha': BUILT}
    return {**run, **other}


class Find(unittest.TestCase):
    def find(self, *answers, expired=False, packages=reuse_build.PACKAGES):
        """Each answer: the runs GitHub lists at that look. The last one stays."""
        self.slept, looks = 0, list(answers)

        def ask(path):
            if '/git/trees/' in path:
                other = {'else': {'port': 'p2'}, 'more': {'new': 'n1'}, 'text': {'README.md': 'r2', 'docs': 'd2'}}
                entries = {**CODE, **other.get(path.rsplit('/', 1)[1], {})}
                return {'tree': [{'path': name, 'sha': number} for name, number in entries.items()]}
            if path.endswith('/artifacts'):
                return {'artifacts': [{'name': name, 'expired': expired} for name in packages]}
            return {'workflow_runs': looks.pop(0) if len(looks) > 1 else looks[0]}

        def sleep(seconds):
            self.slept += seconds
        found = reuse_build.find(REPO, reuse_build.without_documents(CODE.items()), ask, sleep)
        return found and found['id']

    def test_takes_the_newest_finished_build(self):
        self.assertEqual(self.find([a_run(1), a_run(2)]), 2)
        self.assertEqual(self.slept, 0)

    def test_other_builds_do_not_count(self):
        for other in ({'head_commit': {'tree_id': 'else'}}, {'head_commit': {'tree_id': 'more'}}, {'head_commit': None}, {'event': 'pull_request'},
                      {'event': 'workflow_dispatch'}, {'head_branch': 'master'}, {'head_repository': None},
                      {'head_repository': {'full_name': 'fork/game'}}, {'conclusion': 'failure'},
                      {'conclusion': 'cancelled'}):
            self.assertIsNone(self.find([a_run(**other)]), other)
            self.assertEqual(self.slept, 0, other)

    def test_documents_may_differ(self):
        self.assertEqual(self.find([a_run(head_commit={'tree_id': 'text'})]), 1)

    def test_packages_must_still_be_there(self):
        self.assertIsNone(self.find([a_run()], expired=True))
        self.assertIsNone(self.find([a_run()], packages=reuse_build.PACKAGES[:1]))

    def test_waits_for_a_running_build(self):
        running = a_run(status='in_progress', conclusion=None)
        self.assertEqual(self.find([running], [running], [a_run()]), 1)
        self.assertEqual(self.slept, 2 * reuse_build.WAIT_STEP)
        self.assertIsNone(self.find([running], [a_run(conclusion='failure')]))
        self.assertIsNone(self.find([running]))
        self.assertEqual(self.slept, reuse_build.WAIT_LIMIT)

    def test_a_finished_build_goes_before_a_running_one(self):
        self.assertEqual(self.find([a_run(1), a_run(2, status='in_progress', conclusion=None)]), 1)


class Stamp(unittest.TestCase):
    FILES = {'VERSION': f'v2027.01.02-aaaaaaa\ncommit {BUILT}\n'.encode(), 'game': b'\x00\x01' * 5000, 'lib/a.so': b'a'}

    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.zip = str(Path(folder.name, 'w.zip'))
        self.tar = str(Path(folder.name, 'l.tar.gz'))
        with zipfile.ZipFile(self.zip, 'w', zipfile.ZIP_DEFLATED) as package:
            for name, data in self.FILES.items():
                # As Windows' Compress-Archive writes it: backslashes and no attributes.
                entry = zipfile.ZipInfo('x', (2027, 1, 2, 3, 4, 6))
                entry.filename = ('top/' + name).replace('/', '\\')
                entry.create_system, entry.compress_type = 0, zipfile.ZIP_DEFLATED
                package.writestr(entry, data)
                entry.external_attr = 0
        with tarfile.open(self.tar, 'w:gz', format=tarfile.GNU_FORMAT) as package:
            for name, data in self.FILES.items():
                item = tarfile.TarInfo('top/' + name)
                item.size, item.mode = len(data), 0o755 if name == 'game' else 0o644
                package.addfile(item, io.BytesIO(data))
            link = tarfile.TarInfo('top/lib/a.so.1')
            link.type, link.linkname = tarfile.SYMTYPE, 'a.so'
            package.addfile(link)

    def test_only_the_version_changes(self):
        for path, contents in ((self.zip, reuse_build.zip_contents), (self.tar, reuse_build.tar_contents)):
            before = contents(path)
            reuse_build.stamp(path, 'top', 'v1.2.3-release', RELEASE, BUILT)
            after = contents(path)
            self.assertEqual([a[0].replace('\\', '/') for a, b in zip(before, after) if a != b], ['top/VERSION'])
            self.assertEqual(len(before), len(after))
        with zipfile.ZipFile(self.zip) as package:
            self.assertEqual({item.orig_filename for item in package.infolist()},
                             {'top\\VERSION', 'top\\game', 'top\\lib\\a.so'})
            self.assertEqual(package.read(package.infolist()[0]).decode(), f'v1.2.3-release\ncommit {RELEASE}\n')
        with tarfile.open(self.tar) as package:
            self.assertEqual(package.extractfile('top/VERSION').read().decode(), f'v1.2.3-release\ncommit {RELEASE}\n')
            self.assertEqual(package.getmember('top/game').mode, 0o755)
            self.assertEqual(package.getmember('top/lib/a.so.1').linkname, 'a.so')

    def test_the_windows_package_on_either_system(self):
        """The release job runs on Linux, where Python leaves the backslashes in the names."""
        made = []
        original = Path(self.zip).read_bytes()
        for separator in ('/', '\\'):
            Path(self.zip).write_bytes(original)
            with mock.patch('zipfile.os.sep', separator):
                reuse_build.stamp(self.zip, 'top', 'v1.2.3-release', RELEASE, BUILT)
            made.append(reuse_build.zip_contents(self.zip))
        self.assertEqual(*made)

    def test_refuses_a_package_of_another_commit(self):
        for path in (self.zip, self.tar):
            before = Path(path).read_bytes()
            with self.assertRaises(ValueError):
                reuse_build.stamp(path, 'top', 'v1.2.3-release', RELEASE, 'c' * 40)
            self.assertEqual(Path(path).read_bytes(), before)

    def test_writes_the_version_as_the_package_scripts_do(self):
        for system in ('windows', 'linux'):
            text = (ROOT / 'packaging' / system / 'package.sh').read_text(encoding='utf-8')
            self.assertIn('echo "$GITHUB_REF_NAME" > "$dest/VERSION"', text, system)
            self.assertIn('echo "commit $commit" >> "$dest/VERSION"', text, system)


class Workflow(unittest.TestCase):
    """What the reuse leans on in build.yml."""
    FLOW = (ROOT.parent / '.github' / 'workflows' / 'build.yml').read_text(encoding='utf-8')

    def job(self, name):
        start = self.FLOW.index(f'\n  {name}:\n')
        rest = self.FLOW[start + 1:]
        ends = [rest.find(f'\n  {other}:\n') for other in ('find', 'linux', 'windows', 'release')]
        return rest[:min([end for end in ends if end > 0], default=len(rest))]

    def test_package_names(self):
        for name, job, ending in ((reuse_build.LINUX, 'linux', '.tar.gz'), (reuse_build.WINDOWS, 'windows', '.zip')):
            self.assertIn(f'name: {name}\n', self.job(job))
            self.assertIn(f'path: port/dist/{name}{ending}\n', self.job(job))

    def test_the_documents_that_start_no_build(self):
        """without_documents leaves out the same ones."""
        self.assertIn("paths-ignore: ['*.md', 'docs/**']\n", self.FLOW)

    def test_builds_only_when_nothing_was_found(self):
        for job in ('linux', 'windows'):
            self.assertIn("if: needs.find.outputs.run == ''\n", self.job(job), job)

    def test_version_goes_in_before_publishing(self):
        release = self.job('release')
        self.assertLess(release.index('reuse_build.py stamp'), release.index('gh release create'))

    def test_a_running_build_is_never_cancelled(self):
        self.assertNotIn('cancel-in-progress', self.FLOW)


if __name__ == '__main__':
    unittest.main()
