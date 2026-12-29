# SPDX-License-Identifier: GPL-2.0-or-later
"""Release check (issue #110): a newer release once broke the whole launcher home page. The check
must never raise, whatever GitHub answers (or doesn't), and the notice must never break the page.
The window part needs a display and is skipped without one (CI); run it by hand."""
import io
import json
import os
import socket
import sys
import tempfile
import unittest
import urllib.error
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / 'launcher'))
import paths  # noqa: E402,F401  (a throwaway launcher settings folder)
import update_check  # noqa: E402

LANG = Path(__file__).resolve().parent.parent / 'launcher' / 'lang'


def answer_of(payload):
    """A fake urlopen() that returns `payload` (bytes) as the response body."""
    class Response(io.BytesIO):
        def __enter__(self):
            return self

        def __exit__(self, *_):
            return False
    return lambda *_, **__: Response(payload)


class Tags(unittest.TestCase):
    def test_release_tags(self):
        self.assertEqual(update_check.parse('v0.14.0'), (0, 14, 0))
        self.assertEqual(update_check.parse('v0.15.0-release'), (0, 15, 0))
        self.assertEqual(update_check.parse(' v1.2.3-release\n'), (1, 2, 3))

    def test_not_release_tags(self):
        for tag in ('', None, 15, ['v0.1.0'], 'v2026.11.26-abc1234', 'v0.15.0-rc1', '0.15.0',
                    'v0.15', 'v0.15.0-release-x', 'v0.15.0\nv9.9.9'):
            self.assertIsNone(update_check.parse(tag), tag)

    def test_old_launcher_ignores_new_style(self):
        """The rule old builds (v0.9.1..v0.14.0) use: a '-release' tag is never 'newer' for them."""
        import re
        old = re.compile(r'^v(\d+)\.(\d+)\.(\d+)$')
        self.assertIsNone(old.match('v0.15.0-release'.strip()))

    def test_newer_across_styles(self):
        self.assertEqual(update_check.newer('v0.14.0', 'v0.15.0-release'), 'v0.15.0-release')
        self.assertEqual(update_check.newer('v0.15.0-release', 'v0.15.1-release'), 'v0.15.1-release')
        self.assertIsNone(update_check.newer('v0.15.0-release', 'v0.15.0-release'))
        self.assertIsNone(update_check.newer('v0.15.0-release', 'v0.14.0'))
        self.assertIsNone(update_check.newer('dev abc1234', 'v9.0.0-release'))


class ReleaseRules(unittest.TestCase):
    """Rules every future release must keep (issue #110)."""
    PORT = Path(__file__).resolve().parent.parent

    def test_release_tag_form(self):
        for tag in ('v0.15.0-release', 'v1.0.0-release', 'v0.14.1-release'):
            self.assertTrue(update_check.release_tag_ok(tag), tag)
        for tag in ('v0.15.0', 'v0.15.0-rc1', ' v0.15.0-release', 'v0.15.0-release\n', 'v0.15-release',
                    'v2026.11.26-abc1234', '0.15.0-release', '', None):
            self.assertFalse(update_check.release_tag_ok(tag), tag)

    def test_release_tag_command(self):
        import subprocess
        script = str(self.PORT / 'launcher' / 'update_check.py')
        run = lambda tag: subprocess.run([sys.executable, '-I', script, '--release-tag', tag],
                                         capture_output=True, text=True).returncode
        self.assertEqual(run('v0.15.0-release'), 0)
        self.assertEqual(run('v0.15.0'), 1)

    def test_release_job_checks_the_tag(self):
        """The release job must run the tag check before it publishes anything."""
        flow = (self.PORT.parent / '.github' / 'workflows' / 'build.yml').read_text(encoding='utf-8')
        release = flow[flow.index('\n  release:'):]
        self.assertIn('update_check.py --release-tag', release)
        self.assertLess(release.index('update_check.py --release-tag'), release.index('gh release create'))

    def test_shipped_version_file_parses(self):
        """package.sh writes the tag as VERSION: the new form must still compare as a release."""
        self.assertEqual(update_check.parse('v0.15.0-release'), (0, 15, 0))

    def test_no_double_format_in_launcher(self):
        """t() formats itself: t('key').format(...) raises KeyError when the text has {fields}
        (the #110 crash). Pass the fields to t() instead."""
        import re
        pattern = re.compile(r"\bt\(\s*'[^']+'\s*\)\s*\.format\(")
        for path in sorted((self.PORT / 'launcher').glob('*.py')):
            for number, line in enumerate(path.read_text(encoding='utf-8').splitlines(), 1):
                self.assertIsNone(pattern.search(line), f'{path.name}:{number}: {line.strip()}')


class Answers(unittest.TestCase):
    def test_bad_answers_give_none(self):
        for data in (None, [], 'x', {}, {'tag_name': None}, {'tag_name': 7}, {'tag_name': 'nightly'}):
            self.assertIsNone(update_check.answer(data), data)

    def test_url_only_into_our_releases(self):
        ok = update_check.RELEASES + '/tag/v0.15.0-release'
        self.assertEqual(update_check.answer({'tag_name': 'v0.15.0-release', 'html_url': ok})[1], ok)
        for url in (None, 5, 'https://evil.example/x', update_check.RELEASES + '/x y',
                    'https://github.com/someone/else/releases/tag/v1'):
            self.assertEqual(update_check.answer({'tag_name': 'v0.15.0-release', 'html_url': url})[1],
                             update_check.RELEASES, url)

    def test_network_failures_give_none(self):
        errors = (urllib.error.URLError('offline'), socket.timeout('slow'), TimeoutError(), OSError('reset'),
                  urllib.error.HTTPError(update_check.API, 403, 'rate limited', {}, None),
                  ValueError('odd'), RuntimeError('anything'))
        for error in errors:
            with mock.patch('urllib.request.urlopen', side_effect=error):
                self.assertIsNone(update_check.latest(), error)

    def test_odd_bodies_give_none(self):
        for body in (b'', b'not json', b'\xff\xfe', b'[]', b'null', b'{"tag_name": {"x": 1}}',
                     json.dumps({'message': 'Not Found'}).encode()):
            with mock.patch('urllib.request.urlopen', answer_of(body)):
                self.assertIsNone(update_check.latest(), body)


class Check(unittest.TestCase):
    def check_with(self, version, body=None, error=None):
        with tempfile.TemporaryDirectory() as folder:
            if version is not None:
                Path(folder, 'VERSION').write_text(version, encoding='utf-8')
            patch = (mock.patch('urllib.request.urlopen', side_effect=error) if error
                     else mock.patch('urllib.request.urlopen', answer_of(body or b'')))
            with patch:
                return update_check.check(folder)

    def test_finds_newer_release(self):
        body = json.dumps({'tag_name': 'v0.15.0-release',
                           'html_url': update_check.RELEASES + '/tag/v0.15.0-release'}).encode()
        self.assertEqual(self.check_with('v0.14.0\ncommit c6bb7e1\n', body),
                         ('v0.15.0-release', update_check.RELEASES + '/tag/v0.15.0-release'))

    def test_quiet_cases(self):
        body = json.dumps({'tag_name': 'v0.15.0-release'}).encode()
        self.assertIsNone(self.check_with(None, body))                         # no VERSION file
        self.assertIsNone(self.check_with('', body))
        self.assertIsNone(self.check_with('v2026.11.26-abc1234', body))        # CI build
        self.assertIsNone(self.check_with('v0.15.0-release', body))            # up to date
        self.assertIsNone(self.check_with('v0.14.0', error=urllib.error.URLError('offline')))

    def test_never_raises(self):
        with mock.patch.object(update_check, 'latest', side_effect=RuntimeError('boom')):
            with tempfile.TemporaryDirectory() as folder:
                Path(folder, 'VERSION').write_text('v0.14.0', encoding='utf-8')
                self.assertIsNone(update_check.check(folder))
        self.assertIsNone(update_check.check(None))


class ReleaseListShapes(unittest.TestCase):
    """Issue #162: the "What's new" list comes from GitHub's /releases answer. Whatever it holds, the
    launcher gets either None or clean items, never an exception."""

    def random_json(self, rng, depth=0):
        kinds = ['none', 'int', 'str', 'tag', 'bool', 'list', 'dict', 'release']
        kind = rng.choice(kinds if depth < 3 else kinds[:5])
        if kind == 'none':
            return None
        if kind == 'int':
            return rng.randint(-5, 10**12)
        if kind == 'str':
            return rng.choice(['', 'x', 'v0.20.0', '日本', 'https://evil.example/a', update_check.DOWNLOADS + 'a b'])
        if kind == 'tag':
            return f'v{rng.randint(0, 3)}.{rng.randint(0, 30)}.{rng.randint(0, 9)}-release'
        if kind == 'bool':
            return rng.random() < 0.5
        if kind == 'list':
            return [self.random_json(rng, depth + 1) for _ in range(rng.randint(0, 4))]
        if kind == 'dict':
            return {rng.choice(['tag_name', 'body', 'assets', 'x']): self.random_json(rng, depth + 1)
                    for _ in range(rng.randint(0, 4))}
        return {'tag_name': self.random_json(rng, depth + 1) if rng.random() < 0.3 else self.random_json(rng, 3),
                'draft': self.random_json(rng, 3), 'prerelease': self.random_json(rng, 3),
                'body': self.random_json(rng, depth + 1), 'published_at': self.random_json(rng, 3),
                'html_url': self.random_json(rng, 3),
                'assets': self.random_json(rng, depth + 1) if rng.random() < 0.5 else
                [{'name': 'tlg-windows-x86_64.zip', 'browser_download_url': self.random_json(rng, 3)}]}

    def test_random_answers_give_clean_items(self):
        import random
        rng = random.Random(162)
        for _ in range(3000):
            data = self.random_json(rng)
            try:
                items = update_check.release_items(data)
            except Exception as error:  # noqa: BLE001
                self.fail(f'{type(error).__name__}: {error} for {data!r}')
            for item in items:
                self.assertIsInstance(item['tag'], str)
                self.assertIsInstance(item['version'], tuple)
                self.assertIsInstance(item['body'], str)
                self.assertIsInstance(item['date'], str)
                self.assertTrue(all(link.startswith(update_check.DOWNLOADS) for link in item['assets'].values()))
            update_check.since('v0.16.0-release', items)

    def test_list_network_failures_and_odd_bodies(self):
        for error in (urllib.error.URLError('offline'), socket.timeout('slow'), TimeoutError(), OSError('reset'),
                      urllib.error.HTTPError(update_check.LIST_API, 403, 'rate limited', {}, None)):
            with mock.patch('urllib.request.urlopen', side_effect=error):
                self.assertIsNone(update_check.release_list(), error)
        for body in (b'', b'not json', b'\xff\xfe', b'null', b'{}', b'{"message": "Not Found"}'):
            with mock.patch('urllib.request.urlopen', answer_of(body)):
                self.assertIn(update_check.release_list(), (None, []), body)

    def test_requests_carry_a_timeout(self):
        """A hanging GitHub must end in the request itself, not keep a thread forever."""
        seen = []

        def opener(_request, timeout=None):
            seen.append(timeout)
            raise urllib.error.URLError('offline')
        with mock.patch('urllib.request.urlopen', opener):
            update_check.latest()
            update_check.release_list()
        self.assertEqual(len(seen), 2)
        self.assertTrue(all(isinstance(value, (int, float)) and 0 < value <= 10 for value in seen), seen)


class Texts(unittest.TestCase):
    def test_every_pack_formats_the_notice(self):
        for path in sorted(LANG.glob('*.json')):
            data = json.loads(path.read_text(encoding='utf-8'))
            text = (data.get('text') or {}).get('launcher.update_available') if isinstance(data, dict) else None
            if text:
                self.assertIn('v0.15.0-release', text.format(tag='v0.15.0-release'), path.name)


class Window(unittest.TestCase):
    def setUp(self):
        try:
            import tkinter as tk
            self.root = tk.Tk()
        except Exception as error:   # no tkinter or no display
            if os.environ.get('TLG_REQUIRE_TK') == '1':   # CI: a skip would hide a broken window
                raise
            self.skipTest(f'no Tk display: {error}')
        import tlg_launcher
        self.tlg = tlg_launcher

    def tearDown(self):
        self.root.destroy()

    def home_works(self, app):
        app.show_page('home')
        self.root.update_idletasks()
        self.root.update()
        self.assertIn('play_box', app.home_items)
        self.assertTrue(app.home.find_withtag('copycmd'))

    def test_notice_shows_and_page_stays_whole(self):
        app = self.tlg.Launcher(self.root)
        app.update_found = ('v0.15.0-release', update_check.RELEASES + '/tag/v0.15.0-release')
        self.home_works(app)
        self.assertTrue(app.home.find_withtag('update'))

    def test_broken_translation_and_bad_notice_data(self):
        app = self.tlg.Launcher(self.root)
        with mock.patch.dict(self.tlg.TEXT, {'update_available': 'Neu {version} {', 'play': '{x}'}):
            for found in (('v0.15.0-release', update_check.RELEASES), ('v1', None), 'junk', (1, 2, 3)):
                app.update_found = found
                self.home_works(app)

    def test_background_check_paths(self):
        """Check raising, None and a hit: the window keeps working; a hit shows the notice."""
        hit = ('v0.15.0-release', update_check.RELEASES)
        for outcome in (RuntimeError('boom'), None, hit):
            app = self.tlg.Launcher(self.root)
            app.update_checked, app.update_found = False, None
            app.settings['update_check'] = True
            kwargs = {'side_effect': outcome} if isinstance(outcome, Exception) else {'return_value': outcome}
            with mock.patch.object(update_check, 'check', **kwargs):
                app.start_update_check()
                for _ in range(40):                     # up to ~2 s for the thread + pick-up
                    self.root.after(50)
                    self.root.update()
                    if app.update_found or outcome is not hit and not any(
                            t.is_alive() for t in __import__('threading').enumerate()[1:]):
                        break
                for _ in range(15):
                    self.root.after(50)
                    self.root.update()
            self.home_works(app)
            self.assertEqual(bool(app.home.find_withtag('update')), outcome is hit, outcome)

    def test_hanging_github_never_delays_the_start(self):
        """No network, or GitHub answering very slowly: the start of the launcher does not wait."""
        import threading
        import time
        gate = threading.Event()

        def hanging(*_args, **_kwargs):
            gate.wait(10)
            raise urllib.error.URLError('too slow')
        app = self.tlg.Launcher(self.root)
        app.update_checked, app.update_found = False, None
        app.settings['update_check'] = True
        try:
            with mock.patch('urllib.request.urlopen', hanging), \
                    mock.patch.object(update_check, 'own_version', return_value='v0.16.0-release'):
                started = time.monotonic()
                app.start_update_check()
                for _ in range(10):
                    self.root.update()
                self.assertLess(time.monotonic() - started, 1.0)
                self.home_works(app)
                self.assertFalse(app.home.find_withtag('update'))
        finally:
            gate.set()

    # -- the "What's new" window (issue #162) ------------------------------------------------------
    NOTE = ('v0.20.0\n\n- **DLSS stays on in the cave** (#157). Details here.\n- Plain change. More.\n\n'
            'Thanks @someone.\n\n## Download\n\n- Windows: `tlg-windows-x86_64.zip`\n')

    def item(self, tag='v0.20.0-release', body=NOTE, assets=None):
        return {'tag': tag, 'version': update_check.parse(tag), 'url': update_check.RELEASES, 'body': body,
                'date': '2026-12-11', 'assets': assets if assets is not None else
                {'tlg-windows-x86_64.zip': update_check.DOWNLOADS + 'v0.20.0-release/tlg-windows-x86_64.zip'}}

    def open_window(self, answer, wait=True, app=None):
        """The window as a v0.16.0 player sees it, with release_list() answering `answer` (a value, an
        exception, or a callable)."""
        app = app or self.tlg.Launcher(self.root)
        kwargs = ({'side_effect': answer} if callable(answer) or isinstance(answer, Exception)
                  else {'return_value': answer})
        patch = mock.patch.object(update_check, 'release_list', **kwargs)   # before the fetch thread starts
        patch.start()
        self.addCleanup(patch.stop)
        with mock.patch.object(update_check, 'own_version', return_value='v0.16.0-release'):
            window = self.tlg.UpdateWindow(app, update_check.RELEASES)
        loading = app.t('whatsnew_loading')
        for _ in range(60 if wait else 0):
            self.root.after(50)
            self.root.update()
            if str(window.heading.cget('text')) != loading:
                break
        return app, window

    def body_text(self, window):
        return window.body.get('1.0', 'end')

    def test_window_offline(self):
        for answer in (None, urllib.error.URLError('offline'), RuntimeError('boom')):
            app, window = self.open_window(answer)
            self.assertEqual(window.heading.cget('text'), app.t('whatsnew_offline'), answer)
            self.assertEqual(str(window.install_button.cget('state')), 'disabled')
            window.close()

    def test_window_with_hanging_github_opens_at_once(self):
        import threading
        import time
        gate = threading.Event()
        self.addCleanup(gate.set)
        # The launcher is built before the clock starts: that alone takes about a second (it runs a few
        # helper programs), it does not ask GitHub anything here, and it is not what this test is about.
        app = self.tlg.Launcher(self.root)
        self.root.update()
        started = time.monotonic()
        app, window = self.open_window(lambda *_a, **_k: gate.wait(10) and None, wait=False, app=app)
        self.root.update()
        self.assertLess(time.monotonic() - started, 1.0)
        self.assertEqual(window.heading.cget('text'), app.t('whatsnew_loading'))
        window.close()                          # closing while it loads is fine
        gate.set()
        for _ in range(5):
            self.root.after(50)
            self.root.update()

    def test_window_shows_versions_dates_and_changes_only(self):
        app, window = self.open_window([self.item(), self.item('v0.19.2-release', '- **Older fix** (#153). x')])
        text = self.body_text(window)
        for wanted in ('v0.20.0-release', '2026-12-11', 'DLSS stays on in the cave (#157)', 'Plain change.',
                       'v0.19.2-release', 'Older fix (#153)'):
            self.assertIn(wanted, text)
        for unwanted in ('Details here', 'Thanks', 'Download', '**'):
            self.assertNotIn(unwanted, text)
        # From source Install is off (it would overwrite the checkout); the reason is shown.
        self.assertEqual(str(window.install_button.cget('state')), 'disabled')
        self.assertTrue(window.status.cget('text'))
        window.close()

    def test_documented_format_end_to_end(self):
        """docs/releasing.md's example, made into a release page the way CI does, in the window."""
        repo = Path(__file__).resolve().parents[2]
        doc = (repo / 'docs' / 'releasing.md').read_text(encoding='utf-8')
        example = doc.split('```markdown\n', 1)[1].split('```', 1)[0]
        import release_notes
        self.assertEqual(release_notes.check(example), [])       # the doc's own example passes CI
        page = (repo / '.github' / 'release-template.md').read_text(encoding='utf-8')
        page = page.replace('{{CHANGES}}', example).replace('{{REPO}}', 'o/r').replace(
            '{{TAG}}', 'v0.21.0-release').replace('{{COMMIT}}', 'abc1234')
        banner = '> [!IMPORTANT]\n> **Read this first.** Text.\n\n<!-- launcher: manual-install -->\n'
        app, window = self.open_window([self.item('v0.21.0-release', banner + page), self.item(body=page)])
        text = self.body_text(window)
        for wanted in ('v0.21.0-release', 'One-click update in the launcher (#162)',
                       'Boy no longer falls through the floor in the tower (#170)', 'Small fixes:',
                       'The Sharpening box works on the first click (#150)'):
            self.assertIn(wanted, text)
        for unwanted in ('Thanks', 'Shaders are built', 'Download', 'What you need', 'CUSA', '**', 'launcher:'):
            self.assertNotIn(unwanted, text)
        self.assertIn('Read this first', window.banner.cget('text'))
        window.close()

    def test_window_survives_odd_notes(self):
        odd = [self.item(body=''), self.item('v0.19.0-release', body='## Only a heading\n\ntext'),
               self.item('v0.18.0-release', body='> [!IMPORTANT]\n> **Big**\n<!-- launcher: manual-install -->'),
               self.item('v0.17.0-release', body='```\nunclosed fence\n- **x'), self.item('v0.16.1-release', assets={})]
        app, window = self.open_window(odd)
        self.assertIn('v0.17.0-release', self.body_text(window))
        self.assertIn('Big', window.banner.cget('text'))
        window.close()
        # Items that are not what release_items() makes, and note helpers that raise: the window still answers.
        for answer in ([{'tag': 'v0.20.0-release'}], ['junk'], 'junk', [self.item(body=None)]):
            app, window = self.open_window(answer)
            self.assertTrue(window.alive())
            window.close()
        with mock.patch('release_notes.changes', side_effect=RuntimeError('boom')), \
                mock.patch('release_notes.alerts', side_effect=RuntimeError('boom')):
            app, window = self.open_window([self.item()])
            self.assertIn('DLSS stays on in the cave', self.body_text(window))   # shown as written
            window.close()


if __name__ == '__main__':
    unittest.main()
