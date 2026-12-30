# SPDX-License-Identifier: GPL-2.0-or-later
"""RecompLauncher support (packaging/recomplauncher.json) must keep matching the port.

The manifest names our files, settings and values; RecompLauncher reads it from the top of each
release package (recomplauncher.com/sdk). Nothing checks it on their side until a player hits a
broken setting, so every name and value in it is checked here against the code it points at:
a renamed setting, a dropped choice, a moved save folder or a changed start command fails this
test instead of shipping. The other half: a start WITHOUT RecompLauncher (our launcher, any other
front end) must behave exactly as before.

When a test here fails after a change elsewhere: fix packaging/recomplauncher.json to match.
Under RecompLauncher a game may write only inside its install folder (or {install}/recompdata),
so every path in the manifest starts with {install}.
"""
import json
import os
import re
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

from paths import ROOT
sys.path.insert(0, str(ROOT / 'launcher'))
import tlg_run  # noqa: E402
import update_check  # noqa: E402
import userdata  # noqa: E402

MANIFEST = ROOT / 'packaging' / 'recomplauncher.json'
RL = {'RECOMPLAUNCHER': '1'}
# Top-level keys of format 1 (https://recomplauncher.com/schema/recomplauncher.json); the launcher
# refuses a manifest with any other key.
TOP_KEYS = {'$schema', 'format', 'name', 'repo', 'game', 'inputs', 'start', 'prepare', 'config',
            'folders', 'exit_codes', 'settings', 'groups', 'saves', 'games', 'looks', 'mods',
            'actions', 'system'}
TOKEN = re.compile(r'\{[^{}]*\}')


def manifest():
    return json.loads(MANIFEST.read_text(encoding='utf-8'))


def port_env():
    values = {}
    for line in (ROOT / 'packaging' / 'port.env').read_text(encoding='utf-8').splitlines():
        m = re.match(r'(\w+)="([^"]*)"', line)
        if m:
            values[m.group(1)] = m.group(2)
    return values


def expand(path, install):
    """{install}/a/b -> <install>/a/b (the only token our paths use)."""
    assert path.startswith('{install}/'), path
    return Path(install, *path[len('{install}/'):].split('/'))


class ManifestShape(unittest.TestCase):
    def test_format_and_known_keys(self):
        m = manifest()
        self.assertEqual(1, m['format'])
        self.assertLessEqual(set(m), TOP_KEYS)

    def test_repo_is_this_project(self):
        # RecompLauncher drops a copied manifest whose repo does not match the release's repo.
        self.assertEqual('tabnul/the-last-guardian-definitive', manifest()['repo'])

    def test_paths_stay_in_the_install_folder(self):
        m = manifest()
        paths = list(m['saves'])
        paths += [p['path'] for entry in m.get('folders', {}).values() for p in entry]
        paths += [p['path'] for entry in m.get('config', []) for p in entry['file']]
        for path in paths:
            self.assertTrue(path.startswith('{install}/'), path)

    def test_only_tokens_we_fill(self):
        ids = {i['id'] for i in manifest()['inputs']}
        allowed = {'{install}', '{data}'} | {f'{{input:{i}}}' for i in ids}
        text = MANIFEST.read_text(encoding='utf-8')
        for token in TOKEN.findall(text.replace('"$schema"', '')):
            if token.startswith('{ "') or token.startswith('{"'):
                continue   # JSON objects, not tokens
            self.assertIn(token, allowed)


class StartCommand(unittest.TestCase):
    def test_programs_are_the_packaged_launcher(self):
        # packaging/launcher.spec freezes the launcher as PORT_NAME (.exe on Windows).
        name = port_env()['PORT_NAME']
        self.assertEqual([f'{name}.exe', name], manifest()['start']['program'])

    def test_play_mode_exists(self):
        self.assertEqual(['--play'], manifest()['start']['args'])
        source = (ROOT / 'launcher' / 'tlg_launcher.py').read_text(encoding='utf-8')
        self.assertIn("args[:1] == ['--play']", source)
        self.assertIn('tlg_run.main(', source)

    def test_game_folder_reaches_the_game(self):
        env = manifest()['start']['env']
        self.assertEqual({'TLG_GAME_DIR': '{input:game}'}, env)
        seen = {}

        def fake_launch(settings, seconds=0, **_):
            seen['game_dir'] = settings['game_dir']
            raise SystemExit(0)
        with tempfile.TemporaryDirectory() as game, \
                mock.patch.dict(os.environ, {**RL, 'TLG_GAME_DIR': game}), \
                mock.patch.object(tlg_run, 'check_game', return_value=[]), \
                mock.patch.object(tlg_run, 'prepare'), \
                mock.patch.object(tlg_run, 'launch', fake_launch), \
                mock.patch.object(tlg_run, 'attach_stdio'):
            with self.assertRaises(SystemExit):
                tlg_run.main(['--play'][1:])
            self.assertEqual(game, seen['game_dir'])


class GameInput(unittest.TestCase):
    def test_title_ids_are_known_discs(self):
        (game,) = manifest()['inputs']
        self.assertEqual('game', game['id'])
        self.assertEqual([{'type': 'folder'}], game['formats'])
        # Every disc the port runs (userdata.SERIALS), no more, no less; the help text names each.
        self.assertEqual(sorted(userdata.SERIALS), sorted(game['check']['ids']))
        self.assertEqual(set(userdata.SERIALS), set(tlg_run.LANGUAGES_BY_TITLE))
        for title in userdata.SERIALS:
            self.assertIn(title, game['help'])

    def test_checked_file_is_one_the_port_needs(self):
        name = manifest()['inputs'][0]['check']['file']
        with tempfile.TemporaryDirectory() as empty:
            problems = tlg_run.check_game(empty)
        self.assertTrue(any(name in str(detail) for _, detail in problems), problems)


class Places(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.install = self.root / 'install'
        # A player who moved the data folder with our launcher: RecompLauncher must not follow it.
        self.pointer = self.root / 'launcher.json'
        self.pointer.write_text(json.dumps({'user_dir': str(self.root / 'elsewhere')}), encoding='utf-8')

    def patched(self, env):
        # paths.py sets TLG_USER_DIR for every test; these tests need the real lookup order.
        base = {k: v for k, v in os.environ.items() if k not in ('RECOMPLAUNCHER', 'TLG_USER_DIR')}
        return [mock.patch.dict(os.environ, {**base, **env}, clear=True),
                mock.patch.object(tlg_run, 'PORT_DIR', self.install),
                mock.patch.object(userdata, 'pointer_path', lambda *a, **k: self.pointer)]

    def run_with(self, env, fn):
        patches = self.patched(env)
        for p in patches:
            p.start()
        try:
            return fn()
        finally:
            for p in reversed(patches):
                p.stop()

    def test_saves_are_where_the_game_writes_them(self):
        (saves,) = manifest()['saves']
        user = self.run_with(RL, tlg_run.user_dir)
        self.assertEqual(self.install / 'user', user)
        self.assertEqual(user / 'savedata', expand(saves, self.install))
        self.assertIn('savedata', userdata.MIGRATE)

    def test_settings_file_is_the_launchers(self):
        (config,) = manifest()['config']
        self.assertEqual('json', config['format'])
        path = self.run_with(RL, tlg_run.config_path)
        self.assertEqual(path, expand(config['file'][0]['path'], self.install))

    def test_logs_folder(self):
        (logs,) = manifest()['folders']['logs']
        with mock.patch.object(tlg_run, 'PORT_DIR', self.install):
            relative = tlg_run.LOG_DIR.relative_to(tlg_run.OUT_DIR.parent)
        self.assertEqual(self.install / relative, expand(logs['path'], self.install))

    def test_no_pointer_writes_under_recomplauncher(self):
        self.run_with(RL, lambda: userdata.write_pointer({'user_dir': 'x'}))
        self.assertNotIn('"x"', self.pointer.read_text(encoding='utf-8'))

    # ---- everything else unchanged
    def test_other_starts_keep_the_pointer_and_per_user_settings(self):
        if True:
            user = self.run_with({}, tlg_run.user_dir)
            self.assertEqual(self.root / 'elsewhere', user)
            self.assertEqual('pointer', self.run_with({}, userdata.user_dir_source))
            path = self.run_with({}, tlg_run.config_path)
            self.assertEqual(('tlg-launcher', 'settings.json'), path.parts[-2:])
            self.assertNotEqual(self.install / 'user' / 'settings.json', path)

    def test_only_the_exact_value_counts(self):
        for value in ('0', '', 'true', 'yes'):
            self.assertFalse(userdata.external_launcher({'RECOMPLAUNCHER': value}), value)
        self.assertTrue(userdata.external_launcher(RL))


class UpdateNotice(unittest.TestCase):
    def test_off_under_recomplauncher(self):
        with mock.patch.dict(os.environ, RL), \
                mock.patch.object(update_check, 'latest', side_effect=AssertionError('asked GitHub')):
            self.assertIsNone(update_check.check(ROOT))

    def test_unchanged_otherwise(self):
        clean = {k: v for k, v in os.environ.items() if k != 'RECOMPLAUNCHER'}
        with mock.patch.dict(os.environ, clean, clear=True), \
                mock.patch.object(update_check, 'own_version', return_value='v0.1.0-release'), \
                mock.patch.object(update_check, 'latest', return_value=('v9.0.0-release', 'url')) as latest:
            self.assertEqual(('v9.0.0-release', 'url'), update_check.check(ROOT))
            latest.assert_called_once()


class SettingsPage(unittest.TestCase):
    """Every key, default and choice on RecompLauncher's settings page against the launcher."""
    GAME_DISPLAY_MODES = ('windowed', 'borderless', 'fullscreen')

    def settings(self):
        return manifest()['settings']

    def test_keys_exist_with_the_same_defaults(self):
        for row in self.settings():
            for key, raw in row['defaults'].items():
                self.assertIn(key, tlg_run.DEFAULT_SETTINGS, row['id'])
                self.assertEqual(tlg_run.DEFAULT_SETTINGS[key], json.loads(raw), key)

    def test_choices_are_values_the_launcher_takes(self):
        allowed = {
            'resolution': set(tlg_run.RESOLUTIONS),
            'frame_rate': set(tlg_run.FRAME_RATES),
            'display_mode': {m.capitalize() for m in self.GAME_DISPLAY_MODES},
            'vsync': {True, False},
            'show_fps': {True, False},
            'recomp_start': {'game', 'launcher'},
        }
        keys = set()
        for row in self.settings():
            self.assertGreaterEqual(len(row['choices']), 2, row['id'])
            for choice in row['choices']:
                for key, raw in choice['set'].items():
                    keys.add(key)
                    value = json.loads(raw)
                    self.assertIs(type(tlg_run.DEFAULT_SETTINGS[key]), type(value), key)
                    self.assertIn(value, allowed[key], f'{key}={raw}')
            self.assertIn(json.loads(next(iter(row['defaults'].values()))),
                          [json.loads(v) for c in row['choices'] for v in c['set'].values()], row['id'])
        self.assertEqual(set(allowed), keys, 'a page key without a check here (add it to allowed)')

    def test_every_resolution_is_offered(self):
        (row,) = [r for r in self.settings() if r['id'] == 'resolution']
        offered = [json.loads(c['set']['resolution']) for c in row['choices']]
        self.assertEqual(tlg_run.RESOLUTIONS, offered)

    def test_every_frame_rate_is_offered(self):
        (row,) = [r for r in self.settings() if r['id'] == 'frame_rate']
        offered = [json.loads(c['set']['frame_rate']) for c in row['choices']]
        self.assertEqual(tlg_run.FRAME_RATES, offered)

    def test_every_display_mode_is_offered(self):
        (row,) = [r for r in self.settings() if r['id'] == 'display_mode']
        offered = [json.loads(c['set']['display_mode']).lower() for c in row['choices']]
        self.assertEqual(list(self.GAME_DISPLAY_MODES), offered)

    def test_display_modes_are_the_games(self):
        source = (ROOT / 'platform' / 'settings' / 'tlg_graphics.h').read_text(encoding='utf-8')
        for mode in self.GAME_DISPLAY_MODES:
            self.assertIn(f'"{mode}"', source)

    def test_page_values_reach_tlg_ini(self):
        """A settings.json written by RecompLauncher (only page keys) loads and goes into tlg.ini."""
        with tempfile.TemporaryDirectory() as temp:
            install = Path(temp)
            (install / 'user').mkdir()
            page = {'resolution': '2560x1440', 'frame_rate': '60', 'display_mode': 'Borderless',
                    'vsync': False, 'show_fps': True}
            (install / 'user' / 'settings.json').write_text(json.dumps(page), encoding='utf-8')
            base = {k: v for k, v in os.environ.items() if k != 'TLG_USER_DIR'}
            with mock.patch.dict(os.environ, {**base, **RL}, clear=True),                     mock.patch.object(tlg_run, 'PORT_DIR', install):
                settings = tlg_run.load_settings()
                for key, value in page.items():
                    self.assertEqual(value, settings[key], key)
                tlg_run.update_ini(install / 'user' / 'tlg.ini', {
                    'display_mode': str(settings['display_mode']).lower(),
                    'vsync': int(bool(settings['vsync'])),
                    'show_fps': int(bool(settings['show_fps']))})
                ini = tlg_run.read_ini(install / 'user' / 'tlg.ini')
            self.assertEqual({'display_mode': 'borderless', 'vsync': '0', 'show_fps': '1'}, ini)


class StartWith(unittest.TestCase):
    """The page's "Start with" choice: the game at once, or our launcher window first."""
    def test_only_under_recomplauncher(self):
        window = {'recomp_start': 'launcher'}
        self.assertTrue(tlg_run.recomp_window(window, RL))
        self.assertFalse(tlg_run.recomp_window({'recomp_start': 'game'}, RL))
        self.assertFalse(tlg_run.recomp_window(window, {}))   # Steam shortcuts and others: always --play
        # Default: the full launcher, so new players see everything the port offers.
        self.assertTrue(tlg_run.recomp_window(dict(tlg_run.DEFAULT_SETTINGS), RL))
        self.assertFalse(tlg_run.recomp_window(dict(tlg_run.DEFAULT_SETTINGS), {}))

    def test_launcher_main_uses_it(self):
        source = (ROOT / 'launcher' / 'tlg_launcher.py').read_text(encoding='utf-8')
        self.assertIn("args[:1] == ['--play'] and not tlg_run.recomp_window()", source)
        self.assertIn("self.settings['game_dir'] = os.environ['TLG_GAME_DIR']", source)

    def test_menu_keys_in_the_help_are_the_ports(self):
        # The help texts name the keys that open the port's menu; README-player.md has the real ones.
        readme = (ROOT / 'packaging' / 'README-player.md').read_text(encoding='utf-8')
        self.assertIn('**Insert** (or R3 + L2 on a controller): opens the port', readme)
        text = MANIFEST.read_text(encoding='utf-8')
        self.assertIn('Insert (or R3 + L2', text)


class Packaging(unittest.TestCase):
    def test_both_packages_carry_it_at_the_top(self):
        for script in ('windows/package.sh', 'linux/package.sh'):
            text = (ROOT / 'packaging' / script).read_text(encoding='utf-8')
            self.assertIn('cp packaging/recomplauncher.json "$dest/"', text, script)
            self.assertIn('check_package.sh "$dest"', text, script)
        check = (ROOT / 'packaging' / 'check_package.sh').read_text(encoding='utf-8')
        self.assertIn('"$dest/recomplauncher.json"', check)

    def test_against_the_published_schema(self):
        """Optional: TLG_RL_SCHEMA=<downloaded recomplauncher.json schema>, needs jsonschema."""
        path = os.environ.get('TLG_RL_SCHEMA')
        if not path:
            self.skipTest('TLG_RL_SCHEMA not set')
        try:
            import jsonschema
        except ImportError:
            self.skipTest('jsonschema not installed')
        jsonschema.validate(manifest(), json.loads(Path(path).read_text(encoding='utf-8')))


if __name__ == '__main__':
    unittest.main()
