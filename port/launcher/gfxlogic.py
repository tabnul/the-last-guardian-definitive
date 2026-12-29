# SPDX-License-Identifier: GPL-2.0-or-later
"""Graphics screen logic that does not need Qt: presets.

Presets only set switches that already exist (launcher settings and the table in backports_table.py,
which are also the options of the in-game Insert menu); none adds a key.
"""
import backports_table

# ------------------------------------------------------------------------------------- presets
# Keys a preset sets (anything a preset does not list goes back to the default of the table).
# Only options this port's game really reads (backports_table.MENU, checked against ui/ and platform/settings/).
PRESET_SETTINGS = ('vsync',)
PRESET_ITEMS = ('menu:fps_limit', 'menu:frames_queued', 'menu:sharpen', 'menu:sharpness',
                'menu:smaa')
# Imported files (preset_share.py) are applied as "full" presets: they may also set these.
FULL_PRESETS = {}
# Defaults of the launcher settings a preset may set (tlg_run.DEFAULT_SETTINGS; a test keeps them equal).
SETTING_DEFAULTS = {'vsync': True, 'show_fps': False, 'frame_rate': '30'}
# id, settings overrides, item overrides (values as strings; unlisted = default)
PRESETS = (
    ('performance', {'vsync': False}, {'menu:frames_queued': '2'}),
    ('balanced', {}, {}),
    ('quality', {}, {}),
    ('ps4', {}, {'menu:fps_limit': '30', 'menu:sharpen': '0'}),
)
DEFAULT_PRESET = 'balanced'


def item_by_id(item_id):
    return next(i for i in backports_table.ITEMS if i.id == item_id)


def _full_targets(overrides, items):
    """Targets of a full preset: the plain keys plus every key the preset lists."""
    settings = {'vsync': overrides.get('vsync', True)}
    stored = {item_id: backports_table.normalize(item_by_id(item_id), items.get(item_id))
              for item_id in PRESET_ITEMS}
    settings.update(overrides)
    known = {i.id for i in backports_table.ITEMS}
    for item_id, value in items.items():
        if item_id in known:
            stored[item_id] = backports_table.normalize(item_by_id(item_id), value)
    return settings, stored


def preset_targets(preset_id):
    """({settings key: value}, {item id: stored value or None}) for a preset: every key a preset
    can set, so applying one also undoes what another set."""
    _, overrides, items = next(p for p in PRESETS if p[0] == preset_id)
    if preset_id in FULL_PRESETS:
        return _full_targets(overrides, items)
    stored = {item_id: backports_table.normalize(item_by_id(item_id), items.get(item_id))
              for item_id in PRESET_ITEMS}
    return {'vsync': overrides.get('vsync', True)}, stored


def custom_targets(preset):
    """The targets of a preset that is not in PRESETS (an imported file, see preset_share.py): it is
    applied as a full preset."""
    return _full_targets(preset.get('settings', {}), preset.get('items', {}))


def apply_targets(settings, states, targets):
    """Puts the targets of a preset into the launcher settings and the fix states (in place); the
    caller saves them (Backend._save_fixes)."""
    settings.update(targets[0])
    states.update(targets[1])


def same_setting(key, current, wanted):
    return _same_setting(key, current, wanted)


def _same_setting(key, current, wanted):
    default = SETTING_DEFAULTS.get(key, True)
    value = default if current is None else current
    return str(value).lower() == str(wanted).lower()


def matching_preset(settings, states):
    """The id of the preset the current switches equal, or None (custom). `states` = fix states."""
    for preset_id, _, _ in PRESETS:
        want_settings, want_items = preset_targets(preset_id)
        if all(_same_setting(k, settings.get(k), v) for k, v in want_settings.items()) and \
           all(states.get(i) == v for i, v in want_items.items()):
            return preset_id
    return None
