"""The numbers behind offsetof(Record, field): read from the headers in port/arico/binding.

The renderer names a place in a game record as `rd + offsetof(RenderDevice, release_list.count)`. A script that wants the number asks
Records(port).resolve(text): every offsetof(...) it knows becomes a plain hexadecimal number, anything else stays as it is.
"""
import re
from pathlib import Path

SIZES = {'u8': 1, 's8': 1, 'bool': 1, 'char': 1, 'u16': 2, 's16': 2, 'u32': 4, 's32': 4, 'float': 4, 'u64': 8, 's64': 8, 'double': 8}
STRUCT = re.compile(r'^struct (\w+) \{(.*?)^\};', re.S | re.M)
FIELD = re.compile(r'^\s*(\w+) (\w+)((?:\[\w+\])*);', re.M)
CONSTANT = re.compile(r'\bstatic constexpr u32 (\w+) = (\w+);')
OFFSET = re.compile(r'static_assert\(offsetof\((\w+), (\w+)\) == (\w+)\);')
SIZE = re.compile(r'static_assert\(sizeof\((\w+)\) == (\w+)\);')
OFFSETOF = re.compile(r'\boffsetof\(\s*((?:\w+::)*\w+)\s*,\s*((?:[\w.: +]|\[[\w: +]*\])+?)\s*\)')


class Records:
    def __init__(self, port):
        self.offsets, self.sizes, self.fields, self.constants = {}, dict(SIZES), {}, {}
        for header in sorted((Path(port) / 'arico/binding').glob('*.h')):
            text = header.read_text(encoding='utf-8')
            for name, body in STRUCT.findall(text):
                self.fields[name] = {f: (kind, [int(d, 0) for d in re.findall(r'\w+', dims)]) for kind, f, dims in FIELD.findall(body)}
                self.constants.update({f'{name}::{c}': int(value, 0) for c, value in CONSTANT.findall(body)})
            self.offsets.update({(s, f): int(value, 0) for s, f, value in OFFSET.findall(text)})
            self.sizes.update({s: int(value, 0) for s, value in SIZE.findall(text)})

    def _index(self, text):
        """`3`, `0x10`, `DrawList::main`, or a sum of those"""
        total = 0
        for part in (p.strip() for p in text.split('+')):
            total += self.constants['::'.join(part.split('::')[-2:])] if '::' in part else int(part, 0)
        return total

    def offset(self, record, path):
        """The number for offsetof(record, path), None if the headers do not say it."""
        record, total = record.split('::')[-1], 0
        try:
            for part in re.findall(r'\w+(?:\[[^\]]*\])*', path):
                name = re.match(r'\w+', part).group(0)
                total += self.offsets[record, name]
                record, dims = self.fields[record][name]
                for at, index in enumerate(re.findall(r'\[([^\]]*)\]', part), 1):
                    step = self.sizes[record]
                    for d in dims[at:]:
                        step *= d
                    total += step * self._index(index)
        except (KeyError, ValueError):
            return None
        return total

    def resolve(self, text):
        def number(m):
            value = self.offset(m.group(1), m.group(2))
            return m.group(0) if value is None else hex(value)
        return OFFSETOF.sub(number, text)
