# SPDX-License-Identifier: GPL-2.0-or-later
"""Game folder check for players: what is wrong with a dump, in plain words, with the fix.

check(game_dir) returns a list of Problem(key, level, title, fix):
  level 'error'   the game cannot start (Play stays off),
  level 'warning' it starts, but not as it should (30 FPS, an untested disc).
Looked at, in order:
  * the folder at all: empty, not a game, or the update folder alone;
  * the files the game needs (eboot.bin, the two modules in sce_module/, param.sfo, the four main archives);
  * update 01.03: its archives (trico_*p.psarc) next to the base ones, and the 1.03 code in eboot.bin (tlg_run.game_version);
  * cut-off archives: every trico_*.psarc against its own table of contents (an FTP transfer or a FAT32 drive stops big files at
    4 GB; the table still lists the whole content, so the file is shorter than its last block);
  * the disc: a known CUSA, or one nobody has run yet.
No game data is read beyond the archive headers and tables. Works on a folder or a packed .zar (game_image).

    python game_check.py <game folder or .zar>       (prints the problems)
"""
import struct
from collections import namedtuple
from pathlib import Path

import game_image

Problem = namedtuple('Problem', 'key level title fix')

NEEDED = ('eboot.bin', 'sce_module/libc.prx', 'sce_module/libSceFios2.prx')
MAIN_ARCHIVES = ('trico_boot', 'trico_001', 'trico_002', 'trico_003')
DUMP_TIP = 'Dump it again with Itemzflow (base game and update 01.03 merged into one folder) and copy it from an exFAT USB drive.'

_cache = {}


def archive_shortfall(path):
    """How many bytes a PSARC archive is missing at its end (0 when complete), from its own table of contents: the end of the
    furthest file's last packed block. None when the header cannot be read as a PSARC at all."""
    with path.open('rb') as file:
        head = file.read(32)
        if len(head) < 32 or head[:4] != b'PSAR':
            return None
        _ver, _comp, toc_len, ent_size, count, block, _flags = struct.unpack('>I4sIIIII', head[4:])
        toc = file.read(toc_len - 32)
    size = path.stat().st_size
    if len(toc) < toc_len - 32 or ent_size < 30:
        return max(toc_len - size, 1)
    width = 2 if block <= 0x10000 else 3 if block <= 0x1000000 else 4
    sizes = toc[count * ent_size:]
    blocks = [int.from_bytes(sizes[i:i + width], 'big') or block for i in range(0, len(sizes) - width + 1, width)]
    end = toc_len
    for i in range(count):
        e = toc[i * ent_size:(i + 1) * ent_size]
        first, length, offset = struct.unpack('>I', e[16:20])[0], int.from_bytes(e[20:25], 'big'), int.from_bytes(e[25:30], 'big')
        if length == 0:
            continue
        n = -(-length // block)
        end = max(end, offset + sum(blocks[first:first + n]))
    return max(0, end - size)


def _size(n):
    for unit, scale in (('GB', 2**30), ('MB', 2**20), ('KB', 2**10)):
        if n >= scale:
            return f'{n / scale:.1f} {unit}'
    return f'{n} bytes'


def check(game_dir):
    """Problems of the game folder (or .zar), most important first; empty when it looks right."""
    if not game_dir:
        return [Problem('no_folder', 'error', 'No game folder chosen', 'Choose the folder of your dumped game.')]
    if not game_image.is_zar(game_dir) and not Path(game_dir).is_dir():
        return [Problem('no_folder', 'error', 'The game folder does not exist',
                        f'{game_dir} was moved or deleted: choose the game folder again.')]
    has = lambda name: game_image.has_file(game_dir, name)  # noqa: E731
    archives = {p.name: p for p in game_image.root_files(game_dir, 'trico_*.psarc')}
    base = [a for a in MAIN_ARCHIVES if f'{a}.psarc' in archives]
    update = [a for a in MAIN_ARCHIVES if f'{a}p.psarc' in archives]

    if not has('eboot.bin') and not archives:
        return [Problem('not_a_game', 'error', 'This folder is not a game dump',
                        'Choose the folder that has eboot.bin and the trico_*.psarc archives (CUSA03627 or CUSA03745).')]
    if not base and update:
        return [Problem('update_only', 'error', 'This is the update, not the game',
                        'Choose the base game folder (with trico_boot.psarc), with update 01.03 merged on top of it.')]

    problems = []
    missing = [name for name in NEEDED if not has(name)]
    missing += [f'{a}.psarc' for a in MAIN_ARCHIVES if a not in base]
    if missing:
        problems.append(Problem('missing', 'error', 'The dump is incomplete',
                                f'Missing: {", ".join(missing)}. {DUMP_TIP}'))
    if base and len(update) < len(base):
        lacking = [f'{a}p.psarc' for a in base if a not in update]
        problems.append(Problem('no_update', 'error', 'Update 01.03 is missing',
                                f'Not found: {", ".join(lacking)}. Dump the update too and merge it on top of the base game '
                                '(Itemzflow: a "merged" dump does it for you).'))

    for name, path in sorted(archives.items()):
        try:
            stat = path.stat()
            key = (str(game_dir), name, stat.st_size, getattr(stat, 'st_mtime_ns', 0))
            if key not in _cache:
                _cache[key] = archive_shortfall(path)
            short = _cache[key]
        except OSError as error:
            problems.append(Problem('unreadable', 'error', f'{name} cannot be read', f'{error}. Copy it again.'))
            continue
        if short is None:
            problems.append(Problem('damaged', 'error', f'{name} is damaged', f'It is not a valid archive. {DUMP_TIP}'))
        elif short:
            near_4gb = 2**32 - 2**20 <= stat.st_size <= 2**32
            why = ('It stops at 4 GB: an FTP transfer or a FAT32 drive cut it off. ' if near_4gb else 'The copy stopped early. ')
            problems.append(Problem('cut_off', 'error', f'{name} is cut off',
                                    f'{_size(stat.st_size)} of {_size(stat.st_size + short)}. {why}'
                                    'Copy it again from the console, on an exFAT USB drive.'))

    if has('eboot.bin'):
        import tlg_run
        version = tlg_run.game_version(Path(game_image.safe_files_dir(game_dir)))
        if version and version[0] == 'old_version':
            problems.append(Problem('old_version', 'warning', f'The game is version {version[1] or "older than 01.03"}',
                                    'It runs at 30 FPS without the port\'s fixes. Dump it with update 01.03 merged on top.'))
        elif version and version[0] == 'fps_unsupported':
            problems.append(Problem('fps_unsupported', 'warning', 'eboot.bin is not the plain 1.03 game code',
                                    'It runs at 30 FPS. The update was not merged on top of the base game, or eboot.bin was '
                                    'changed by another patch or cheat: dump it again with update 01.03.'))

    if has('sce_sys/param.sfo'):
        import shader_cache
        import tlg_run
        title = shader_cache.title_id(game_image.safe_files_dir(game_dir))
        if title and title not in tlg_run.LANGUAGES_BY_TITLE:
            problems.append(Problem('unknown_disc', 'warning', f'{title} has not been tested',
                                    'The port is made for CUSA03627 (US) and CUSA03745 (EU); other versions may not start.'))
        elif title in tlg_run.UNTESTED_TITLES:
            problems.append(Problem('untested_disc', 'warning', f'{title} has not been tested yet',
                                    'It should run; if it does not, send the log with Report a problem.'))
    else:
        problems.append(Problem('no_sfo', 'warning', 'sce_sys/param.sfo is missing',
                                'The game version and region cannot be told. Copy the whole sce_sys folder from the dump.'))
    return problems


if __name__ == '__main__':
    import sys
    found = check(sys.argv[1] if len(sys.argv) > 1 else '')
    for problem in found:
        print(f'[{problem.level}] {problem.title}: {problem.fix}')
    print('No problems found.' if not found else f'{len(found)} problem(s).')
