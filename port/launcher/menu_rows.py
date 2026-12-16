"""Exit Game row (issue #164, asked by @TruePCgamer): the files the Exit row of the pause menu and
of the start menu needs.
1. Its layout. The game places every menu row by a small layout file (..._model_pos). The disc has
   none for Exit, so this makes one per menu from the player's own layout of the last row (Back in
   the pause menu, Options in the start menu): the same file, renamed (same length, so nothing
   else moves) and set one row step lower.
2. Its models. The disc's Exit Game picture and its question are unfinished: they have no animation
   graph, and a menu row without one never shows (its state list stays empty). This makes copies
   that name the graph of the stock rows and questions. The originals stay as they are: the
   PC Settings row of Options uses them, placed by hand. A copy also gets its own labels for its
   parts (the tag of its extensions, the "#..." ends of its nodes): the game's objects that share
   one picture always differ there, and two loaded objects with the same labels crash Options.
3. Its shape. The disc's Exit row is cut on the left: its flat shape (one per language) starts 4 to 8
   pixels of its picture after the text does, where the stock rows leave 0 to 3 pixels. The copy
   names its own shape (SYS_EXITMENU), made from the player's shape of the language the game runs
   in and WIDEN_PX picture pixels wider on each side; the picture and its size stay as they are.
   The launcher builds it again when the player picks another language (tlg_run.py).
Nothing of the game is shipped: the bytes come from the player's trico_boot archives at start.
They go into the models archive (tlg_run.py build_mod_models); gpu/shim/tlg_lua.cpp names them.
  python menu_rows.py <game folder or .zar>"""
import re
import struct
import sys
import zlib

import game_image
import soundtrack

MODEL = 'game/objects/ui/gamemenu/model/'
SOURCE = MODEL + 'sys_pause_item_%s_model_pos.bod'
EXIT_PATH = SOURCE % 'exitgm'               # tlg_lua.cpp: SYS_PAUSE_ITEM_EXITGM_model_pos
NAME_FROM, NAME_TO = b'PAUSE_ITEM_RETURN', b'PAUSE_ITEM_EXITGM'
ROW_X = struct.pack('<f', -0.81)             # every pause row's x, followed by its y
TITLE = MODEL + 'sys_%s_model_pos.bod'       # the start menu's rows: newgame, continue, option
TITLE_PATH = TITLE % 'exitgm'                # tlg_lua.cpp: SYS_EXITGM_model_pos
TITLE_FROM, TITLE_TO = b'SYS_OPTION', b'SYS_EXITGM'
TITLE_AT, TITLE_X = 80, -0.85                # where a start menu row's x and y are, and its x
GRAPH = 'game/graphs/animation/ui/gamemenu/gamemenu_menu_%s_basic'
# The animated copies: disc model -> (our name of the same length, the graph of that kind of part,
# the copy's own extension tag: three characters no object of the game uses).
ANIMATED = {'SYS_EXITGAME': ('SYS_EXITMENU', GRAPH % 'item', 'Exi'),          # a row
            'SYS_QS_EXITGAME': ('SYS_QS_EXITMENU', GRAPH % 'title', 'Exq')}   # a question
EXT_LABEL = re.compile(rb'(\w+Ext\d{6}_)[0-9A-Za-z]{3}([0-9A-Za-z]{3})')     # ...Ext808621_RIC00c
NODE_LABEL = re.compile(rb'(.+_#)[0-9a-f]{8}')                               # ..._ui2d_#a4b4970b
ASSET = 'game/assets/ui/gamemenu/model/'
SHAPE_FROM, SHAPE_TO = b'/SYS_EXITGAME', b'/SYS_EXITMENU'   # the shape's names, in both model files
SHAPE_PARTS = ('.bod', '_gbuf_verts.data', '_gbuf_uv1.data', '_gbuf_elems.data')
LANGUAGE_ARCHIVE = re.compile(r'trico_([a-z]{3})p?\.psarc')
WIDEN_PX, PICTURE_PX = 8, 1024                             # added per side; the picture's width
BASE_LANGUAGE = 'ene'                                      # when the game's language has no shape
# The game's own table (eboot): PS4 language number (TLG_LANGUAGE) -> its language archive code.
LANGUAGE_CODES = ('jpn', 'enu', 'frf', 'ess', 'ger', 'ita', 'dut', 'ptp', 'rus', 'kor', 'zht', 'zhc',
                  'fin', 'swe', 'dan', 'nor', 'pol', 'ptb', 'ene', 'tur', 'esl', 'ara', 'frc', 'ena')


def row_at(data):
    """Where the row's y is in a pause row layout; ValueError when the file is not one."""
    at = data.find(ROW_X)
    if at < 0 or at % 4 or data.find(ROW_X, at + 4) >= 0 or b'PAUSE_ITEM' not in data:
        raise ValueError('not a pause row layout')
    y = struct.unpack_from('<f', data, at + 4)[0]
    if not -1 < y < 1:
        raise ValueError(f'unexpected row position {y:.4f}')
    return at + 4


def row_y(data):
    return struct.unpack_from('<f', data, row_at(data))[0]


def exit_layout(files):
    """files: {name: bytes} of the four stock pause rows -> the Exit row layout, one step under Back."""
    back = files['return']
    if NAME_FROM not in back:
        raise ValueError('Back layout without its name')
    # The step between rows: Continue and Option sit two steps apart.
    step = (row_y(files['continue_last_save']) - row_y(files['option'])) / 2
    if not 0.03 < step < 0.07:
        raise ValueError(f'unexpected row step {step:.4f}')
    out = bytearray(back.replace(NAME_FROM, NAME_TO))
    struct.pack_into('<f', out, row_at(back), row_y(back) - step)
    return bytes(out)


def title_y(data):
    """A start menu row's y; ValueError when the file is not such a layout."""
    if len(data) < TITLE_AT + 8 or b'_root_MenuLayout' not in data:
        raise ValueError('not a start menu row layout')
    x, y = struct.unpack_from('<2f', data, TITLE_AT)
    if abs(x - TITLE_X) > 0.01 or not -1 < y < 1:
        raise ValueError(f'unexpected row position {x:.4f}, {y:.4f}')
    return y


def title_layout(files):
    """files: {name: bytes} of the start menu's New Game and Options rows -> the Exit row layout,
    one step under Options (Continue sits between the two, so they are two steps apart)."""
    options = files['option']
    if TITLE_FROM not in options or TITLE_TO in options:
        raise ValueError('Options layout without its name')
    step = (title_y(files['newgame']) - title_y(options)) / 2
    if not 0.03 < step < 0.09:
        raise ValueError(f'unexpected row step {step:.4f}')
    out = bytearray(options.replace(TITLE_FROM, TITLE_TO))
    struct.pack_into('<f', out, TITLE_AT + 4, title_y(options) - step)
    return bytes(out)


def names(data):
    """A model file's name table: (offset of the table, its end, the names). The header has the
    offset at 12 and the end at 16 and 20; the table is a count, then every name with its length."""
    start, end, end2 = struct.unpack_from('<3I', data, 12)
    if not 24 <= start < end == end2 <= len(data):
        raise ValueError('not a model file')
    count = struct.unpack_from('<I', data, start)[0]
    at, found = start + 4, []
    for _ in range(count):
        size = struct.unpack_from('<I', data, at)[0]
        if at + 4 + size > end:
            raise ValueError('name table runs past its end')
        found.append(data[at + 4:at + 4 + size])
        at += 4 + size
    if at != end:
        raise ValueError('name table does not end where the header says')
    return start, end, found


def graph_at(data, table):
    """Where a model's animation graph is named (two name numbers: kind, path), or ValueError."""
    start, _, found = table
    if b'bhvRoot' not in found:
        raise ValueError('model without an animation part')
    key = struct.pack('<2I', found.index(b'bhvRoot'), 8)     # the field, then its size
    at = data.find(key, 24)
    while at >= 0 and at % 4:
        at = data.find(key, at + 1)
    if at < 0 or at + 16 > start or data.find(key, at + 4, start) >= 0:
        raise ValueError('animation field not found')
    return at + 8


def own_labels(data, path, tag):
    """The model with its own part labels, each of the same length: the extension tag becomes
    `tag`, a node's "#" end a number made from the copy's path and the node's name. Names without
    either (the picture's own names, the material) stay: those are shared."""
    out = bytearray(data)
    start, _, found = names(data)
    at, changed = start + 4, 0
    for text in found:
        ext, node = EXT_LABEL.fullmatch(text), NODE_LABEL.fullmatch(text)
        new = text
        if ext:
            new = ext.group(1) + tag.encode() + ext.group(2)
        elif node:
            new = node.group(1) + b'%08x' % zlib.crc32(path + b'/' + node.group(1))
        if new != text:
            out[at + 4:at + 4 + len(text)] = new
            changed += 1
        at += 4 + len(text)
    if not changed:
        raise ValueError('model without part labels')
    return bytes(out)


def labels(data):
    """A model's part labels (extension and node names): what two loaded objects must not share."""
    return {text for text in names(data)[2] if EXT_LABEL.fullmatch(text) or NODE_LABEL.fullmatch(text)}


def animated(data, name, new_name, graph, tag):
    """A copy of an unfinished menu model with the animation graph of the stock ones: the two names
    are added at the end of the name table (so no other name number moves) and the empty graph
    field points at them. The copy gets its own name of the same length and its own part labels."""
    table = names(data)
    start, end, found = table
    at = graph_at(data, table)
    kind, path = struct.unpack_from('<2I', data, at)
    if kind != path or found[kind] != b'\0':
        raise ValueError('model already has an animation graph')
    old, new = (MODEL + name).encode(), (MODEL + new_name).encode()
    if len(old) != len(new) or data.count(old) != 1:
        raise ValueError('model without its own name')
    added = b''.join(struct.pack('<I', len(text)) + text for text in (b'AnimationGraph', graph.encode()))
    out = bytearray(data[:end] + added + data[end:])
    struct.pack_into('<2I', out, 16, end + len(added), end + len(added))
    struct.pack_into('<I', out, start, len(found) + 2)
    struct.pack_into('<2I', out, at, len(found), len(found) + 1)
    return own_labels(bytes(out).replace(old, new), new, tag)


def graph_of(data):
    """The animation graph a model names, or '' (for the tests and the command line)."""
    table = names(data)
    kind, path = struct.unpack_from('<2I', data, graph_at(data, table))
    return table[2][path].decode() if table[2][kind] == b'AnimationGraph' else ''


def read_models(game_dir):
    """The disc's unfinished Exit models (the update archive wins): {disc name: bytes}."""
    found = {}
    for path in game_image.root_files(game_dir, 'trico_boot*.psarc'):
        archive = soundtrack.Psarc(path)
        try:
            lower = {entry.lower(): entry for entry in archive.names}
            for name in ANIMATED:
                entry = lower.get((MODEL + name + '.bod').lower())
                if entry:
                    found[name] = archive.read(entry)
        finally:
            archive.close()
    missing = set(ANIMATED) - set(found)
    if missing:
        raise ValueError('Exit models not found: ' + ', '.join(sorted(missing)))
    return found


def read_rows(game_dir, source=SOURCE, rows=('continue_last_save', 'option', 'return')):
    """Stock row layouts from the game's boot archives (the update archive wins): the pause menu's
    three, or with TITLE and its rows the start menu's."""
    found = {}
    for path in game_image.root_files(game_dir, 'trico_boot*.psarc'):
        archive = soundtrack.Psarc(path)
        try:
            for row in rows:
                if source % row in archive.names:
                    found[row] = archive.read(source % row)
        finally:
            archive.close()
    missing = set(rows) - set(found)
    if missing:
        raise ValueError('row layouts not found: ' + ', '.join(sorted(source % row for row in missing)))
    return found


def widened(verts, model, px=WIDEN_PX):
    """A row's shape and its model px picture pixels wider on each side, its middle where it was:
    the vertex file is a 16-byte header and 4 vertices of 8 floats (x at 0, u at 6), the model holds
    the same half width in its box (x, y of the corner, twice)."""
    if len(verts) != 16 + 4 * 32:
        raise ValueError('not a row shape')
    points = [struct.unpack_from('<8f', verts, 16 + 32 * i) for i in range(4)]
    half_w, half_h = max(abs(p[0]) for p in points), max(abs(p[1]) for p in points)
    lows = [p for p in points if p[0] < 0]
    highs = [p for p in points if p[0] > 0]
    if len(lows) != 2 or not 0.01 < half_w < 1 or any(abs(abs(p[0]) - half_w) > 1e-6 for p in points):
        raise ValueError('row shape is not a centred quad')
    span = highs[0][6] - lows[0][6]
    if not 0.01 < span <= 1:
        raise ValueError('row shape without its picture area')
    du = px / PICTURE_PX
    dx = du * 2 * half_w / span
    out = bytearray(verts)
    for i, p in enumerate(points):
        side = 1 if p[0] > 0 else -1
        struct.pack_into('<f', out, 16 + 32 * i, side * (half_w + dx))
        struct.pack_into('<f', out, 16 + 32 * i + 24, p[6] + side * du)
    box = bytearray(model)
    for side in (-1, 1):
        key = struct.pack('<2f', side * half_w, side * half_h)
        at = model.find(key)
        if at < 0 or model.find(key, at + 1) >= 0:
            raise ValueError('row model without its box')
        struct.pack_into('<f', box, at, side * (half_w + dx))
    return bytes(out), bytes(box)


def read_shapes(game_dir):
    """The Exit row's shape files of every language on the disc (an update archive wins):
    {language: {part: bytes}}, the parts as in SHAPE_PARTS."""
    found = {}
    for path in game_image.root_files(game_dir, 'trico_*.psarc'):
        match = LANGUAGE_ARCHIVE.fullmatch(path.name.lower())
        if not match:
            continue
        language = match.group(1)
        archive = soundtrack.Psarc(path)
        try:
            lower = {entry.lower(): entry for entry in archive.names}
            for part in SHAPE_PARTS:
                entry = lower.get(f'game_{language}/assets/ui/gamemenu/model/sys_exitgame{part}')
                if entry:
                    found.setdefault(language, {})[part] = archive.read(entry)
        finally:
            archive.close()
    shapes = {language: parts for language, parts in found.items() if len(parts) == len(SHAPE_PARTS)}
    if not shapes:
        raise ValueError('Exit row shapes not found')
    return shapes


def language_code(engine_id):
    """The language archive code (trico_<code>.psarc) the game opens for a PS4 language number
    (TLG_LANGUAGE), as the game's own table lists them; '' for a number outside it."""
    try:
        number = int(engine_id)
    except (TypeError, ValueError):
        return ''
    return LANGUAGE_CODES[number] if 0 <= number < len(LANGUAGE_CODES) else ''


def shape_language(shapes, language=''):
    """The language whose shape the row gets: the one the game runs in, else BASE_LANGUAGE (the
    English the EU disc falls back to), else the first the disc has."""
    if language in shapes:
        return language
    return BASE_LANGUAGE if BASE_LANGUAGE in shapes else sorted(shapes)[0]


def shape_files(shapes, language=''):
    """{path: bytes}: the wider Exit shape under its own name, of the language the game runs in.
    As on the disc, the game loads the shape from game/... and that file names its buffers under
    game_<LANGUAGE>/..., a folder the game only opens for the language it runs in. So the shape
    is made for that one language: the English one shows nothing in Russian (issue #164)."""
    chosen = shape_language(shapes, language)
    parts = shapes[chosen]
    verts, model = widened(parts['_gbuf_verts.data'], parts['.bod'])
    if model.count(SHAPE_FROM) < 2:
        raise ValueError('row model without its shape names')
    made = {'.bod': model.replace(SHAPE_FROM, SHAPE_TO), '_gbuf_verts.data': verts,
            '_gbuf_uv1.data': parts['_gbuf_uv1.data'], '_gbuf_elems.data': parts['_gbuf_elems.data']}
    files = {}
    for part, data in made.items():
        files[f'game_{chosen}/assets/ui/gamemenu/model/sys_exitmenu{part}'] = data
        files[ASSET + 'sys_exitmenu' + part] = data
    return files


def build(game_dir, language=''):
    """{path in the archive: bytes}: the two Exit row layouts and the animated Exit models, the
    row's shape for `language` (an archive code, language_code())."""
    files = {EXIT_PATH: exit_layout(read_rows(game_dir)),
             TITLE_PATH: title_layout(read_rows(game_dir, TITLE, ('newgame', 'option')))}
    for name, data in read_models(game_dir).items():
        new_name, graph, tag = ANIMATED[name]
        copy = animated(data, name, new_name, graph, tag)
        if name == 'SYS_EXITGAME':        # the row: its own, wider shape (the question keeps the disc's)
            old = (ASSET[5:] + name).encode()
            if copy.count(old) < 2:
                raise ValueError('Exit model without its shape names')
            copy = copy.replace(old, (ASSET[5:] + new_name).encode())
        if labels(copy) & labels(data):
            raise ValueError('Exit model copy shares part labels with the original')
        files[(MODEL + new_name + '.bod').lower()] = copy
    files.update(shape_files(read_shapes(game_dir), language))
    return files


if __name__ == '__main__':
    for name, data in build(sys.argv[1]).items():
        print(name, len(data), f'y={row_y(data):.4f}' if name == EXIT_PATH else
              f'y={title_y(data):.4f}' if name == TITLE_PATH else graph_of(data))
