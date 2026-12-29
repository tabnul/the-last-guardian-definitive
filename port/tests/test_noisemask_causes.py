"""noisemask.py reads the CAUSES field of noise-ignore.txt (comma list) the way sweep.py uses it: no game, no pictures."""
import os
import sys
import tempfile
import unittest

import paths

sys.path.insert(0, str(paths.ROOT / 'tools' / 'vkb-sweep'))
import noisemask  # noqa: E402

GARDEN = ("confirmed s04_FirstAntenna FA_c01_GardenTerrace_001 0.47% foliage,boy,moving,own-limit | moving-things mask "
          "0.47% left out; owner decision 2026-11-19 (PR 33)\n")
THREE = "confirmed s03_Canyon CA_c01_StatueBreakEnd_001 0.58% boy,takes=3,moving,own-limit | 3-photo mask\n"
PLAIN = "proposed s03_Canyon CA_d01_ChainRoom_001 1.20% boy,mist | plain mask\n"


class CausesTest(unittest.TestCase):
    def load(self, text):
        with tempfile.NamedTemporaryFile("w", suffix=".txt", delete=False) as f:
            f.write(text)
        try:
            return noisemask.load_list(f.name)
        finally:
            os.remove(f.name)

    def test_confirmed_line_is_moving(self):
        # one confirmed line of the real list: the sweep must build the moving-things mask with 2 takes
        e = noisemask.confirmed_mask("s04_FirstAntenna", "FA_c01_GardenTerrace_001", self.load(GARDEN))
        self.assertIsNotNone(e)
        self.assertTrue(noisemask.is_moving(e[2]))
        self.assertEqual(noisemask.takes_needed(e[2]), 2)

    def test_takes3_and_plain(self):
        listing = self.load(THREE + PLAIN)
        three = listing[("s03_Canyon", "CA_c01_StatueBreakEnd_001")][2]
        plain = listing[("s03_Canyon", "CA_d01_ChainRoom_001")][2]
        self.assertTrue(noisemask.is_moving(three))
        self.assertEqual(noisemask.takes_needed(three), 3)
        self.assertFalse(noisemask.is_moving(plain))
        self.assertEqual(noisemask.takes_needed(plain), 2)

    def test_words_not_parts(self):
        # a word that only contains `moving` is not `moving`; a single string works too
        self.assertFalse(noisemask.is_moving(["not-moving,boy"]))
        self.assertTrue(noisemask.is_moving("boy, moving"))

    def test_real_list_matches_its_text(self):
        # every entry of the real list whose CAUSES text names `moving` / `takes=3` is read that way
        for key, (status, share, causes, reason) in noisemask.load_list().items():
            words = ",".join(causes).split(",")
            self.assertEqual(noisemask.is_moving(causes), "moving" in words, key)
            self.assertEqual(noisemask.takes_needed(causes), 3 if "takes=3" in words else 2, key)


if __name__ == "__main__":
    unittest.main()
