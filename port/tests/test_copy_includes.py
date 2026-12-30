"""The renderer's own files take nothing from the emulator copy (port/tools/migration/copy_includes.py)."""
import sys
import unittest

from paths import ROOT

sys.path.insert(0, str(ROOT / 'tools/migration'))
import copy_includes  # noqa: E402


class CopyIncludeTests(unittest.TestCase):
    def test_what_counts(self):
        for name, code, found in (('a.cpp', '#include "arico/old_draw/shadps4/x/y.h"', {'arico/old_draw/shadps4/x/y.h'}),
                                  ('a.cpp', '  #  include "tools/shader-build/shader_recompiler/z.h" // why', {'tools/shader-build/shader_recompiler/z.h'}),
                                  ('arico/old_draw/shadps4/z.cpp', '#include "arico/old_draw/shadps4/z.h"\n#include "tools/shader-build/shader_recompiler/y.h"',
                                   {'tools/shader-build/shader_recompiler/y.h'}),
                                  ('a.cpp', '// #include "arico/old_draw/shadps4/y.h"', set()), ('a.cpp', '#include "arico/vk/vk_common.h"', set()),
                                  ('a.cpp', '#include "common/types.h"', set())):
            self.assertEqual(copy_includes.headers(name, code), found, code)

    def test_no_new_include_of_the_copy(self):
        new = sorted(copy_includes.scan() - copy_includes.allowed())
        self.assertEqual(new, [], '(file, header): the device layer has its own headers in arico/vk and arico/device, '
                                  'see docs/agents/architecture.md, "The shader translator stays a tool"')


if __name__ == '__main__':
    unittest.main()
