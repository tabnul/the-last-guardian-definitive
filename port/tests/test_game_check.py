# SPDX-License-Identifier: GPL-2.0-or-later
"""The game folder check (launcher/game_check.py) on small made-up folders: a complete one, an archive cut off as by FTP or
FAT32, the update missing, the update folder alone, an empty folder. The archives are tiny PSARC files built here (header,
table of contents, zlib blocks), never game data."""
import random
import struct
import sys
import tempfile
import unittest
import zlib
from pathlib import Path
from unittest import mock

from paths import ROOT
sys.path.insert(0, str(ROOT / 'launcher'))
sys.path.insert(0, str(ROOT / 'scripts'))
import game_check  # noqa: E402

BLOCK = 0x10000
CONTENT = random.Random(1).randbytes(230_000)     # packs to about its own size, like real archive content


def psarc(files):
    """A PSARC archive holding files (list of bytes), each zlib-packed in 64 KiB blocks; entry 0 is the name list."""
    entries = [b'\n'.join(f'f{i}'.encode() for i in range(len(files)))] + list(files)
    sizes, packed = [], []
    for data in entries:
        chunks = []
        for i in range(0, len(data), BLOCK):
            raw = data[i:i + BLOCK]
            packed_raw = zlib.compress(raw)
            chunks.append(packed_raw if len(packed_raw) < len(raw) else raw)   # stored as is when packing does not help
        packed.append(chunks)
    count, ent_size = len(entries), 30
    total_blocks = sum(len(c) for c in packed)
    toc_len = 32 + count * ent_size + 2 * total_blocks
    toc, block_sizes, offset, first = b'', b'', toc_len, 0
    for data, chunks in zip(entries, packed):
        toc += b'\0' * 16 + struct.pack('>I', first) + len(data).to_bytes(5, 'big') + offset.to_bytes(5, 'big')
        for chunk in chunks:
            block_sizes += struct.pack('>H', 0 if len(chunk) == BLOCK else len(chunk))   # 0: one whole block
            offset += len(chunk)
        first += len(chunks)
    header = struct.pack('>4sI4sIIIII', b'PSAR', 0x10004, b'zlib', toc_len, ent_size, count, BLOCK, 0)
    return header + toc + block_sizes + b''.join(b''.join(c) for c in packed)


def make_game(folder, update=True, cut=None):
    folder = Path(folder)
    (folder / 'sce_module').mkdir(parents=True)
    (folder / 'sce_sys').mkdir()
    for name in game_check.NEEDED:
        (folder / name).write_bytes(b'x')
    names = list(game_check.MAIN_ARCHIVES) + ([f'{a}p' for a in game_check.MAIN_ARCHIVES] if update else [])
    for name in names:
        data = psarc([CONTENT, b'small'])     # 230 KB that does not compress: four blocks for the first file
        if name == cut:
            data = data[:len(data) - 5000]
        (folder / f'{name}.psarc').write_bytes(data)
    return folder


class GameCheckTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        game_check._cache.clear()
        # eboot.bin and param.sfo here are stand-ins: the version and region checks have their own tests in tlg_run
        patcher = mock.patch('tlg_run.game_version', return_value=None)
        patcher.start(); self.addCleanup(patcher.stop)

    def keys(self, folder):
        return [p.key for p in game_check.check(str(folder))]

    def test_complete_folder_has_no_errors(self):
        game = make_game(Path(self.tmp.name) / 'game')
        self.assertEqual([p for p in game_check.check(str(game)) if p.level == 'error'], [])

    def test_cut_off_archive_is_found_with_its_size(self):
        game = make_game(Path(self.tmp.name) / 'game', cut='trico_002')
        problems = [p for p in game_check.check(str(game)) if p.key == 'cut_off']
        self.assertEqual(len(problems), 1)
        self.assertIn('trico_002.psarc', problems[0].title)
        self.assertEqual(problems[0].level, 'error')

    def test_shortfall_counts_the_missing_bytes(self):
        whole = psarc([CONTENT])
        path = Path(self.tmp.name) / 'a.psarc'
        path.write_bytes(whole[:-1234])
        self.assertEqual(game_check.archive_shortfall(path), 1234)
        path.write_bytes(whole)
        self.assertEqual(game_check.archive_shortfall(path), 0)
        path.write_bytes(b'not an archive')
        self.assertIsNone(game_check.archive_shortfall(path))

    def test_missing_update(self):
        game = make_game(Path(self.tmp.name) / 'game', update=False)
        self.assertIn('no_update', self.keys(game))

    def test_update_folder_alone(self):
        folder = Path(self.tmp.name) / 'patch'
        folder.mkdir()
        (folder / 'eboot.bin').write_bytes(b'x')
        (folder / 'trico_bootp.psarc').write_bytes(psarc([b'u']))
        self.assertEqual(self.keys(folder), ['update_only'])

    def test_empty_folder_is_not_a_game(self):
        self.assertEqual(self.keys(self.tmp.name), ['not_a_game'])

    def test_missing_module_is_named(self):
        game = make_game(Path(self.tmp.name) / 'game')
        (game / 'sce_module' / 'libc.prx').unlink()
        problem = next(p for p in game_check.check(str(game)) if p.key == 'missing')
        self.assertIn('sce_module/libc.prx', problem.fix)


if __name__ == '__main__':
    unittest.main()
