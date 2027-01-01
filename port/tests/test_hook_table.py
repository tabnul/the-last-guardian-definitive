"""The hook table must be complete and must fit the game as it is when the hooks go in.

The installer is all or nothing: one address with other bytes than expected and no hook is installed, and the game restarted forever
(118bf9d3b: a fix of probe.c had patched a hook's address first; #179: three discs had no table). No game is needed here:
port/tools/migration/hook_table.py reads the table and the sources.

After a change made on purpose: python port/tools/migration/hook_table.py --write, and look at the difference in git.
"""
import json
import os
import re
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

from paths import ROOT

# TLG_GUARD_PORT: another port folder to judge (used to prove that the guard sees the faults of the past)
PORT = Path(os.environ.get('TLG_GUARD_PORT') or ROOT)
sys.path[:0] = [str(ROOT / 'tools/migration'), str(ROOT / 'scripts')]
import cppscan  # noqa: E402
import hook_table  # noqa: E402
import tlg_patches  # noqa: E402

# Shorter than the 5 bytes of the jump, on purpose
SHORT_EXPECT = {'A18_GarlicSize': 'the launcher changes the number in this instruction (more graphics memory), so only its first two bytes are fixed'}
# Addresses of probe.c in or right before the bytes of a hook that are only read there, never written
READ_ONLY = {
    ('install_bind_guard', '0x01ee5130', 'InstanceLoop'): 'the target of the call it wraps, not the place it writes to',
    ('install_bind_guard', '0x01ee7814', 'InstRefreshClaim'): 'compares the bytes to know the game version',
    ('install_bind_guard', '0x01ee83f3', 'InstRefreshLateClear'): 'compares the bytes to know the game version',
    # these three call the game's NameIntern; code_differs in src/probe.c allows the jump of its hook there
    ('install_pause_quit', '0x01e45240', 'NameIntern'): 'calls the function, writes nothing there',
    ('install_title_quit', '0x01e45240', 'NameIntern'): 'calls the function, writes nothing there',
    ('install_pc_door', '0x01e45240', 'NameIntern'): 'calls the function, writes nothing there',
    ('install_lua_hook', '0x01e7e430', 'LuaDumpLoadBuffer'): 'the target of the calls it wraps',
    ('install_reinit_lock', '0x01c45170', 'RenderDataCreate'): 'the target of the calls it wraps',
}


class TableTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.table = hook_table.Table(PORT)
        cls.committed = json.loads(cppscan.read(hook_table.BASELINE))

    def test_the_counts_are_the_committed_ones(self):
        self.assertEqual(self.table.counts(), self.committed['counts'])

    def test_no_new_address_with_two_hooks(self):
        """Two hooks on one address run in the order of the table (the last one installed first), so the order counts as well."""
        self.assertEqual(self.table.shared(), self.committed['shared'])

    def test_every_hook_is_the_committed_one(self):
        """Address, mode, handler and expected bytes: a wrong one of these is still a table that reads well."""
        self.assertEqual(hook_table.differences(self.table.baseline(), self.committed), [], 'If on purpose: python port/tools/migration/hook_table.py --write')

    def test_no_hook_writes_into_the_next_one(self):
        self.assertEqual(self.table.too_close(), [])

    def test_names_are_unique_and_modes_known(self):
        names = [h.name for h in self.table.hooks]
        self.assertEqual(sorted({n for n in names if names.count(n) > 1 or not n}), [])
        self.assertEqual({h.mode for h in self.table.hooks} - set(hook_table.MODES), set())

    def test_every_hook_checks_the_bytes_it_replaces(self):
        """Without 'expect' the installer writes the hook into whatever is there."""
        bad = [h.name for h in self.table.hooks if not re.fullmatch(r'(?:[0-9a-f]{2})+', h.expect or '')
               or (len(h.expect) // 2 < hook_table.JUMP and h.name not in SHORT_EXPECT)]
        self.assertEqual(bad, [])


class ScriptTests(unittest.TestCase):
    """The check itself: its exit code is 1 when something in the table changed."""

    def run_on(self, change):
        """(exit code, what it printed) for a copy of the table with `change` made to its hooks."""
        data = json.loads(cppscan.read(hook_table.Table(ROOT).path))
        change(data['hooks'])
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / hook_table.Table(ROOT).path.relative_to(ROOT)
            path.parent.mkdir(parents=True)
            path.write_text(json.dumps(data), encoding='utf-8')
            r = subprocess.run([sys.executable, str(ROOT / 'tools/migration/hook_table.py'), '--port', tmp], capture_output=True, text=True)
        self.assertEqual(r.stderr, '')
        return r.returncode, r.stdout

    def test_the_table_as_it_is(self):
        self.assertEqual(self.run_on(lambda hooks: None)[0], 0)

    def test_every_change_of_a_hook_is_seen(self):
        def swap(hooks):
            a, b = [h for h in hooks if h['mode'] == 'call'][:2]
            a['handler'], b['handler'] = b['handler'], a['handler']

        changes = {'address': lambda hooks: hooks[0].update(game_address=hex(int(hooks[0]['game_address'], 16) + 0x10)),
                   'mode': lambda hooks: hooks[0].update(mode='mid'), 'expect': lambda hooks: hooks[0].update(expect='90' * 8), 'swap': swap,
                   'gone': lambda hooks: hooks.pop(0), 'name': lambda hooks: hooks[0].update(name='Renamed')}
        for what, change in changes.items():
            with self.subTest(what):
                code, said = self.run_on(change)
                self.assertEqual(code, 1)
                self.assertIn('hooks DrawIndexedCommon: baseline', said)


class CodeTests(unittest.TestCase):
    """The table against the code that uses it."""

    @classmethod
    def setUpClass(cls):
        cls.table = hook_table.Table(PORT)
        cls.sources = cppscan.load_renderer(PORT)

    def test_every_handler_exists(self):
        known = hook_table.handler_names(self.sources)
        self.assertGreater(len(known), 400)
        self.assertEqual([(h.name, h.handler) for h in self.table.hooks if h.handler and h.handler not in known], [])
        self.assertEqual([h.name for h in self.table.hooks if h.mode in ('call', 'mid', 'replace') and not h.handler], [])

    def test_the_lookup_asks_every_finder(self):
        """A Find...Handler that hook_lookup.cpp does not call: its handlers exist, but no hook gets them."""
        finders = {name for s in self.sources for name, _, _ in s.functions if name.startswith('Find') and name.endswith('Handler')} - {'FindHandler'}
        self.assertGreater(len(finders), 10)
        lookup = next(s for s in self.sources if s.name.replace('\\', '/').endswith('binding/hook_lookup.cpp'))
        self.assertEqual({f for f in finders if '&' + f not in lookup.code}, set())

    def test_every_hook_asked_for_by_name_is_in_the_table(self):
        """OriginalEntry of an unknown name is 0: a call to address 0."""
        used = hook_table.names_used(self.sources)
        self.assertGreater(len(used), 40)
        self.assertEqual({n: f for n, f in used.items() if n not in {h.name for h in self.table.hooks}}, {})


class OtherWritersTests(unittest.TestCase):
    """What else changes the game's code. One changed byte under a hook and all hooks stay out."""

    @classmethod
    def setUpClass(cls):
        cls.table = hook_table.Table(PORT)

    def test_no_fix_of_the_loader_touches_a_hook(self):
        self.assertGreater(len(hook_table.installers(PORT)), 10)
        self.assertEqual([c for c in hook_table.clashes(self.table, PORT) if c not in READ_ONLY], [])

    def test_no_patch_of_the_launcher_touches_a_hook(self):
        writes = [(name, address, new) for name, patch in tlg_patches.PATCHES.items() for address, _, new, *_ in patch]
        writes += [('logos', address, new) for address, _, new, *_ in tlg_patches.LOGO_WRITES]
        for name, value in vars(tlg_patches).items():  # the patches that are worked out at the start: their whole range counts
            if name.endswith('_EXPECTED') and hasattr(tlg_patches, name[:-9]):
                writes.append((name, getattr(tlg_patches, name[:-9]), value))
        writes.append(('RESOLUTION', tlg_patches.RESOLUTION_ENTRY, tlg_patches.RESOLUTION_EXPECTED))
        writes += [('GARLIC_PRO_CMOVES', address, expected) for address, expected, *_ in tlg_patches.GARLIC_PRO_CMOVES]
        writes.append(('MENU_EXPECTED', tlg_patches.MENU_OFFSET + tlg_patches.IMAGE_BASE, tlg_patches.MENU_EXPECTED))
        writes.append(('GUIDE_LIST', tlg_patches.GUIDE_LIST, bytes(tlg_patches.GUIDE_LIST_SIZE)))
        self.assertGreater(len(writes), 15)
        hit = {(name, h.name) for name, address, new in writes
               for h in self.table.hit_by(address, address + len(new if isinstance(new, bytes) else bytes.fromhex(new)))}
        self.assertEqual(hit, {('GARLIC_SIZE_EXPECTED', 'A18_GarlicSize')})  # see SHORT_EXPECT


class DiscTests(unittest.TestCase):
    def test_every_supported_disc_has_the_table(self):
        accepted = hook_table.accepted_discs(PORT)
        self.assertGreaterEqual(len(accepted), 4)
        for place, serials in hook_table.listed_discs(PORT).items():
            self.assertEqual(serials, accepted, place)

    def test_the_build_puts_the_table_in_the_program(self):
        self.assertEqual(hook_table.embedded_table(PORT), hook_table.Table(PORT).path)
        source = cppscan.read(PORT / 'arico/binding/native_builtin_data.cpp')
        for suffix in ('.hooks.json', '.lua_patches.json'):
            named = re.search(r'suffix == "' + re.escape(suffix) + r'"\)\s*\{\s*source = "built in \(([^)]+)\)"', source).group(1)
            # the log line keeps the folder it always named; the file is in the binding folder
            self.assertTrue((PORT / 'arico/binding/data' / Path(named).name).is_file(), named)


if __name__ == '__main__':
    unittest.main()
