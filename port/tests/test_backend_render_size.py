# SPDX-License-Identifier: GPL-2.0-or-later
"""Issue 188: the Quality row's render size reaches the new engine (it upscales in place of the game's enlarge pass,
native_vkb_aa.h UpscalePs); switch TLG_VKB_UPSCALE=0 keeps the old way (the size held back, the game draws at the output size)."""
import os
import sys
import unittest
from unittest import mock

from paths import ROOT
sys.path.insert(0, str(ROOT / 'launcher'))
import tlg_run  # noqa: E402


class BackendRenderSizeTests(unittest.TestCase):
    def setUp(self):
        patcher = mock.patch.dict(os.environ)
        patcher.start()
        self.addCleanup(patcher.stop)
        for key in ('TLG_VKB_UPSCALE', 'TLG_RENDER_RESOLUTION', 'TLG_DERIVED'):
            os.environ.pop(key, None)
        os.environ['TLG_VKB'] = '1'
        for name, value in (('applied_render_resolution', '1280x720'), ('applied_resolution', '1920x1080')):
            patch = mock.patch.object(tlg_run, name, value)
            patch.start()
            self.addCleanup(patch.stop)

    def env(self):
        settings = tlg_run.load_settings()
        return tlg_run.build_env(settings)

    def test_render_size_reaches_the_engine(self):
        env = self.env()
        self.assertEqual(env.get('TLG_RENDER_RESOLUTION'), '1280x720')
        self.assertEqual(env.get('TLG_RESOLUTION_PATCH'), '1920x1080')

    def test_switch_off_holds_it_back(self):
        os.environ['TLG_VKB_UPSCALE'] = '0'
        self.assertNotIn('TLG_RENDER_RESOLUTION', self.env())


if __name__ == '__main__':
    unittest.main()
