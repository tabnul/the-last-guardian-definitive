"""Small C++ source scanner for the checks in this folder (port/tests runs them too).

It is not a compiler: it blanks comments and strings, matches brackets and finds function bodies. That is enough for the questions
asked here (which game function is called, with how many arguments, from which function) and it needs no build.
"""
import re
import subprocess
from pathlib import Path

CPP = ('.cpp', '.h', '.inl', '.inc', '.c', '.hpp')  # the C++ files the checks read; boundaries.py refuses other kinds
IMAGE_BASE = 0x1000000  # addresses in the renderer count from this image base; port/src/probe.c uses offsets from the image start
CONTROL = {'if', 'for', 'while', 'switch', 'catch', 'return', 'sizeof', 'alignas', 'decltype', 'noexcept', 'do', 'else', 'requires'}
_TOKEN = re.compile(
    r'//[^\n]*(?:\\\n[^\n]*)*|/\*.*?\*/'          # comments
    r'|(?:u8|[uUL])?R"(?P<d>[^()\\\s]{0,16})\(.*?\)(?P=d)"'  # raw strings
    r'|"(?:\\.|[^"\\\n])*"'                       # strings
    r"|(?<![0-9a-fA-F])'(?:\\.|[^'\\\n])+'",      # characters, not the digit separator in 1'000
    re.S)


def _blank(text):
    return re.sub(r'[^\n]', ' ', text)


def without_comments(text, strings=True):
    """The same text with comments (and with strings=False the contents of strings too) as spaces: positions and lines stay the same."""
    def sub(m):
        t = m.group(0)
        if t.startswith(('//', '/*')):
            return _blank(t)
        if strings:
            return t
        return t[0] + _blank(t[1:-1]) + t[-1]
    return _TOKEN.sub(sub, text)


def read(path):
    return Path(path).read_text(encoding='utf-8', errors='replace')


def raised(path, commit, limits):
    """{exception: (allowed now, allowed at that commit)} of a list of exceptions, for what was added or went up since.
    limits(text) gives {exception: number} of such a list."""
    old = subprocess.run(['git', 'show', f'{commit}:./{path.name}'], cwd=path.parent, capture_output=True, check=True).stdout.decode('utf-8')
    before = limits(old)
    return {key: (n, before.get(key, 0)) for key, n in limits(read(path)).items() if n > before.get(key, 0)}


def matching(code, i):
    """Index of the bracket that closes the one at code[i]; code has no strings or comments."""
    opening = code[i]
    closing = {'(': ')', '{': '}', '[': ']', '<': '>'}[opening]
    depth = 0
    for j in range(i, len(code)):
        c = code[j]
        if c == opening:
            depth += 1
        elif c == closing and not (closing == '>' and code[j - 1] == '-'):
            depth -= 1
            if depth == 0:
                return j
    raise ValueError(f'no {closing} for position {i}')


def split_list(code):
    """Split "a, f(b, c), g<d, e>(h)" at its outer commas; an empty list gives []."""
    out, depth, start = [], 0, 0
    i = 0
    while i < len(code):
        c = code[i]
        if c in '([{':
            depth += 1
        elif c in ')]}':
            depth -= 1
        elif c == '<' and re.search(r'(?:_cast|\bR|\bRd|\bmin|\bmax|\barray|\bspan|\bpair|\btuple|\bvector|\bis_\w+|\bE)$', code[:i]):
            i = matching(code, i)
        elif c == ',' and depth == 0:
            out.append(code[start:i].strip())
            start = i + 1
        i += 1
    out.append(code[start:].strip())
    return [] if out == [''] else out


class Source:
    """One C++ file: .text (as is), .code (no comments, strings kept), .bare (no comments, string contents blanked)."""

    def __init__(self, path, name=None):
        self.path = Path(path)
        self.name = name or self.path.name
        self.text = read(path)
        self.code = without_comments(self.text)
        self.bare = without_comments(self.text, strings=False)
        self._functions = None

    def line(self, pos):
        return self.text.count('\n', 0, pos) + 1

    @property
    def functions(self):
        """[(name, start, end)] of the outermost function bodies; start is the opening brace."""
        if self._functions is None:
            self._functions = list(self._find_functions())
        return self._functions

    def _find_functions(self):
        code, i = self.bare, 0
        while True:
            i = code.find('{', i)
            if i < 0:
                return
            head_start = max(code.rfind(c, 0, i) for c in ';{}') + 1
            # a for-loop header or a default argument cannot stand at file level, so the head is one declaration
            head = re.sub(r'^\s*#[^\n]*$', '', code[head_start:i], flags=re.M)
            name = self._function_name(head)
            if name:
                end = matching(code, i)
                yield name, i, end
                i = end + 1
            elif re.search(r'=\s*$|\breturn\s*$|[\w>\]]\s*$', head) and not re.search(
                    r'\b(?:namespace|struct|class|union|enum|extern)\b', head):
                i = matching(code, i) + 1  # an initializer
            elif re.search(r'\benum\b', head):
                i = matching(code, i) + 1
            else:
                i += 1  # namespace, struct, extern "C": look inside

    @staticmethod
    def _function_name(head):
        if re.search(r'=\s*(?:\[[^\]]*\].*)?$', head.strip(), re.S) and '(' not in head.split('=')[0]:
            return None
        for m in re.finditer(r'(operator\s*\(\)|operator\s*[^\s\w(]+|~?[A-Za-z_]\w*)\s*\(', head):
            word = m.group(1)
            if word in CONTROL or word in ('__attribute__', 'alignas', 'defined'):
                continue
            if re.search(r'\b(?:struct|class|enum|union)\s+$', head[:m.start()]):
                return None
            return word
        return None

    def function_at(self, pos):
        for name, start, end in self.functions:
            if start <= pos <= end:
                return name, start, end
        return None


CONSTANT = re.compile(r'\b([A-Za-z_]\w*)\s*=\s*(0x0?[0-9a-fA-F]{6,7})(?:ull|ULL|u|U|ul|UL)?\s*[;,}]')


def constants(source):
    """{name: address} for the address constants of one file."""
    return {m.group(1): int(m.group(2), 16) for m in CONSTANT.finditer(source.bare)}


COPY = ('arico/old_draw/shadps4/', 'tools/shader-build/shader_recompiler/')  # the emulator's code


def renderer_files(port):
    """[(name, path)] of every file of the renderer. Names are relative to port (arico/systems/native_ai.cpp)."""
    port = Path(port)
    out = []
    for top in ('arico', 'platform', 'tools/shader-build'):
        out += [(p.relative_to(port).as_posix(), p) for p in sorted((port / top).rglob('*')) if p.is_file()]
    return out


def load_renderer(port):
    """All own C/C++ files of the renderer: renderer_files without the emulator's code."""
    return [Source(p, name) for name, p in renderer_files(port)
            if p.suffix in CPP and not name.startswith(COPY)]
