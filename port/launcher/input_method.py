# SPDX-License-Identifier: GPL-2.0-or-later
"""Whether the Tk launcher keeps the X input method (XIM) on (Launcher.__init__).

Tk makes an XIM input context for every widget window. With ibus behind XWayland each one costs
several round trips of about 0.1 s, so a launcher window of a few hundred widgets drew nothing
for about a minute; with XIM off it is ready in under a second. XIM is only needed to type
with an input-method engine (Chinese, Japanese, Korean, ...); keyboard layouts (Russian, German,
...) work without it. So XIM stays on only when the desktop has such an engine set up:

- TLG_LAUNCHER_XIM=1 / 0 decides outright.
- XMODIFIERS names no input method (unset, @im=none): off (there is nothing to talk to).
- ibus: GNOME's input sources (org.gnome.desktop.input-sources: ('ibus', 'mozc-jp') is an
  engine, ('xkb', 'ru') a layout) and ibus's own list (org.freedesktop.ibus.general
  preload-engines: anything but xkb:...).
- fcitx / fcitx5: the profile's input methods (anything but keyboard-...).
- Not known (no gsettings, another input method): off in a Wayland session (where it was
  measured slow), on in an X11 session (Tk's default).
"""
import os
from pathlib import Path
import re
import subprocess

ENV = 'TLG_LAUNCHER_XIM'


def _run(cmd):
    try:
        result = subprocess.run(cmd, capture_output=True, text=True, timeout=3,
                                stdin=subprocess.DEVNULL)
    except (OSError, subprocess.SubprocessError):
        return None
    return result.stdout if result.returncode == 0 else None


def _gsettings(schema, key, run):
    """The quoted strings of a gsettings value (a list of strings or of string pairs, flattened
    in pairs for the latter); None when gsettings or the schema is missing."""
    out = run(['gsettings', 'get', schema, key])
    if out is None:
        return None
    return re.findall(r"'([^']*)'", out)


def gnome_engines(run=_run):
    """GNOME's input sources that are input-method engines (type 'ibus'); None when not known."""
    values = _gsettings('org.gnome.desktop.input-sources', 'sources', run)
    if values is None or len(values) % 2:
        return None
    pairs = zip(values[0::2], values[1::2])
    return [source for kind, source in pairs if kind != 'xkb']


def ibus_engines(run=_run):
    """ibus's preloaded engines that are not keyboard layouts; None when not known."""
    values = _gsettings('org.freedesktop.ibus.general', 'preload-engines', run)
    if values is None:
        return None
    return [engine for engine in values if not engine.startswith('xkb:')]


def fcitx_engines(config):
    """The input methods in fcitx5's or fcitx's profile (in the config folder) that are not
    keyboard layouts; None when there is no profile."""
    config = Path(config)
    found = None
    profile = config / 'fcitx5' / 'profile'
    try:
        text = profile.read_text(encoding='utf-8', errors='replace')
        found = [name for name in re.findall(r'^Name=(.+)$', text, re.M)
                 if not name.strip().startswith('keyboard-')]
    except OSError:
        pass
    profile = config / 'fcitx' / 'profile'
    try:
        text = profile.read_text(encoding='utf-8', errors='replace')
        match = re.search(r'^EnabledIMList=(.*)$', text, re.M)
        if match:
            items = [item.split(':') for item in match.group(1).split(',') if item]
            names = [parts[0] for parts in items if len(parts) > 1 and parts[1].strip() == 'True']
            found = (found or []) + [name for name in names if not name.startswith('fcitx-keyboard')]
    except OSError:
        pass
    return found


def engines(env=None, run=_run, home=None):
    """Input-method engines the desktop has set up: a list ([] = keyboard layouts only), or None
    when it cannot be told."""
    env = os.environ if env is None else env
    match = re.search(r'@im=([^\s]*)', env.get('XMODIFIERS', ''))
    im = match.group(1).lower() if match else ''
    if im in ('', 'none'):
        return []
    if im.startswith('fcitx'):
        config = env.get('XDG_CONFIG_HOME') or Path(Path.home() if home is None else home) / '.config'
        return fcitx_engines(config)
    if im == 'ibus':
        found = None
        if 'GNOME' in env.get('XDG_CURRENT_DESKTOP', '').upper():
            found = gnome_engines(run)
        preload = ibus_engines(run)
        if preload is not None:
            found = (found or []) + preload
        return found
    return None


def use_xim(env=None, run=_run, home=None):
    """(on, why): whether to keep XIM on, and the reason in a few words."""
    env = os.environ if env is None else env
    forced = env.get(ENV, '').strip().lower()
    if forced in ('1', 'on', 'yes', 'true'):
        return True, f'{ENV}={forced}'
    if forced in ('0', 'off', 'no', 'false'):
        return False, f'{ENV}={forced}'
    found = engines(env, run, home)
    if found:
        return True, 'input method engines: ' + ', '.join(found)
    if found == []:
        return False, 'keyboard layouts only'
    wayland = bool(env.get('WAYLAND_DISPLAY')) or env.get('XDG_SESSION_TYPE', '').lower() == 'wayland'
    return (not wayland), 'input methods not known; ' + ('Wayland session' if wayland else 'X11 session')
