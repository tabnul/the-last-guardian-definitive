"""Both packages ship tlg-shader-build where the game starts it (native_vkb_shader_tool.cpp, Program):
the folder of the engine module, out/ on Windows and out/gpu/ on Linux. The package check stops without it."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

from paths import ROOT

PACKAGING = ROOT / 'packaging'


def find_bash():
    """MSYS2's bash on Windows: a plain `bash` may be WSL, which does not know the paths."""
    if os.name != 'nt':
        return shutil.which('bash')
    bash = Path(os.environ.get('MSYS2_ROOT', 'C:/msys64')) / 'usr/bin/bash.exe'
    return str(bash) if bash.is_file() else None


BASH = find_bash()


class PackageShaderToolTests(unittest.TestCase):
    def test_the_scripts_package_it(self):
        windows = (PACKAGING / 'windows/package.sh').read_text(encoding='utf-8')
        self.assertRegex(windows, r'for exe in [^\n]*\btlg-shader-build\.exe\b')
        self.assertRegex(windows, r'queue=\([^\n]*"\$dest/out/tlg-shader-build\.exe"')  # its DLLs
        linux = (PACKAGING / 'linux/package.sh').read_text(encoding='utf-8')
        self.assertIn('-o "$dest/out/gpu/tlg-shader-build" out/gpu/tlg-shader-build', linux)
        self.assertRegex(linux, r'ldd [^\n|]*out/gpu/tlg-shader-build')  # its libraries

    @unittest.skipUnless(BASH, 'needs bash')
    def test_the_check_wants_it(self):
        for game, tool in (('out/tlg-probe.exe', 'out/tlg-shader-build.exe'), ('out/tlg-probe', 'out/gpu/tlg-shader-build')):
            with self.subTest(game=game), tempfile.TemporaryDirectory() as tmp:
                dest = Path(tmp)
                (dest / 'out/gpu').mkdir(parents=True)
                (dest / 'recomplauncher.json').write_text('{}')
                (dest / game).write_text('#!/bin/sh\n')

                def check():
                    env = dict(os.environ, PATH=str(Path(BASH).parent) + os.pathsep + os.environ.get('PATH', ''))
                    return subprocess.run([BASH, str(PACKAGING / 'check_package.sh'), dest.as_posix()],
                                          env=env, capture_output=True, text=True)
                without = check()
                self.assertEqual(without.returncode, 1)
                self.assertIn('Package lacks ' + tool, without.stderr)
                (dest / tool).write_text('#!/bin/sh\n')
                (dest / tool).chmod(0o755)
                complete = check()
                self.assertEqual(complete.returncode, 0, complete.stderr)


if __name__ == '__main__':
    unittest.main()
