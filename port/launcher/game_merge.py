# SPDX-License-Identifier: GPL-2.0-or-later
"""Merging update 01.03 into the base game for players who dumped them as two folders (Itemzflow and other dumpers can write
CUSA03627 / CUSA03627-app and CUSA03627-patch side by side; the port runs one folder, the update on top of the base game).

find_pair(folder): the (base, update) pair around a chosen folder, or None: the chosen folder is the base game and its update
  sits next to it, or the chosen folder is the update and the base game sits next to it. Both must carry the same TITLE_ID.
plan(base, update): what a merge would do (files, bytes, the same drive or not, enough free space).
merge(base, update, progress): moves every file of the update into the base game, keeping the update's folder layout and
  replacing what the base has at the same path. The base files it replaces (the old eboot.bin, sce_sys/, sce_module/: small)
  are kept in "<base>-before-update" next to it, never deleted. On the same drive each move is a rename (instant, no space);
  across drives it copies and then deletes, file by file. The emptied update folders are removed; the update folder itself is
  removed when nothing is left in it.
"""
import os
import shutil
from collections import namedtuple
from pathlib import Path

import game_image

Plan = namedtuple('Plan', 'base update files size replaced same_drive free enough backup')

BASE_MARK = 'trico_boot.psarc'
UPDATE_MARK = 'trico_bootp.psarc'


def _title(folder):
    import shader_cache
    return shader_cache.title_id(folder)


def is_base(folder):
    return (Path(folder) / BASE_MARK).is_file()


def is_update(folder):
    folder = Path(folder)
    return (folder / UPDATE_MARK).is_file() and not (folder / BASE_MARK).is_file()


def has_update(folder):
    return (Path(folder) / UPDATE_MARK).is_file()


def find_pair(folder):
    """(base, update) Paths around the chosen folder, or None when there is nothing to merge or no partner was found. A packed
    game (.zar) is never merged."""
    if not folder or game_image.is_zar(folder):
        return None
    folder = Path(folder)
    if not folder.is_dir():
        return None
    if is_base(folder) and not has_update(folder):
        want, wanted = is_update, 'update'
    elif is_update(folder):
        want, wanted = is_base, 'base'
    else:
        return None
    title = _title(folder)
    try:
        siblings = sorted(p for p in folder.parent.iterdir() if p.is_dir() and p != folder)
    except OSError:
        return None
    # the usual names first (CUSA03627-patch / CUSA03627-app / CUSA03627), then any folder of the same game
    stem = folder.name.split('-')[0].split('_')[0]
    siblings.sort(key=lambda p: (not p.name.startswith(stem), p.name))
    for other in siblings:
        try:
            if want(other) and (title is None or _title(other) in (None, title)):
                return (folder, other) if wanted == 'update' else (other, folder)
        except OSError:
            continue
    return None


def check_update_folder(base, update):
    """Why `update` cannot be merged into `base`, or '' when it can (for a folder the player picks by hand)."""
    base, update = Path(base), Path(update)
    if base.resolve() == update.resolve():
        return 'That is the game folder itself: choose the folder of the update.'
    if not has_update(update):
        return f'{update.name} is not the update: it has no {UPDATE_MARK}.'
    if is_base(update):
        return f'{update.name} is a whole game, not the update.'
    a, b = _title(base), _title(update)
    if a and b and a != b:
        return f'The update is for {b}, the game is {a}: they do not belong together.'
    return ''


def _files(folder):
    for root, _dirs, names in os.walk(folder):
        for name in names:
            path = Path(root) / name
            yield path, path.relative_to(folder)


def backup_folder(base):
    base = Path(base)
    return base.parent / f'{base.name}-before-update'


def plan(base, update):
    base, update = Path(base), Path(update)
    files = list(_files(update))
    size = sum(p.stat().st_size for p, _ in files)
    replaced = [rel for _, rel in files if (base / rel).exists()]
    try:
        same_drive = os.stat(base).st_dev == os.stat(update).st_dev
    except OSError:
        same_drive = False
    free = shutil.disk_usage(base).free
    # same drive: renames need no room; across drives the update is copied in (the base files it replaces move aside on the
    # game drive, which takes no room either)
    enough = same_drive or free > size + 256 * 2**20
    return Plan(base, update, len(files), size, replaced, same_drive, free, enough, backup_folder(base))


def merge(base, update, progress=lambda done, total, name: None):
    """Moves the update into the base game (see the module text). Returns the Plan it followed. Raises OSError on the first
    file it cannot move; what was moved until then stays moved (running it again carries on)."""
    p = plan(base, update)
    if not p.enough:
        raise OSError(f'Not enough free space on the game drive: {p.size / 2**30:.1f} GB needed, {p.free / 2**30:.1f} GB free.')
    base, update = Path(base), Path(update)
    files = sorted(_files(update), key=lambda f: (f[1].name.endswith('.psarc'), str(f[1])))   # small files first
    for done, (source, rel) in enumerate(files, 1):
        target = base / rel
        target.parent.mkdir(parents=True, exist_ok=True)
        if target.exists():
            kept = p.backup / rel
            kept.parent.mkdir(parents=True, exist_ok=True)
            if kept.exists():
                kept.unlink()
            os.replace(target, kept)              # the base file it replaces: kept, same drive as the game
        if p.same_drive:
            os.replace(source, target)
        else:
            shutil.copy2(source, target.with_name(target.name + '.part'))
            os.replace(target.with_name(target.name + '.part'), target)
            source.unlink()
        progress(done, len(files), str(rel))
    for root, dirs, _names in sorted(os.walk(update), key=lambda w: -len(w[0])):   # deepest first
        for d in dirs:
            try:
                (Path(root) / d).rmdir()
            except OSError:
                pass
    try:
        update.rmdir()
    except OSError:
        pass
    return p
