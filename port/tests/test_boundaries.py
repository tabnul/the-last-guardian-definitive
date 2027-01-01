"""Each folder of the renderer keeps to its own part of the work (port/tools/migration/boundaries.py, which has the rules)."""
import contextlib
import io
import re
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

from paths import ROOT

sys.path.insert(0, str(ROOT / 'tools/migration'))
import boundaries  # noqa: E402

INC = '#include "%s"\n'


class BoundaryTests(unittest.TestCase):
    def test_what_counts(self):
        for name, code, found in (
                ('arico/binding/a.cpp', 'vk::Format f; VkImage i; vkCmdDraw(c); // vk::Buffer', {('vulkan', ''): 3}),
                ('arico/binding/a.cpp', 'Log("vkCmdDraw(");', {}),
                ('arico/vk/a.cpp', 'vk::Format f;', {}),
                ('arico/systems/a.cpp', INC % 'arico/device/memory.h' + INC % 'arico/binding/ai.h', {('layer below', 'arico/device/memory.h'): 1}),
                ('arico/frame/a.cpp', 'auto x = R<u32>(rd + 0x2d0);', {('raw offset', 'raw_offsets.txt'): 1}),
                ('arico/tracker/a.cpp', 'Call(0x16b0355); mask = 0x2ffffffull;', {('game address', ''): 1}),
                ('arico/tracker/a.h', INC % '../binding/fur.h', {('binding header', 'arico/binding/fur.h'): 1}),
                ('arico/vk/a.h', '  #  include "arico/formats/regs.h"\n', {('ps4 format', 'arico/formats/regs.h'): 1}),
                ('arico/output/deep/a.comp', INC % '../../frame/scene.h', {('drawing header', 'arico/frame/scene.h'): 1}),
                ('arico/output/a.cpp', '// ' + INC % 'arico/binding/ai.h' + INC % 'binding_notes.h', {}),
                ('arico/assets/a.cpp', INC % 'arico/tracker/state.h', {('drawing header', 'arico/tracker/state.h'): 1}),
                ('arico/formats/a.h', INC % 'arico/vk/vk_common.h' + INC % 'arico/formats/b.h', {('renderer header', 'arico/vk/vk_common.h'): 1}),
                ('platform/a.cpp', INC % 'video_core/x.h', {('renderer header', 'arico/output/video_core/x.h'): 1}),
                ('arico/diag/a.cpp', INC % 'arico/old_draw/native_draw.h', {('old draw path', 'arico/old_draw/native_draw.h'): 1}),
                ('arico/diag/a.cpp', 'x = At(0x16b0355); mask = 0x6000000; base = 0x1000000;', {('game address', ''): 1}),
                *((f'arico/{folder}/a.cpp', 'Global(0x16b0355); size = 0x1700000; spirv = 0x07230203u;', {('game address', ''): 1})
                  for folder in ('systems', 'frame', 'device', 'vk', 'output', 'assets', 'formats')),
                ('arico/binding/a.h', 'inline constexpr u64 Place = 0x16b0355;', {}),
                ('arico/diag/a.cpp', 'auto x = R<u32>(rd + 0x2d0);', {('raw offset', 'raw_offsets.txt'): 1}),
                *((f'{folder}/a.cpp', 'colour = 0x5aa9ff; VkImage i; x = 0x16b0355u;', {('game address', ''): 1}) for folder in ('ui', 'app')),
                *((f'{folder}/a.cpp', INC % 'arico/binding/fur.h' + INC % 'arico/vk/draw.h', {('binding header', 'arico/binding/fur.h'): 1}) for folder in ('ui', 'app')),
                ('platform/window/a.cpp', 'VkImage i; x = 0x16b0355u; auto y = R<u32>(rd + 0x2d0);', {('game address', ''): 1, ('raw offset', 'raw_offsets.txt'): 1}),
                ('tools/replay/a.cpp', INC % 'arico/binding/fur.h' + 'x = 0x16b0355 - 0x1000000;',
                 {('binding header', 'arico/binding/fur.h'): 1, ('game address', ''): 1}),
                ('arico/systems/a.cpp', "x = 0x1'6b0'355; y = 0X16B0355;", {('game address', ''): 2}),
                ('arico/systems/a.cpp', 'x = NativeDraw::ImageBase() + 0xe45240; y = 0xe45240ull + NativeDraw::ImageBase(); colour = 0xe45240;', {('game address', ''): 2}),
                ('arico/tracker/a.cpp', 'x = ImageBase() + 0xe45240; y = ImageBase() + 0x45240;', {('game address', ''): 2}),
                ('arico/binding/a.cpp', 'x = ImageBase() + 0xe45240;', {}),
                ('arico/systems/a.cpp', '#define H "arico/vk/draw.h"\n#include H\n', {('include by a name', ''): 1}),
                ('arico/old_draw/a.cpp', INC % 'arico/old_draw/native_draw.h' + 'vk::Format f;', {})):
            self.assertEqual(boundaries.breaches(name, code), found, (name, code))

    def test_a_header_that_comes_along_counts(self):
        texts = {'arico/vk/a.cpp': INC % 'arico/device/b.h', 'arico/vk/c.cpp': INC % 'arico/device/b.h',
                 'arico/device/b.h': INC % 'd.h' + '// ' + INC % 'arico/binding/hooks.h', 'arico/device/d.h': INC % 'arico/formats/e.h',
                 'arico/formats/e.h': INC % 'arico/formats/f.h', 'arico/formats/f.h': '',
                 'arico/systems/g.cpp': INC % 'base/h.h', 'platform/base/h.h': INC % 'arico/vk/i.h',  # found through a search folder
                 'arico/assets/j.cpp': INC % 'arico/tracker/k.h', 'arico/tracker/k.h': ''}  # directly: `breaches` has that one
        self.assertEqual(boundaries.doors(texts), {('arico/device/d.h', 'ps4 format, for arico/vk', 'arico/formats/e.h'): 1,
                                                   ('platform/base/h.h', 'layer below, for arico/systems', 'arico/vk/i.h'): 1})

    def test_the_search_folders_are_there(self):
        self.assertEqual([folder for folder in boundaries.SEARCHED if not (ROOT / folder).is_dir()], [])

    def test_no_new_breach(self):
        limits, _ = boundaries.allowed()
        self.assertEqual(boundaries.too_many(boundaries.scan(), limits), {}, '{(file, rule, header): places}: see port/tools/migration/boundaries.py')

    def test_the_list_has_dates_and_reasons_and_is_no_longer_than_needed(self):
        limits, notes = boundaries.allowed()
        self.assertEqual([key for key, (date, why) in notes.items() if not re.fullmatch(r'20\d\d-\d\d-\d\d', date) or len(why) < 20], [])
        now = boundaries.scan()
        self.assertEqual([key for key, n in limits.items() if now.get(key, 0) < n], [], 'gone or fewer: run boundaries.py --lower')

    def test_which_layer_a_file_is_in(self):
        for name, layer in (
                ('platform/base/log.h', 'platform'), ('arico/formats/a.h', 'formats'), ('arico/binding/ai.h', 'binding'), ('arico/device/device_interface.h', 'device'),
                ('arico/systems/a.cpp', 'systems'), ('arico/frame/a.cpp', 'frame'), ('arico/assets/a.cpp', 'assets'), ('arico/vk/deep/a.comp', 'vk'),
                ('arico/output/video_core/x.h', 'output'), ('ui/a.cpp', 'ui'), ('app/a.cpp', 'wiring'), ('src/runtime.h', 'loader'), ('arico/diag/a.h', 'diag'),
                # by the list of files, not by their folder
                ('arico/binding/hook_lookup.cpp', 'wiring'), ('arico/binding/hook_lookup.h', 'binding'), ('arico/device/draw_entries.h', 'wiring'),
                ('arico/device/native_device.cpp', 'wiring'), ('arico/device/native_device.h', 'device'), ('arico/tracker/native_vkb.h', 'vk'),
                ('arico/tracker/native_vkb_stream.cpp', 'vk'), ('arico/tracker/copy_rules.h', 'device'), ('app/tlggpu.h', 'wiring'),
                ('vulkan/vulkan.hpp', None), ('gpu/third_party/imgui/imgui.h', None)):
            self.assertEqual(boundaries.layer_of(name), layer, name)
        self.assertEqual([name for name in boundaries.FILE_LAYERS if not (ROOT / name).is_file()], [], 'moved or gone: change FILE_LAYERS')

    def test_the_order_of_the_layers(self):
        for name, header, pair in (
                ('arico/vk/a.cpp', 'arico/output/b.h', ('vk', 'output')), ('arico/output/a.cpp', 'arico/vk/b.h', None),
                ('arico/device/a.cpp', 'arico/device/draw_entries.h', ('device', 'wiring')), ('arico/device/draw_entries.cpp', 'arico/vk/b.h', None),
                ('arico/binding/hook_lookup.cpp', 'arico/frame/b.h', None), ('arico/binding/a.cpp', 'arico/frame/b.h', ('binding', 'frame')),
                ('arico/frame/a.cpp', 'arico/tracker/native_vkb.h', ('frame', 'vk')), ('arico/frame/a.cpp', 'arico/tracker/copy_rules.h', None),
                ('arico/systems/a.cpp', 'arico/frame/b.h', None), ('arico/frame/a.cpp', 'arico/systems/b.h', None),
                ('platform/a.cpp', 'app/b.h', ('platform', 'wiring')), ('platform/a.cpp', 'src/runtime.h', ('platform', 'loader')),
                ('arico/assets/a.cpp', 'arico/formats/b.h', None), ('arico/assets/a.cpp', 'arico/binding/b.h', ('assets', 'binding')),
                ('tools/replay/a.cpp', 'arico/output/b.h', None), ('tools/replay/a.cpp', 'tools/shader-build/b.h', None),
                ('tools/replay/a.cpp', 'arico/frame/b.h', ('replay', 'frame')), ('tools/replay/a.cpp', 'app/b.h', ('replay', 'wiring')),
                ('arico/output/a.cpp', 'ui/b.h', ('output', 'ui')), ('ui/a.cpp', 'arico/output/b.h', None), ('ui/a.cpp', 'app/b.h', ('ui', 'wiring')), ('app/a.cpp', 'ui/b.h', None),
                ('arico/output/a.cpp', 'tools/shader-build/b.h', ('output', 'shader-build')),
                ('arico/diag/a.cpp', 'ui/b.h', None), ('arico/formats/a.h', 'arico/diag/b.h', None),
                ('platform/a.cpp', 'platform/settings/tlg_settings.h', None), ('arico/vk/a.cpp', 'vulkan/vulkan.hpp', None)):
            self.assertEqual(boundaries.goes_up(name, header), pair, (name, header))

    def test_a_crossing_is_found_as_the_compiler_finds_the_header(self):
        texts = {'arico/vk/a.cpp': INC % 'video_core/b.h' + INC % 'near.h' + '// ' + INC % 'arico/output/no.h', 'arico/output/video_core/b.h': '',
                 'arico/vk/near.h': '', 'platform/c.cpp': INC % 'window.h' + INC % 'start.h', 'gpu/window.h': '', 'app/window.h': ''}
        self.assertEqual(boundaries.crossings(texts, {'src/start.h'}), {('arico/vk/a.cpp', 'arico/output/video_core/b.h'): ('vk', 'output'),
                                                                        ('platform/c.cpp', 'src/start.h'): ('platform', 'loader')})

    def run_check(self, up, listed, *args):
        """(does it fail, what it prints, the list afterwards) of boundaries.py with these crossings in the code and those in boundaries.txt"""
        with tempfile.TemporaryDirectory() as folder:
            allowed, out = Path(folder) / 'boundaries.txt', io.StringIO()
            allowed.write_text(boundaries.HEADER + boundaries.write_crossings(listed), encoding='utf-8')
            with mock.patch.multiple(boundaries, ALLOWED=allowed, scan=dict, out_of_place=list, own_files=list, scan_crossings=lambda: up), \
                    mock.patch.object(sys, 'argv', ['boundaries.py', *args]), contextlib.redirect_stdout(out):
                failed = boundaries.main()
            return failed, out.getvalue(), boundaries.read_crossings(allowed.read_text(encoding='utf-8'))

    def test_a_new_crossing_and_one_that_is_gone_both_fail(self):
        old = {('arico/vk/a.cpp', 'arico/output/b.h'): ('vk', 'output')}
        planted = {('arico/device/c.cpp', 'arico/vk/d.h'): ('device', 'vk')}
        self.assertEqual(self.run_check(old, old)[0], False)
        failed, text, _ = self.run_check(old | planted, old)
        self.assertTrue(failed)
        self.assertIn('arico/device/c.cpp: includes arico/vk/d.h, up from device to vk, not in boundaries.txt', text)
        failed, text, _ = self.run_check(old, old | planted)
        self.assertTrue(failed)
        self.assertIn('arico/device/c.cpp -> arico/vk/d.h: gone', text)
        # --lower takes the old line out, and does not let the new one in
        self.assertEqual(self.run_check(old, old | planted, '--lower')[::2], (False, set(old)))
        self.assertEqual(self.run_check(old | planted, old, '--lower')[::2], (True, set(old)))

    def test_the_crossings_of_today_are_the_ones_in_the_list(self):
        up, text = boundaries.scan_crossings(), boundaries.ALLOWED.read_text(encoding='utf-8')
        listed = boundaries.read_crossings(text)
        self.assertEqual(sorted(set(up) - listed), [], 'new: a lower layer must not include a higher one, see port/tools/migration/boundaries.py')
        self.assertEqual(sorted(listed - set(up)), [], 'gone: run boundaries.py --lower')
        self.assertTrue(text.endswith(boundaries.write_crossings(up)), 'the groups or their counts are not right: run boundaries.py --lower')

    def test_code_that_no_check_reads_is_refused(self):
        refused = ['arico/systems/a.cc', 'arico/systems/a.hh', 'arico/vk/a.S', 'ui/a.tpp', 'newfolder/a.cpp', 'gpu/a.cpp', 'src/a.cpp', 'src/deep/a.c',
                   'tools/newtool/a.cpp', 'a.cpp']
        fine = ['arico/systems/a.cpp', 'arico/systems/a.inl', 'arico/vk/a.comp', 'src/a.c', 'gpu/dlss_bridge/a.cpp', 'gpu/third_party/x/a.cc', 'tests/a.cpp',
                'packaging/windows/play.c', 'tools/replay/a.cpp', 'tools/pad_tool.c', 'tools/a.py', 'newfolder/a.md']
        self.assertEqual(boundaries.unwatched(refused + fine), refused)
        self.assertEqual(boundaries.unwatched(boundaries.own_files()), [])

    def test_every_folder_is_there_and_no_other(self):
        """A renamed folder must not make the check pass on nothing."""
        names = [name for name, _ in boundaries.files(ROOT)]
        for folder in boundaries.RULES:
            self.assertTrue(any(name.startswith(folder) for name in names), folder)
        self.assertEqual(boundaries.out_of_place(), [])


if __name__ == '__main__':
    unittest.main()
