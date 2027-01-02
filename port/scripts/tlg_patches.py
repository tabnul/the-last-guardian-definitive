#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The Last Guardian frame rate patches (TLG_FPS=30|60|unlocked) and community mods/cheats,
written together to out/patches.bin.

Each built-in frame rate patch is a list of {image offset, expected bytes, new bytes} for the
1.03 game code. Every expected byte is checked in eboot.bin (a plain ELF, or the ELF inside a
SELF dump) before anything is written, so another build never gets byte writes in the wrong
place. That byte check is the gate, not a file hash: US and EU 1.03 dumps from different tools
differ outside the patched code (#87) and all get the patches when the code matches. The
loader (probe.c apply_patches) applies the file after relocation. Image offsets are eboot
virtual addresses; the game addresses in the comments (base 0x1000000) are offset + 0x1000000.

30 with no mods and the default Cross-confirm writes an empty patch file.
Circle-confirm adds a separately hash-guarded game-menu conversion (verified EU 01.03 only).

Mods/cheats (--mods-dir/--mods-config, mod_patches.py): shadPS4/GoldHEN cheat XML files the
player drops in the mods folder. Nothing in there has any effect until it is enabled (the
file's own isEnabled="true", or mods.json), same contract as the built-in patches above.

Resolution (--resolution WxH, TLG_RESOLUTION wins): the default 1920x1080 mode becomes WxH,
rendered natively; wider than 16:9 also gets Hor+ cameras and a UI canvas of that aspect.
"""
import argparse
import hashlib
import os
from pathlib import Path
import struct
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
import mod_patches

TITLE_IDS = {'CUSA03627', 'CUSA03745', 'CUSA04936', 'CUSA04937'}   # US, EU, Asia/KR, Asia (untested) (tlg_run.py LANGUAGES_BY_TITLE)
SELF_MAGIC = b'O\x15=\x1d'
TEXT_FILE_OFFSET = 0x4000      # PT_LOAD 0 (R E): file offset of vaddr 0
TEXT_SIZE = 0x16b2d5c
IMAGE_BASE = 0x1000000


def f32(value):
    return struct.pack('<f', value)


def rip_disp(instruction_end, target):
    """disp32 of a rip-relative operand: target - address of the next instruction (game addresses)."""
    return struct.pack('<i', target - instruction_end)


# Patches by name: [(game address, expected bytes, new bytes, what it does)].
PATCHES = {
    # JsDevice/JsSwapChain init (0x1c4f9f0): sceVideoOutSetFlipRate(handle, 1) -> 0.
    # Rate 1 shows a frame every second vblank (30 Hz on the 60 Hz vblank); 0 every vblank.
    'flip_rate_60': [
        (0x1c5151a, bytes.fromhex('be01000000'), bytes.fromhex('be00000000'),
         'sceVideoOutSetFlipRate(h, 1) -> (h, 0)'),
    ],
    # Lua SetMaxFps(fps) binding (0x12091a0): game+0x180 = 1.0/fps, the engine's minimum frame
    # time. The scripts call SetMaxFps(30) (states/main.lua, common/gamesetuptbl.lua).
    # 60: load 0.5 (0x24f17e8) instead of 1.0 (0x24eaf84) -> 0.5/fps: SetMaxFps(30) means 60.
    'max_fps_double': [
        (0x12091db, bytes.fromhex('c5fa100d') + rip_disp(0x12091e3, 0x24eaf84),
         bytes.fromhex('c5fa100d') + rip_disp(0x12091e3, 0x24f17e8),
         'SetMaxFps(n): minimum frame time 1/n -> 0.5/n'),
    ],
    # Unlocked: vdivss xmm1,xmm1,xmm0 -> vxorps xmm1,xmm1,xmm1: minimum frame time 0 (no limit),
    # as SetMaxFps(0) does.
    'max_fps_off': [
        (0x12091e3, bytes.fromhex('c5f25ec8'), bytes.fromhex('c5f057c9'),
         'SetMaxFps(n): minimum frame time 1/n -> 0'),
    ],
    # SmoothDeltaTime (0x1d16480): a frame time in (0.031667, 0.035) s becomes exactly 1/30 s
    # before the 2nd-order filter and the 1/360 s rounding. These three constants are read only
    # here. 60: the same snap one octave up, (0.0158333, 0.0175) -> 1/60.
    'dt_snap_60': [
        (0x24f17f8, f32(0.035), f32(0.0175), 'dt snap upper bound 0.035 -> 0.0175'),
        (0x24f17fc, f32(1 / 30), f32(1 / 60), 'dt snap target 1/30 -> 1/60'),
        (0x24f1800, f32(0.0316666663), f32(0.0158333331), 'dt snap lower bound 0.031667 -> 0.015833'),
    ],
    # 120 (the owner's 120 FPS mode from the HayatoG-based port): the same snap at 1/120.
    'dt_snap_120': [
        (0x24f17f8, f32(0.035), f32(0.00875), 'dt snap upper bound 0.035 -> 0.00875'),
        (0x24f17fc, f32(1 / 30), f32(1 / 120), 'dt snap target 1/30 -> 1/120'),
        (0x24f1800, f32(0.0316666663), f32(0.00791666672), 'dt snap lower bound 0.031667 -> 0.0079167'),
    ],
    # The Lua garbage collector's time budget per frame (read only by the per-frame collection step):
    # at 120 frames a quarter of the 30 FPS budget, so the collection costs per second what it does at 30.
    'gc_budget_120': [
        (0x24f17e0, bytes.fromhex('95bf5633'), bytes.fromhex('95bf5632'), 'Lua GC time budget per frame 50 ns/KB -> 12.5 ns/KB'),
    ],
    # Material/cloth update null pointer guard (0x128c100, loop header at 0x128c161..0x128c1a4):
    # At 60+ FPS on fast multi-core CPUs, worker threads can run 0x128c100 before streaming
    # populates the pointer table at [r12 + 0x28] (fault at 0x28c193) or an element entry at
    # [rcx + rax*8] (fault at 0x28c197 reading [rax + 0x28] right before test r15, r15).
    # A null element leaves r15 = 0 (mov r15, rax before the test), as an element without a
    # [rax + 0x28] does: the loop tests r15 again at 0x28c3aa and reads [r15 + 0x210] otherwise.
    'cloth_null_guard': [
        (0x128c161,
         bytes.fromhex(
             '6666666666662e0f1f840000000000'
             '4d8b7424484863c7498b4c242841bb00000000488d1c4048c1e306'
             '4963841ea0000000488b04c14c8b7828488945904d85ff7479'
         ),
         bytes.fromhex(
             '49837c2428000f84f90400000f1f00'
             '4d8b742448498b4c24284531db69dfc0000000'
             '4963841ea0000000488b04c148894590'
             '4989c74885c074074c8b78284d85ff7479'
         ),
         'cloth update null table/element guard at 0x28c161..0x28c1a4'),
    ],
}

MODES = {
    '30': [],
    # max_fps_double/max_fps_off are left out: 60 and unlocked were reached without them
    # (game+0x180 is no frame limiter in the tested scenes; its reader is not found yet).
    # TLG_FPS_PATCHES=flip_rate_60,max_fps_off tries them.
    '60': ['flip_rate_60', 'dt_snap_60', 'cloth_null_guard'],
    # 120: a fixed 120 FPS (the present thread holds it at the engine rate), not the uncapped mode.
    '120': ['flip_rate_60', 'dt_snap_120', 'cloth_null_guard', 'gc_budget_120'],
    'unlocked': ['flip_rate_60', 'cloth_null_guard'],
}
# The engine rate each mode presents at most (TLG_ENGINE_FPS: the overlay's frame limiter and
# tlg_graphics.h PresentLimit). Unlocked is paced by the present thread (TLG_VBLANK_HZ=0).
ENGINE_FPS = {'30': 30, '60': 60, '120': 120, 'unlocked': 240}


def normalize_mode(value):
    value = (value or '30').strip().lower()
    return {'unlimited': 'unlocked', 'uncapped': 'unlocked', 'free': 'unlocked', '0': 'unlocked'}.get(value, value)


def mode_writes(eboot, names):
    """[(image offset, new bytes, description)] after checking every expected byte in eboot."""
    writes = []
    for name in names:
        for address, expected, new, what in PATCHES[name]:
            offset = address - IMAGE_BASE
            if not (0 <= offset and offset + len(expected) <= TEXT_SIZE) or len(expected) != len(new):
                raise ValueError(f'{name}: bad patch entry at {address:#x}')
            start = file_offset(eboot, offset, len(expected))
            found = b'' if start is None else eboot[start:start + len(expected)]
            if found != expected:
                raise ValueError(f'{name}: {address:#x} has {found.hex()}, expected {expected.hex()}')
            writes.append((offset, new, f'{name}: {address:#x} {what}'))
    return writes


def fps_patches_fit(eboot):
    """True when the ELF eboot holds every byte the 60 FPS and unlocked patches expect (the
    launcher's warning: with False the game runs at 30 FPS whatever the frame rate setting)."""
    try:
        mode_writes(eboot or b'', sorted({name for names in MODES.values() for name in names}))
        return True
    except ValueError:
        return False


# The game's own check (src/probe.c lua_calls_match): the three Lua loadbuffer calls sit where
# update 01.03's code has them, all calling the same function. Without that the game does not start.
# The structure of the player's own eboot.bin, no reference data from the game.
LUA_CALLS = (0xd4fe8e, 0xe7e37f, 0xec24bc)
LUA_TARGET = 0xe7e430


def game_code_fits(eboot):
    """True when the ELF eboot is update 01.03's game code as the game checks it at start."""
    for address in LUA_CALLS:
        at = file_offset(eboot or b'', address, 5)
        if at is None or eboot[at] != 0xe8:
            return False
        relative, = struct.unpack_from('<i', eboot, at + 1)
        if address + 5 + relative != LUA_TARGET:
            return False
    return True


# Resolution (TLG_RESOLUTION=WxH, e.g. 3440x1440): the mode table (0x18 bytes per entry: u16
# render W,H, output W,H; u64 checkerboard; name pointer) starts with the normal (non-Pro) list,
# whose default entry at 0x26ec3a0 is 1920x1080 rendered, 1920x1080 output. It becomes WxH, WxH;
# the Pro list (0x26ec3e8, picked when the output height is > 1080) is left alone.
RESOLUTION_ENTRY = 0x26ec3a0
RESOLUTION_EXPECTED = bytes.fromhex('80073804800738040000000000000000')
# Segment types the loader maps: PT_LOAD and PT_SCE_RELRO (read-only data fixed up at load).
LOADED_SEGMENTS = (1, 0x61000010)


def parse_resolution(value):
    """(width, height) of "WxH", or None when it is empty, not a size or 1920x1080."""
    parts = str(value or '').lower().replace(' ', '').split('x')
    if len(parts) != 2 or not all(part.isdigit() for part in parts):
        return None
    width, height = (int(part) for part in parts)
    if not (0 < width <= 0xffff and 0 < height <= 0xffff) or (width, height) == (1920, 1080):
        return None
    return width, height


def file_offset(eboot, offset, length):
    """File offset of image bytes [offset, offset + length) of the ELF eboot through its PT_LOAD
    and PT_SCE_RELRO headers; None when no segment holds them."""
    if eboot[:4] != b'ELF' or len(eboot) < 0x40:
        return None
    phoff, = struct.unpack_from('<Q', eboot, 0x20)
    phentsize, phnum = struct.unpack_from('<HH', eboot, 0x36)
    for i in range(phnum):
        kind, _, p_offset, vaddr, _, filesz, _, _ = struct.unpack_from('<IIQQQQQQ', eboot, phoff + i * phentsize)
        if kind in LOADED_SEGMENTS and vaddr <= offset and offset + length <= vaddr + filesz:
            return p_offset + offset - vaddr
    return None


# Hor+ for frames wider than 16:9. The perspective builder 0x1de0440 sets m00 = cot(fov/2) and
# m11 = m00 * aspect ([camera+0x414]), and the gameplay cameras keep that aspect at 16:9 whatever
# the frame size, so a wider frame stretched the 16:9 view. Its post-tan code spills the same 13
# registers on both paths (0x1de06af and 0x1de076c); doing that once before the branch frees
# 0x1de076c-0x1de07e1 for a routine, called instead of `vmulss xmm8,xmm10,[rsp+160h]` (m11), that
# sets m00 = m11 / frame aspect when the camera aspect is within 1.70-1.85. Cameras that take the
# aspect from the frame size (the main gameplay camera once the mode is patched) would keep the
# 16:9 width and lose height (Vert-); they get m11 = m00 * 16/9 first, so they widen the same way.
# Other cameras (square targets) are left alone.
HOR_PLUS_CALL = 0x1de0584
HOR_PLUS_CALL_EXPECTED = bytes.fromhex('c52a59842460010000')
HOR_PLUS_CALL_NEW = bytes.fromhex('e8e30100000f1f4000')  # call 0x1de076c; nop
HOR_PLUS_BLOCK = 0x1de06a1
HOR_PLUS_BLOCK_EXPECTED = bytes.fromhex(
    'c5782eb3080400000f84bd000000c5f8298424c0000000c58a590564137100c57829ac24d0000000c578299c24e0'
    '000000c5f829bc24f0000000c5f829a42400010000c5f8299c2410010000c5f829942420010000c5f8298c243001'
    '0000c57829a42440010000c57829942450010000c578298c2460010000c5f829b42470010000c5f829ac24800100'
    '00c57a11b42490010000e88ed36d00c5fa100dea127100c5f25ec0c5fa118304040000c5fa11830c040000c5fa10'
    '842490010000c5fa118308040000e9ce000000c5f8298424c0000000c57829ac24d0000000c578299c24e0000000'
    'c5f829bc24f0000000c5f829a42400010000c5f8299c2410010000c5f829942420010000c5f8298c243001000'
    '0c57829a42440010000c57829942450010000c578298c2460010000c5f829b42470010000c5f829ac2480010000')
# Spills, vucomiss xmm14,[rbx+408h]; je 0x1de07e1; the unchanged fov path ending in jmp 0x1de083a;
# then at 0x1de076c: vmovss xmm3,[rsp+168h] (aspect); an aspect within 0.02 of the frame's becomes
# 16:9; vmulss xmm8,xmm10,xmm3; skip unless 1.70 <= aspect <= 1.85; vmulss xmm10,xmm8,[1/frame
# aspect]; ret; f32 1.70, 1.85, 16/9, then the frame aspect - 0.02 and + 0.02 and 1/frame aspect.
HOR_PLUS_BLOCK_NEW = bytes.fromhex(
    'c5f8298424c0000000c57829ac24d0000000c578299c24e0000000c5f829bc24f0000000c5f829a42400010000c5'
    'f8299c2410010000c5f829942420010000c5f8298c2430010000c57829a42440010000c57829942450010000c578'
    '298c2460010000c5f829b42470010000c5f829ac2480010000c5782eb3080400000f84bd000000c58a5905f81271'
    '00c57a11b42490010000e88ed36d00c5fa100dea127100c5f25ec0c5fa118304040000c5fa11830c040000c5fa10'
    '842490010000c5fa118308040000e9ce000000'
    'c5fa109c2468010000c5f82e1d410000007212c5f82e1d3b0000007708c5fa101d29000000c52a59c3c5f82e1d15'
    '0000007212c5f82e1d0f0000007708c53a591515000000c39a99d93fcdccec3f398ee33f')


# Vert+ (taller frames): the routine's last instruction vmulss xmm10,xmm8,[rip+15h] becomes
# vmulss xmm8,xmm10,[rip+15h] (same length), and its constant the frame aspect.
VERT_FROM = bytes.fromhex('c53a591515000000')
VERT_TO = bytes.fromhex('c52a590515000000')

# UI canvas: the UI init copies {1920, 1080, 1920, 1080} from 0x2525480 (its only reference) into
# the UI state; the first pair becomes the UI projection size, the second the layout size that
# anchors elements to the screen edges. For a wider frame both widths become 1080 * frame aspect,
# so the UI keeps its proportions and edge-anchored elements (HUD prompts, menus) move out to the
# edges. Widening only the projection leaves the screen grey.
UI_SIZE = 0x2525480
UI_SIZE_EXPECTED = struct.pack('<4i', 1920, 1080, 1920, 1080)
# Guide (button hint box) draw, 0x190fdf0: scales its 1920x1080 layout to the UI canvas with
# width/1920 and height/1080 and its 16 px corners with width*16/1920 (these four floats, used
# only there). With a wider canvas the box stretched sideways; dividing by the canvas width keeps it square.
GUIDE_SCALE = 0x24efa14
GUIDE_SCALE_EXPECTED = struct.pack('<4f', 1 / 1920, 1 / 1080, -32, 16 / 1920)
# The same draw takes the height of those corners from canvas height * 16/1080 (this float, read only
# there); with a taller canvas the corners grew taller than wide (17.8 px instead of 16 on 16:10).
GUIDE_CORNER_HEIGHT = 0x24efa24
GUIDE_CORNER_HEIGHT_EXPECTED = struct.pack('<f', 16 / 1080)
# Subtitle draw, 0x1c30320: the same width/1920, height/1080 scale (these two floats, used only
# there) stretched the subtitle lines sideways on a wider canvas.
SUBTITLE_SCALE = 0x24f1464
SUBTITLE_SCALE_EXPECTED = struct.pack('<2f', 1 / 1920, 1 / 1080)
# Menu layer: the routine that fills the per-object constants of a drawn object gives objects with
# draw flag 0x1000 or 0x100000 (the menu words, title and cursor, the Controls picture, the start
# texts) no camera, only the object's matrix with x times 2/1.92 and y times 2/1.08 (these two floats,
# read only there): a fixed 16:9 area spread over the whole frame, so on 21:9 every menu word was 1.35
# times too wide. On another frame shape x (wider) or y (taller) gets the frame aspect instead, and the
# layer keeps its proportions in the centred 16:9 box, like the 2D interface's own canvas does.
MENU_LAYER_SCALE = 0x24f1af8
MENU_LAYER_SCALE_EXPECTED = bytes.fromhex('5655853f7b09ed3f')  # f32 1.0416666, 1.8518519
# Start screen frame (the box around "Press Any Button"): drawn in nine pieces (corners, edges, middle)
# whose left edges and widths are shares of the UI canvas width and whose top edges and heights are
# shares of its height (these twelve floats, read only by that draw; the 5th and 9th are texture
# coordinates). That is a 712 x 150 box in the middle of a 1920x1080 canvas, but on a wider canvas
# the box and its corners grew with the canvas: 1.35 times as wide on 21:9. For another canvas the
# shares are worked out again so the box keeps its 1920x1080 size in the middle of the canvas.
START_FRAME = 0x24efad0
START_FRAME_EXPECTED = bytes.fromhex(
    '1211a13ececc4c3cc771dc3e600bb63ccdcccc3e7dd2e73e176cc13dc1160c3fcdcc4c3f7877a73e1211b13e45442c3f')
# (left edges, widths) and (top edges, heights): indices of the floats above
START_FRAME_X = ((0, 9, 11), (1, 10))
START_FRAME_Y = ((2, 5, 7), (3, 6))
# Guide (button hint box) list layout, 0x1bbbcf0: places the hint boxes from the guide's layout
# parameters (a game data file, game/guide/GuideUIParameters), whose x values are 1920-layout
# pixels; it is the only caller of the per-box position setter (0x1bc3210), and every part of a box
# (frame, text, pad picture, glow) is placed relative to that position. On a wider UI canvas the
# boxes stayed where a 1920-wide screen has its right edge. With `wide_hint` the function is replaced
# by the same code whose three reads of the layout's x add (canvas width - 1920), so the boxes keep
# their margin to the right edge. The room for the adds comes from its stack canary check (the
# function keeps only single floats on its stack). Source: scripts/asm/guide_list_hint_edge.S
# (test_tlg_patches assembles it and compares); the original is checked by its hash (no game code here).
GUIDE_LIST = 0x1bbbcf0
GUIDE_LIST_SIZE = 448
GUIDE_LIST_SHA256 = 'f61e2eb6b4f795613e6175d556d51943dac96d6f252cf40312e52cfc0a71102b'
GUIDE_LIST_NEW = bytes.fromhex(
    '554889e54157415641554154534883ec284989ff498bbf80000000418b9788000000488d34d7e895010000498b7f1848'
    '85ff0f84d2000000498b8798000000488d75c8c5fa7e4024c5fa580558010000c5f9d645c8e8c6740000498b87980000'
    '00c5fa10402cc5fa58053a010000c5fa1145c0c5fa104030498b4f18c5fa1089f4010000c5f25c483cc5f258c0c5fa11'
    '45c4c5fa1145bc458baf880000004d85ed0f84ed0000004d8ba78000000049c1e5034c8d75c0498b1c2483bbc4000000'
    '007438837b100774324889df4c89f6e84c740000498b8798000000c5fa104dbcc5fa10405cc5fa5883f4010000c5fa58'
    'c9c5fa114dbcc5fa114dc44983c4084983c5f875b1e98a000000498b8798000000c5fa10402cc5fa58058a000000c5fa'
    '1145c08b40308945c4458ba7880000004d85e4745f498b9f80000000c5f96ec049c1e4034c8d75c0c5fa1145bc4c8b2b'
    '41837d100774334c89ef4c89f6e8be730000498b8798000000c5fa104dbcc5fa10405cc4c17a5885f4010000c5fa58c9'
    'c5fa114dbcc5fa114dc44883c3084983c4f875b941c64709004883c4285b415c415d415e415f5dc300000000cccccccc'
    'cccccccccccccccccccccccccccccccc')
# f32 (canvas width - 1920) inside GUIDE_LIST_NEW
GUIDE_LIST_SHIFT_AT = 0x1a8
# Garlic (GPU) heap: the render setup (0x1dd3a46) allocates 0xb0000000 bytes (2816 MiB; the Pro
# path adds 512 MiB) for the game's own allocator (Gomalloc), render targets included. A large
# stage at 1080p already uses most of it, so it always gets 4064 MiB: headroom for larger frames
# and supersampling. The launcher grows the direct memory (TLG_DMEM_MB) by the same amount.
# mov r15d, imm32 caps it below 4 GiB; 32 MiB stay free in case the allocator rounds sizes up
# in 32 bits.
GARLIC_SIZE = 0x1dd3a46
GARLIC_SIZE_EXPECTED = bytes.fromhex('41bf000000b0')
GARLIC_EXTRA_MB = 1248
# Above 4 GiB (supersampling only, experimental): the Pro path adds 512 MiB with a 32-bit
# displacement (lea r13, [r15 + 0x20000000] at 0x1dd3a8c) and three cmove instructions fall
# back to the base size when the console is not a Pro. Both sizes reach the allocate/map calls
# as 64-bit values. Raising the displacement and clearing the cmoves (4-byte nops) gives
# base + extra on every console: ceiling just under 6 GiB. 2026-11-07: 200% supersampling at
# 3840x1600 (7680x3200 render) runs with 5120 MB (game used 4590 MB).
GARLIC_PRO_LEA = 0x1dd3a8c
GARLIC_PRO_LEA_EXPECTED = bytes.fromhex('4d8daf00000020')
GARLIC_PRO_CMOVES = [(0x1dd3aad, bytes.fromhex('490f44d7')), (0x1dd3b21, bytes.fromhex('490f44f7')),
                     (0x1dd3b47, bytes.fromhex('4d0f44ef'))]
GARLIC_ABOVE_4G_MB = 1056  # 4064 + 1056 = 5120 MB


# Boot logos (owner's Skip Intro patch, kept over the logo-table patch, 2026-11-16): the boot
# wait (22 s) and the SIE, Japan Studio and genDESIGN logo times go to zero or 0.1 s, about 10 s
# to the title instead of about 41 s. Game addresses (the shadPS4 XML ones + 0xc00000), with
# the 01.03 bytes each write replaces.
LOGO_WRITES = [
    (0x2507900, '0000b041', '00000000', 'boot wait 22 s -> 0'),
    (0x2507920, '0000004000004040000000400000803f', 'cdcccc3dcdcccc3dcdcccc3dcdcccc3d',
     'logo times 2, 3, 2, 1 s -> 0.1 s'),
    (0x2507930, '00000000000000400000404000000040', '00000000cdcccc3dcdcccc3dcdcccc3d',
     'logo times 2, 3, 2 s -> 0.1 s'),
    (0x24efa90, '00000040000000c0', '0000000000000000', 'logo fade 2, -2 s -> 0'),
    (0x24efa9c, '00004040000040c03333b33f3333b3bf', '00000000000000000000000000000000',
     'logo fade 3, -3, 1.4, -1.4 s -> 0'),
]


def logo_writes(eboot):
    """[(image offset, new bytes, description)] that skip the boot logos, after checking them."""
    return [(checked_offset(eboot, address, bytes.fromhex(old)), bytes.fromhex(new), f'skip logos: {address:#x} {what}')
            for address, old, new, what in LOGO_WRITES]


def checked_offset(eboot, address, expected):
    """Image offset of `address` (a game address) after checking the eboot holds `expected` there."""
    offset = address - IMAGE_BASE
    start = file_offset(eboot or b'', offset, len(expected))
    if start is None:
        raise ValueError(f'{address:#x} is not in the eboot image')
    found = eboot[start:start + len(expected)]
    if found != expected:
        raise ValueError(f'{address:#x} has {found.hex()}, expected {expected.hex()}')
    return offset


def checked_hash_offset(eboot, address, size, sha256):
    """Image offset of `address` (a game address) after checking the `size` bytes there have the hash `sha256`."""
    offset = address - IMAGE_BASE
    start = file_offset(eboot or b'', offset, size)
    if start is None:
        raise ValueError(f'{address:#x} is not in the eboot image')
    if hashlib.sha256(eboot[start:start + size]).hexdigest() != sha256:
        raise ValueError(f'{address:#x}: other bytes than expected ({size} bytes, hash differs)')
    return offset


def guide_list_writes(eboot, ui_width):
    """The hint-box list layout with its x moved by (ui_width - 1920) (see GUIDE_LIST)."""
    offset = checked_hash_offset(eboot, GUIDE_LIST, GUIDE_LIST_SIZE, GUIDE_LIST_SHA256)
    shift = ui_width - 1920
    new = bytearray(GUIDE_LIST_NEW)
    assert new[GUIDE_LIST_SHIFT_AT:GUIDE_LIST_SHIFT_AT + 4] == bytes(4)
    new[GUIDE_LIST_SHIFT_AT:GUIDE_LIST_SHIFT_AT + 4] = struct.pack('<f', shift)
    return [(offset, bytes(new), f'UI: {GUIDE_LIST:#x} hint boxes anchored to the right edge (+{shift} px)')]


def start_frame_writes(eboot, canvas_width, canvas_height):
    """The start screen frame at its 1920x1080 size in the middle of the UI canvas (see START_FRAME)."""
    offset = checked_offset(eboot, START_FRAME, START_FRAME_EXPECTED)
    shares = list(struct.unpack('<12f', START_FRAME_EXPECTED))
    for (edges, sizes), layout, canvas in ((START_FRAME_X, 1920, canvas_width), (START_FRAME_Y, 1080, canvas_height)):
        for i in edges:
            shares[i] = 0.5 - (0.5 - shares[i]) * layout / canvas
        for i in sizes:
            shares[i] *= layout / canvas
    return [(offset, struct.pack('<12f', *shares),
             f'UI: {START_FRAME:#x} start screen frame keeps its 1920x1080 size in the {canvas_width}x{canvas_height} canvas')]


def parse_render_resolution(value):
    """(width, height) of the smaller render size "WxH" (TLG_RENDER_RESOLUTION), or None."""
    parts = str(value or '').lower().replace(' ', '').split('x')
    if len(parts) != 2 or not all(part.isdigit() for part in parts):
        return None
    width, height = (int(part) for part in parts)
    if not (0 < width <= 0xffff and 0 < height <= 0xffff):
        return None
    return width, height


def resolution_writes(eboot, size, render=None, tall_ui=False, wide_hint=False, notes=None):
    """[(image offset, new bytes, description)] of the default mode entry, and of Hor+ and the UI
    canvas for frames wider than 16:9, after checking them. `render` (w, h) makes the engine
    render the scene at that size and enlarge it to `size` with its own PS_Upscale pass (the
    PS4 Pro "1920x1080(scale)" path); None renders at the output size. `tall_ui`: frames taller
    than 16:9 get a UI canvas of the frame's shape too (1920 wide); without it the interface
    stays 1920x1080 and the renderer has to place it. `wide_hint`: on frames wider than 16:9 the
    game anchors the hint boxes to the right edge of the wider canvas (else the renderer moves them);
    with a `notes` list, other bytes there only drop that part (a line in `notes`), not the resolution."""
    width, height = size
    render_width, render_height = render or size
    offset = checked_offset(eboot, RESOLUTION_ENTRY, RESOLUTION_EXPECTED)
    new = struct.pack('<4H', render_width, render_height, width, height) + RESOLUTION_EXPECTED[8:]
    what = f'{width}x{height}' if not render else f'render {render_width}x{render_height}, output {width}x{height}'
    writes = [(offset, new, f'resolution: {RESOLUTION_ENTRY:#x} default mode 1920x1080 -> {what}')]
    if width * 9 > height * 16:
        call = checked_offset(eboot, HOR_PLUS_CALL, HOR_PLUS_CALL_EXPECTED)
        block = checked_offset(eboot, HOR_PLUS_BLOCK, HOR_PLUS_BLOCK_EXPECTED)
        aspect = width / height
        new = HOR_PLUS_BLOCK_NEW + struct.pack('<3f', aspect - 0.02, aspect + 0.02, height / width)
        new += b'\xcc' * (len(HOR_PLUS_BLOCK_EXPECTED) - len(new))
        writes += [(block, new, f'Hor+: {HOR_PLUS_BLOCK:#x} 16:9 cameras -> {width}:{height}'),
                   (call, HOR_PLUS_CALL_NEW, f'Hor+: {HOR_PLUS_CALL:#x} calls it')]
        ui = checked_offset(eboot, UI_SIZE, UI_SIZE_EXPECTED)
        ui_width = round(1080 * width / height)
        writes.append((ui, struct.pack('<4i', ui_width, 1080, ui_width, 1080),
                       f'UI: {UI_SIZE:#x} canvas 1920x1080 -> {ui_width}x1080'))
        guide = checked_offset(eboot, GUIDE_SCALE, GUIDE_SCALE_EXPECTED)
        writes.append((guide, struct.pack('<4f', 1 / ui_width, 1 / 1080, -32, 16 / ui_width),
                       f'UI: {GUIDE_SCALE:#x} hint box scale 1920 -> {ui_width}'))
        subtitle = checked_offset(eboot, SUBTITLE_SCALE, SUBTITLE_SCALE_EXPECTED)
        writes.append((subtitle, struct.pack('<2f', 1 / ui_width, 1 / 1080),
                       f'UI: {SUBTITLE_SCALE:#x} subtitle scale 1920 -> {ui_width}'))
        layer = checked_offset(eboot, MENU_LAYER_SCALE, MENU_LAYER_SCALE_EXPECTED)
        scale_y = struct.unpack('<2f', MENU_LAYER_SCALE_EXPECTED)[1]
        writes.append((layer, struct.pack('<2f', scale_y * height / width, scale_y),
                       f'Menu layer: {MENU_LAYER_SCALE:#x} 16:9 area -> centred in {width}:{height}'))
        writes += start_frame_writes(eboot, ui_width, 1080)
        if wide_hint:
            try:
                writes += guide_list_writes(eboot, ui_width)
            except ValueError as error:
                if notes is None:
                    raise
                notes.append(f'Resolution: hint boxes at the right edge: {error}: not applied')
    elif width * 9 < height * 16:
        # Taller than 16:9 (16:10): Vert+, the same routine with its last multiply swapped from
        # m00 = m11 / frame aspect (Hor+) to m11 = m00 * frame aspect (vmulss xmm8,xmm10,[rip+15h]),
        # so 16:9 cameras keep their width and show more at the top and bottom. The interface stays
        # 1920x1080; with `tall_ui` the game lays it out for the taller frame itself, below.
        call = checked_offset(eboot, HOR_PLUS_CALL, HOR_PLUS_CALL_EXPECTED)
        block = checked_offset(eboot, HOR_PLUS_BLOCK, HOR_PLUS_BLOCK_EXPECTED)
        aspect = width / height
        assert HOR_PLUS_BLOCK_NEW.count(VERT_FROM) == 1
        new = HOR_PLUS_BLOCK_NEW.replace(VERT_FROM, VERT_TO)
        new += struct.pack('<3f', aspect - 0.02, aspect + 0.02, aspect)
        new += bytes([0xcc]) * (len(HOR_PLUS_BLOCK_EXPECTED) - len(new))
        writes += [(block, new, f'Vert+: {HOR_PLUS_BLOCK:#x} 16:9 cameras -> {width}:{height}'),
                   (call, HOR_PLUS_CALL_NEW, f'Vert+: {HOR_PLUS_CALL:#x} calls it')]
        if tall_ui:
            # The same canvas the wider frames get, the other way: 1920 x (1920 / frame aspect), so the
            # UI keeps its proportions and edge-anchored elements move out to the top and bottom
            # edges. The hint box and subtitle scales follow the canvas height as they follow its
            # width above. Only the projection taller (layout left 1080) leaves the screen grey.
            ui_height = round(1920 * height / width)
            ui = checked_offset(eboot, UI_SIZE, UI_SIZE_EXPECTED)
            writes.append((ui, struct.pack('<4i', 1920, ui_height, 1920, ui_height),
                           f'UI: {UI_SIZE:#x} canvas 1920x1080 -> 1920x{ui_height}'))
            guide = checked_offset(eboot, GUIDE_SCALE, GUIDE_SCALE_EXPECTED)
            writes.append((guide, struct.pack('<4f', 1 / 1920, 1 / ui_height, -32, 16 / 1920),
                           f'UI: {GUIDE_SCALE:#x} hint box scale 1080 -> {ui_height}'))
            corner = checked_offset(eboot, GUIDE_CORNER_HEIGHT, GUIDE_CORNER_HEIGHT_EXPECTED)
            writes.append((corner, struct.pack('<f', 16 / ui_height),
                           f'UI: {GUIDE_CORNER_HEIGHT:#x} hint box corner height 1080 -> {ui_height}'))
            subtitle = checked_offset(eboot, SUBTITLE_SCALE, SUBTITLE_SCALE_EXPECTED)
            writes.append((subtitle, struct.pack('<2f', 1 / 1920, 1 / ui_height),
                           f'UI: {SUBTITLE_SCALE:#x} subtitle scale 1080 -> {ui_height}'))
            layer = checked_offset(eboot, MENU_LAYER_SCALE, MENU_LAYER_SCALE_EXPECTED)
            scale_x = struct.unpack('<2f', MENU_LAYER_SCALE_EXPECTED)[0]
            writes.append((layer, struct.pack('<2f', scale_x, scale_x * width / height),
                           f'Menu layer: {MENU_LAYER_SCALE:#x} 16:9 area -> centred in {width}:{height}'))
            writes += start_frame_writes(eboot, 1920, ui_height)
    return writes


def garlic_writes(eboot, above_4g=False):
    """[(image offset, new bytes, description)] of the larger GPU heap, after checking it.
    `above_4g` (supersampling) adds GARLIC_ABOVE_4G_MB through the Pro add-on path."""
    garlic = checked_offset(eboot, GARLIC_SIZE, GARLIC_SIZE_EXPECTED)
    size_mb = 2816 + GARLIC_EXTRA_MB
    total_mb = size_mb + (GARLIC_ABOVE_4G_MB if above_4g else 0)
    writes = [(garlic, GARLIC_SIZE_EXPECTED[:2] + struct.pack('<I', size_mb << 20),
               f'garlic: {GARLIC_SIZE:#x} GPU heap 2816 -> {total_mb} MB')]
    if above_4g:
        lea = checked_offset(eboot, GARLIC_PRO_LEA, GARLIC_PRO_LEA_EXPECTED)
        writes.append((lea, GARLIC_PRO_LEA_EXPECTED[:3] + struct.pack('<I', GARLIC_ABOVE_4G_MB << 20),
                       f'garlic above 4 GiB: {GARLIC_PRO_LEA:#x} Pro add-on 512 -> {GARLIC_ABOVE_4G_MB} MB'))
        for address, expected in GARLIC_PRO_CMOVES:
            writes.append((checked_offset(eboot, address, expected), bytes.fromhex('0f1f4000'),
                           f'garlic above 4 GiB: {address:#x} non-Pro size fallback cleared'))
    return writes
# Verified EU CUSA03745 01.03, decoded from the SELF. Other builds fail closed.
MENU_ELF_SHA256 = 'ce2a5da1de13d7e43a2403cefe649f0f35a968e8b3779b911a314292472ef573'
MENU_OFFSET = 0xd2ebee
MENU_EXPECTED = bytes.fromhex('41c1e20541c1e5034509d54489e9')


def menu_writes(eboot, preference):
    """Only synthesize different menu flags; ordinary gameplay face-button bits stay intact.

    The game ignores system parameter 1000. Its normalizer separately appends confirm
    (0x20000) and cancel (0x40000): raw Circle 0x2000 << 5, raw Cross 0x4000 << 3.
    Shifting both by 4 exchanges these two extra flags, not the ordinary Cross/Circle bits.
    """
    if preference == 'cross':
        return []
    if preference != 'circle':
        raise ValueError(f'unknown menu confirm button: {preference!r}')
    if not eboot or hashlib.sha256(eboot).hexdigest() != MENU_ELF_SHA256:
        raise ValueError('Circle confirm requires the verified CUSA03745 01.03 executable')
    start = TEXT_FILE_OFFSET + MENU_OFFSET
    if eboot[start:start + len(MENU_EXPECTED)] != MENU_EXPECTED:
        raise ValueError('menu flag conversion instructions do not match')
    return [(MENU_OFFSET, bytes.fromhex('41c1e20441c1e504'), 'Circle-confirm / Cross-back menu flags')]


def write_patch_file(path, writes):
    """TLGPATCH (probe.c apply_patches): base 0 (no pointer slots), then (offset, length, bytes).
    Base 0 only matters for a write that lands exactly on a relocated pointer slot (none of the
    built-in frame rate patches or typical shadPS4/GoldHEN literal-value mods do); it does not
    change plain byte/float writes either way."""
    blob = struct.pack('<8sQQ', b'TLGPATCH', 0, len(writes))
    for offset, data, _ in writes:
        blob += struct.pack('<QQ', offset, len(data)) + data
    Path(path).write_bytes(blob)


def read_eboot_elf(game_dir):
    """eboot.bin as a plain ELF, unwrapping a SELF dump of any game version; None if unreadable
    or an unparsable SELF. Independent of the v1.03 pin below: mods filter by their own AppVer."""
    try:
        eboot = (Path(game_dir) / 'eboot.bin').read_bytes()
    except OSError:
        return None
    if eboot[:4] == SELF_MAGIC:
        try:
            from prepare import parse_self
            return bytes(parse_self(eboot)[0])
        except ValueError:
            return None
    return eboot


def compile_mods(game_dir, eboot, mods_dir, mods_config, lines):
    """[(offset, bytes, description)] from the player's mods folder, or [] when mods_dir is not
    set, the eboot could not be read, or nothing in there is enabled."""
    if not mods_dir or not eboot:
        return []
    try:
        segments = mod_patches.eboot_segments(eboot)
        app_version = mod_patches.game_app_version(game_dir)
        found = mod_patches.external_patches(mods_dir, app_version, TITLE_IDS)
        selected = mod_patches.external_selection(found, mods_config)
        return mod_patches.compile_external(selected, segments)
    except (OSError, ValueError, struct.error) as error:
        lines.append(f'Mods: {error}: not applied')
        return []


def prepare(game_dir, out_dir, mode, mods_dir=None, mods_config=None, resolution=None,
            skip_logos=False, menu_confirm='cross', render_resolution=None, tall_ui=False,
            wide_hint=False):
    """Writes out/patches.bin for the mode plus any enabled mod; returns (applied mode, lines).
    Any problem with the frame rate patches (other eboot build, unexpected bytes) falls back to
    30 FPS without them; a mod problem only drops that mod, never the frame rate patches."""
    mode = normalize_mode(mode)
    lines = []
    if mode not in MODES:
        lines.append(f'Frame rate: unknown TLG_FPS={mode!r}; using 30')
        mode = '30'
    fps_writes = []
    eboot = None
    # TLG_FPS_PATCHES="a,b" (measurements): these patches instead of the mode's own.
    names = [n for n in os.environ.get('TLG_FPS_PATCHES', '').split(',') if n in PATCHES] or MODES[mode]
    if names:
        try:
            eboot = (Path(game_dir) / 'eboot.bin').read_bytes()
        except OSError as error:
            eboot = b''
            lines.append(f'Frame rate: cannot read eboot.bin ({error})')
        digest = hashlib.sha256(eboot).hexdigest()
        if eboot[:4] == SELF_MAGIC:
            # A SELF dump (#40) wraps the ELF at other file offsets: check and patch the ELF
            # inside (the image prepare.py hands the loader).
            try:
                from prepare import parse_self
                eboot = bytes(parse_self(eboot)[0])
                lines.append(f'Frame rate: eboot.bin is a SELF ({digest[:16]}…), checking the ELF inside')
            except ValueError as error:
                eboot = b''
                lines.append(f'Frame rate: cannot read the SELF eboot.bin ({error})')
        if eboot[:4] != b'ELF':
            lines.append(f'Frame rate: eboot.bin ({digest[:16]}…) is not a game executable: '
                         f'{mode} FPS patches not applied, 30 FPS')
            mode = '30'
        else:
            # The expected bytes are the check (any region or dump tool of 1.03 passes, #87).
            try:
                fps_writes = mode_writes(eboot, names)
                lines.append(f'Frame rate: eboot.bin ({digest[:16]}…) has the 1.03 code the patches expect')
            except ValueError as error:
                lines.append(f'Frame rate: eboot.bin ({digest[:16]}…) is not the 1.03 game code ({error}): '
                             f'{mode} FPS patches not applied, 30 FPS')
                mode, fps_writes = '30', []
    for _, data, what in fps_writes:
        lines.append(f'Frame rate patch {what} ({data.hex()})')
    mod_writes = []
    if mods_dir:
        mod_writes = compile_mods(game_dir, eboot or read_eboot_elf(game_dir), mods_dir, mods_config, lines)
        for _, data, what in mod_writes:
            lines.append(f'Mod {what} ({data.hex()})')
    res_writes = []
    size = parse_resolution(os.environ.get('TLG_RESOLUTION') or resolution)
    render = parse_render_resolution(os.environ.get('TLG_RENDER_RESOLUTION') or render_resolution)
    if render and not size:
        size = (1920, 1080)
    if render and render == size:
        render = None
    supersampling = False
    if render and (render[0] > size[0]) != (render[1] > size[1]):
        lines.append(f'Resolution: render {render[0]}x{render[1]} must be smaller or larger than '
                     'the output on both sides: ignored')
        render = None
    elif render and render[0] > size[0]:
        # Supersampling: the engine's PS_Upscale pass shrinks the larger render into the output.
        supersampling = True
        lines.append(f'Resolution: render {render[0]}x{render[1]} larger than output (supersampling)')
    if size:
        try:
            res_writes = resolution_writes(read_eboot_elf(game_dir), size, render, tall_ui, wide_hint, lines)
        except ValueError as error:
            lines.append(f'Resolution: {error}: not applied, 1920x1080')
            render, supersampling = None, False
        for _, data, what in res_writes:
            lines.append(f'Resolution patch {what} ({data.hex()})')
        if res_writes and render:
            # The launcher reads this line: TLG_RENDER_RESOLUTION for the renderer.
            lines.append(f'Resolution patch render size: {render[0]}x{render[1]}')
    logo = []
    if skip_logos or os.environ.get('TLG_SKIP_LOGOS') == '1':
        try:
            logo = logo_writes(read_eboot_elf(game_dir))
        except ValueError as error:
            lines.append(f'Skip logos: {error}: not applied')
        for _, data, what in logo:
            lines.append(f'Patch {what} ({data.hex()})')
    heap = []
    try:
        # Supersampling renders a frame too large for the 4 GiB heap: the experimental
        # above-4-GiB heap comes only with it.
        heap = garlic_writes(read_eboot_elf(game_dir), above_4g=supersampling)
    except (OSError, ValueError) as error:
        lines.append(f'GPU heap: {error}: not applied, 2816 MB')
    for _, data, what in heap:
        lines.append(f'Patch {what} ({data.hex()})')
    menu = []
    if menu_confirm != 'cross':
        try:
            menu = menu_writes(read_eboot_elf(game_dir), menu_confirm)
            lines.append('Menu buttons: Circle confirms, Cross goes back (gameplay unchanged)')
        except ValueError as error:
            lines.append(f'Menu buttons: {error}; game-menu patch not applied')
    # External mods must not silently overwrite the selected menu policy.
    if any(a < b + len(other) and b < a + len(data)
           for a, data, _ in menu for b, other, _ in mod_writes):
        lines.append('Mods: overlap with menu-button conversion; external mods not applied')
        mod_writes = []
    writes = fps_writes + menu + mod_writes + res_writes + logo + heap
    write_patch_file(Path(out_dir) / 'patches.bin', writes)
    lines.append(f'Frame rate: {mode} FPS mode, {len(writes)} patch writes')
    return mode, lines


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('game_dir')
    p.add_argument('--out', type=Path, required=True)
    p.add_argument('--mode', default='30', help='30, 60 or unlocked')
    p.add_argument('--mods-dir', help='folder of shadPS4/GoldHEN cheat XML files')
    p.add_argument('--mods-config', help='mods.json: {"enabled": [...], "disabled": [...]}')
    p.add_argument('--resolution', help='WxH, e.g. 3440x1440 (default 1920x1080)')
    p.add_argument('--render-resolution',
                   help='WxH the engine renders at: smaller than --resolution = upscaling '
                        '(DLSS/FSR replace the engine pass), larger = supersampling (experimental, '
                        'GPU heap above 4 GiB)')
    p.add_argument('--skip-logos', action='store_true', help='skip the boot logos')
    p.add_argument('--menu-confirm', choices=('cross', 'circle'), default='cross',
                   help='menu confirm button; Circle game-menu patch requires verified EU 01.03')
    p.add_argument('--tall-ui', action='store_true',
                   help='frames taller than 16:9: a UI canvas of the frame shape (the engine-to-Vulkan backend)')
    p.add_argument('--hint-edge', action='store_true',
                   help='frames wider than 16:9: hint boxes anchored to the right edge (the engine-to-Vulkan backend)')
    a = p.parse_args()
    _, lines = prepare(a.game_dir, a.out, a.mode, a.mods_dir, a.mods_config, a.resolution,
                       a.skip_logos, a.menu_confirm, a.render_resolution, a.tall_ui, a.hint_edge)
    print('\n'.join(lines))


if __name__ == '__main__':
    sys.exit(main())
