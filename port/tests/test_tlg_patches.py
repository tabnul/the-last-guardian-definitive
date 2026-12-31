from paths import ROOT
import struct
import tempfile
import unittest
from pathlib import Path
import tlg_patches as t


def text_with(names, expected=True):
    """A text segment with each patch's expected bytes (or other bytes) at its offset."""
    text = bytearray(t.TEXT_SIZE)
    for name in names:
        for address, original, _, _ in t.PATCHES[name]:
            offset = address - t.IMAGE_BASE
            text[offset:offset + len(original)] = original if expected else b'\xcc' * len(original)
    return text


def plain_elf(text):
    data = bytearray(t.TEXT_FILE_OFFSET) + text
    struct.pack_into('<16sHHIQQQIHHHHHH', data, 0,
                     b'\x7fELF\x02\x01\x01\x09', 0xfe10, 62, 1, 0, 64, 0, 0, 64, 56, 1, 0, 0, 0)
    struct.pack_into('<IIQQQQQQ', data, 64, 1, 5, t.TEXT_FILE_OFFSET, 0, 0, len(text), len(text), 0x4000)
    return data


def self_dump(text):
    """The same ELF in a SELF: one plaintext segment, stored at another file offset."""
    data = bytearray(0x200) + text
    data[:4] = t.SELF_MAGIC
    struct.pack_into('<H', data, 24, 1)
    struct.pack_into('<QQQQ', data, 32, 0x800, 0x200, len(text), len(text))
    struct.pack_into('<16sHHIQQQIHHHHHH', data, 64,
                     b'\x7fELF\x02\x01\x01\x09', 0xfe10, 62, 1, 0, 64, 0, 0, 64, 56, 1, 0, 0, 0)
    struct.pack_into('<IIQQQQQQ', data, 128, 1, 5, t.TEXT_FILE_OFFSET, 0, 0, len(text), len(text), 0x4000)
    return data


class FrameRatePatchTests(unittest.TestCase):
    def prepare(self, eboot, mode):
        with tempfile.TemporaryDirectory() as tmp:
            Path(tmp, 'eboot.bin').write_bytes(eboot)
            applied, lines = t.prepare(tmp, tmp, mode)
            return applied, lines, Path(tmp, 'patches.bin').read_bytes()

    def test_self_dump_of_103_gets_the_patches(self):
        # #40: a SELF dump of 1.03 has another sha256 than the plain dump, but the same code.
        applied, lines, blob = self.prepare(self_dump(text_with(t.MODES['60'])), '60')
        self.assertEqual(applied, '60')
        self.assertIn('Frame rate: 60 FPS mode, 5 patch writes', lines)
        self.assertEqual(struct.unpack_from('<8sQQ', blob), (b'TLGPATCH', 0, 5))

    def test_self_dump_of_another_build_stays_at_30(self):
        applied, lines, blob = self.prepare(self_dump(text_with(t.MODES['unlocked'], expected=False)), 'unlocked')
        self.assertEqual(applied, '30')
        self.assertEqual(struct.unpack_from('<8sQQ', blob), (b'TLGPATCH', 0, 0))

    def test_unreadable_self_stays_at_30(self):
        applied, lines, _ = self.prepare(t.SELF_MAGIC + bytes(60), '60')
        self.assertEqual(applied, '30')
        self.assertTrue(any(line.startswith('Frame rate: cannot read the SELF') for line in lines))

    def test_plain_elf_with_another_hash_gets_the_patches(self):
        # #87: a US CUSA03627 1.03 dump (PS5 dump tool) has another sha256 than the EU dump but
        # the same code; the expected bytes decide, not the file hash.
        applied, lines, blob = self.prepare(plain_elf(text_with(t.MODES['60'])), '60')
        self.assertEqual(applied, '60')
        self.assertIn('Frame rate: 60 FPS mode, 5 patch writes', lines)
        self.assertEqual(struct.unpack_from('<8sQQ', blob), (b'TLGPATCH', 0, 5))

    def test_plain_elf_of_another_build_stays_at_30(self):
        applied, lines, blob = self.prepare(plain_elf(text_with(t.MODES['60'], expected=False)), '60')
        self.assertEqual(applied, '30')
        self.assertTrue(any('is not the 1.03 game code' in line for line in lines))
        self.assertEqual(struct.unpack_from('<8sQQ', blob), (b'TLGPATCH', 0, 0))

    def test_not_an_executable_stays_at_30(self):
        applied, lines, _ = self.prepare(b'junk' * 100, 'unlocked')
        self.assertEqual(applied, '30')
        self.assertTrue(any('is not a game executable' in line for line in lines))

    def test_fps_patches_fit(self):
        every = sorted({name for names in t.MODES.values() for name in names})
        self.assertTrue(t.fps_patches_fit(plain_elf(text_with(every))))
        self.assertFalse(t.fps_patches_fit(plain_elf(text_with(every, expected=False))))
        self.assertFalse(t.fps_patches_fit(None))

    def test_game_code_fits(self):
        # The game's own start check (probe.c require_game_code): three calls to one function.
        text = bytearray(t.TEXT_SIZE)
        for address in t.LUA_CALLS:
            text[address] = 0xe8
            struct.pack_into('<i', text, address + 1, t.LUA_TARGET - (address + 5))
        self.assertTrue(t.game_code_fits(plain_elf(text)))
        text[t.LUA_CALLS[1]] = 0x90   # other game code: the game refuses to start
        self.assertFalse(t.game_code_fits(plain_elf(text)))
        self.assertFalse(t.game_code_fits(None))

    def test_30_writes_an_empty_patch_file(self):
        applied, lines, blob = self.prepare(b'', '30')
        self.assertEqual((applied, struct.unpack_from('<8sQQ', blob)), ('30', (b'TLGPATCH', 0, 0)))


class ModTitleIdTests(unittest.TestCase):
    EU_XML = """<?xml version="1.0"?>
<Patch>
  <TitleID><ID>CUSA03745</ID></TitleID>
  <Metadata Title="The Last Guardian" Name="Test" Author="x" PatchVer="1.0" AppVer="01.03" AppElf="eboot.bin" isEnabled="true">
    <PatchList><Line Type="bytes" Address="0x00401000" Value="90"/></PatchList>
  </Metadata>
</Patch>"""

    def test_eu_title_id_is_accepted(self):
        # The EU disc is CUSA03745 (tlg_run.py LANGUAGES_BY_TITLE); a cheat file scoped to it
        # must not be silently filtered out by TITLE_IDS.
        with tempfile.TemporaryDirectory() as tmp:
            Path(tmp, 'eu.xml').write_text(self.EU_XML)
            found = t.mod_patches.external_patches(tmp, '01.03', t.TITLE_IDS)
            self.assertEqual([key for key, _, _ in found], ['eu.xml/Test'])


if __name__ == '__main__':
    unittest.main()


def resolution_elf(expected=True, guide=None):
    """An ELF whose one PT_LOAD maps image offset 0 up to the mode table, with the bytes the
    resolution patches expect (or other bytes) in place; `guide`: bytes at GUIDE_LIST."""
    size = t.RESOLUTION_ENTRY - t.IMAGE_BASE + 0x100
    image = bytearray(size)
    if guide:
        image[t.GUIDE_LIST - t.IMAGE_BASE:t.GUIDE_LIST - t.IMAGE_BASE + len(guide)] = guide
    for address, original in ((t.RESOLUTION_ENTRY, t.RESOLUTION_EXPECTED),
                               (t.HOR_PLUS_CALL, t.HOR_PLUS_CALL_EXPECTED),
                               (t.HOR_PLUS_BLOCK, t.HOR_PLUS_BLOCK_EXPECTED),
                               (t.UI_SIZE, t.UI_SIZE_EXPECTED),
                               (t.GUIDE_SCALE, t.GUIDE_SCALE_EXPECTED),
                               (t.GUIDE_CORNER_HEIGHT, t.GUIDE_CORNER_HEIGHT_EXPECTED),
                               (t.SUBTITLE_SCALE, t.SUBTITLE_SCALE_EXPECTED),
                               (t.MENU_LAYER_SCALE, t.MENU_LAYER_SCALE_EXPECTED),
                               (t.START_FRAME, t.START_FRAME_EXPECTED),
                               (t.GARLIC_SIZE, t.GARLIC_SIZE_EXPECTED),
                               (t.GARLIC_PRO_LEA, t.GARLIC_PRO_LEA_EXPECTED),
                               *t.GARLIC_PRO_CMOVES):
        offset = address - t.IMAGE_BASE
        image[offset:offset + len(original)] = original if expected else b'\xcc' * len(original)
    return plain_elf(image)


class ResolutionPatchTests(unittest.TestCase):
    def test_parse(self):
        self.assertEqual(t.parse_resolution('3840x1600'), (3840, 1600))
        self.assertEqual(t.parse_resolution(' 3440 X 1440'), (3440, 1440))
        for value in (None, '', '1920x1080', 'native', '0x1080', '70000x1080'):
            self.assertIsNone(t.parse_resolution(value))

    def test_16_9_changes_only_the_mode(self):
        writes = t.resolution_writes(resolution_elf(), (2560, 1440))
        self.assertEqual(len(writes), 1)
        self.assertEqual(writes[0][1][:8], struct.pack('<4H', 2560, 1440, 2560, 1440))

    def test_gpu_heap(self):
        (offset, data, _), = t.garlic_writes(resolution_elf())
        self.assertEqual(offset, t.GARLIC_SIZE - t.IMAGE_BASE)
        self.assertEqual(data, bytes.fromhex('41bf') + struct.pack('<I', (2816 + t.GARLIC_EXTRA_MB) << 20))
        with self.assertRaises(ValueError):
            t.garlic_writes(resolution_elf(expected=False))

    def test_gpu_heap_above_4g_only_with_supersampling(self):
        writes = t.garlic_writes(resolution_elf(), above_4g=True)
        self.assertEqual(len(writes), 2 + len(t.GARLIC_PRO_CMOVES))
        self.assertIn(f'-> {2816 + t.GARLIC_EXTRA_MB + t.GARLIC_ABOVE_4G_MB} MB', writes[0][2])
        self.assertEqual(writes[1][0], t.GARLIC_PRO_LEA - t.IMAGE_BASE)
        self.assertEqual(writes[1][1][3:], struct.pack('<I', t.GARLIC_ABOVE_4G_MB << 20))
        for (address, _), (offset, data, what) in zip(t.GARLIC_PRO_CMOVES, writes[2:]):
            self.assertEqual(offset, address - t.IMAGE_BASE)
            self.assertEqual(data, bytes.fromhex('0f1f4000'))
            self.assertTrue(what.startswith('garlic above 4 GiB: '))

    def test_prepare_render_size(self):
        # The Quality row: a smaller render size logs the line the launcher reads; a larger one
        # (supersampling) also turns on the heap above 4 GiB.
        with tempfile.TemporaryDirectory() as tmp:
            Path(tmp, 'eboot.bin').write_bytes(resolution_elf())
            _, lines = t.prepare(tmp, tmp, '30', resolution='3840x1600', render_resolution='1920x800')
            self.assertIn('Resolution patch render size: 1920x800', lines)
            self.assertFalse(any(line.startswith('Patch garlic above 4 GiB') for line in lines))
            _, lines = t.prepare(tmp, tmp, '30', resolution='3840x1600', render_resolution='7680x3200')
            self.assertIn('Resolution patch render size: 7680x3200', lines)
            self.assertTrue(any(line.startswith('Patch garlic above 4 GiB') for line in lines))
            _, lines = t.prepare(tmp, tmp, '30', resolution='3840x1600', render_resolution='3840x1600')
            self.assertFalse(any('render size' in line for line in lines))

    def test_ultrawide_gets_hor_plus_and_a_wider_ui(self):
        writes = t.resolution_writes(resolution_elf(), (3840, 1600))
        offsets = {offset: data for offset, data, _ in writes}
        self.assertEqual(len(writes), 8)
        # the menu layer's 16:9 area keeps its height and gets the frame's width share: x scale = y scale / aspect
        sx, sy = struct.unpack('<2f', offsets[t.MENU_LAYER_SCALE - t.IMAGE_BASE])
        self.assertAlmostEqual(sy, 2 / 1.08, places=5)
        self.assertAlmostEqual(sx, 2 / 1.08 * 1600 / 3840, places=5)
        self.assertEqual(offsets[t.UI_SIZE - t.IMAGE_BASE], struct.pack('<4i', 2592, 1080, 2592, 1080))
        self.assertEqual(offsets[t.GUIDE_SCALE - t.IMAGE_BASE],
                         struct.pack('<4f', 1 / 2592, 1 / 1080, -32, 16 / 2592))
        self.assertEqual(offsets[t.SUBTITLE_SCALE - t.IMAGE_BASE], struct.pack('<2f', 1 / 2592, 1 / 1080))
        self.assertNotIn(t.GUIDE_CORNER_HEIGHT - t.IMAGE_BASE, offsets)  # the canvas keeps 1080 lines
        block = offsets[t.HOR_PLUS_BLOCK - t.IMAGE_BASE]
        self.assertEqual(len(block), len(t.HOR_PLUS_BLOCK_EXPECTED))
        self.assertIn(struct.pack('<f', 1600 / 3840), block)

    def test_taller_gets_a_taller_ui_only_when_asked(self):
        # 16:10: Vert+ only; with tall_ui (the engine-to-Vulkan backend) a 1920 x 1200 UI canvas too.
        self.assertEqual(len(t.resolution_writes(resolution_elf(), (1920, 1200))), 3)
        writes = t.resolution_writes(resolution_elf(), (1920, 1200), tall_ui=True)
        offsets = {offset: data for offset, data, _ in writes}
        self.assertEqual(len(writes), 9)
        # the menu layer keeps its width and gets the frame's height share: y scale = x scale * aspect
        sx, sy = struct.unpack('<2f', offsets[t.MENU_LAYER_SCALE - t.IMAGE_BASE])
        self.assertAlmostEqual(sx, 2 / 1.92, places=5)
        self.assertAlmostEqual(sy, 2 / 1.92 * 1920 / 1200, places=5)
        self.assertNotIn(t.MENU_LAYER_SCALE - t.IMAGE_BASE,
                         [o for o, _, _ in t.resolution_writes(resolution_elf(), (1920, 1200))])
        self.assertEqual(offsets[t.UI_SIZE - t.IMAGE_BASE], struct.pack('<4i', 1920, 1200, 1920, 1200))
        self.assertEqual(offsets[t.GUIDE_SCALE - t.IMAGE_BASE],
                         struct.pack('<4f', 1 / 1920, 1 / 1200, -32, 16 / 1920))
        self.assertEqual(offsets[t.SUBTITLE_SCALE - t.IMAGE_BASE], struct.pack('<2f', 1 / 1920, 1 / 1200))
        # hint box corners: canvas height * this = 16 px, as wide as they are on every canvas
        self.assertEqual(offsets[t.GUIDE_CORNER_HEIGHT - t.IMAGE_BASE], struct.pack('<f', 16 / 1200))
        # the launcher reads the applied canvas from the end of this line (TLG_UI_CANVAS)
        what = next(w for o, _, w in writes if o == t.UI_SIZE - t.IMAGE_BASE)
        self.assertTrue(what.startswith('UI: ') and ' canvas 1920x1080 -> ' in what)
        self.assertEqual(what.split()[-1], '1920x1200')
        # 16:9 gets nothing from it
        self.assertEqual(len(t.resolution_writes(resolution_elf(), (2560, 1440), tall_ui=True)), 1)
        # wider frames are not changed by it
        self.assertEqual(t.resolution_writes(resolution_elf(), (3840, 1600), tall_ui=True),
                         t.resolution_writes(resolution_elf(), (3840, 1600)))

    def test_prepare_tall_ui_line_for_the_launcher(self):
        # The real log line of prepare(); the launcher takes the canvas from it (TLG_UI_CANVAS) only
        # for the taller canvas, never for the wider one or without the flag.
        import sys
        if str(ROOT / 'launcher') not in sys.path:
            sys.path.insert(0, str(ROOT / 'launcher'))
        import tlg_run
        with tempfile.TemporaryDirectory() as tmp:
            Path(tmp, 'eboot.bin').write_bytes(resolution_elf())
            _, lines = t.prepare(tmp, tmp, '30', resolution='2560x1600', tall_ui=True)
            self.assertEqual([tlg_run.tall_ui_canvas(line) for line in lines if tlg_run.tall_ui_canvas(line)],
                             ['1920x1200'])
            for resolution, tall in (('2560x1600', False), ('2560x1080', True), ('2560x1440', True)):
                _, lines = t.prepare(tmp, tmp, '30', resolution=resolution, tall_ui=tall)
                self.assertFalse(any(tlg_run.tall_ui_canvas(line) for line in lines), resolution)

    def test_other_bytes_are_refused(self):
        with self.assertRaises(ValueError):
            t.resolution_writes(resolution_elf(expected=False), (3440, 1440))


class StartFrameTests(unittest.TestCase):
    """The start screen frame keeps its 1920x1080 size in the middle of any UI canvas."""

    SIZES = [(2560, 1080), (3440, 1440), (3840, 1600), (5120, 1440), (1920, 1200), (1280, 800),
             (1920, 1080), (3840, 2160)]

    @staticmethod
    def box(shares, canvas_width, canvas_height):
        """The nine pieces' rectangles (x, y, w, h) in canvas pixels, as the game's draw makes them."""
        x0, w0, y0, h0, _, y1, h1, y2, _, x1, w1, x2 = shares
        columns = [(x0, w0), (x1, w1), (x2, w0)]
        rows = [(y0, h0), (y1, h1), (y2, h0)]
        return [(x * canvas_width, y * canvas_height, w * canvas_width, h * canvas_height)
                for x, w in columns for y, h in rows]

    def frame(self, size, tall_ui=True):
        writes = t.resolution_writes(resolution_elf(), size, tall_ui=tall_ui)
        return [(data, what) for offset, data, what in writes if offset == t.START_FRAME - t.IMAGE_BASE]

    def test_every_shape_keeps_the_16_9_box(self):
        original = self.box(struct.unpack('<12f', t.START_FRAME_EXPECTED), 1920, 1080)
        # at 16:9 the box is 712 x 150 in the middle
        self.assertAlmostEqual(original[0][0], 604, places=2)
        self.assertAlmostEqual(original[8][0] + original[8][2] - original[0][0], 712, places=2)
        self.assertAlmostEqual(original[8][1] + original[8][3] - original[0][1], 150, places=2)
        for width, height in self.SIZES:
            frame = self.frame((width, height))
            if width * 9 == height * 16:
                self.assertEqual(frame, [], (width, height))
                continue
            (data, what), = frame
            canvas = (round(1080 * width / height), 1080) if width * 9 > height * 16 else (1920, round(1920 * height / width))
            self.assertTrue(what.endswith(f'in the {canvas[0]}x{canvas[1]} canvas'), what)
            shares = struct.unpack('<12f', data)
            # the texture coordinates stay
            self.assertEqual(data[16:20], t.START_FRAME_EXPECTED[16:20])
            self.assertEqual(data[32:36], t.START_FRAME_EXPECTED[32:36])
            shift = ((canvas[0] - 1920) / 2, (canvas[1] - 1080) / 2)
            for (x, y, w, h), (x0, y0, w0, h0) in zip(self.box(shares, *canvas), original):
                self.assertAlmostEqual(x, x0 + shift[0], delta=0.01, msg=(width, height))
                self.assertAlmostEqual(y, y0 + shift[1], delta=0.01, msg=(width, height))
                self.assertAlmostEqual(w, w0, delta=0.01, msg=(width, height))
                self.assertAlmostEqual(h, h0, delta=0.01, msg=(width, height))

    def test_16_9_writes_nothing_new(self):
        # 1920x1080 is no resolution patch at all; 3840x2160 only the mode entry, with every flag
        self.assertIsNone(t.parse_resolution('1920x1080'))
        for size in ((3840, 2160), (2560, 1440)):
            for tall_ui in (False, True):
                writes = t.resolution_writes(resolution_elf(), size, tall_ui=tall_ui, wide_hint=True)
                self.assertEqual([o for o, _, _ in writes], [t.RESOLUTION_ENTRY - t.IMAGE_BASE])

    def test_taller_only_with_the_taller_canvas(self):
        # without tall_ui the canvas stays 1920x1080 and the renderer places it: no frame write
        for size in ((1920, 1200), (1280, 800)):
            self.assertEqual(self.frame(size, tall_ui=False), [])

    def test_other_bytes_are_refused(self):
        image = bytearray(t.START_FRAME - t.IMAGE_BASE + 0x40)
        with self.assertRaises(ValueError):
            t.start_frame_writes(plain_elf(image), 2592, 1080)


class GuideListTests(unittest.TestCase):
    """The hint boxes anchored to the right edge of a wider UI canvas (--hint-edge, the engine-to-Vulkan backend)."""

    # stands in for the game's function: the test checks only the hash, never game code
    FAKE = bytes(range(256)) + bytes(range(192))

    def elf(self, original=None):
        image = bytearray(t.GUIDE_LIST - t.IMAGE_BASE + t.GUIDE_LIST_SIZE + 0x10)
        offset = t.GUIDE_LIST - t.IMAGE_BASE
        image[offset:offset + t.GUIDE_LIST_SIZE] = original or self.FAKE
        return plain_elf(image)

    def setUp(self):
        import hashlib
        from unittest import mock
        patcher = mock.patch.object(t, 'GUIDE_LIST_SHA256', hashlib.sha256(self.FAKE).hexdigest())
        patcher.start()
        self.addCleanup(patcher.stop)

    def test_assembly_source_is_the_patch(self):
        import shutil
        import subprocess
        if not (shutil.which('as') and shutil.which('ld')):
            self.skipTest('no GNU as / ld')
        version = subprocess.run(['as', '--version'], capture_output=True, text=True).stdout
        if 'GNU assembler' not in version:
            self.skipTest('as is not GNU as (MSYS2 CLANG64 has the LLVM one)')
        source = ROOT / 'scripts' / 'asm' / 'guide_list_hint_edge.S'
        with tempfile.TemporaryDirectory() as tmp:
            subprocess.run(['as', '--64', '-o', f'{tmp}/g.o', str(source)], check=True)
            subprocess.run(['ld', '-Ttext=0x1bbbcf0', '-e', '_start', '--oformat', 'binary', '-o', f'{tmp}/g.bin',
                            f'{tmp}/g.o'], check=True)
            code = Path(tmp, 'g.bin').read_bytes()
        self.assertLessEqual(len(code), t.GUIDE_LIST_SIZE)
        self.assertEqual(code + b'\xcc' * (t.GUIDE_LIST_SIZE - len(code)), t.GUIDE_LIST_NEW)

    def test_shift_is_the_extra_canvas_width(self):
        for size, ui_width in (((2560, 1080), 2560), ((3440, 1440), 2580), ((3840, 1600), 2592)):
            writes = t.guide_list_writes(self.elf(), ui_width)
            self.assertEqual(len(writes), 1)
            offset, data, _ = writes[0]
            self.assertEqual(offset, t.GUIDE_LIST - t.IMAGE_BASE)
            self.assertEqual(len(data), t.GUIDE_LIST_SIZE)
            at = t.GUIDE_LIST_SHIFT_AT
            self.assertEqual(struct.unpack('<f', data[at:at + 4])[0], ui_width - 1920)
            self.assertEqual(data[:at], t.GUIDE_LIST_NEW[:at])

    def test_only_wider_frames_with_the_flag(self):
        elf = resolution_elf(guide=self.FAKE)
        guide = t.GUIDE_LIST - t.IMAGE_BASE
        writes = t.resolution_writes(elf, (2560, 1080), wide_hint=True)
        self.assertEqual(writes[:-1], t.resolution_writes(elf, (2560, 1080)))
        self.assertEqual(writes[-1][0], guide)
        at = t.GUIDE_LIST_SHIFT_AT
        self.assertEqual(struct.unpack('<f', writes[-1][1][at:at + 4])[0], 640)
        for size in ((2560, 1440), (1920, 1200)):
            for tall in (False, True):
                self.assertNotIn(guide, [o for o, _, _ in t.resolution_writes(elf, size, tall_ui=tall,
                                                                               wide_hint=True)])

    def test_other_bytes_drop_only_the_hint_part(self):
        # another game build: the resolution stays, one line says the hint part is not applied
        elf = resolution_elf(guide=b'\xcc' * t.GUIDE_LIST_SIZE)
        notes = []
        writes = t.resolution_writes(elf, (2560, 1080), wide_hint=True, notes=notes)
        self.assertEqual(writes, t.resolution_writes(elf, (2560, 1080)))
        self.assertEqual(len(notes), 1)
        self.assertIn('not applied', notes[0])
        with tempfile.TemporaryDirectory() as tmp:
            Path(tmp, 'eboot.bin').write_bytes(elf)
            _, lines = t.prepare(tmp, tmp, '30', resolution='2560x1080', wide_hint=True)
        self.assertTrue(any('canvas 1920x1080 -> 2560x1080' in line for line in lines))
        self.assertTrue(any('hint boxes at the right edge' in line and 'not applied' in line for line in lines))

    def test_launcher_asks_for_it_only_with_the_new_engine(self):
        import os
        import sys
        from unittest import mock
        if str(ROOT / 'launcher') not in sys.path:
            sys.path.insert(0, str(ROOT / 'launcher'))
        import tlg_run
        with mock.patch.dict(os.environ, {}, clear=False):
            os.environ.pop('TLG_VKB_UI_HINT_EDGE', None)
            self.assertTrue(tlg_run.hint_edge())
            os.environ['TLG_VKB_UI_HINT_EDGE'] = '0'
            self.assertFalse(tlg_run.hint_edge())

    def test_other_bytes_are_refused(self):
        with self.assertRaises(ValueError):
            t.guide_list_writes(self.elf(b'\xcc' * t.GUIDE_LIST_SIZE), 2560)
