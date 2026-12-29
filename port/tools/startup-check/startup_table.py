"""The settings a start-up test covers, as data: one numbered line per setting or combination.

A line: n, text, how ('auto': startup_check.py runs it; 'static': checked without the game; 'owner': a person has to do it),
short (in the short set), why (static and owner: the reason; auto: what the run leaves out), runs (auto: one start of the
game each) and static (the check's name).

A run: ini (tlg.ini on top of startup_game.BASE_INI), settings (launcher settings on top of BASE_SETTINGS), env, scene, data
('shared' caches, 'empty': a new user folder, 'last empty': the folder the line before left), title_s, steady_s, want (checks at
the end of the standing still) and steps (live changes, each with its own want).

want: picture (fields of the Picture line), lines / not_lines (texts of the log; for a step only the lines after it), counters
([path, op, value] in the debug server's /stats and /native), fps (a cap the middle second must keep within 2%).

Every run shows its picture at this PC's own size (startup_game.native_size) and, unless it has a Quality row pick, renders at it
(sizes()). The lines about another output size are held back by startup_check.py unless --other-sizes.

known_faults: [{check, detail, text}] of a run: this check fails today in the untouched base, with this text in its detail."""

from startup_game import native_size

W, H = (int(n) for n in native_size().split('x'))
GARDEN = ('s04_FirstAntenna', '_090_GardenTerrace_001')
TAIL_PINCH = ('s14_CondorClash', '_030_BeforeTailPinch')
QUALITY = {0: 1.0, 1: 1.5, 2: 1.7, 3: 2.0, 4: 3.0}
QUALITY_NAMES = {0: 'Native AA', 1: 'Quality', 2: 'Balanced', 3: 'Performance', 4: 'Ultra Performance'}
HDR_ENV = {'TLG_VKB_HDR_TEST': '1'}
HDR_LEAVES_OUT = ('TLG_VKB_HDR_TEST=1 runs the whole HDR path of the game and the engine, but the screen itself stays SDR: '
                  'the switch of the real screen to HDR10 and the look on it are not proven')


def size(w, h, preset=0):
    """The render size of a Quality row pick, as the launcher works it out (tlg_run.render_resolution)."""
    scale = QUALITY[preset]
    return f'{int(w / scale / 2 + 0.5) * 2}x{int(h / scale / 2 + 0.5) * 2}' if preset else f'{w}x{h}'


def picture(upscaler, preset=0, fg='off', w=W, h=H):
    """What the Picture line must say; upscaler None: no anti-aliasing at all."""
    return {'screen': f'{w}x{h}', 'render': size(w, h, preset), 'fg': fg, 'aa': 'off' if upscaler is None else f'{upscaler} {QUALITY_NAMES[preset]}'}


def up(names, preset, w=W, h=H):
    """The log text of an upscaler (a regular expression for its name) that really enlarges."""
    return rf'vkb aa: {names}.* upscale {size(w, h, preset)} -> {w}x{h}'


DLSS = r'DL(?:SS|AA)'       # the log uses both names when DLSS upscales
UPSCALE_SOUND = [['upscale.unusable', '==', 0], ['upscale.enlarge_without_scene_frame', 'still', None], ['upscale.enlarge_aa_not_upscaling', 'still', None]]
UPSCALE_RUNS = [['upscale.now', '==', True], ['upscale.runs', 'grows', None], *UPSCALE_SOUND]
HDR_SOUND = [['upscale.inputs_dropped', '==', 0], ['hdr_ui_enlarge.refused_image', '==', 0], ['hdr_ui_enlarge.refused_format', '==', 0],
             ['hdr_ui_enlarge.refused_output_image', '==', 0], ['hdr_ui_enlarge.refused_output_size', '==', 0]]
HDR_LINE = r'vkb presenter: HDR10 output on'
FG_LINE = r'vkb frame generation: [1-9]\d* generated'
NO_FG = [r'vkb frame generation: [1-9]\d* generated']


def aa_ini(upscaler, preset=0, **more):
    return {'upscaler': upscaler, 'dlaa': '0' if upscaler == 'off' else '1', 'preset': str(preset), **more}


OFF = {'upscaler': 'off', 'dlaa': '0', 'game_smaa': '0', 'smaa': '0'}

# In-game menu > Extras > eye colours has no tlg.ini key. This is what its row runs (app/tlg_lua.cpp EyeLua + EyeColour).
EYES = """local function L(s) local g = (loadstring or load)('--TLGLOG ' .. tostring(s)) if g then g() end end
local ok, e = pcall(function()
  local c = Ai2.Utils.GetAIProps('Condor').currentInfo.ai2Ext.eyeControl
  local function Col(t) local v = {} for x in tostring(t):gmatch('%S+') do v[#v + 1] = tonumber(x) end return {A = v[4], I = v[5]} end
  for _, n in ipairs({'defaultColor', 'exciteColor', 'lightColor', 'pulseColor', 'barrelColor', 'tapetumColor', 'chargeColor', 'manipulatedColor'}) do
    local found, s = pcall(function() return c[n] end)
    if found and s then
      for _, k in ipairs({'pointLightColor', 'spotLightColor'}) do local o = Col(s[k]) s[k] = {R, G, B, o.A, o.I} end
      s.eyeiris = {R, G, B, 255, 30} s.tapetum = {R, G, B, 255, 0.8}
    end
  end
  L('startup-check eyes R G B')
end)
if not ok then L('error: startup-check eyes ' .. tostring(e)) end
"""


def eyes(r, g, b):
    import re
    values = {'R': r, 'G': g, 'B': b}
    return re.sub(r'\b[RGB]\b', lambda m: str(values[m[0]]), EYES)


def trico_size(scale):
    """Extras > Trico's size (tlg_lua.cpp Size)."""
    return ("local ok, e = pcall(function() OBJ.Condor.scale = '%.3f %.3f %.3f 1' end)\n"
            "local g = (loadstring or load)('--TLGLOG ' .. (ok and 'startup-check size %.2f' or 'error: startup-check size'))\n"
            "if g then g() end\n") % (scale, scale, scale, scale)


def run(ini=None, want=None, steps=(), **more):
    return {'ini': ini or {}, 'want': want or {}, 'steps': list(steps), **more}


def upscales(run_):
    """The run renders below the output size (a Quality row pick): the exception to 'tests on this PC run with DLAA'."""
    return run_.get('preset') == 'deck' or run_['ini'].get('preset', '0') != '0'


def sizes(run_):
    """(on-screen size, render size) every Picture line of the run must show."""
    if run_.get('preset') == 'deck':
        return '1280x800', size(1280, 800, 1)
    w, h = (int(n) for n in run_.get('settings', {}).get('resolution', f'{W}x{H}').split('x'))
    return f'{w}x{h}', size(w, h, int(run_['ini'].get('preset', '0')))


def other_size(run_):
    return sizes(run_)[0] != f'{W}x{H}'


def step(name, want=None, wait=10, **do):
    """do: ini, lua or jump (a point)."""
    return {'name': name, 'want': want or {}, 'wait': wait, **do}


def auto(n, text, *runs, short=False, why=''):
    return {'n': n, 'text': text, 'how': 'auto', 'short': short, 'runs': list(runs), 'why': why}


def hdr(ini, want, **more):
    """An HDR run: the test switch, hdr=1 and the HDR checks on top."""
    want = {**want, 'lines': [HDR_LINE, *want.get('lines', [])], 'counters': [*HDR_SOUND, *want.get('counters', [])]}
    return run({**ini, 'hdr': '1'}, want, env=HDR_ENV, **more)


def aa(n, text, upscaler, preset, line, short=False):
    return auto(n, text, run(aa_ini(upscaler, preset),
                             {'picture': picture(upscaler, preset), 'lines': [line], 'fps': 60,
                              'counters': [['aa.failed', '==', 0], *(UPSCALE_RUNS if preset else [])]}), short=short)


def live_aa(name, upscaler, line):
    """One stop of the live tour at the native size (the Quality row needs a restart)."""
    return step(name, {'picture': picture(upscaler), 'lines': [line] if line else []}, wait=8, ini=aa_ini(upscaler, game_smaa='0'))


TOUR = [live_aa('FSR 4', 'fsr4', r'vkb aa: .*FSR 4'), live_aa('FSR 3.1', 'fsr3', r'vkb aa: .*FSR 3\.1'), live_aa('XeSS', 'xess', r'vkb aa: .*XeSS'),
        live_aa('TAA', 'taa', r'vkb aa: .*TAA'),
        step("the game's own AA", {}, wait=8, ini={**OFF, 'game_smaa': '1'}),
        step('SMAA (ours)', {}, wait=8, ini={**OFF, 'smaa': '1'}),
        step('off', {'picture': picture(None)}, wait=8, ini=OFF),
        live_aa('DLSS', 'dlss', r'vkb aa: .*DLAA|vkb aa: .*DLSS')]


def output(n, text, w, h, short=False, why='', want=None, **ini):
    return auto(n, text, run({**aa_ini('dlss'), **ini}, {'picture': picture('dlss', 0, w=w, h=h), **(want or {})},
                             settings={'resolution': f'{w}x{h}'}), short=short, why=why)


def shadow(size_):
    return [['shadow_map.size', '==', size_], ['shadow_map.stored_shadow_not_2048', '==', 0]]


EFFECTS = ('bloom', 'dof', 'motion_blur', 'vignette_add', 'ssao', 'ssr', 'game_sharpen', 'fog_distance', 'haze_fringe')
PACK_ON = r'vkb: texture pack .*: [1-9]\d* entries'
CLASSIC_ONLY = {'renderer': 'default', 'readback_batch': '4', 'texture_cleanup': '1', 'keep_gpu_textures': '1', 'arena_release': '1',
                'gc_live_budget': '1', 'deferred_readback': '1', 'stale_readback': '1'}
UNLOCKED = {'frame_rate': 'unlocked'}

LINES = [
    # A. Anti-aliasing and upscaling (60 FPS cap, HDR off; every run is at this PC's native size)
    aa(1, 'DLSS, native', 'dlss', 0, r'vkb aa: .*DLAA'),
    aa(2, 'DLSS, Quality', 'dlss', 1, up(DLSS, 1), short=True),
    aa(3, 'DLSS, Ultra Performance', 'dlss', 4, up(DLSS, 4)),
    aa(4, 'FSR 4, native', 'fsr4', 0, r'vkb aa: FSR 4 .*native'),
    aa(5, 'FSR 4, Quality', 'fsr4', 1, up('FSR 4', 1), short=True),
    aa(6, 'FSR 3.1, native', 'fsr3', 0, r'vkb aa: FSR 3\.1 native AA'),
    aa(7, 'FSR 3.1, Quality', 'fsr3', 1, up(r'FSR 3\.1', 1), short=True),
    aa(8, 'XeSS, native', 'xess', 0, r'vkb aa: XeSS'),
    aa(9, 'XeSS, Quality', 'xess', 1, up('XeSS', 1), short=True),
    aa(10, 'TAA', 'taa', 0, r'vkb aa: .*TAA'),
    auto(11, 'SMAA (ours)', run({**OFF, 'smaa': '1'}, {'fps': 60}), why='no log line names SMAA: only that the game runs, and the picture'),
    auto(12, "The game's own AA", run({**OFF, 'game_smaa': '1'}, {'counters': [['game_smaa.drawn', 'grows', None]], 'fps': 60})),
    auto(13, 'AA off, full size', run(OFF, {'picture': picture(None), 'counters': [['game_smaa.drawn', 'still', None], ['game_smaa.cleared_row_off', 'grows', None]],
                                            'fps': 60})),
    auto(14, 'AA off, render size below output', run({**OFF, 'preset': '1'}, {'picture': picture('off', 1), 'fps': 60})),
    auto(15, 'Live switch through all of them, HDR off', run(aa_ini('dlss'), {'picture': picture('dlss')}, TOUR),
         why='native size only: the Quality row needs a restart'),
    auto(16, 'Live switch through all of them, HDR on (R14)',
         hdr(aa_ini('dlss'), {'picture': picture('dlss')}, steps=TOUR), why=HDR_LEAVES_OUT),
    # B. Frame generation (unlocked)
    auto(17, 'DLSS frame generation + DLSS Quality',
         run(aa_ini('dlss', 1, frame_generation='1'),
             {'picture': picture('dlss', 1, 'DLSS'), 'counters': UPSCALE_RUNS,
              'lines': [up(DLSS, 1), FG_LINE, rf'vkb frame generation \(DLSS\): {W}x{H} ']}, settings=UNLOCKED), short=True),
    auto(18, 'DLSS frame generation + AA off (R47)',
         run({**OFF, 'frame_generation': '1'}, {'picture': picture(None, 0, 'DLSS'), 'lines': [FG_LINE]}, settings=UNLOCKED)),
    auto(19, 'FSR frame generation + FSR 3.1 native',
         run(aa_ini('fsr3', frame_generation='2'), {'picture': picture('fsr3', 0, 'FSR 3.1'), 'lines': [FG_LINE]}, settings=UNLOCKED)),
    auto(20, 'FSR frame generation + FSR 3.1 Quality (R48)',
         run(aa_ini('fsr3', 1, frame_generation='2'),
             {'picture': picture('fsr3', 1, 'FSR 3.1'), 'counters': UPSCALE_RUNS,
              'lines': [up(r'FSR 3\.1', 1), FG_LINE, rf'vkb frame generation \(FSR, portable API\): {W}x{H}']},
             settings=UNLOCKED), short=True),
    auto(21, 'Frame generation asked for at 30 FPS: must stay off',
         run(aa_ini('dlss', frame_generation='1'), {'picture': picture('dlss'), 'not_lines': NO_FG, 'fps': 30}, settings={'frame_rate': '30'})),
    auto(22, 'Frame generation switched on and off live',
         run(aa_ini('dlss'), {'picture': picture('dlss'), 'not_lines': NO_FG}, [
             step('DLSS on', {'picture': picture('dlss', 0, 'DLSS'), 'lines': [FG_LINE]}, ini={'frame_generation': '1'}),
             step('off', {'picture': picture('dlss')}, ini={'frame_generation': '0'})], settings=UNLOCKED)),
    auto(23, 'DLSS frame generation + HDR; then FSR frame generation + HDR',
         hdr(aa_ini('dlss', frame_generation='1'), {'picture': picture('dlss', 0, 'DLSS'), 'lines': [FG_LINE]}, settings=UNLOCKED),
         hdr(aa_ini('fsr3', frame_generation='2'), {'picture': picture('fsr3', 0, 'FSR 3.1'), 'lines': [FG_LINE]}, settings=UNLOCKED), why=HDR_LEAVES_OUT),
    # C. HDR
    auto(24, 'HDR + DLSS native', hdr(aa_ini('dlss'), {'picture': picture('dlss')}), why=HDR_LEAVES_OUT),
    auto(25, 'HDR + DLSS Quality (R18)',
         hdr(aa_ini('dlss', 1), {'picture': picture('dlss', 1), 'counters': [*UPSCALE_RUNS, ['upscale.hdr_runs', '>', 0], ['upscale.hdr_unusable', '==', 0]],
                                 'lines': [r'vkb aa: .*DLSS.*HDR scene result|vkb aa: HDR output: .*upscales the HDR scene result']}),
         short=True, why=HDR_LEAVES_OUT),
    auto(26, 'HDR + AA off + render size below output (R17)',
         hdr({**OFF, 'preset': '1'}, {'picture': picture('off', 1), 'counters': [['hdr_ui_enlarge.interface_frames_used', '>', 0]]}),
         short=True, why=HDR_LEAVES_OUT),
    {'n': 27, 'text': 'HDR photo: two files', 'how': 'owner', 'short': False,
     'why': "photo mode is opened and shot by key or pad combo, read from the window's own input; a sent key would be a blind press"},
    # D. Resolution and window
    auto(28, '1280x800 (16:10) with the Steam Deck preset values',
         run({}, {'picture': picture('fsr4', 1, w=1280, h=800), 'fps': 30, 'counters': shadow(1024)}, preset='deck'),
         why="the preset's values on this PC; nothing about the Deck itself"),
    output(29, '1920x1080', 1920, 1080),
    output(30, '1920x1200 (16:10, R37)', 1920, 1200, short=True, why='the height of the hint box (R37) is for the eye: the Garden shows none'),
    output(31, '3840x2160', 3840, 2160, why='this screen is 3840x1600: the picture is scaled down to fit it'),
    output(32, '3840x1600 (21:9)', 3840, 1600, short=True),
    output(33, '5120x1440 (32:9, experimental: must start, picture not judged)', 5120, 1440),
    {'n': 34, 'text': 'Full screen to window and back (F11), and a live Resolution change', 'how': 'owner', 'short': False,
     'why': 'F11 is a real key press in the game window, and the Resolution row applies through the in-game menu'},
    # E. Frame rate
    auto(35, 'Locked 30', run({}, {'fps': 30}, settings={'frame_rate': '30'})),
    auto(36, '60', run({}, {'fps': 60}, settings={'frame_rate': '60'})),
    auto(37, 'Unlocked, cap 90', run({'fps_limit': '90'}, {'fps': 90}, settings=UNLOCKED)),
    auto(38, 'Unlocked, cap 120', run({'fps_limit': '120'}, {'fps': 120}, settings=UNLOCKED), short=True),
    auto(39, 'Unlocked, cap 240 and Unlimited', run({'fps_limit': '240'}, {}, [step('Unlimited', ini={'fps_limit': '0'})], settings=UNLOCKED),
         why='the FPS is reported, not judged: this PC may not reach 240'),
    # F. Shadows
    auto(40, 'Shadows Low 1024, Garden and s14 before the tail pinch',
         run({'shadow_scale': '0'}, {'counters': [*shadow(1024), ['shadow_map.stored_shadow_redraws', '==', 2]]}, [
             step('s14 before the tail pinch', {'counters': shadow(1024)}, jump=TAIL_PINCH)])),
    auto(41, 'Shadows High 4096, same places',
         run({'shadow_scale': '2'}, {'counters': shadow(4096)}, [step('s14 before the tail pinch', {'counters': shadow(4096)}, jump=TAIL_PINCH)])),
    auto(42, 'Shadows live Medium to High to Low (R1, R25)',
         run({'shadow_scale': '1'}, {'counters': [*shadow(2048), ['shadow_map.stored_shadow_redraws', '==', 0]]}, [
             step('High', {'counters': shadow(4096)}, ini={'shadow_scale': '2'}),
             step('Low', {'counters': shadow(1024)}, ini={'shadow_scale': '0'})]), short=True),
    auto(43, 'Lite shadows + shadow timing',
         run({'shadow_lite': '1', 'shadow_stagger': '1'}, {'counters': shadow(2048)}),
         why='no log line names the two settings: the run and the picture only'),
    auto(44, 'Old tlg.ini with 8192: loads as High', run({'shadow_scale': '4'}, {'counters': shadow(4096)})),
    # G. Textures and icons
    auto(45, 'Texture pack on, then off and on live (R41)',
         run({'texture_pack': 'first'}, {'lines': [PACK_ON, r'vkb: texture pack: [1-9]\d* lookups swapped'],
                                         'counters': [['texture_pack.entries', '>', 0], ['texture_pack.images_resident', '>', 0]]}, [
             step('off', {'lines': [r'vkb: texture pack off'], 'counters': [['texture_pack.entries', '==', 0]]}, ini={'texture_pack': 'off'}),
             step('on again', {'lines': [PACK_ON], 'counters': [['texture_pack.entries', '>', 0], ['texture_pack.images_resident', '>', 0]]},
                  ini={'texture_pack': 'first'}, wait=15)]), short=True),
    auto(46, 'Xbox icons (R24)', run({'button_icons': 'xbox'}, {'counters': [['xbox_pad.load_failed', '==', 0], ['xbox_pad.refused_lookups', '==', 0]]}),
         why='the controller picture itself is on the Controls screen, which the run does not open'),
    auto(47, 'Keyboard icons, then live to PlayStation icons (R21)',
         run({'button_icons': 'keyboard'}, {'counters': [['xbox_pad.load_failed', '==', 0], ['xbox_pad.refused_lookups', '==', 0]]}, [
             step('PlayStation', {'counters': [['xbox_pad.load_failed', '==', 0]]}, ini={'button_icons': 'playstation'})]), short=True),
    auto(48, 'LOD bias and anisotropic at both ends',
         run({'lod_bias': '-12', 'aniso': '16'}, {}, [step('the other end', ini={'lod_bias': '4', 'aniso': '0'})]), why='the sharpness is for the eye'),
    # H. Extras
    auto(49, 'ICO horns', run({'mod_horns': '1'}), why='the look is for the eye'),
    auto(50, 'Foxtail toy', run({'mod_foxtail': '1'}), why='the look is for the eye'),
    auto(51, "Boy's look + tattoos full and glowing", run({'boy_look': '1', 'boy_tattoos': '4'}, {'lines': [r'Lua: fun boy look', r'Lua: fun tattoos: full, glowing']})),
    auto(52, 'Drool + helmet + coat 500% + coloured eyes',
         run({'trico_drool': '2', 'trico_helmet': '1', 'trico_fur': '500'}, {}, [
             step('green eyes', {'lines': [r'Lua: startup-check eyes 0 255 0']}, lua=eyes(0, 255, 0))]), short=True,
         why="the eye colours have no tlg.ini key: the run sends the menu row's own Lua, so the row itself is not tested"),
    {'n': 53, 'text': '8 extra Tricos, then removed', 'how': 'owner', 'short': False,
     'why': 'only the in-game menu row can do it; its Lua is built inside app/tlg_lua.cpp, a copy here would test the copy'},
    auto(54, 'Trico 0.5x and 2x', run({}, {}, [step('0.5x', {'lines': [r'startup-check size 0\.50']}, lua=trico_size(0.5)),
                                               step('2x', {'lines': [r'startup-check size 2\.00']}, lua=trico_size(2.0))]),
         why="the menu row's own Lua is sent, the row itself is not tested"),
    auto(55, 'Tree shade Off, Medium, Extreme, live', run({'leaf_ao': '0'}, {}, [step('Medium', ini={'leaf_ao': '2'}), step('Extreme', ini={'leaf_ao': '4'})]),
         why='the shade is for the eye'),
    auto(56, 'Trust meter + trophy pop-up + F10 stats, once with HDR',
         run({'trust_meter': '1', 'trophy_popup': '1'}, steady_s=30, settings={'show_fps': True}, env={'TLG_TROPHY_TEST': 'next'}),
         hdr({'trust_meter': '1', 'trophy_popup': '1'}, {}, steady_s=30, settings={'show_fps': True}),
         why='the F10 key itself is not pressed: show_fps switches the same overlay on. ' + HDR_LEAVES_OUT),
    auto(57, 'Effects all at 0, then all at maximum; field of view 50 and 110',
         run({**{k: '0' for k in EFFECTS}, 'fov': '50'}, {}, [step('maximum', ini={**{k: '400' for k in EFFECTS}, 'fov': '110'})]),
         why='the look is for the eye'),
    # I. Starting up
    auto(58, 'First start with empty shader cache, "Build shaders ahead" on',
         run({'shader_prebuild': '1'}, {'lines': [r'Shader prebuild \(new engine\): building the shader list in the background: [1-9]\d* entries']},
             data='empty', title_s=420), short=True),
    auto(59, 'Second start: nothing built while drawing (R60)',
         run({'shader_prebuild': '1'}, {'lines': [r'nothing to build|0 built']}, data='last empty'),
         why='needs the user folder line 58 just left: run them together'),
    auto(60, '"Build shaders ahead" off', run({'shader_prebuild': '0'}, {'not_lines': [r'building the shader list in the background']}, data='empty', title_s=420)),
    auto(61, 'Old tlg.ini with renderer=default and the Classic-only settings',
         run({**CLASSIC_ONLY, 'preset': '0'}, {'picture': picture('dlss')}), short=True),
    {'n': 62, 'text': 'Each supported disc version', 'how': 'static', 'short': False, 'static': 'discs',
     'why': 'one disc (CUSA03745) is at hand here: the list of accepted discs is compared, no other disc is started'},
    {'n': 63, 'text': 'Photo mode by key and by pad; every key from the README does what it says', 'how': 'owner', 'short': False,
     'why': 'real key presses and pad combos in the game window'},
    # Our own line: fsr411 was a test setting of older releases, the game loads it as FSR 4
    aa(64, 'tlg.ini with upscaler=fsr411 of an older release: the game draws with FSR 4', 'fsr411', 0, r'vkb aa: FSR 4 .*native'),
]

SHORT = (2, 5, 7, 9, 17, 20, 25, 26, 30, 32, 38, 42, 45, 47, 52, 58, 61)


def by_number():
    return {line['n']: line for line in LINES}
