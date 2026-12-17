# SPDX-License-Identifier: GPL-2.0-or-later
"""The foxtail toy (launcher/foxtail.py) is built on the player's PC, in one archive with the ICO horns:
every machine must get the same bytes for the toy, and the generator must not read any file. Only the
toy's own files are checked here, so a change to the horns (tests/test_ico_horns.py) leaves this alone."""
import builtins
import hashlib
import sys
import tempfile
import unittest
from pathlib import Path

from paths import ROOT
sys.path.insert(0, str(ROOT / 'launcher'))
import foxtail  # noqa: E402
import ico_horns  # noqa: E402

APPROVED = '278eab929c19af89facdbc68ff251242b70232e4bb43fb15893f99df809b1ff6'   # the toy's own files


class Foxtail(unittest.TestCase):
    def test_same_bytes_everywhere(self):
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder) / 'foxtail_toy.psarc'
            ico_horns.write_psarc(str(path), foxtail.build_toy())
            self.assertEqual(hashlib.sha256(path.read_bytes()).hexdigest(), APPROVED)

    def test_archive_is_horns_plus_toy(self):
        horns, toy, files = ico_horns.build(), foxtail.build_toy(), foxtail.build()
        self.assertFalse(set(horns) & set(toy))
        self.assertEqual(files, {**horns, **toy})

    def test_reads_no_file(self):
        real, opened = builtins.open, []

        def watched(file, mode='r', *args, **kwargs):
            opened.append((str(file), mode))
            return real(file, mode, *args, **kwargs)

        builtins.open = watched
        try:
            files = foxtail.build()
        finally:
            builtins.open = real
        self.assertEqual(opened, [])
        self.assertIn('game/assets/props/level/foxtail_toy/foxtail_toy.bod', files)


if __name__ == '__main__':
    unittest.main()
