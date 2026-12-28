"""Button icons: keyboard and mouse (issue #136). The game draws every button hint from one pad
picture; with keys shown, each hint gets a picture of its own. These are the empty "slot" pictures
for that: game/textures/ui/alert/tlg_guide_NN, 256x128, fully see-through, with a mark in the first
block ("TLGK", the slot number, a version) by which the port swaps each for the keys it draws on the
PC (gpu/shim/tlg_keycaps.cpp; swapped by vk_texture_pack.cpp and, in the new engine, native_vkb_xbox_pad.cpp). They go into the models archive
(tlg_run.py build_mod_models).
  python guide_slots.py   (prints the file names)"""
import sys

import ico_horns as H

SLOTS = 32                  # TlgKeycaps::Slots
VERSION = 1
WIDTH, HEIGHT = 256, 128
BC7 = 41
PATH = 'game/textures/ui/alert/tlg_guide_%02d.gnf'


def picture(slot):
    """BC7, every block mode 6 with all colours and alpha zero; block 0 carries the mark."""
    empty = b'\x40' + b'\x00' * 15
    first = bytearray(empty)
    first[10:14] = b'TLGK'
    first[14] = slot
    first[15] = VERSION
    blocks = bytes(first) + empty * ((WIDTH // 4) * (HEIGHT // 4) - 1)
    return H.gnf(WIDTH, HEIGHT, BC7, False, (4, 5, 6, 7), blocks)


def build():
    return {PATH % slot: picture(slot) for slot in range(SLOTS)}


if __name__ == '__main__':
    for name, data in build().items():
        print(name, len(data))
    sys.exit(0)
