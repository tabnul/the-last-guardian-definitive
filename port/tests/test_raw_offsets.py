"""Game records are read by field name; the number of raw offsets per file may only go down (port/tools/migration/raw_offsets.py)."""
import contextlib
import io
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

from paths import ROOT

sys.path.insert(0, str(ROOT / 'tools/migration'))
import boundaries  # noqa: E402
import copy_includes  # noqa: E402
import raw_offsets  # noqa: E402


class RawOffsetTests(unittest.TestCase):
    def test_what_counts(self):
        for code, n in (('R<u64>(rd + 0x2d0)', 1), ('W<u32>(Self(a, b) + 0x10 + i * 8, 5)', 1), ('Rd<u32>(view, 0x48)', 1),
                        ('Wr<u32>(view, 0x48, 1)', 1), ('R<u64>(R<u64>(x + 8) + 0x10ull)', 2), ('R<u64>(rd + offsetof(Device, list))', 0),
                        ('Rd<u32>(view, offsetof(View, format))', 0), ('W<u32>(x, 0x48)', 0), ('R<u64>(x + i * 8)', 0),
                        ('R<u64>(image + 0x6b03558 - 0x1000000)', 0), ('// R<u64>(rd + 0x2d0)', 0)):
            self.assertEqual(raw_offsets.count(code), n, code)

    def test_every_way_to_write_it(self):
        for code, n in (('u64 row = x + 0x40; W<u32>(row, 1);', 1), ('auto* p = reinterpret_cast<float*>(x + 0x40);', 1),
                        ('std::memcpy(&a, reinterpret_cast<const void*>(x + 0x40), 4);', 1), ('c->rbp - 0x40', 1), ('GuestTcb() - 0x18', 1),
                        ('R<u64>(node + offsetof(Node, matrix) + 8)', 1), ('if (IsHeapPointer(ctx + 0x88)) {}', 1), ('Vcall(object, 0x28)(object);', 1),
                        ('G::VcallVoid(object, 0x28);', 1),
                        ('u64 A(u64 o, u32 slot) { return Vcall(o, slot); } u64 B(u64 o, u32 slot) { return A(o, slot); } void F(u64 x) { B(x, 0x28); }', 1),
                        ('CallA(f, table + 0x10, 3);', 1), ('R<u64>(object + (wide ? 0x58 : 0x54))', 1), ('Q(R<u64>(items - 0x10))', 1),
                        ('auto* bytes = reinterpret_cast<const u8*>(R<u64>(x)); f(bytes[0x30]);', 1),
                        ('void F() { const auto at = [&](u64 o) { return R<float>(rec + o); }; f(at(0x3a0) + at(0)); }', 2),
                        ('u64 Row(u64 off) { return base + off; } void F() { W<u32>(Row(0x18), 1); }', 1),
                        ('u32 Get(u64 at) { return R<u32>(at); } void F(u64 node) { Get(node + 0x80); }', 1)):
            self.assertEqual(raw_offsets.count(code), n, (code, raw_offsets.places(code)))

    def test_what_is_no_offset(self):
        for code in ('R<u64>(list + 8 * i + 8)', 'u64 size = (R<u64>(x) + 0xf) & ~0xfull;', 'u8 own[64]; std::memcpy(own + 16, &a, 4);',
                     'const auto* rows = reinterpret_cast<const float*>(x); f(rows + 4);', 'for (u64 i = 0; i < 4; i += 1) { f(i + 2); }',
                     'data.data() + 0x10', 'Vcall(object, offsetof(NodeFunctions, tick))(object);', 'CallA(f, x, n + 1);',
                     'VcallVoid(object, offsetof(NodeFunctions, tick));',
                     'R<u32>(x) + 0x10', 'static_cast<u32>(c->r14) + 0xeu', 'void F() { const auto m = [&](u32 i) { return R<float>(x + 4 * i); }; m(3); }',
                     'void F() { const auto M = [&](u32 o) { return R<float>(x + o); }; } void G() { const auto M = [&](u32 i) { return a[i]; }; M(3); }'):
            self.assertEqual(raw_offsets.places(code), [], code)

    def test_offsets_that_come_from_a_list(self):
        for code, n in (('void F() { for (u32 field : {0x90u, 0x98u}) { W<u64>(rd + field, 0); } }', 2),
                        ('constexpr u32 Fields[] = {0x90, 0x98}; void F() { for (u32 f : Fields) { W<u64>(rd + f, 0); } }', 2),
                        ('constexpr u32 Fields[] = {0x90, 0x98}; void F() { for (u32 i = 0; i < 2; ++i) { W<u64>(rd + Fields[i], 0); } }', 2),
                        ('struct Row { u32 from, to; const char* name; }; constexpr Row Rows[] = {{0x90, 0x10, "a"}, {0x98, 0x18, "b"}}; '
                         'void F() { for (const Row& r : Rows) { W<u64>(rd + r.to, 0); } }', 2),
                        ('void F() { for (const auto [bit, at] : {std::pair{4, 0x90}, {5, 0x98}}) { W<u64>(rd + at, 0); } }', 2),
                        ('void F() { u32 o = 0x90; W<u64>(rd + o, 0); }', 1),
                        ('void F() { const u32 o = wide ? 0x90 : 0x40; W<u64>(rd + o, 0); }', 1),
                        ('void F() { for (u32 o = 0x90; o < 0x200; o += 8) { W<u64>(rd + o, 0); } }', 2)):
            self.assertEqual(raw_offsets.count(code), n, (code, raw_offsets.places(code)))

    def test_sizes_of_game_records(self):
        for code in ('R<u32>(rows + 0x60 * i)', 'R<u32>(rows + (u64{i} << 5))', 'u64 row = rows + i * 0x18; W<u32>(row, 1);', 'ItemAt<u32>(row, 6)',
                     'ItemAt<float>(matrix, 16)', 'Global(At::Names + 0x24ull * k)', 'BqAlloc(count * 0x38u, pool)', 'void F() { BqAlloc(u64{count} << 7, pool); }',
                     'std::memcpy(own, reinterpret_cast<const void*>(row + offsetof(Row, box)), 0x20); R<u32>(row);',
                     'u8 own[0x60]; std::memcpy(own, reinterpret_cast<const void*>(row), sizeof(own)); R<u32>(row);',
                     'u64 row = 0; row = R<u64>(x); std::memset(reinterpret_cast<void*>(row + offsetof(Row, box)), 0, 0x20);',
                     'void F() { CallA(At::OperatorNew, u64{0x98}); }', 'reinterpret_cast<Call1>(Global(At::OperatorNew))(0x28)',
                     'reinterpret_cast<Call4>(Vcall(pool, offsetof(AllocatorFunctions, allocate)))(pool, 0x18, 0x20, 1)',
                     'void Zero(u64 at, u64 bytes) { Fill(at, bytes); } void F() { Zero(row, 0x278); }',
                     'void F() { const auto put = [&](u64 at, const void* from, u32 size) { Fill(at, from, size); }; put(row, own, 24); }'):
            self.assertEqual(raw_offsets.count(code), 1, (code, raw_offsets.places(code)))

    def test_what_is_no_size_of_a_game_record(self):
        for code in ('R<u32>(rows + sizeof(Row) * i)', 'R<u32>(words + 4 * i)', 'R<u64>(list + (u64{i} << 3))', 'R<u64>(rows + sizeof(u64) * 24)',
                     'ItemAt<float>(matrix, 15)', 'ItemAt<u32>(row, 3)', 'Global(At::Names + 8ull * k)',
                     'R<u32>(m); std::memcpy(own, reinterpret_cast<const void*>(m), 0x40);', 'R<u32>(m); std::memcpy(own, reinterpret_cast<const void*>(m), 0x10);',
                     'std::memcpy(own, picture.data(), 0x60);', 'std::memset(own, 0, 0x278);', 'R<u32>(row); // std::memcpy(own, row, 0x60)',
                     'void F() { CallA(At::OperatorNew, u64{sizeof(View)}); }', 'const u32 shader = 0x3a5; Draw(R<u64>(x), shader);', 'DrawCall(context, 36, 0);',
                     'const u64 hash = (seed ^ 0x9e37) * 0x1f; R<u64>(x);', 'const u32 room = R<u32>(x) + 0x20; Grow(room);', 'InternCreate(Global(At::Text), 0x23)',
                     'void F() { for (u32 i = 0; i < 64; ++i) { W<u32>(x + 4 * i, 0); } }', 'std::memcpy(dump.data() + 0x18, &word, 4);',
                     'void Zero(u64 at, u64 bytes) { Fill(at, bytes); } void F() { Zero(row, sizeof(Row)); Zero(row, 8); Zero(row, 0x40); }',
                     'void Job(u64 function, u32 word) { Run(function, word); } void F() { Job(f, 0x20); }'):
            self.assertEqual(raw_offsets.places(code), [], code)

    def test_one_more_is_too_many(self):
        self.assertEqual(raw_offsets.too_many({'a.cpp': 2, 'b.cpp': 1, 'c.cpp': 3}, {'a.cpp': 1, 'c.cpp': 3}), {'a.cpp': (2, 1), 'b.cpp': (1, 0)})

    def test_a_list_with_more_than_before_is_refused(self):
        """What a pull request adds to a list of exceptions itself (--since)"""
        def git(*args):
            subprocess.run(['git', '-c', 'user.name=test', '-c', 'user.email=test@localhost', '-c', 'commit.gpgsign=false', *args],
                           cwd=folder, check=True, capture_output=True)

        crossing = 'arico/vk/a.cpp -> arico/output/b.h\n'
        breach = '2027-01-01\tarico/vk/a.cpp\tgame address\t%d\twhy\n'
        for script, before, same_or_less, more in (
                (raw_offsets, 'a.cpp\t2\n', ('a.cpp\t2\n', 'a.cpp\t1\n', ''), ('a.cpp\t3\n', 'a.cpp\t2\nb.cpp\t1\n')),
                (copy_includes, 'a.cpp\tx.h\n', ('a.cpp\tx.h\n', ''), ('a.cpp\tx.h\na.cpp\ty.h\n',)),
                (boundaries, breach % 2 + crossing, (breach % 2 + crossing, breach % 1, crossing, ''),
                 (breach % 3 + crossing, breach % 2 + crossing + 'arico/vk/a.cpp -> ui/c.h\n'))):
            with self.subTest(script.__name__), tempfile.TemporaryDirectory() as folder:
                path = Path(folder) / script.ALLOWED.name
                path.write_text(before, encoding='utf-8')
                git('init')
                git('add', '.')
                git('commit', '-m', 'before')
                for text in same_or_less + more:
                    path.write_text(text, encoding='utf-8')
                    clean = {'scan': set if script is copy_includes else dict, 'ALLOWED': path}
                    if script is boundaries:
                        clean |= {'out_of_place': list, 'scan_crossings': lambda t=text: dict.fromkeys(boundaries.read_crossings(t), ('vk', 'output'))}
                    with mock.patch.multiple(script, **clean), mock.patch.object(sys, 'argv', ['check', '--since', 'HEAD']), \
                            contextlib.redirect_stdout(io.StringIO()):
                        self.assertEqual(script.main(), text in more, (script.__name__, text))

    def test_no_file_has_more_than_allowed(self):
        wrong = raw_offsets.too_many(raw_offsets.scan(), raw_offsets.allowed())
        self.assertEqual(wrong, {}, '{file: (raw offsets now, allowed)}: name the field, see docs/agents/hooking-a-game-function.md, "Naming a field"')


if __name__ == '__main__':
    unittest.main()
