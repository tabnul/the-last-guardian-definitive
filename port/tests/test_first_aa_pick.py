# SPDX-License-Identifier: GPL-2.0-or-later
"""The launcher's first anti-aliasing pick (tlg_run.first_aa_pick / select_first_aa, owner 2026-12-15):
with nothing chosen yet the launcher selects DLSS on an NVIDIA RTX card with the DLSS files, else FSR 4
on an RX 9000 card, else FSR 3.1, and writes it to tlg.ini; a choice that exists is never touched."""
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

from paths import ROOT
sys.path.insert(0, str(ROOT / 'launcher'))
import tlg_run  # noqa: E402

RTX = (0x10de, 0x2684, 'NVIDIA GeForce RTX 4090')
GTX = (0x10de, 0x1c82, 'NVIDIA GeForce GTX 1050 Ti')
RX9070 = (0x1002, 0x7550, 'AMD Radeon RX 9070 XT')
RX7900 = (0x1002, 0x744c, 'AMD Radeon RX 7900 XTX')
DECK = (0x1002, 0x163f, 'AMD Custom GPU 0405')
ARC = (0x8086, 0x56a0, 'Intel(R) Arc(TM) A770 Graphics')


class FirstAaPick(unittest.TestCase):
    def pick(self, card, ini=None, dlss_files=True, fsr4_files=True):
        with mock.patch.object(tlg_run, 'missing_files', return_value=[] if dlss_files else ['tlg_dlss.dll']), \
             mock.patch.object(tlg_run, 'fsr4_installed', return_value=fsr4_files):
            return tlg_run.first_aa_pick(card, ini or {})

    def test_cards(self):
        self.assertEqual(self.pick(RTX), 'dlss')
        self.assertEqual(self.pick(GTX), 'fsr3')       # NVIDIA without RTX: no DLSS
        self.assertEqual(self.pick(RX9070), 'fsr4')    # RDNA 4: FSR 4 runs fast
        self.assertEqual(self.pick(RX7900), 'fsr3')    # FSR 4 runs (INT8) but slowly: not the pick
        self.assertEqual(self.pick(DECK), 'fsr3')
        self.assertEqual(self.pick(ARC), 'fsr3')

    def test_files_and_failed_checks(self):
        self.assertEqual(self.pick(RTX, dlss_files=False), 'fsr3')
        self.assertEqual(self.pick(RTX, {'dlss_supported': '0'}), 'fsr3')  # the game's check said no
        self.assertEqual(self.pick(RX9070, fsr4_files=False), 'fsr3')
        self.assertEqual(self.pick(RX9070, {'fsr4_supported': '0'}), 'fsr3')


class SelectFirstAa(unittest.TestCase):
    def run_select(self, ini_text, card=RTX):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / 'tlg.ini'
            if ini_text is not None:
                path.write_text(ini_text, encoding='utf-8')
            with mock.patch.object(tlg_run, 'user_dir', return_value=Path(tmp)), \
                 mock.patch.object(tlg_run, 'gpu_card', return_value=card), \
                 mock.patch.object(tlg_run, 'missing_files', return_value=[]), \
                 mock.patch.object(tlg_run, 'fsr4_installed', return_value=True):
                picked = tlg_run.select_first_aa({})
            ini = tlg_run.read_ini(path) if path.is_file() else {}
            return picked, ini

    def test_fresh_install_selects(self):
        picked, ini = self.run_select(None)
        self.assertEqual(picked, 'dlss')
        self.assertEqual((ini.get('aa_row'), ini.get('upscaler')), ('1', 'dlss'))
        picked, ini = self.run_select('preset=0\n', RX9070)
        self.assertEqual((picked, ini.get('aa_row'), ini.get('upscaler'), ini.get('preset')), ('fsr4', '1', 'fsr4', '0'))

    def test_existing_choice_untouched(self):
        picked, ini = self.run_select('aa_row=1\nupscaler=fsr3\n')
        self.assertIsNone(picked)
        self.assertEqual(ini.get('upscaler'), 'fsr3')

    def test_aa_off_untouched(self):
        picked, ini = self.run_select('dlaa=0\n')
        self.assertIsNone(picked)
        self.assertNotIn('aa_row', ini)

    def test_unknown_card_leaves_it_to_the_game(self):
        picked, ini = self.run_select(None, card=None)
        self.assertIsNone(picked)
        self.assertNotIn('aa_row', ini)


if __name__ == '__main__':
    unittest.main()
