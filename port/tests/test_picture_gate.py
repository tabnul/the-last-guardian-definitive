"""The picture gate's scoring (tools/vkb-sweep/gate.py) on small made-up pictures: no game, no graphics card."""
import argparse
import ast
import json
import sys
import tempfile
import unittest
from pathlib import Path

import paths

try:
    import numpy as np
    from PIL import Image
except ImportError:
    np = None
else:
    sys.path.insert(0, str(paths.ROOT / 'tools' / 'vkb-sweep'))
    import gate

SCENE = ('s99_Test', 'Scene_001')
W, H = 320, 180


@unittest.skipIf(np is None, 'needs numpy and Pillow')
class PictureGate(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.addCleanup(setattr, gate, 'MASK', gate.MASK)
        gate.MASK = (0, 0)
        self.base, self.out = str(Path(self.tmp.name) / 'base'), str(Path(self.tmp.name) / 'out')
        rng = np.random.default_rng(1)
        self.scene = rng.integers(60, 180, (H, W, 3)).astype(np.int16)
        for n in range(1, 4):
            self.take(self.base, n, self.moving_grass(n))

    def moving_grass(self, seed):
        """The scene with one restless corner, as grass in the wind gives."""
        pic = self.scene.copy()
        pic[140:, :60] = np.random.default_rng(seed).integers(0, 255, (40, 60, 3))
        return pic

    def take(self, root, n, pic, flicker=0.0, counters=None, log='', **more):
        folder = Path(gate.folder_of(root, SCENE))
        folder.mkdir(parents=True, exist_ok=True)
        stem = folder / f'vkb1_take{n}'
        Image.fromarray(np.clip(pic, 0, 255).astype(np.uint8)).save(f'{stem}.png')
        Path(f'{stem}.log').write_text(log or 'Renderer: engine-to-Vulkan backend\n')
        burst = np.zeros((gate.GY, gate.GX))
        burst[2, 3] = flicker
        row = dict(take=n, ok=True, status='ok', crash=False, harness=False, picture=f'vkb1_take{n}.png', blank=False,
                   counters=counters or {'gfx_failed': 0}, bad=[], seconds=1.0,
                   burst={'share': burst.tolist(), 'shift': (burst * 0).tolist()})
        row.update(more)
        Path(f'{stem}.gate.json').write_text(json.dumps(row))

    def judge(self, listing=None):
        return gate.judge(self.base, self.out, SCENE, 5.0, listing or {})

    def test_the_masked_corner_is_not_compared(self):
        pic = self.moving_grass(9)
        pic[:20, :40] = 255
        self.take(self.out, 1, pic)
        self.assertEqual(self.judge()['verdict'], 'changed')
        gate.MASK = (40, 20)
        self.assertEqual(self.judge()['verdict'], 'clean')

    def test_same_picture_is_clean(self):
        self.take(self.out, 1, self.moving_grass(9))
        row = self.judge()
        self.assertEqual((row['verdict'], row['judged'], row['flagged']), ('clean', 'picture and log', False), row)

    def test_missing_object_is_changed(self):
        pic = self.moving_grass(9)
        pic[60:80, 100:120] = 0
        self.take(self.out, 1, pic)
        row = self.judge()
        self.assertEqual(row['verdict'], 'changed', row)
        self.assertTrue(Path(row['picture']['takes'][0]['sheet']).is_file())

    def test_small_even_tint_is_changed(self):
        self.take(self.out, 1, self.moving_grass(9) + 6)  # no pixel is off by more than 16
        row = self.judge()
        self.assertEqual(row['verdict'], 'changed', row)
        self.assertEqual(row['picture']['takes'][0]['share_tiles'], 0)

    def test_flicker_is_changed(self):
        self.take(self.out, 1, self.moving_grass(9), flicker=30.0)
        self.assertEqual(self.judge()['verdict'], 'changed')

    def test_one_of_three_takes_is_clean_with_a_loud_note(self):
        bad = self.moving_grass(9)
        bad[60:80, 100:120] = 0
        self.take(self.out, 1, bad)
        self.take(self.out, 2, self.moving_grass(10))
        self.take(self.out, 3, self.moving_grass(11))
        row = self.judge()
        self.assertEqual(row['verdict'], 'clean')
        self.assertTrue(row['notes'][0].startswith('LOOK'), row)

    def test_counter_crash_and_missing_proof_fail(self):
        for more in ({'counters': {'gfx_skipped': 2}}, {'crash': True}, {'bad': ['hooks: 3 installed, 1 failed']}):
            self.take(self.out, 1, self.moving_grass(9), **more)
            self.assertEqual(self.judge()['verdict'], 'failed', more)

    def test_new_error_line_fails_new_warning_is_a_note(self):
        line = 'GPU [Render.Vulkan] <{}> native_vkb.cpp:10 Draw: something 5\n'
        self.take(self.out, 1, self.moving_grass(9), log=line.format('Error'))
        self.assertEqual(self.judge()['verdict'], 'failed')
        self.take(self.out, 1, self.moving_grass(9), log=line.format('Warning'))
        row = self.judge()
        self.assertEqual(row['verdict'], 'clean')
        self.assertIn('new warning', row['notes'][0])

    def test_listed_and_restless_scenes_are_judged_by_log(self):
        self.take(self.out, 1, self.scene * 0)
        self.assertIn('log-only.txt', self.judge({SCENE: ('confirmed', 'cutscene')})['judged'])
        self.assertEqual(self.judge({SCENE: ('confirmed', 'cutscene')})['verdict'], 'clean')
        self.assertEqual(self.judge({SCENE: ('proposed', 'cutscene')})['verdict'], 'changed')
        self.take(self.base, 2, 255 - self.scene)
        self.assertIn("own takes differ", self.judge()['judged'])

    def test_title_line_with_another_line_mixed_in_is_seen(self):
        tree = ast.parse((paths.ROOT / "tools/vkb-sweep/shot.py").read_text(encoding="utf-8"))  # shot.py runs on import
        wanted = [n for n in tree.body if getattr(n, "name", "") == "said"
                  or isinstance(n, ast.Assign) and getattr(n.targets[0], "id", "") == "TITLE"]
        shot = {}
        exec(compile(ast.Module(wanted, []), "shot.py", "exec"), shot)
        ready = "Lua: demo game/stages/s01_OpeningA/demo/opA_010 ready"
        mixed = "GLua: demo game/Pstages/s01_OpeningA/demo/opA_010U [Render.Vul titleScreenk"
        rest = "an] <Warning> native_vkb_aa.cpp:2043 Record: vkb aa: camera cut at AA run 430 (cut frames so far 1)"
        self.assertTrue(shot["said"]([ready, shot["TITLE"]], shot["TITLE"]))
        self.assertTrue(shot["said"]([ready, mixed, rest], shot["TITLE"]))
        self.assertFalse(shot["said"]([ready, "Lua: mission s01_Opening OP_A_Start", rest], shot["TITLE"]))

    def test_unfinished_baseline_is_refused(self):
        Path(self.base, 'gate.json').write_text(json.dumps({'unfinished': [['s99_Test', 'Scene_002']]}))
        with self.assertRaises(SystemExit) as end:
            gate.check(argparse.Namespace(base=self.base, out=self.out, scenes=None), [], run=False)
        self.assertEqual(end.exception.code, 2)

    def test_fast_list_names_real_scenes(self):
        fast, full = gate.scene_list('fast'), gate.scene_list('full')
        self.assertTrue(set(fast) <= set(full))


if __name__ == '__main__':
    unittest.main()
