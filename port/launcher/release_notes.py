"""Release notes for the launcher's "What's new" window (issue #162).

GitHub release notes are Markdown. A Tk Text widget shows styled runs, so this turns the small part
of Markdown the notes use (headings, bullets, **bold**, *italic*, `code`, [links](url), bare links,
quotes, rules, <details> blocks) into lines of (text, style, link) runs. Anything else stays plain
text. No HTML is ever run; tags are dropped.
"""
import re

# One inline token: link, bold, italic, code, bare https link. Checked in this order.
_INLINE = re.compile(r'\[(?P<label>[^\]\n]+)\]\((?P<url>https?://[^)\s]+)\)'
                     r'|\*\*(?P<bold>[^*\n]+)\*\*'
                     r'|__(?P<bold2>[^_\n]+)__'
                     r'|(?<![\w*])\*(?P<italic>[^*\n]+)\*(?![\w*])'
                     r'|(?<!\w)_(?P<italic2>[^_\n]+)_(?!\w)'
                     r'|`(?P<code>[^`\n]+)`'
                     r'|(?P<bare>https?://[^\s<>)\]]+)')
_TAG = re.compile(r'</?[A-Za-z][^>]*>')
_HEADING = re.compile(r'(#{1,6})\s+(.*)')
_BULLET = re.compile(r'(\s*)[-*+]\s+(.*)')
_NUMBER = re.compile(r'(\s*)(\d{1,3})[.)]\s+(.*)')


def inline(text, base=''):
    """Runs (text, style, link) for one line of Markdown. style is base plus 'bold'/'italic'/'code'/
    'link' joined by spaces; link is the url for a link run, else None."""
    runs = []
    pos = 0
    for match in _INLINE.finditer(text):
        if match.start() > pos:
            runs.append((text[pos:match.start()], base, None))
        kind = next(name for name in ('label', 'bold', 'bold2', 'italic', 'italic2', 'code', 'bare')
                    if match.group(name) is not None)
        value = match.group(kind)
        if kind == 'label':
            runs.append((value, _join(base, 'link'), match.group('url')))
        elif kind == 'bare':
            url = value.rstrip('.,;:!?')
            runs.append((url, _join(base, 'link'), url))
            if len(url) < len(value):
                runs.append((value[len(url):], base, None))
        else:
            style = {'bold': 'bold', 'bold2': 'bold', 'italic': 'italic', 'italic2': 'italic', 'code': 'code'}[kind]
            runs.append((value, _join(base, style), None))
        pos = match.end()
    if pos < len(text):
        runs.append((text[pos:], base, None))
    return [run for run in runs if run[0]]


def _join(*styles):
    return ' '.join(style for style in styles if style)


def render(markdown):
    """Lines of runs for a whole release note: a list of lists of (text, style, link). Block styles:
    'h1'..'h3' for headings, 'bullet' (the run list starts with the bullet sign), 'quote', 'rule'."""
    lines = []
    fenced = False
    markdown = re.sub(r'<!--.*?-->', '', markdown or '', flags=re.DOTALL)   # hidden markers, comments
    for raw in markdown.replace('\r\n', '\n').replace('\r', '\n').split('\n'):
        if raw.strip().startswith('```'):
            fenced = not fenced
            continue
        if fenced:
            lines.append([(raw, 'code', None)] if raw else [])
            continue
        summary = re.search(r'<summary>(.*?)</summary>', raw, re.IGNORECASE)
        line = summary.group(1) if summary else raw
        line = _TAG.sub('', line).rstrip()
        if not line.strip():
            if raw.strip() and _TAG.fullmatch(raw.strip()):
                continue                       # a line that was only an HTML tag: no gap
            if lines and lines[-1]:
                lines.append([])
            continue
        if summary:
            lines.append(inline(line.strip(), 'h3'))
            continue
        heading = _HEADING.fullmatch(line.strip())
        if heading:
            level = min(len(heading.group(1)), 3)
            lines.append(inline(heading.group(2).strip().rstrip('#').strip(), f'h{level}'))
            continue
        if re.fullmatch(r'\s*([-*_])(\s*\1){2,}\s*', line):
            lines.append([('', 'rule', None)])
            continue
        if line.lstrip().startswith('>'):
            alert = _ALERT.fullmatch(line)
            if alert:                          # GitHub's alert title: '> [!IMPORTANT]' -> 'Important'
                lines.append([(alert.group(1).capitalize(), 'quote bold', None)])
                continue
            lines.append(inline(line.lstrip()[1:].strip(), 'quote'))
            continue
        bullet = _BULLET.fullmatch(line)
        if bullet:
            depth = len(bullet.group(1).replace('\t', '    ')) // 2
            lines.append([('    ' * depth + '•  ', 'bullet', None)] + inline(bullet.group(2)))
            continue
        number = _NUMBER.fullmatch(line)
        if number:
            depth = len(number.group(1).replace('\t', '    ')) // 2
            lines.append([('    ' * depth + number.group(2) + '.  ', 'bullet', None)] + inline(number.group(3)))
            continue
        lines.append(inline(line.strip()))
    while lines and not lines[-1]:
        lines.pop()
    return lines


# Messages to the player in a release note (issue #162). A GitHub alert block of the kind IMPORTANT,
# WARNING or CAUTION:
#     > [!IMPORTANT]
#     > 1.0 is coming in about two weeks with a new launcher.
# shows on GitHub as a coloured box and in the launcher's "What's new" window as a banner above the notes.
# The hidden marker <!-- launcher: manual-install --> (invisible on GitHub) turns one-click Install off
# for every update that goes past that release: a jump that needs a fresh download (new launcher, other
# program names).
_ALERT = re.compile(r'\s*>\s*\[!(IMPORTANT|WARNING|CAUTION|NOTE|TIP)\]\s*', re.IGNORECASE)
BANNER_KINDS = ('IMPORTANT', 'WARNING', 'CAUTION')
_MANUAL = re.compile(r'<!--\s*launcher:\s*manual-install\s*-->', re.IGNORECASE)


def alerts(markdown):
    """The banner messages (IMPORTANT/WARNING/CAUTION alert blocks) of a note, as plain text."""
    found, current = [], None
    for raw in (markdown or '').replace('\r\n', '\n').replace('\r', '\n').split('\n'):
        start = _ALERT.fullmatch(raw)
        if start:
            current = [] if start.group(1).upper() in BANNER_KINDS else None
            if current is not None:
                found.append(current)
            continue
        if current is not None and raw.lstrip().startswith('>'):
            text = raw.lstrip()[1:].strip()
            current.append(''.join(part for part, _style, _link in inline(_TAG.sub('', text))))
            continue
        current = None
    return [message for message in ('\n'.join(lines).strip() for lines in found) if message]


def manual_install(markdown):
    """True when the note carries <!-- launcher: manual-install -->."""
    return bool(_MANUAL.search(markdown or ''))


# The change list of a note, for the "What's new" window. Our notes start with the version line, then one
# bullet per change ("- **What changed** (#N). Details..."), then thanks, then "## Download" and "## What
# you need", which are the same in every release. Only the bullets before the first "## " heading are
# changes; each is cut to its bold headline (plus an issue number right after it) or else its first
# sentence. Sub-bullets are details and are left out. A note without such bullets is shown whole, so a
# different layout never hides anything.
_LEAD = re.compile(r'(\*\*[^*\n]+\*\*(?:\s*\(#\d+(?:,\s*#\d+)*\))?)')
_SENTENCE = re.compile(r'(.+?[.!?])(?=\s+[A-Z(]|$)')
_SQUASHED = re.compile(r'\s+-\s+(?=\*\*)')     # "... text. - **Next change**" on one line


def _short(item):
    """One change as a plain headline: all lines in one style, so they read evenly."""
    item = item.strip()
    lead = _LEAD.match(item)
    if lead and not lead.group(1).rstrip('*').endswith(':'):
        short = lead.group(1)
    else:                                  # no headline, or "**Small fixes:** a, b and c." -> first sentence
        sentence = _SENTENCE.match(item)
        short = sentence.group(1) if sentence else item
    return re.sub(r'\*\*|__', '', short).strip()


def changes(markdown):
    """The note cut to its change list (Markdown, one '- ' line per change), or the note itself."""
    text = re.sub(r'<!--.*?-->', '', markdown or '', flags=re.DOTALL)
    text = text.replace('\r\n', '\n').replace('\r', '\n')
    head = re.split(r'(?m)^##\s', text, maxsplit=1)[0]
    lines = []
    for raw in head.split('\n'):
        bullet = _BULLET.fullmatch(raw)
        if not bullet or not bullet.group(2).strip():
            continue
        if not bullet.group(1):                            # a change
            lines.extend('- ' + _short(item) for item in _SQUASHED.split(bullet.group(2)) if item.strip())
        elif lines and lines[-1].endswith(':') or lines and lines[-1].startswith('  - '):
            lines.append('  - ' + _short(bullet.group(2)))  # the items of a "Small fixes:" kind of list
    return '\n'.join(lines) if lines else markdown or ''


def check(markdown):
    """Problems with a release's change text (the annotated tag message), as a list of strings; empty
    when the launcher can show it as a change list. Run by CI before a release is published."""
    text = (markdown or '').replace('\r\n', '\n').replace('\r', '\n')
    head = re.split(r'(?m)^##\s', text, maxsplit=1)[0]
    problems = []
    if not any(_BULLET.fullmatch(raw) and not _BULLET.fullmatch(raw).group(1) for raw in head.split('\n')):
        problems.append('no change bullets: write one "- **What changed** (#N). Details." line per change')
    for number, raw in enumerate(head.split('\n'), 1):
        bullet = _BULLET.fullmatch(raw)
        if not bullet:
            continue
        if _SQUASHED.search(raw):
            problems.append(f'line {number}: two changes on one line ("... - **"); start each on its own line')
        if bullet.group(1):                                # a sub-item ("Small fixes:" lists): free form
            continue
        if not _LEAD.match(bullet.group(2).strip()):
            problems.append(f'line {number}: a change must start with a bold headline: "- **What changed** (#N). Details."')
    return problems


def plain(markdown):
    """The note as plain text (tests, logs)."""
    return '\n'.join(''.join(text for text, _style, _link in line) for line in render(markdown))


if __name__ == '__main__':          # python3 -I release_notes.py --check changes.md
    import sys
    if len(sys.argv) != 3 or sys.argv[1] != '--check':
        sys.exit('usage: release_notes.py --check <file>')
    with open(sys.argv[2], encoding='utf-8') as handle:
        found = check(handle.read())
    for problem in found:
        print('release notes:', problem)
    sys.exit(1 if found else 0)
