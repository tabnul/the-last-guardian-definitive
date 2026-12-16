"""menu_rows.py (issue #164): the Exit row layout is the last row's (Back in the pause menu, Options
in the start menu), renamed and one row step lower; the Exit models are the disc's, with the
animation graph of the stock rows added."""
import struct
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / 'launcher'))
import menu_rows  # noqa: E402


def layout(name, y, pad=0):
    """A stand-in pause row layout: some header bytes, the row's x and y, then its names."""
    return (b'\0' * (0x48 + pad) + menu_rows.ROW_X + struct.pack('<f', y) + b'\0' * 8 +
            b'SM_SYS_PAUSE_ITEM_' + name + b'_root\0game/objects/ui/gamemenu/model/SYS_PAUSE_ITEM_' + name)


def title(name, x, y):
    """A stand-in start menu row layout: the row's x and y at their fixed place, then its names."""
    return (b'\0' * menu_rows.TITLE_AT + struct.pack('<2f', x, y) + b'\0' * 8 +
            b'0a62fab3_SM_SYS_' + name + b'_root_MenuLayout_#2e64c2a8\0game/objects/ui/gamemenu/model/SYS_' + name +
            b'_model_pos\0game/assets/ui/gamemenu/SYS_' + name + b'/SYS_' + name + b'_model_pos')


def model(name, graph=None):
    """A stand-in menu model: header, fields (the animation field among them), then the name table."""
    found = [b'CharacterAnimationExt', b'CharacterAnimationExt808621_RIC00c', b'\0', b'4c3516ff_ui2d_#a4b4970b',
             b'4c3516ff_ui2d', (menu_rows.MODEL + name).encode(), b'bhvRoot']
    value = (2, 2)
    if graph:
        value = (len(found), len(found) + 1)
        found += [b'AnimationGraph', graph.encode()]
    found += [b'userdata', b'flags']
    body = struct.pack('<8I', 0, 1, 3, 8, 4, 5, 6, 8) + struct.pack('<2I', *value) + struct.pack('<4I', 9, 4, 2, 10)
    table = struct.pack('<I', len(found)) + b''.join(struct.pack('<I', len(text)) + text for text in found)
    start, end = 24 + len(body), 24 + len(body) + len(table)
    return struct.pack('<6I', 1, 0x15, 0x2c, start, end, end) + body + table + struct.pack('<2I', 1, 0)


class ExitModelTest(unittest.TestCase):
    GRAPH = menu_rows.GRAPH % 'item'

    def test_copy_names_the_graph_like_a_stock_row(self):
        disc = model('SYS_EXITGAME')
        self.assertEqual(menu_rows.graph_of(disc), '')
        out = menu_rows.animated(disc, 'SYS_EXITGAME', 'SYS_EXITMENU', self.GRAPH, 'Exi')
        self.assertEqual(menu_rows.graph_of(out), self.GRAPH)
        self.assertEqual(menu_rows.graph_of(model('SYS_NEWGAME', self.GRAPH)), self.GRAPH)
        start, end, found = menu_rows.names(out)
        # The other names keep their numbers, the fields their place, and the tail stays the tail.
        old = menu_rows.names(disc)[2]
        self.assertEqual(found[:-2], [old[0], b'CharacterAnimationExt808621_Exi00c', old[2], found[3], old[4],
                                      (menu_rows.MODEL + 'SYS_EXITMENU').encode()] + old[6:])
        # The copy's part labels are its own (two loaded objects with the same ones crash Options);
        # the picture's own names stay.
        self.assertRegex(found[3], rb'^4c3516ff_ui2d_#[0-9a-f]{8}$')
        self.assertFalse(menu_rows.labels(out) & menu_rows.labels(disc))
        self.assertEqual(len(menu_rows.labels(out)), 2)
        self.assertEqual(start, menu_rows.names(disc)[0])
        self.assertEqual(out[end:], struct.pack('<2I', 1, 0))
        self.assertNotIn(b'SYS_EXITGAME', out)

    def test_refuses_finished_and_other_files(self):
        for data in (model('SYS_EXITGAME', self.GRAPH), model('SYS_OTHER'), b'\0' * 300):
            with self.assertRaises((ValueError, struct.error)):
                menu_rows.animated(data, 'SYS_EXITGAME', 'SYS_EXITMENU', self.GRAPH, 'Exi')


class MenuRowsTest(unittest.TestCase):
    def rows(self):
        return {'continue_last_save': layout(b'CONTINUE_LAST_SAVE', 0.0482, pad=8),
                'option': layout(b'OPTION', -0.0465), 'return': layout(b'RETURN', -0.1381)}

    def test_exit_is_back_one_step_lower(self):
        rows = self.rows()
        out = menu_rows.exit_layout(rows)
        self.assertEqual(len(out), len(rows['return']))
        self.assertAlmostEqual(menu_rows.row_y(out), -0.1381 - (0.0482 + 0.0465) / 2, places=4)
        self.assertNotIn(b'RETURN', out)
        self.assertIn(b'SYS_PAUSE_ITEM_EXITGM', out)

    def test_refuses_other_files(self):
        rows = self.rows()
        rows['return'] = b'\0' * 200
        with self.assertRaises(ValueError):
            menu_rows.exit_layout(rows)


class TitleRowsTest(unittest.TestCase):
    def rows(self):
        return {'newgame': title(b'NEWGAME', -0.8496, 0.0672), 'option': title(b'OPTION', -0.85, -0.0624)}

    def test_exit_is_options_one_step_lower(self):
        rows = self.rows()
        out = menu_rows.title_layout(rows)
        self.assertEqual(len(out), len(rows['option']))
        self.assertAlmostEqual(menu_rows.title_y(out), -0.0624 - (0.0672 + 0.0624) / 2, places=4)
        self.assertNotIn(b'SYS_OPTION', out)
        self.assertEqual(out.count(b'SYS_EXITGM'), rows['option'].count(b'SYS_OPTION'))
        # Only the name and the y differ.
        back = bytearray(out.replace(b'SYS_EXITGM', b'SYS_OPTION'))
        struct.pack_into('<f', back, menu_rows.TITLE_AT + 4, -0.0624)
        self.assertEqual(bytes(back), rows['option'])

    def test_refuses_other_files(self):
        for bad in (b'\0' * 200, title(b'OPTION', -0.2, -0.0624), title(b'CONTINUE', -0.85, 0.0)):
            rows = self.rows()
            rows['option'] = bad
            with self.assertRaises(ValueError):
                menu_rows.title_layout(rows)
        rows = self.rows()
        rows['newgame'] = title(b'NEWGAME', -0.85, -0.05)    # no room for a row between the two
        with self.assertRaises(ValueError):
            menu_rows.title_layout(rows)


def shape(half_w=0.104, half_h=0.0235, u0=0.3984, u1=0.6016):
    """A disc-like row shape: header, then 4 vertices (x, y, 0, 0, 2 packed, u, v)."""
    out = b'CDAT' + bytes(12)
    for x, y, u, v in ((-half_w, half_h, u0, 0.3), (half_w, -half_h, u1, 0.7),
                       (-half_w, -half_h, u0, 0.7), (half_w, half_h, u1, 0.3)):
        out += struct.pack('<8f', x, y, 0, 0, 0, 0, u, v)
    model = b'head' + struct.pack('<2f', -half_w, -half_h) + b'mid.' + struct.pack('<2f', half_w, half_h)
    return out, model


class ExitShapeTest(unittest.TestCase):
    def test_wider_on_both_sides_same_scale(self):
        verts, model = shape()
        new, box = menu_rows.widened(verts, model, px=8)
        points = [struct.unpack_from('<8f', new, 16 + 32 * i) for i in range(4)]
        du = 8 / 1024
        for p in points:
            side = 1 if p[0] > 0 else -1
            self.assertAlmostEqual(p[6], (0.6016 if side > 0 else 0.3984) + side * du, places=6)
        # world units per picture unit stay the same: the text keeps its size
        scale = (points[1][0] - points[0][0]) / (points[1][6] - points[0][6])
        self.assertAlmostEqual(scale, 0.208 / (0.6016 - 0.3984), places=4)
        self.assertAlmostEqual(struct.unpack_from('<f', box, 4)[0], points[0][0], places=6)
        self.assertAlmostEqual(struct.unpack_from('<f', box, 16)[0], points[1][0], places=6)

    def test_refuses_other_files(self):
        verts, model = shape()
        with self.assertRaises(ValueError):
            menu_rows.widened(verts[:-4], model)
        with self.assertRaises(ValueError):
            menu_rows.widened(verts, b'no box here')

    @staticmethod
    def parts(language):
        """A language's shape files as on the disc: the model names its buffers under game_<LANG>."""
        verts, model = shape()
        model += b'game_%s/assets/ui/gamemenu/model/SYS_EXITGAME_gbuf.game/assets/ui/gamemenu/model/SYS_EXITGAME' \
            % language.upper().encode()
        return {'.bod': model, '_gbuf_verts.data': verts, '_gbuf_uv1.data': b'uv', '_gbuf_elems.data': b'el'}

    def test_the_shape_of_the_game_language(self):
        """Issue #164: the game loads game/... and opens only its own language's game_<LANG>
        folder, so both copies are the running language's, never the English one."""
        files = menu_rows.shape_files({'rus': self.parts('rus'), 'ene': self.parts('ene')}, 'rus')
        shared = files['game/assets/ui/gamemenu/model/sys_exitmenu.bod']
        self.assertEqual(shared, files['game_rus/assets/ui/gamemenu/model/sys_exitmenu.bod'])
        self.assertIn(b'game_RUS/assets/ui/gamemenu/model/SYS_EXITMENU_gbuf', shared)
        self.assertNotIn(b'EXITGAME', shared)
        self.assertFalse(any(path.startswith('game_ene/') for path in files))
        self.assertEqual(len(files), 2 * len(menu_rows.SHAPE_PARTS))

    def test_english_when_the_language_has_no_shape(self):
        shapes = {'ger': self.parts('ger'), 'ene': self.parts('ene')}
        for language in ('', 'enu', 'kor'):
            files = menu_rows.shape_files(shapes, language)
            self.assertIn(b'game_ENE/', files['game/assets/ui/gamemenu/model/sys_exitmenu.bod'])
        files = menu_rows.shape_files({'esl': self.parts('esl'), 'ptb': self.parts('ptb')}, 'enu')
        self.assertIn('game_esl/assets/ui/gamemenu/model/sys_exitmenu.bod', files)

    def test_language_codes_follow_the_game_table(self):
        self.assertEqual(menu_rows.language_code('8'), 'rus')
        self.assertEqual(menu_rows.language_code(1), 'enu')
        self.assertEqual(menu_rows.language_code('18'), 'ene')
        self.assertEqual(menu_rows.language_code('21'), 'ara')
        for wrong in ('', None, 'x', '-1', '24'):
            self.assertEqual(menu_rows.language_code(wrong), '')


if __name__ == '__main__':
    unittest.main()
