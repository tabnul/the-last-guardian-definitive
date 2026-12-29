"""Install a newer release over this folder, from the launcher (issue #162).

The steps, all in <port>/update/ (never in the package, so an update never ships one):
  1. download/  the release package and SHA256SUMS (the release job writes it next to the packages);
                the package must match its SHA-256 line, else nothing is installed.
  2. new/       the package unpacked; every name is checked first (no absolute paths, no '..', no
                links that point outside), so a package can only write inside new/.
  3. swap       each file of the package: the old one is moved to backup/, the new one moved in.
                Moves on one disk, so a running program (the launcher itself, its DLLs) can be moved
                on Windows too and nothing needs a helper. Any failure moves every file back.
  4. restart    the new launcher is started and the old one quits.

Never written: user/ (saves, settings, screenshots, trophies, shader cache) and any file that is not
in the package (logs, the player's own files, system_lib/ of older versions). backup/ holds the replaced
files of the last update (with update.json) until the next update, so the old version can be put back
by hand. Files an older version had and the new one dropped stay where they are; they do no harm.
"""
import hashlib
import json
import os
from pathlib import Path, PurePosixPath
import shutil
import stat
import subprocess
import sys
import tarfile
import time
import urllib.request
import zipfile

import update_check

WORK = 'update'
KEEP = ('user', WORK)
ASSET = 'tlg-windows-x86_64.zip' if os.name == 'nt' else 'tlg-linux-x86_64.tar.gz'
SUMS = 'SHA256SUMS'
MAX_PACKAGE = 2 << 30
CHUNK = 1 << 20


class UpdateError(Exception):
    """A step failed: key is a launcher text (update_err_*), fmt its {placeholders}."""

    def __init__(self, key, **fmt):
        super().__init__(key, fmt)
        self.key, self.fmt = key, fmt

    def __str__(self):
        return f'{self.key} {self.fmt}' if self.fmt else self.key


class Cancelled(UpdateError):
    def __init__(self):
        super().__init__('update_err_cancelled')


def work_dir(port_dir):
    return Path(port_dir) / WORK


def probe_path(port_dir):
    return Path(port_dir) / 'out' / ('tlg-probe.exe' if os.name == 'nt' else 'tlg-probe')


def can_install(port_dir, frozen=None):
    """None when this launcher may install an update here, else the key of the reason it cannot:
    a source checkout (git pull is the update there) or a folder it may not write to."""
    frozen = bool(getattr(sys, 'frozen', False)) if frozen is None else frozen
    if not frozen:
        return 'update_err_source'
    try:
        work = work_dir(port_dir)
        work.mkdir(exist_ok=True)
        probe = work / 'write-test'
        probe.write_bytes(b'')
        probe.unlink()
    except OSError:
        return 'update_err_no_write'
    return None


def game_running(port_dir):
    """True when the game (out/tlg-probe) of this folder runs: its files must not be swapped then."""
    probe = probe_path(port_dir)
    if not probe.is_file():
        return False
    if os.name == 'nt':
        try:
            with open(probe, 'r+b'):        # Windows refuses to open a running program for writing
                return False
        except PermissionError:
            return True
        except OSError:
            return False
    try:
        wanted = probe.resolve()
        for entry in Path('/proc').iterdir():
            if entry.name.isdigit():
                try:
                    if Path(os.readlink(entry / 'exe')) == wanted:
                        return True
                except OSError:
                    continue
    except OSError:
        pass
    return False


def package_links(item):
    """(package url, SHA256SUMS url) of a release item (update_check.release_items) for this system."""
    assets = item.get('assets') or {}
    if ASSET not in assets or SUMS not in assets:
        raise UpdateError('update_err_no_package', tag=item.get('tag', '?'))
    return assets[ASSET], assets[SUMS]


def download(url, dest, progress=None, stop=None, limit=MAX_PACKAGE, timeout=30):
    """url (only this repository's release downloads) to dest, through dest.part. progress(done, total)
    after each piece; stop() true cancels."""
    if not (isinstance(url, str) and url.startswith(update_check.DOWNLOADS)):
        raise UpdateError('update_err_download', error='not a release download of this port')
    dest = Path(dest)
    part = dest.with_name(dest.name + '.part')
    request = urllib.request.Request(url, headers={'User-Agent': 'tlg-launcher'})
    try:
        with urllib.request.urlopen(request, timeout=timeout) as response, open(part, 'wb') as out:
            total = int(response.headers.get('Content-Length') or 0)
            if total > limit:
                raise UpdateError('update_err_download', error=f'package too large ({total} bytes)')
            done = 0
            while True:
                if stop and stop():
                    raise Cancelled()
                piece = response.read(CHUNK)
                if not piece:
                    break
                done += len(piece)
                if done > limit:
                    raise UpdateError('update_err_download', error='package too large')
                out.write(piece)
                if progress:
                    progress(done, total)
        os.replace(part, dest)
    except UpdateError:
        _remove(part)
        raise
    except Exception as error:  # noqa: BLE001 - network, disk
        _remove(part)
        raise UpdateError('update_err_download', error=error) from error
    return dest


def parse_sums(text):
    """{file name: sha256 hex} from sha256sum output ('<hex>  <name>' or '<hex> *<name>')."""
    sums = {}
    for line in (text or '').splitlines():
        parts = line.strip().split(None, 1)
        if len(parts) == 2 and len(parts[0]) == 64:
            try:
                int(parts[0], 16)
            except ValueError:
                continue
            sums[parts[1].lstrip('*').strip()] = parts[0].lower()
    return sums


def sha256(path, stop=None):
    digest = hashlib.sha256()
    with open(path, 'rb') as source:
        for piece in iter(lambda: source.read(CHUNK), b''):
            if stop and stop():
                raise Cancelled()
            digest.update(piece)
    return digest.hexdigest()


def verify(path, sums_text, name=ASSET, stop=None):
    """Raises unless path has the SHA-256 that SHA256SUMS gives for name."""
    wanted = parse_sums(sums_text).get(name)
    if not wanted:
        raise UpdateError('update_err_checksum', name=name)
    if sha256(path, stop) != wanted:
        raise UpdateError('update_err_checksum', name=name)


def _safe_name(name):
    """The member name as a relative PurePosixPath, or None when it could leave the folder."""
    name = name.replace('\\', '/')
    path = PurePosixPath(name)
    if not name or name.startswith('/') or path.is_absolute() or ':' in path.parts[0] \
            or any(part in ('..',) for part in path.parts):
        return None
    parts = [part for part in path.parts if part not in ('', '.')]
    return PurePosixPath(*parts) if parts else None


def extract(archive, into, progress=None, stop=None):
    """Unpack the package into an empty folder `into`; returns the package's own top folder in it.
    Refuses the whole package when any name could write outside `into`."""
    archive, into = Path(archive), Path(into)
    if into.exists():
        _rmtree(into)
    into.mkdir(parents=True)
    tops = set()
    try:
        if str(archive).endswith('.zip'):
            with zipfile.ZipFile(archive) as zf:
                members = zf.infolist()
                names = [_safe_name(member.filename) for member in members]
                if any(name is None for name in names):
                    raise UpdateError('update_err_package', error='unsafe file name')
                for index, (member, name) in enumerate(zip(members, names)):
                    if stop and stop():
                        raise Cancelled()
                    tops.add(name.parts[0])
                    target = into.joinpath(*name.parts)
                    if member.is_dir() or member.filename.endswith(('/', '\\')):
                        target.mkdir(parents=True, exist_ok=True)
                        continue
                    target.parent.mkdir(parents=True, exist_ok=True)
                    with zf.open(member) as source, open(target, 'wb') as out:
                        shutil.copyfileobj(source, out, CHUNK)
                    mode = (member.external_attr >> 16) & 0o777
                    if mode and os.name != 'nt':
                        os.chmod(target, mode & 0o755 | 0o600)
                    if progress:
                        progress(index + 1, len(members))
        else:
            with tarfile.open(archive, 'r:*') as tf:
                members = tf.getmembers()
                for index, member in enumerate(members):
                    if stop and stop():
                        raise Cancelled()
                    name = _safe_name(member.name)
                    if name is None:
                        raise UpdateError('update_err_package', error='unsafe file name')
                    tops.add(name.parts[0])
                    target = into.joinpath(*name.parts)
                    if member.isdir():
                        target.mkdir(parents=True, exist_ok=True)
                    elif member.isfile():
                        target.parent.mkdir(parents=True, exist_ok=True)
                        with tf.extractfile(member) as source, open(target, 'wb') as out:
                            shutil.copyfileobj(source, out, CHUNK)
                        os.chmod(target, member.mode & 0o755 | 0o600)
                    elif member.issym():
                        link = PurePosixPath(member.linkname)
                        inside = _safe_name(str(name.parent / link)) if not link.is_absolute() else None
                        if inside is None:
                            raise UpdateError('update_err_package', error='link outside the package')
                        target.parent.mkdir(parents=True, exist_ok=True)
                        os.symlink(member.linkname, target)
                    # hard links, devices, fifos: not in a package of ours, left out
                    if progress:
                        progress(index + 1, len(members))
    except UpdateError:
        raise
    except Exception as error:  # noqa: BLE001 - broken archive, disk full
        raise UpdateError('update_err_package', error=error) from error
    if len(tops) != 1:
        raise UpdateError('update_err_package', error='expected one top folder')
    root = into / tops.pop()
    if not root.is_dir():
        raise UpdateError('update_err_package', error='expected one top folder')
    return root


def package_files(root):
    """The package's files (and links) as relative PurePosixPaths, without user/ and update/."""
    root = Path(root)
    files = []
    for folder, dirs, names in os.walk(root):
        rel = Path(folder).relative_to(root)
        if rel.parts and rel.parts[0] in KEEP:
            dirs[:] = []
            continue
        for name in list(dirs):
            if (Path(folder) / name).is_symlink():
                files.append(PurePosixPath(*(rel / name).parts))
                dirs.remove(name)
        for name in names:
            path = PurePosixPath(*(rel / name).parts)
            if path.parts[0] not in KEEP:
                files.append(path)
    return sorted(files)


def apply(root, port_dir, backup, version_from='', version_to='', progress=None):
    """Swap the package in root into port_dir; the replaced files go to backup (emptied first).
    All or nothing: on any failure every file is moved back and UpdateError is raised."""
    root, port_dir, backup = Path(root), Path(port_dir), Path(backup)
    files = package_files(root)
    if not files:
        raise UpdateError('update_err_package', error='empty package')
    if backup.exists():
        _rmtree(backup)
    backup.mkdir(parents=True)
    done = []
    try:
        for index, rel in enumerate(files):
            target, incoming, saved = port_dir.joinpath(*rel.parts), root.joinpath(*rel.parts), backup.joinpath(*rel.parts)
            if target.is_dir() and not target.is_symlink():
                raise UpdateError('update_err_swap', path=str(rel), error='a folder has that name')
            target.parent.mkdir(parents=True, exist_ok=True)
            if target.exists() or target.is_symlink():
                saved.parent.mkdir(parents=True, exist_ok=True)
                os.replace(target, saved)
                done.append(('saved', rel))
            os.replace(incoming, target)
            done.append(('placed', rel))
            if progress:
                progress(index + 1, len(files))
    except Exception as error:
        problems = _undo(done, root, port_dir, backup)
        if isinstance(error, UpdateError) and not problems:
            raise
        detail = error if not problems else f'{error}; could not put back: {", ".join(problems[:5])}'
        failed = next((str(rel) for kind, rel in reversed(done)), '?') if done else '?'
        raise UpdateError('update_err_swap', path=failed, error=detail) from error
    record = {'from': version_from, 'to': version_to, 'time': time.strftime('%Y-%m-%d %H:%M:%S'),
              'files': [str(rel) for kind, rel in done if kind == 'saved']}
    try:
        (backup / 'update.json').write_text(json.dumps(record, indent=1), encoding='utf-8')
    except OSError:
        pass
    return files


def _undo(done, root, port_dir, backup):
    """Every step of apply() in reverse; the names that could not be put back."""
    problems = []
    for kind, rel in reversed(done):
        target = port_dir.joinpath(*rel.parts)
        try:
            if kind == 'placed':
                os.replace(target, root.joinpath(*rel.parts))
            else:
                os.replace(backup.joinpath(*rel.parts), target)
        except OSError:
            problems.append(str(rel))
    return problems


def install(item, port_dir, version_from='', progress=None, stop=None):
    """Download, check, unpack and swap in release item (update_check.release_items). progress(step,
    done, total) with step download/verify/extract/apply. Returns the new launcher's path."""
    port_dir = Path(port_dir)
    reason = can_install(port_dir)
    if reason:
        raise UpdateError(reason)
    if game_running(port_dir):
        raise UpdateError('update_err_game_running')
    url, sums_url = package_links(item)
    work = work_dir(port_dir)
    downloads = work / 'download'
    downloads.mkdir(parents=True, exist_ok=True)
    report = progress or (lambda *_: None)

    sums = download(sums_url, downloads / SUMS, stop=stop, limit=64 * 1024)
    sums_text = sums.read_text(encoding='utf-8', errors='replace')
    if ASSET not in parse_sums(sums_text):
        raise UpdateError('update_err_checksum', name=ASSET)
    free = shutil.disk_usage(port_dir).free
    if free < 3 * 512 * 1024 * 1024:
        raise UpdateError('update_err_space', need=f'{1.5:.1f} GB')
    package = download(url, downloads / ASSET, lambda done, total: report('download', done, total), stop)
    if shutil.disk_usage(port_dir).free < package.stat().st_size * 3:
        raise UpdateError('update_err_space', need=f'{package.stat().st_size * 3 / 1e9:.1f} GB')
    report('verify', 0, 1)
    verify(package, sums_text, ASSET, stop)
    root = extract(package, work / 'new', lambda done, total: report('extract', done, total), stop)
    if not (root / Path(sys.executable).name).is_file() and getattr(sys, 'frozen', False):
        raise UpdateError('update_err_package', error=f'no {Path(sys.executable).name} in the package')
    if stop and stop():
        raise Cancelled()
    if game_running(port_dir):
        raise UpdateError('update_err_game_running')
    apply(root, port_dir, work / 'backup', version_from, item.get('tag', ''),
          lambda done, total: report('apply', done, total))
    cleanup(port_dir)
    return port_dir / Path(sys.executable).name


def cleanup(port_dir):
    """Remove download/ and new/ (an update that stopped half way, or a finished one). backup/ stays."""
    work = work_dir(port_dir)
    for name in ('download', 'new'):
        if (work / name).exists():
            try:
                _rmtree(work / name)
            except OSError:
                pass


def restart(launcher):
    """Start the new launcher on its own; the caller quits right after."""
    env = os.environ.copy()
    env['PYINSTALLER_RESET_ENVIRONMENT'] = '1'     # a fresh PyInstaller start, not a child of this one
    options = {'cwd': str(Path(launcher).parent), 'env': env, 'close_fds': True}
    if os.name == 'nt':
        options['creationflags'] = subprocess.DETACHED_PROCESS | subprocess.CREATE_NEW_PROCESS_GROUP
    else:
        original = env.pop('LD_LIBRARY_PATH_ORIG', None)
        if original:
            env['LD_LIBRARY_PATH'] = original
        else:
            env.pop('LD_LIBRARY_PATH', None)
        options['start_new_session'] = True
    subprocess.Popen([str(launcher)], stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                     stderr=subprocess.DEVNULL, **options)


def _remove(path):
    try:
        Path(path).unlink()
    except OSError:
        pass


def _rmtree(path):
    def writable(function, name, _info):
        os.chmod(name, stat.S_IWRITE)
        function(name)
    if sys.version_info >= (3, 12):
        shutil.rmtree(path, onexc=writable)
    else:
        shutil.rmtree(path, onerror=writable)
