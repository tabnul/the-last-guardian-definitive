"""Headers of the emulator copy that the renderer's own files still include.

The copy is what COPY names: the shader translator and the rest of the emulator's code. copy_includes.txt holds every include that was
left when the check was made, as `file<TAB>header`; one may go, none may come (docs/agents/architecture.md, "The shader
translator stays a tool", says what belongs in its place). After taking some out: copy_includes.py --lower writes the shorter list. It never adds a line.

Looked at: every file of the renderer (cppscan.renderer_files) outside the copy and outside tools/shader-build, the translator's own folder.
"""
import argparse
import re
import sys
from collections import Counter
from pathlib import Path

import cppscan

PORT = Path(__file__).resolve().parents[2]
COPY = cppscan.COPY
ALLOWED = Path(__file__).with_name('copy_includes.txt')
HEADER = '# Includes of the emulator copy that files of the renderer may still have; see copy_includes.py. Lines only go.\n'
INCLUDE = re.compile(r'^[ \t]*#[ \t]*include[ \t]*"([^"]+)"', re.M)


def headers(name, text):
    """The copy's headers that the file `name` includes; both as cppscan.renderer_files names them"""
    copy = tuple(folder for folder in COPY if not name.startswith(folder))
    code = cppscan.without_comments(text, strings=True)
    return {p for p in (m.group(1) for m in INCLUDE.finditer(code)) if p.startswith(copy)}


def scan(port=PORT):
    found = set()
    for name, p in cppscan.renderer_files(port):
        if p.suffix in ('.cpp', '.h', '.inl') and not name.startswith((*cppscan.COPY, 'tools/shader-build/')):
            found |= {(name, h) for h in headers(name, cppscan.read(p))}
    return found


def allowed(text=None):
    lines = (ALLOWED.read_text(encoding='utf-8') if text is None else text).splitlines()
    return {tuple(line.split('\t')) for line in lines if line and not line.startswith('#')}


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('--lower', action='store_true', help='take out the lines that are gone')
    ap.add_argument('--since', metavar='COMMIT', help='also refuse what was added to the list, or raised in it, since that commit')
    a = ap.parse_args()
    now, limits = scan(), allowed()
    if a.lower:
        limits &= now
        ALLOWED.write_text(HEADER + ''.join(f'{f}\t{h}\n' for f, h in sorted(limits)), encoding='utf-8', newline='\n')
    new = sorted(now - limits)
    for name, header in new:
        print(f'{name}: includes {header} of the emulator copy, which is not in the list')
    for header, n in Counter(h for _, h in now).most_common():
        print(f'{n:4} {header}')
    print(f'{len(now)} includes of the copy in {len({f for f, _ in now})} files, allowed {len(limits)}')
    raised = cppscan.raised(ALLOWED, a.since, lambda text: dict.fromkeys(allowed(text), 1)) if a.since else {}
    for name, header in sorted(raised):
        print(f'{name}: {header} was added to copy_includes.txt: the list only gets shorter')
    return bool(new or raised)


if __name__ == '__main__':
    sys.exit(main())
