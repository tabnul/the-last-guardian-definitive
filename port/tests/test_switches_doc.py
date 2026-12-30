# SPDX-License-Identifier: GPL-2.0-or-later
"""docs/switches.md lists every TLG_* environment switch: each switch the game, the launcher or the
build scripts read has a row there, and each row is a switch that still exists. A new switch without
a row (or a removed switch whose row stays behind) fails here."""
import re
import unittest

from paths import ROOT

DOC = ROOT / 'docs' / 'switches.md'
NAMES = ROOT / 'arico' / 'diag' / 'switch_names.inc'
ROW = re.compile(r'^\|\s*`(TLG_[A-Z0-9_]+)`\s*\|', re.M)
TOKEN = re.compile(r'\bTLG_[A-Z0-9_]+\b')

# Where a switch is read, per kind of file. C/C++: any quoted name (getenv, the Flag/Number/
# the tlg.ini override table) and the C files' switch_on(TLG_NAME) of platform/switches.h. Python: os.environ /
# env lookups. Shell: $NAME.
READS = {
    ('.c', '.cpp', '.h', '.hpp', '.inc'): re.compile(r'"(TLG_[A-Z0-9_]+)"|\bswitch_\w+\((TLG_[A-Z0-9_]+)'),
    ('.py',): re.compile(r'(?:environ\.get|env\.get|getenv)\(\s*[\'"](TLG_[A-Z0-9_]+)|environ\[[\'"](TLG_[A-Z0-9_]+)'),
    ('.sh',): re.compile(r'\$\{?(TLG_[A-Z0-9_]+)'),
}
# Every read of the environment in our C and C++ code. The first line is the one place that reads a TLG_* switch; the others ask for
# names that are not ours (Windows, the Linux desktop).
CODE = ('.c', '.cc', '.cpp', '.h', '.hpp', '.inc', '.inl')
CODE_FOLDERS = ('arico', 'platform', 'src', 'tools', 'packaging', 'ui', 'app', 'gpu/dlss_bridge')
ENVIRONMENT = re.compile(r'(?:getenv|dupenv|GetEnvironmentVariable|SDL_GetEnv)\w*\s*\(\s*([^()]*)', re.I)
MAY_READ = {
    'platform/switch_text.h': {'names[index]'},
    'app/tlg_gamecheck.cpp': {'"XDG_CURRENT_DESKTOP"', '"GAMESCOPE_WAYLAND_DISPLAY"'},
    'ui/tlg_lang.h': {'"WINDIR"'},
    'packaging/tlg-entry.c': {'name'},  # the Linux package's start program: takes the host's library folders away
}
WRITTEN = ('TLG_GPU_USER_DIR',)  # the program sets these while it runs: a reader that keeps the first value would be wrong
SKIP = ('third_party', 'tests', 'out', 'build', 'node_modules', '.venv')


def source_files():
    for path in ROOT.rglob('*'):
        rel = path.relative_to(ROOT).parts
        if path.is_file() and not any(part in SKIP or part.startswith('build') for part in rel[:-1]):
            if any(path.suffix in suffixes for suffixes in READS):
                yield path


def scan():
    read, mentioned = set(), set()
    for path in source_files():
        text = path.read_text(encoding='utf-8', errors='replace')
        mentioned.update(TOKEN.findall(text))
        for suffixes, pattern in READS.items():
            if path.suffix in suffixes:
                for match in pattern.finditer(text):
                    read.update(name for name in match.groups() if name)
    return read, mentioned


class SwitchesDocTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.rows = ROW.findall(DOC.read_text(encoding='utf-8'))
        cls.read, cls.mentioned = scan()

    def test_every_switch_has_a_row(self):
        missing = sorted(self.read - set(self.rows))
        self.assertFalse(missing, 'switches without a row in docs/switches.md: %s' % ', '.join(missing))

    def test_every_row_is_a_switch_that_still_exists(self):
        stale = sorted(set(self.rows) - self.mentioned)
        self.assertFalse(stale, 'rows in docs/switches.md for switches nothing uses: %s' % ', '.join(stale))

    def test_one_row_per_switch(self):
        seen = set()
        twice = sorted({name for name in self.rows if name in seen or seen.add(name)})
        self.assertFalse(twice, 'switches with more than one row: %s' % ', '.join(twice))

    def test_the_readers_list(self):
        """arico/diag/switch_names.inc: the names the one switch reader accepts."""
        blocks = [re.findall(r'^TLG_SWITCH\((\w+)\)$', block, re.M) for block in NAMES.read_text(encoding='utf-8').split('\n\n')]
        names = [name for block in blocks for name in block]
        self.assertTrue(names)
        self.assertEqual(len(names), len(set(names)), 'list each name once')
        for block in blocks:
            self.assertEqual(block, sorted(block), 'keep each block sorted')
        unread = ['TLG_' + name for name in names if 'TLG_' + name not in self.read]
        self.assertFalse(unread, 'listed names nothing reads: %s' % ', '.join(unread))

    def test_our_library_patches_read_no_environment(self):
        """A library of others takes its settings from its caller: our changes to it (gpu/patches) add no read of the environment."""
        patches = sorted((ROOT / 'gpu' / 'patches').rglob('*.patch'))
        self.assertTrue(patches)
        for path in patches:
            added = '\n'.join(re.findall(r'^\+(.*)', path.read_text(encoding='utf-8', errors='replace'), re.M))
            self.assertFalse([match.group(0) for match in ENVIRONMENT.finditer(added)], path.name)
            self.assertFalse(TOKEN.findall(added), path.name)

    def test_only_one_place_reads_the_environment(self):
        raw, kept = {}, []
        for folder in CODE_FOLDERS:
            self.assertTrue((ROOT / folder).is_dir(), folder)  # a moved folder must not leave the check without files
            for path in (ROOT / folder).rglob('*'):
                if path.suffix in CODE and path.is_file():
                    text, name = path.read_text(encoding='utf-8', errors='replace'), path.relative_to(ROOT).as_posix()
                    asked = {match.strip() for match in ENVIRONMENT.findall(text)}
                    if asked:
                        raw[name] = asked
                    kept += [f'{name}: {w}' for w in WRITTEN if re.search(r'\b(?:Raw|IsSet|On|Int|U64|Hex|Float|Text|Mode)\(\s*"%s"' % w, text)]
        self.assertEqual(raw, MAY_READ, 'read a switch with Core::Diag (arico/diag/switch_reader.h) or, in C and platform/, with platform/switches.h')
        self.assertFalse(kept, 'the program writes this switch: read it with Core::Diag::Current')


if __name__ == '__main__':
    unittest.main()
