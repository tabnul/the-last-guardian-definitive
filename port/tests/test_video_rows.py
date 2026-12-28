# SPDX-License-Identifier: GPL-2.0-or-later
"""The launcher's three video rows (Upscale method, Upscale quality, Anti-aliasing) and what a pick writes to
tlg.ini preset/upscaler. The Arico Engine uses the very same rows and rules as the Classic Engine (owner 12-26):
an upscale method upscales (work issue 188) and greys the Anti-aliasing row; with method Off that row picks."""
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / 'launcher'))

import tlg_run  # noqa: E402
from tlg_launcher import AA_CHOICES, METHOD_OFF, METHODS, fg_modes_for, video_choice  # noqa: E402

M = [value for _, value in METHODS]
A = [value for _, value in AA_CHOICES]


class VideoRows(unittest.TestCase):
    def test_picking_an_upscale_method_upscales(self):
        # native DLAA, method row set to FSR 4: FSR 4 at Quality (preset 1)
        self.assertEqual(video_choice((0, 'dlss'), M.index('fsr4'), -1, A.index('dlss')), (1, 'fsr4'))

    def test_quality_row_sets_the_render_size(self):
        self.assertEqual(video_choice((1, 'fsr4'), M.index('fsr4'), 2, 0), (3, 'fsr4'))

    def test_aa_row_does_not_count_while_an_upscaler_is_the_method(self):
        # the greyed row shows Off (index 0): the upscaler stays
        self.assertEqual(video_choice((2, 'fsr4'), M.index('fsr4'), 1, 0), (2, 'fsr4'))

    def test_method_off_draws_at_the_output_size_and_the_aa_row_picks(self):
        self.assertEqual(video_choice((0, 'dlss'), METHOD_OFF, -1, A.index('fsr3')), (0, 'fsr3'))
        self.assertEqual(video_choice((0, 'dlss'), METHOD_OFF, -1, A.index('none')), (0, 'none'))

    def test_frame_generation_choices_are_the_same_with_both_renderers(self):
        # Off, DLSS, FSR with both (the Arico Engine runs FSR frame generation too); DLSS out on a card without it
        for renderer in ('default', 'vulkan'):
            settings = {**tlg_run.DEFAULT_SETTINGS, 'renderer': renderer}
            self.assertEqual(fg_modes_for(settings, {}), [0, 1, 2], renderer)
            self.assertEqual(fg_modes_for(settings, {'dlss_fg_supported': '0'}), [0, 2], renderer)


if __name__ == '__main__':
    unittest.main()
