# SPDX-License-Identifier: GPL-2.0-or-later
"""In-launcher update (issue #162): the release list, the checksum, the package unpack (nothing may
land outside its folder) and the swap (user/ never touched, all or nothing, backup kept)."""
import hashlib
import io
import json
import os
import sys
import tarfile
import tempfile
import unittest
import zipfile
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / 'launcher'))
import paths  # noqa: E402,F401  (a throwaway launcher settings folder)
import release_notes  # noqa: E402
import update_check  # noqa: E402
import updater  # noqa: E402

DL = update_check.DOWNLOADS


def release(tag, body='', assets=('tlg-windows-x86_64.zip', 'tlg-linux-x86_64.tar.gz', 'SHA256SUMS'), **extra):
    entry = {'tag_name': tag, 'html_url': f'{update_check.RELEASES}/tag/{tag}', 'body': body,
             'published_at': '2026-12-01T10:00:00Z',
             'assets': [{'name': name, 'browser_download_url': f'{DL}{tag}/{name}'} for name in assets]}
    entry.update(extra)
    return entry


class ReleaseList(unittest.TestCase):
    def test_items_newest_first_and_filtered(self):
        data = [release('v0.19.0-release'), release('v0.21.0-release'), release('v0.20.0-release'),
                release('v0.22.0-release', draft=True), release('v0.23.0-release', prerelease=True),
                release('v2026.12.01-abc'), 'junk', None]
        items = update_check.release_items(data)
        self.assertEqual([item['tag'] for item in items], ['v0.21.0-release', 'v0.20.0-release', 'v0.19.0-release'])
        self.assertEqual(items[0]['date'], '2026-12-01')
        self.assertIn('SHA256SUMS', items[0]['assets'])

    def test_foreign_download_links_dropped(self):
        entry = release('v0.21.0-release')
        entry['assets'].append({'name': 'evil.zip', 'browser_download_url': 'https://example.com/evil.zip'})
        self.assertNotIn('evil.zip', update_check.release_items([entry])[0]['assets'])

    def test_since(self):
        items = update_check.release_items([release('v0.21.0-release'), release('v0.20.0-release'),
                                            release('v0.19.0')])
        self.assertEqual([i['tag'] for i in update_check.since('v0.19.0-release', items)],
                         ['v0.21.0-release', 'v0.20.0-release'])
        self.assertEqual(update_check.since('dev abc1234', items), [])
        self.assertEqual(update_check.since('v0.21.0-release', items), [])

    def test_release_list_never_raises(self):
        with mock.patch('urllib.request.urlopen', side_effect=OSError('offline')):
            self.assertIsNone(update_check.release_list())
        with mock.patch('urllib.request.urlopen', return_value=io.BytesIO(b'{not json')):
            self.assertIsNone(update_check.release_list())


class Notes(unittest.TestCase):
    NOTE = ('## Fixed\n- **Bold** and *italic*, `code`, [page](https://example.com/a)\n'
            '  - nested https://example.com/b.\n<details><summary>More</summary>\n\nhidden\n</details>\n'
            '> [!IMPORTANT]\n> 1.0 comes **soon**.\n> Back up `user/`.\n\n'
            '> [!NOTE]\n> only a note\n<!-- launcher: manual-install -->\n---\n')

    def test_render_styles(self):
        lines = release_notes.render(self.NOTE)
        styles = [run[1] for line in lines for run in line]
        self.assertEqual(lines[0], [('Fixed', 'h2', None)])
        for style in ('bullet', 'bold', 'italic', 'code', 'link', 'h3', 'quote', 'rule'):
            self.assertIn(style, styles)
        links = [run[2] for line in lines for run in line if run[2]]
        self.assertEqual(links, ['https://example.com/a', 'https://example.com/b'])
        text = release_notes.plain(self.NOTE)
        self.assertNotIn('<', text)
        self.assertNotIn('manual-install', text)
        self.assertNotIn('[!IMPORTANT]', text)

    def test_alerts_and_marker(self):
        self.assertEqual(release_notes.alerts(self.NOTE), ['1.0 comes soon.\nBack up user/.'])
        self.assertTrue(release_notes.manual_install(self.NOTE))
        self.assertEqual(release_notes.alerts('## plain\n> quote'), [])
        self.assertFalse(release_notes.manual_install('<!-- other -->'))
        self.assertEqual(release_notes.render(None), [])

    REAL = ('v0.19.2\n\n- **No more crash with FSR 3.1 frame generation** (#153). With FG on, memory grew. It does not now.\n'
            '- Linux: the RAM line now counts memory once. The process figure counts it twice.\n'
            '- **Small fixes:**\n  - The box works. More words.\n  - Second fix.\n\n'
            'Thanks @someone for the report.\n\nShaders are built again once.\n\n## Download\n\n- Windows: `x.zip`\n')

    def test_changes_keeps_only_the_change_headlines(self):
        self.assertEqual(release_notes.changes(self.REAL),
                         '- No more crash with FSR 3.1 frame generation (#153)\n'
                         '- Linux: the RAM line now counts memory once.\n'
                         '- Small fixes:\n  - The box works.\n  - Second fix.')
        squashed = '- **One** (#1). Text. - **Two** (#2). More.\n'
        self.assertEqual(release_notes.changes(squashed), '- One (#1)\n- Two (#2)')
        inline_list = '- **Small fixes:** a leak is fixed, and a box works. Thanks to a.\n'
        self.assertEqual(release_notes.changes(inline_list), '- Small fixes: a leak is fixed, and a box works.')

    def test_changes_falls_back_to_the_whole_note(self):
        for note in ('Just a paragraph.\n\n## Download\n- x', '', None, '## Only\n- after the heading'):
            self.assertEqual(release_notes.changes(note), note or '')

    def test_odd_notes_never_raise(self):
        import random
        rng = random.Random(162)
        parts = ['- ', '  - ', '**', '*', '`', '(#1)', '## ', '> [!IMPORTANT]', '<!--', '-->', '\n', '. ',
                 'Word', ' - **', '[a](https://x)', '\r\n', '\t- ', '1. ', '<details>', ':', '日本']
        for _ in range(2000):
            note = ''.join(rng.choice(parts) for _ in range(rng.randint(0, 40)))
            release_notes.render(release_notes.changes(note))
            release_notes.check(note)
            release_notes.alerts(note)

    def test_check(self):
        # old notes still show (test above), but a new release with a plain line is refused
        self.assertEqual([p.split(':')[0] for p in release_notes.check(self.REAL)], ['line 4'])
        self.assertEqual(release_notes.check(self.REAL.replace('- Linux:', '- **Linux:** RAM line.')), [])
        self.assertEqual(len(release_notes.check('Only a sentence.')), 1)
        self.assertEqual(len(release_notes.check('')), 1)
        self.assertTrue(any('one line' in p for p in release_notes.check('- **A**. x - **B**. y')))
        # every change starts with a bold headline; sub-items under a "Small fixes:" lead are free form
        plain_line = '- **Fixed A** (#1). Details.\n- Photo mode always freezes the world.\n'
        self.assertEqual(len([p for p in release_notes.check(plain_line) if 'bold headline' in p]), 1)
        self.assertEqual(release_notes.check('- **Small fixes:** a long first sentence ' + 'x' * 300 + '.\n'
                                             '- **Fixed B** (#2, #3). Details.\n  - free form item\n'), [])


def make_tree(root, files):
    for name, data in files.items():
        path = Path(root) / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(data)


class Install(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.root = Path(self.tmp.name)
        self.port = self.root / 'port'
        make_tree(self.port, {'Play.exe': b'old exe', 'out/tlg-probe.exe': b'old probe', 'VERSION': b'v0.1.0-release\n',
                              'user/tlg.ini': b'mine', 'system_lib/libSceNgs2.sprx': b'player file',
                              'system_lib/README.txt': b'old readme', 'old-only.txt': b'stale'})

    def tearDown(self):
        self.tmp.cleanup()

    def package(self, files, kind='zip', top='tlg-windows-x86_64'):
        path = self.root / ('pkg.zip' if kind == 'zip' else 'pkg.tar.gz')
        if kind == 'zip':
            with zipfile.ZipFile(path, 'w') as zf:
                for name, data in files.items():
                    zf.writestr(f'{top}/{name}' if top else name, data)
        else:
            with tarfile.open(path, 'w:gz') as tf:
                for name, data in files.items():
                    info = tarfile.TarInfo(f'{top}/{name}' if top else name)
                    info.size = len(data)
                    tf.addfile(info, io.BytesIO(data))
        return path

    NEW = {'Play.exe': b'new exe', 'out/tlg-probe.exe': b'new probe', 'VERSION': b'v0.2.0-release\n',
           'system_lib/README.txt': b'new readme', 'out/new.dll': b'dll'}

    def test_sums(self):
        sums = updater.parse_sums(f'{"a" * 64}  tlg-windows-x86_64.zip\n{"B" * 64} *x.tar.gz\nbad line\n')
        self.assertEqual(sums, {'tlg-windows-x86_64.zip': 'a' * 64, 'x.tar.gz': 'b' * 64})
        pkg = self.package(self.NEW)
        good = hashlib.sha256(pkg.read_bytes()).hexdigest()
        updater.verify(pkg, f'{good}  {updater.ASSET}\n')
        with self.assertRaises(updater.UpdateError) as caught:
            updater.verify(pkg, f'{"0" * 64}  {updater.ASSET}\n')
        self.assertEqual(caught.exception.key, 'update_err_checksum')
        with self.assertRaises(updater.UpdateError):
            updater.verify(pkg, '')

    def test_extract_both_kinds(self):
        for kind in ('zip', 'tar'):
            top = updater.extract(self.package(self.NEW, kind), self.root / f'new-{kind}')
            self.assertEqual(top.name, 'tlg-windows-x86_64')
            self.assertEqual((top / 'out' / 'new.dll').read_bytes(), b'dll')

    def test_extract_refuses_escapes(self):
        for kind in ('zip', 'tar'):
            for bad in ('../evil.txt', '/abs.txt', 'C:/evil.txt'):
                with self.subTest(kind=kind, name=bad), self.assertRaises(updater.UpdateError):
                    updater.extract(self.package({bad: b'x'}, kind, top=''), self.root / 'x')
            self.assertFalse((self.root / 'evil.txt').exists())
        path = self.root / 'link.tar.gz'
        with tarfile.open(path, 'w:gz') as tf:
            info = tarfile.TarInfo('top/link')
            info.type, info.linkname = tarfile.SYMTYPE, '../../outside'
            tf.addfile(info)
        with self.assertRaises(updater.UpdateError):
            updater.extract(path, self.root / 'y')

    def test_extract_needs_one_top_folder(self):
        with self.assertRaises(updater.UpdateError):
            updater.extract(self.package({'a.txt': b'1', 'b.txt': b'2'}, top=''), self.root / 'z')

    def test_apply_swaps_and_keeps_user(self):
        top = updater.extract(self.package(dict(self.NEW, **{'user/tlg.ini': b'shipped'})), self.root / 'new')
        backup = self.root / 'backup'
        updater.apply(top, self.port, backup, 'v0.1.0-release', 'v0.2.0-release')
        read = lambda *p: self.port.joinpath(*p).read_bytes()  # noqa: E731
        self.assertEqual(read('Play.exe'), b'new exe')
        self.assertEqual(read('out', 'new.dll'), b'dll')
        self.assertEqual(read('system_lib', 'README.txt'), b'new readme')
        self.assertEqual(read('user', 'tlg.ini'), b'mine')                       # never touched
        self.assertEqual(read('system_lib', 'libSceNgs2.sprx'), b'player file')  # not in the package
        self.assertEqual(read('old-only.txt'), b'stale')                          # left where it was
        self.assertEqual((backup / 'Play.exe').read_bytes(), b'old exe')
        record = json.loads((backup / 'update.json').read_text(encoding='utf-8'))
        self.assertEqual((record['from'], record['to']), ('v0.1.0-release', 'v0.2.0-release'))
        self.assertIn('Play.exe', record['files'])

    def test_apply_all_or_nothing(self):
        top = updater.extract(self.package(self.NEW), self.root / 'new')
        real = os.replace
        calls = []

        def flaky(src, dst):
            calls.append(src)
            if len(calls) == 5:
                raise OSError('locked')
            return real(src, dst)
        with mock.patch('updater.os.replace', side_effect=flaky), self.assertRaises(updater.UpdateError) as caught:
            updater.apply(top, self.port, self.root / 'backup')
        self.assertEqual(caught.exception.key, 'update_err_swap')
        self.assertEqual((self.port / 'Play.exe').read_bytes(), b'old exe')
        self.assertEqual((self.port / 'out' / 'tlg-probe.exe').read_bytes(), b'old probe')
        self.assertEqual((self.port / 'VERSION').read_bytes(), b'v0.1.0-release\n')
        self.assertFalse((self.port / 'out' / 'new.dll').exists())

    @unittest.skipIf(os.name == 'nt', 'Linux/macOS file modes and links')
    def test_linux_program_flag_and_links_survive(self):
        """The Linux package: programs stay runnable, library links stay links, after unpack + swap."""
        path = self.root / 'linux.tar.gz'
        with tarfile.open(path, 'w:gz') as tf:
            for name, data, mode in (('Play', b'new launcher', 0o755), ('out/tlg-probe', b'new probe', 0o755),
                                     ('out/libfoo.so.1', b'lib', 0o644), ('VERSION', b'v0.2.0-release\n', 0o644)):
                info = tarfile.TarInfo(f'tlg-linux-x86_64/{name}')
                info.size, info.mode = len(data), mode
                tf.addfile(info, io.BytesIO(data))
            link = tarfile.TarInfo('tlg-linux-x86_64/out/libfoo.so')
            link.type, link.linkname = tarfile.SYMTYPE, 'libfoo.so.1'
            tf.addfile(link)
        (self.port / 'out' / 'libfoo.so').write_bytes(b'old plain file')   # a file becomes a link
        top = updater.extract(path, self.root / 'new')
        updater.apply(top, self.port, self.root / 'backup')
        for name in ('Play', 'out/tlg-probe'):
            self.assertTrue(os.access(self.port / name, os.X_OK), name)
        self.assertFalse(os.access(self.port / 'VERSION', os.X_OK))
        lib = self.port / 'out' / 'libfoo.so'
        self.assertTrue(lib.is_symlink())
        self.assertEqual(os.readlink(lib), 'libfoo.so.1')
        self.assertEqual(lib.read_bytes(), b'lib')
        self.assertEqual((self.root / 'backup' / 'out' / 'libfoo.so').read_bytes(), b'old plain file')

    @unittest.skipIf(os.name == 'nt', 'Linux/macOS file modes')
    def test_zip_keeps_the_program_flag(self):
        path = self.root / 'modes.zip'
        with zipfile.ZipFile(path, 'w') as zf:
            for name, mode in (('top/run', 0o755), ('top/data', 0o644)):
                info = zipfile.ZipInfo(name)
                info.external_attr = (0o100000 | mode) << 16
                zf.writestr(info, b'x')
        top = updater.extract(path, self.root / 'z')
        self.assertTrue(os.access(top / 'run', os.X_OK))
        self.assertFalse(os.access(top / 'data', os.X_OK))

    @unittest.skipIf(os.name == 'nt', 'Linux restart environment')
    def test_restart_drops_the_bundled_library_path(self):
        launched = []
        fake = lambda args, **options: launched.append(options['env'])  # noqa: E731
        bundle = {'LD_LIBRARY_PATH': '/tmp/_MEI123', 'LD_LIBRARY_PATH_ORIG': '/usr/local/lib'}
        with mock.patch.dict(os.environ, bundle), mock.patch('updater.subprocess.Popen', side_effect=fake):
            updater.restart(self.port / 'Play')
        with mock.patch.dict(os.environ, {'LD_LIBRARY_PATH': '/tmp/_MEI123'}), \
                mock.patch('updater.subprocess.Popen', side_effect=fake):
            os.environ.pop('LD_LIBRARY_PATH_ORIG', None)
            updater.restart(self.port / 'Play')
        self.assertEqual(launched[0]['LD_LIBRARY_PATH'], '/usr/local/lib')
        self.assertNotIn('LD_LIBRARY_PATH_ORIG', launched[0])
        self.assertNotIn('LD_LIBRARY_PATH', launched[1])
        self.assertEqual(launched[0]['PYINSTALLER_RESET_ENVIRONMENT'], '1')

    def test_download_only_from_this_repository(self):
        with self.assertRaises(updater.UpdateError):
            updater.download('https://example.com/tlg.zip', self.root / 'x.zip')

    def test_install_refused_from_source_and_cleanup(self):
        with mock.patch.object(updater.sys, 'frozen', False, create=True), self.assertRaises(updater.UpdateError) as caught:
            updater.install({'tag': 'v0.2.0-release', 'assets': {}}, self.port)
        self.assertEqual(caught.exception.key, 'update_err_source')
        make_tree(self.port, {'update/download/x.part': b'1', 'update/new/a/b': b'2', 'update/backup/keep': b'3'})
        updater.cleanup(self.port)
        self.assertFalse((self.port / 'update' / 'download').exists())
        self.assertFalse((self.port / 'update' / 'new').exists())
        self.assertTrue((self.port / 'update' / 'backup' / 'keep').exists())

    def test_install_end_to_end(self):
        pkg = self.package(self.NEW, 'zip' if os.name == 'nt' else 'tar',
                           'tlg-windows-x86_64' if os.name == 'nt' else 'tlg-linux-x86_64')
        sums = f'{hashlib.sha256(pkg.read_bytes()).hexdigest()}  {updater.ASSET}\n'.encode()
        item = {'tag': 'v0.2.0-release', 'assets': {updater.ASSET: DL + 'v0.2.0-release/' + updater.ASSET,
                                                    updater.SUMS: DL + 'v0.2.0-release/SHA256SUMS'}}

        def fake_urlopen(request, timeout=None):
            data = sums if request.full_url.endswith('SHA256SUMS') else pkg.read_bytes()
            response = io.BytesIO(data)
            response.headers = {'Content-Length': str(len(data))}
            response.__enter__ = lambda self=response: self
            return response
        steps = []
        with mock.patch.object(updater.sys, 'frozen', True, create=True), \
                mock.patch.object(updater.sys, 'executable', str(self.port / 'Play.exe')), \
                mock.patch('urllib.request.urlopen', side_effect=fake_urlopen), \
                mock.patch('updater.game_running', return_value=False):
            updater.install(item, self.port, 'v0.1.0-release', lambda step, *_: steps.append(step))
        self.assertEqual((self.port / 'VERSION').read_bytes(), b'v0.2.0-release\n')
        self.assertEqual((self.port / 'user' / 'tlg.ini').read_bytes(), b'mine')
        self.assertEqual(steps[0], 'download')
        self.assertIn('apply', steps)
        self.assertFalse((self.port / 'update' / 'download').exists())
        self.assertTrue((self.port / 'update' / 'backup' / 'update.json').is_file())


if __name__ == '__main__':
    unittest.main()
