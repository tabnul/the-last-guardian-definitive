# SPDX-FileCopyrightText: Copyright 2026 TLG PC port
# SPDX-License-Identifier: GPL-2.0-or-later
"""Button icons: keyboard and mouse (issue #136). The launcher writes empty "slot" pictures with a mark
(launcher/guide_slots.py); the renderer finds them by that mark and shows the drawn keys instead. If it does
not know the mark, hints show without keys, only the glow (issue #183)."""
import re
import sys
import unittest

from paths import ROOT
sys.path.insert(0, str(ROOT / 'launcher'))
import guide_slots  # noqa: E402

RENDERER = ROOT / 'arico/vk/native_vkb_xbox_pad.cpp'


class KeyboardSlotTests(unittest.TestCase):
    def test_the_mark_is_in_the_first_block(self):
        for slot in (0, 7, guide_slots.SLOTS - 1):
            data = guide_slots.picture(slot)
            self.assertEqual(data.count(b'TLGK'), 1)
            at = data.index(b'TLGK')
            blocks = data[at - 10:at - 10 + (guide_slots.WIDTH // 4) * (guide_slots.HEIGHT // 4) * 16]
            self.assertEqual(len(blocks), 32768)  # the whole top level follows: the mark is in block 0
            self.assertEqual(blocks[14], slot)

    def test_the_renderer_looks_for_the_mark(self):
        code = RENDERER.read_text(encoding='utf-8')
        self.assertRegex(code, r'memcmp\([\w.()]+ \+ 10, "TLGK", 4\) == 0 && \w+\[14\] < Core::Vk::KeyPictures::Slots')
        self.assertIn('Core::Vk::Keys().Picture(', code)
        self.assertIn('Core::Vk::Keys().Version()', code)
        self.assertIn('tlg_pad_kbm_controls_dds_end', code)

    def test_the_renderer_has_the_controls_pictures_with_the_mirror(self):
        """Once the boy has the mirror the Controls screen gets its own Xbox and keyboard pictures and the
        game's mirror line, which points to where a PlayStation pad has its d-pad, is hidden."""
        code = RENDERER.read_text(encoding='utf-8')
        self.assertIn('tlg_pad_xbox_controls_mirror_dds', code)
        self.assertIn('tlg_pad_kbm_controls_mirror_dds', code)
        self.assertIn('MirrorControls()', code)
        self.assertRegex(code, r'MirrorLineKey\s*=\s*0x[0-9a-fA-F]+')

    def test_the_mirror_pictures_have_the_size_of_the_normal_ones(self):
        for pad in ('xbox', 'kbm'):
            normal = (ROOT / f'gpu/assets/pad_{pad}_controls.dds').read_bytes()
            mirror = (ROOT / f'gpu/assets/pad_{pad}_controls_mirror.dds').read_bytes()
            self.assertEqual(normal[:148], mirror[:148])
            self.assertEqual(len(normal), len(mirror))
            self.assertNotEqual(normal, mirror)

    def test_the_slot_counts_agree(self):
        header = (ROOT / 'arico/vk/key_pictures.h').read_text(encoding='utf-8')
        self.assertEqual(int(re.search(r'constexpr int Slots = (\d+);', header)[1]), guide_slots.SLOTS)


if __name__ == '__main__':
    unittest.main()
