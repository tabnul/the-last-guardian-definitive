"""What each folder of the renderer may not contain: the folder table and the order of the layers of docs/agents/architecture.md as a check.

  arico/binding       no Vulkan
  arico/systems       no Vulkan, no headers of device, tracker, vk and output, no game addresses, no raw offsets
  arico/frame         no Vulkan, no game addresses, no raw offsets
  arico/device        no Vulkan, no game addresses
  arico/tracker       no binding headers, no game addresses, no raw offsets
  arico/vk            no binding headers, no headers of the PS4 formats, no game addresses
  arico/output        no binding headers, no headers of the code that drew the picture, no game addresses
  arico/assets        no headers of the code that draws, no game addresses
  arico/formats       no header of another renderer folder, no game addresses
  arico/diag          no game addresses, no raw offsets (measuring tools: they look into every layer, but ask the binding where things are)
  platform            no renderer header at all; only the list of switch names (arico/diag/switch_names.inc, names and no code) comes along with platform/switches.h;
                      no game addresses, no raw offsets
  ui, app             no binding headers, no game addresses, no raw offsets
  tools/replay        no binding headers, no game addresses, no raw offsets: it runs without the game
  every folder        no header of arico/old_draw: the old draw path is deleted and nobody brings it back; no #include of a macro
  elsewhere           no new program code: a folder without a rule, or a kind of file the checks do not read (.cc, .hh, .S), is refused (ELSEWHERE)

A header that comes along with another one counts too. Such a breach stands on the header that opens the door: the last one that is still allowed, with
the rule named "<rule>, for <folder>". A folder that may not have formats, and includes a device header that includes them, gives one line for that
device header, however many files go through it.

boundaries.txt holds what still breaks a rule, one line each: `date<TAB>file<TAB>rule<TAB>what<TAB>why`. The date is the day it was let in. `what` is
the header, or for Vulkan and game addresses how many places the file has; raw offsets have their own list, raw_offsets.txt: only a file with more than that list allows shows here.
A line may go and a number may go down, nothing may come: after a cleanup, boundaries.py --lower writes that. On a pull request the list
is compared with the one of the target branch (--since), so a line added by hand is refused as well.

The layers, low to high. A file may include its own layer and the ones below it, never one above:

  platform            the lowest: the window, the settings, the switches, what the runtime and the renderer share;
                      nothing of the renderer, ui, app or src
  formats             shared small types and formats
  binding             facts about the game: addresses, records, the hook table (not hook_lookup.cpp)
  device              what the game's calls mean, as our own data: device_interface.h, the rules, stage_*, native_device.h; and the
                      tables and rules of arico/tracker, which know no Vulkan
  systems, frame      the game's side and the building of a frame (one level: they may include each other)
  assets              may include formats and platform only
  vk                  Vulkan: pipelines, draws, memory; and native_vkb.* and native_vkb_stream.* of arico/tracker
  output              upscaling, frame generation, HDR, presenting
  ui                  the in-game menu and everything it draws: texts, key pictures, trophies, the numbers in the corner
  wiring              what ties the layers together: app (the start, what src calls), hook_lookup.cpp, the hook entries of arico/device
  loader              src: the program that starts all this

Beside the order:
  arico/diag          looks into every layer, and every layer may include it (switches, logs, counters); its folder rule above still counts
  tools/replay        may include formats, device, vk, output, platform and tools/shader-build
  tools/shader-build  a tool of its own, its includes are not checked here; only tools/replay may include it
  platform/settings/tlg_settings.h   the settings: allowed from every layer

Which layer a file has follows from its folder; FILE_LAYERS names the files that sit in the folder of another layer. Only direct includes
count here: a header that opens the door to a higher layer is a crossing itself.

The second part of boundaries.txt holds the crossings of today, `includer -> included`, per pair of layers and with a count. It only gets
shorter: a crossing that is not there fails the check, and so does a line whose crossing is gone (boundaries.py --lower takes it out).

"No Vulkan" means no Vulkan name at all (vk::, VkFormat, vkCmdDraw, VK_...), types too: easier to see than a call and stricter.
ui and app may use Vulkan: ui draws the menu. The checks beside this one: copy_includes.py (who
includes the shader translator of tools/shader-build) and tests/check_translator_sources.cmake (what of it is linked into the game).
"""
import argparse
import posixpath
import re
import subprocess
import sys
from pathlib import Path

import cppscan
import raw_offsets

PORT = Path(__file__).resolve().parents[2]
ALLOWED = Path(__file__).with_name('boundaries.txt')
HEADER = '# What still breaks the rule of its folder: date let in, file, rule, header or number of places, why; see boundaries.py. Lines only go.\n'
CROSSINGS_HEADER = '''
# Includes that go up in the order of the layers (boundaries.py has the order): includer -> included. Lines only go; boundaries.py --lower
# takes out the ones that are gone and counts again.
'''
ARROW = ' -> '
CODE = (*cppscan.CPP, '.comp', '.frag', '.vert', '.glsl')
# Program code of a kind no check here reads
UNREAD = ('.cc', '.cxx', '.c++', '.hh', '.hxx', '.h++', '.ipp', '.tpp', '.txx', '.ixx', '.cppm', '.s', '.S', '.asm', '.def')
INCLUDE = re.compile(r'^[ \t]*#[ \t]*include[ \t]*["<]([^">]+)[">]', re.M)
VULKAN = re.compile(r'\bvk::\w|\bVk[A-Z]\w*|\bvk[A-Z]\w*\s*\(|\bVK_[A-Z]\w*|\bvma[A-Z]\w*\s*\(|\bVma[A-Z]\w*')
ADDRESS = re.compile(r"\b0[xX](?:'?[0-9a-fA-F]){6,8}(?:ull|ULL|u|U|ul|UL)?\b")
# An address counted from the start of the program in memory: ImageBase() + 0xe45240
FROM_IMAGE = re.compile(r"\bImageBase\(\)\s*\+\s*(0[xX][0-9a-fA-F']+)|\b(0[xX][0-9a-fA-F']+)[uUlL]*\s*\+\s*(?:\w+::)*ImageBase\(\)")
INCLUDE_BY_NAME = re.compile(r'^[ \t]*#[ \t]*include[ \t]+[A-Za-z_]\w*', re.M)
DRAWING = ('arico/frame/', 'arico/systems/', 'arico/tracker/')
OLD = 'arico/old_draw/'
# Where the compiler looks for a header, after the folder of the file that includes it (gpu/CMakeLists.txt)
SEARCHED = ('', 'arico/output/', 'gpu/', 'platform/', 'tools/shader-build/', 'src/')
FOLDERS = ('assets', 'binding', 'device', 'diag', 'formats', 'frame', 'old_draw', 'output', 'systems', 'tracker', 'vk')

ORDER = (('platform',), ('formats',), ('binding',), ('device',), ('systems', 'frame'), ('assets',), ('vk',), ('output',), ('ui',), ('wiring',), ('loader',))
LEVEL = {layer: level for level, layers in enumerate(ORDER) for layer in layers}
# Layers that may include these only, whatever the order says
ONLY = {'assets': ('formats', 'platform'), 'replay': ('formats', 'device', 'vk', 'output', 'platform', 'shader-build')}
FOLDER_LAYERS = {'arico/tracker/': 'device', 'platform/': 'platform', 'ui/': 'ui', 'app/': 'wiring', 'src/': 'loader', 'tools/replay/': 'replay',
                 'tools/shader-build/': 'shader-build',
                 **{f'arico/{layer}/': layer for layer in ('formats', 'binding', 'device', 'systems', 'frame', 'assets', 'vk', 'output', 'diag')}}
# Files that belong to another layer than their folder says. Nothing moves for this: it says what the file does today.
FILE_LAYERS = {
    'arico/binding/hook_lookup.cpp': 'wiring',  # finds the handler of every hook, so it knows all layers
    **{f'arico/device/{name}': 'wiring' for name in (  # what the game's calls enter; native_device.h stays in device: the kinds of object
        'draw_entries.h', 'draw_entries.cpp', 'map_entries.h', 'map_entries.cpp', 'copy_entries.h', 'copy_entries.cpp',
        'fence_entries.h', 'fence_entries.cpp', 'resource_entries.h', 'resource_entries.cpp', 'native_device.cpp')},
    **{f'arico/tracker/{name}': 'vk' for name in (  # command buffers, fences and submits
        'native_vkb.h', 'native_vkb.cpp', 'native_vkb_stream.h', 'native_vkb_stream.cpp')},
}
FROM_EVERYWHERE = ('arico/diag/', 'platform/settings/tlg_settings.h')
# Written above the crossings in boundaries.txt, as long as the file is in one of them
KNOWN = {
    'arico/device/draw_entries.h': 'known exception: it is wiring, but lower files use the helpers it declares beside the hook entries',
}


def included(name, code):
    """The headers `code` of the file `name` includes, from port/: ../ goes from the file's own folder, and arico/output is searched too."""
    for header in (m.group(1).replace('\\', '/') for m in INCLUDE.finditer(code)):
        if header.startswith('.'):
            header = posixpath.normpath(posixpath.join(posixpath.dirname(name), header))
        yield 'arico/output/' + header if header.startswith('video_core/') else header


class headers:
    """No header of these folders; what comes along with an allowed header is found by `doors`."""

    def __init__(self, *folders, but=()):
        self.folders, self.but = folders, but

    def banned(self, header):
        return header.startswith(self.folders) and not header.startswith(self.but)

    def __call__(self, name, code, bare):
        return {h for h in included(name, code) if self.banned(h)}


def places(pattern, test=lambda text: True):
    return lambda name, code, bare: sum(test(m.group(0)) for m in pattern.finditer(bare))


def number(text):
    return int(text.replace("'", '').rstrip('uUlL'), 16)


def game_address(text):
    """In the game's program, and not a bit mask (0x2ffffff)"""
    n = number(text)
    return 0x400000 <= n < 0x8000000 and n & 0xffffff != 0xffffff


SPIRV_START = 0x07230203  # the first word of every compiled shader


def program_address(text):
    """The same outside the drawing, where colours and sizes stand too: from the start of the program (0x1000000) up, and not a round number"""
    n = number(text)
    return game_address(text) and n >= 0x1000000 and n & 0xfffff != 0 and n != SPIRV_START


def addresses(test):
    """How many game addresses: those in full that pass the test, and those counted from ImageBase(), as long as that is no round number"""
    def look(name, code, bare):
        from_image = [number(m.group(1) or m.group(2)) for m in FROM_IMAGE.finditer(bare)]
        return places(ADDRESS, test)(name, code, bare) + sum(n < 0x1000000 and n & 0xfffff != 0 and not (test is game_address and n >= 0x400000)
                                                             for n in from_image)
    return look


OLD_RULE = ('old draw path', headers(OLD))
NAME_RULE = ('include by a name', places(INCLUDE_BY_NAME))  # #include SOME_MACRO: nobody sees which header that is
VULKAN_RULE = ('vulkan', places(VULKAN))
BINDING_RULE = ('binding header', headers('arico/binding/'))
ADDRESS_RULE = ('game address', addresses(program_address))
OFFSET_RULE = ('raw offset', lambda name, code, bare: {'raw_offsets.txt'} if raw_offsets.count(code) > raw_offsets.allowed().get(name, 0) else set())
RULES = {
    'arico/binding/': (VULKAN_RULE,),
    'arico/systems/': (VULKAN_RULE, ('layer below', headers('arico/device/', 'arico/tracker/', 'arico/vk/', 'arico/output/')),
                       ADDRESS_RULE, OFFSET_RULE),
    'arico/frame/': (VULKAN_RULE, ADDRESS_RULE, OFFSET_RULE),
    'arico/device/': (VULKAN_RULE, ADDRESS_RULE),
    'arico/tracker/': (BINDING_RULE, ('game address', addresses(game_address)), OFFSET_RULE),
    'arico/vk/': (BINDING_RULE, ('ps4 format', headers('arico/formats/')), ADDRESS_RULE),
    'arico/output/': (BINDING_RULE, ('drawing header', headers(*DRAWING)), ADDRESS_RULE),
    'arico/assets/': (('drawing header', headers(*DRAWING)), ADDRESS_RULE),
    'arico/formats/': (('renderer header', headers('arico/', 'tools/shader-build/', but=('arico/formats/', OLD))), ADDRESS_RULE),
    'arico/diag/': (ADDRESS_RULE, OFFSET_RULE),
    'ui/': (BINDING_RULE, ADDRESS_RULE, OFFSET_RULE),
    'app/': (BINDING_RULE, ADDRESS_RULE, OFFSET_RULE),
    'tools/replay/': (BINDING_RULE, ADDRESS_RULE, OFFSET_RULE),
    'platform/': (('renderer header', headers('arico/', 'tools/shader-build/', but=(OLD, 'arico/diag/switch_names.inc'))), ADDRESS_RULE, OFFSET_RULE),
}


def breaches(name, text):
    """{(rule, header or ''): how many places} of one file; an include counts once."""
    found, code = {}, cppscan.without_comments(text)
    bare = cppscan.without_comments(text, strings=False)
    rules = next((rules for folder, rules in RULES.items() if name.startswith(folder)), ())
    for rule, look in () if name.startswith(OLD) else (*rules, OLD_RULE, NAME_RULE):
        seen = look(name, code, bare)
        if isinstance(seen, set):
            found |= {(rule, header): 1 for header in seen}
        elif seen:
            found[rule, ''] = seen
    return found


def files(port=PORT):
    """[(name from port/, path)]: the renderer's files, and the folders beside it that have a rule"""
    port = Path(port)
    beside = [(p.relative_to(port).as_posix(), p) for folder in ('ui', 'app', 'tools/replay') for p in sorted((port / folder).rglob('*'))]
    return [(name, p) for name, p in (*cppscan.renderer_files(port), *beside) if p.is_file() and p.suffix in CODE]


def all_includes(texts, others=()):
    """{file: the files it includes}, looked up as the compiler does; `texts` is {file: text}, `others` are names of files without a text here."""
    def find(name, header):
        near = posixpath.normpath(posixpath.join(posixpath.dirname(name), header))
        return next((h for h in (near, *(folder + header for folder in SEARCHED)) if h in texts or h in others), header)

    return {name: {find(name, h) for h in included(name, cppscan.without_comments(text))} for name, text in texts.items()}


def doors(texts):
    """{(header, rule, banned header): 1} for the banned headers that come along with an allowed one; `texts` is {file: text}."""
    includes = all_includes(texts)
    found = {}
    for folder, rules in RULES.items():
        for rule, look in ((rule, look) for rule, look in rules if isinstance(look, headers)):
            to_do = [name for name in texts if name.startswith(folder)]
            seen = set(to_do)
            while to_do:
                name = to_do.pop()
                for h in includes.get(name, ()):
                    if look.banned(h):  # in the folder itself `breaches` has it
                        if not name.startswith(folder):
                            found[name, f'{rule}, for {folder.rstrip("/")}', h] = 1
                    elif h not in seen:
                        seen.add(h)
                        to_do.append(h)
    return found


def scan(port=PORT):
    """{(file, rule, header or ''): how many places}"""
    texts = {name: cppscan.read(p) for name, p in files(port)}
    return {(name, rule, header): n for name, text in texts.items() for (rule, header), n in breaches(name, text).items()} | doors(texts)


def layer_of(name):
    """The layer of a file (its name from port/), None for one outside the layers: a system or third-party header"""
    return FILE_LAYERS.get(name) or next((layer for folder, layer in FOLDER_LAYERS.items() if name.startswith(folder)), None)


def goes_up(name, header):
    """(layer of the file, layer of the header) if the file may not include the header, else None"""
    low, high = layer_of(name), layer_of(header)
    if low in (None, high, 'diag', 'shader-build') or high is None or header.startswith(FROM_EVERYWHERE):
        return None
    fine = high in ONLY[low] if low in ONLY else high in LEVEL and LEVEL[high] <= LEVEL[low]
    return None if fine else (low, high)


def crossings(texts, others=()):
    """{(file, header): (layer of the file, layer of the header)} for every direct include that goes up"""
    return {(name, h): pair for name, headers_ in all_includes(texts, others).items() for h in headers_ if (pair := goes_up(name, h))}


def scan_crossings(port=PORT):
    port = Path(port)
    loader = {p.relative_to(port).as_posix() for p in (port / 'src').rglob('*.h')}
    return crossings({name: cppscan.read(p) for name, p in files(port)}, loader)


def read_crossings(text):
    """{(file, header)} of the second part of boundaries.txt"""
    return {tuple(line.split(ARROW)) for line in text.splitlines() if ARROW in line and not line.startswith('#') and '\t' not in line}


def write_crossings(pairs):
    """The second part of boundaries.txt; `pairs` is what `crossings` gives"""
    groups = {}
    for key, pair in sorted(pairs.items()):
        groups.setdefault(pair, []).append(ARROW.join(key))
    out = [f'# {len(pairs)} in all\n']
    out += [f'# {name}: {why}.\n' for name, why in KNOWN.items() if any(name in key for key in pairs)]
    for pair, lines in sorted(groups.items(), key=lambda group: (-len(group[1]), group[0])):
        out.append(f'\n# {ARROW.join(pair)}: {len(lines)}\n' + ''.join(line + '\n' for line in lines))
    return CROSSINGS_HEADER + ''.join(out)


def allowed(text=None):
    """The same from boundaries.txt, and the date and the reason of each line"""
    limits, notes = {}, {}
    for line in (ALLOWED.read_text(encoding='utf-8') if text is None else text).splitlines():
        if '\t' in line and not line.startswith('#'):
            date, name, rule, what, why = line.split('\t')
            key = (name, rule, '' if what.isdigit() else what)
            limits[key], notes[key] = int(what) if what.isdigit() else 1, (date, why)
    return limits, notes


def exceptions(text):
    """{exception: number} of everything in boundaries.txt: the lines with a rule and the includes that go up"""
    return allowed(text)[0] | dict.fromkeys(read_crossings(text), 1)


def too_many(now, limits):
    return {key: n for key, n in now.items() if n > limits.get(key, 0)}


def out_of_place(port=PORT):
    """Files that are in no folder with a rule: loose in arico/, in a new folder there, or back in gpu/native"""
    return [name for name, p in cppscan.renderer_files(port) if name.startswith('arico/')
            and (name.count('/') == 1 or name.split('/')[1] not in FOLDERS)] + ['gpu/native'] * (Path(port) / 'gpu/native').exists()


# Program code outside the folders with a rule: the loader in C, and small programs of their own. New code goes in a folder with a rule.
ELSEWHERE = re.compile(r'(?:src/[^/]+\.(?:c|h|inc)|gpu/dlss_bridge/[^/]+|packaging/.+|tests/.+|(?:.+/)?third_party/.+|tools/shader-build/.+'
                       r'|scripts/asm/guide_list_hint_edge\.S|tools/(?:gpu_capabilities|music_tool|pad_tool)\.c)')


def unwatched(names):
    """The files with program code that no rule looks at: in a folder without rules, or of a kind the checks do not read"""
    return [name for name in names if name.endswith((*CODE, *UNREAD)) and not ELSEWHERE.fullmatch(name)
            and not name.startswith(OLD) and (name.endswith(UNREAD) or not name.startswith(tuple(RULES)))]


def own_files(port=PORT):
    """Every file of the port that is in git, or new and not ignored; names from port/"""
    out = subprocess.run(['git', 'ls-files', '-z', '--cached', '--others', '--exclude-standard'], cwd=port, capture_output=True, check=True).stdout
    return sorted({name for name in out.decode('utf-8').split('\0') if name and (Path(port) / name).is_file()})


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('--lower', action='store_true', help='take out the lines that are gone and write the numbers that went down')
    ap.add_argument('--since', metavar='COMMIT', help='also refuse what was added to the list, or raised in it, since that commit')
    a = ap.parse_args()
    now, (limits, notes) = scan(), allowed()
    up, listed = scan_crossings(), read_crossings(ALLOWED.read_text(encoding='utf-8'))
    if a.lower:
        listed &= set(up)
        limits = {key: min(n, now[key]) for key, n in limits.items() if key in now}
        ALLOWED.write_text(HEADER + ''.join('\t'.join((notes[key][0], *key[:2], key[2] or str(n), notes[key][1])) + '\n' for key, n in sorted(limits.items()))
                           + write_crossings({key: up[key] for key in listed}), encoding='utf-8', newline='\n')
    wrong, loose, unseen = too_many(now, limits), out_of_place(), unwatched(own_files())
    for (name, rule, what), n in sorted(wrong.items()):
        print(f'{name}: {rule}: {what or n}, not in boundaries.txt' + ('' if what else f' (allowed {limits.get((name, rule, what), 0)})'))
    for name in loose:
        print(f'{name}: in none of the folders of docs/agents/architecture.md')
    for name in unseen:
        print(f'{name}: no check reads this file: put it in a folder with a rule, as {", ".join(cppscan.CPP)}')
    for (name, header), pair in sorted(up.items()):
        if (name, header) not in listed:
            print(f'{name}: includes {header}, up from {pair[0]} to {pair[1]}, not in boundaries.txt')
    for name, header in sorted(listed - set(up)):
        print(f'{name}{ARROW}{header}: gone, take it out of boundaries.txt (boundaries.py --lower)')
    print(f'{len(now)} breaches in {len({key[0] for key in now})} files, allowed {len(limits)}')
    print(f'{len(up)} includes go up in the order of the layers, allowed {len(listed)}')
    raised = cppscan.raised(ALLOWED, a.since, exceptions) if a.since else {}
    for key, (n, before) in sorted(raised.items()):
        print(f'{ARROW.join(key) if len(key) == 2 else ": ".join(filter(None, key))}: boundaries.txt allows {n}, before this change {before}: '
              'the list only gets shorter')
    return bool(wrong or loose or unseen or set(up) != listed or raised)


if __name__ == '__main__':
    sys.exit(main())
