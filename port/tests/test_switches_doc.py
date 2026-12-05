# SPDX-License-Identifier: GPL-2.0-or-later
"""docs/switches.md lists every TLG_* environment switch: each switch the game, the launcher or the
build scripts read has a row there, and each row is a switch that still exists. A new switch without
a row (or a removed switch whose row stays behind) fails here."""
import re
import unittest

from paths import ROOT

DOC = ROOT / 'docs' / 'switches.md'
ROW = re.compile(r'^\|\s*`(TLG_[A-Z0-9_]+)`\s*\|', re.M)
TOKEN = re.compile(r'\bTLG_[A-Z0-9_]+\b')

# Where a switch is read, per kind of file. C/C++: any quoted name (getenv, the Flag/Number/
# env_fraction helpers, the tlg.ini override table). Python: os.environ / env lookups. Shell: $NAME.
READS = {
    ('.c', '.cpp', '.h', '.hpp', '.inc'): re.compile(r'"(TLG_[A-Z0-9_]+)"'),
    ('.patch',): re.compile(r'^\+.*getenv\("(TLG_[A-Z0-9_]+)"', re.M),
    ('.py',): re.compile(r'(?:environ\.get|env\.get|getenv)\(\s*[\'"](TLG_[A-Z0-9_]+)|environ\[[\'"](TLG_[A-Z0-9_]+)'),
    ('.sh',): re.compile(r'\$\{?(TLG_[A-Z0-9_]+)'),
}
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


if __name__ == '__main__':
    unittest.main()
