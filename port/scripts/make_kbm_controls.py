#!/usr/bin/env python3
# SPDX-FileCopyrightText: Copyright 2026 TLG PC port
# SPDX-License-Identifier: GPL-2.0-or-later
"""Builds the keyboard and mouse Controls screen (issue #136): gpu/assets/pad_kbm_controls.dds,
and pad_kbm_controls_mirror.dds for after the boy got the mirror (more labels, more keys).

Options > Controls shows one 1920x1088 picture of the game (a panel, the pad, lines to the labels the
game writes itself). With "Button icons: Keyboard and mouse" (or Automatic after keyboard or mouse
use) the port shows this one instead (native_vkb_xbox_pad.cpp): the Xbox picture of make_xbox_pad.py with
the DEFAULT keys of src/runtime_pad.c next to the label words, and a note that these are the default
keys. With a PlayStation or Xbox pad in use the normal picture stays. It is drawn once here, not from
the player's own key map (the hints follow that one).

Run after a change of the Xbox drawing or the default keys (needs Pillow):
    python scripts/make_kbm_controls.py           writes both DDS files
    python scripts/make_kbm_controls.py --png x   also writes preview PNGs (x, x_mirror)
"""
import argparse
import sys
from pathlib import Path

from PIL import Image, ImageDraw, ImageFont

sys.path.insert(0, str(Path(__file__).resolve().parent))
import make_xbox_pad as xbox  # noqa: E402

FONT = xbox.ROOT / 'gpu' / 'third_party' / 'fonts' / 'DejaVuSans.ttf'
K = 4                                   # drawn this much larger, then scaled down
CAP_H, CAP_MIN, GAP = 40, 40, 4         # picture pixels
FILL, OUTLINE, INNER, WHITE = (14, 14, 14, 237), (235, 235, 235, 255), (92, 92, 92, 255), (255,) * 4
NOTE = 'Shows the default keys, not your own key map.'


def P(bx, by):
    """A point of the pad drawing in the Controls picture."""
    return xbox.C_OX + bx * xbox.C_SCALE, xbox.C_OY + by * xbox.C_SCALE


class Draw:
    def __init__(self, size):
        self.image = Image.new('RGBA', (size[0] * K, size[1] * K), (0, 0, 0, 0))
        self.d = ImageDraw.Draw(self.image)
        self.fonts = {}

    def font(self, size):
        if size not in self.fonts:
            self.fonts[size] = ImageFont.truetype(str(FONT), round(size * K))
        return self.fonts[size]

    def width(self, text, size):
        return self.font(size).getlength(text) / K

    def text(self, text, size, cx, cy, fill=WHITE, anchor='mm'):
        for dx in (0, 0.5):                 # a light bold look, as on the hint pictures
            self.d.text(((cx + dx) * K, cy * K), text, font=self.font(size), fill=fill, anchor=anchor)

    def cap(self, x, y, w, label, arrow=None):
        """A key cap with its top left at (x, y); arrow: 'up', 'left', 'down', 'right'."""
        h, k = CAP_H, K
        box = (x * k, y * k, (x + w) * k, (y + h) * k)
        self.d.rounded_rectangle(box, radius=7 * k, fill=FILL, outline=OUTLINE, width=round(1.6 * k))
        self.d.rounded_rectangle(((x + 3.5) * k, (y + 3.5) * k, (x + w - 3.5) * k, (y + h - 7) * k),
                                 radius=5 * k, outline=INNER, width=round(1.1 * k))
        size = 21 if len(label) <= 2 else 16
        tx, ty = x + w / 2, y + h / 2 - 1.5
        if arrow:
            dx, dy = {'up': (0, -1), 'left': (-1, 0), 'down': (0, 1), 'right': (1, 0)}[arrow]
            if dx:
                self.arrowhead(x + 8 if dx < 0 else x + w - 8, ty, dx, 0, 3.4)
                tx -= dx * 3.5
            else:
                self.arrowhead(tx, y + 8.5 if dy < 0 else y + h - 12, 0, dy, 3.4)
                ty += 5 if dy < 0 else -4
        self.text(label, size, tx, ty)

    def arrowhead(self, cx, cy, dx, dy, s):
        px, py = -dy, dx
        pts = [(cx + dx * s, cy + dy * s), (cx - dx * s + px * s, cy - dy * s + py * s),
               (cx - dx * s - px * s, cy - dy * s - py * s)]
        self.d.polygon([(a * K, b * K) for a, b in pts], fill=WHITE)

    def mouse(self, x, y, w, h, lit=None, arrows=False):
        k, split, mx = K, y + h * 0.4, x + w / 2
        self.d.rounded_rectangle((x * k, y * k, (x + w) * k, (y + h) * k), radius=w * 0.45 * k, fill=FILL)
        if lit == 'Mouse Left':
            self.d.rounded_rectangle(((x + 3) * k, (y + 3) * k, (mx - 1.5) * k, (split - 1.5) * k),
                                     radius=8 * k, fill=(200, 200, 200, 255))
        if lit == 'Mouse Right':
            self.d.rounded_rectangle(((mx + 1.5) * k, (y + 3) * k, (x + w - 3) * k, (split - 1.5) * k),
                                     radius=8 * k, fill=(200, 200, 200, 255))
        self.d.rounded_rectangle((x * k, y * k, (x + w) * k, (y + h) * k), radius=w * 0.45 * k,
                                 outline=OUTLINE, width=round(1.6 * k))
        self.d.line((mx * k, y * k, mx * k, split * k), fill=OUTLINE, width=round(1.6 * k))
        self.d.line(((x + 1) * k, split * k, (x + w - 1) * k, split * k), fill=OUTLINE, width=round(1.6 * k))
        wheel = (200, 200, 200, 255) if lit == 'Mouse Middle' else OUTLINE
        self.d.rounded_rectangle(((mx - 3) * k, (y + 7) * k, (mx + 3) * k, (y + 18) * k), radius=3 * k, fill=wheel)
        if arrows:
            cy = y + h / 2 + 2
            self.arrowhead(x - 8, cy, -1, 0, 5)
            self.arrowhead(x + w + 8, cy, 1, 0, 5)
            self.arrowhead(mx, y - 8, 0, -1, 5)
            self.arrowhead(mx, y + h + 8, 0, 1, 5)

    def keys(self, cx, cy, keys):
        """Key caps (and mouse buttons) side by side, centred on (cx, cy), '/' between them."""
        parts = []
        for i, key in enumerate(keys):
            if i:
                parts.append(('/', 18))
            parts.append((key, 30 if key.startswith('Mouse') else max(CAP_MIN, self.width(key, 16) + 18)))
        x = cx - (sum(w for _, w in parts) + 3 * (len(parts) - 1)) / 2
        for key, w in parts:
            if key == '/':
                self.text('/', 22, x + w / 2, cy)
            elif key.startswith('Mouse'):
                self.mouse(x, cy - 22, w, 44, key)
            else:
                self.cap(x, cy - CAP_H / 2, w, key)
            x += w + 3

    def cluster(self, cx, cy, up, left, down, right):
        kw = max([CAP_MIN] + [self.width(k, 16) + 18 for k in (up, left, down, right)])
        x0, y0 = cx - (kw * 3 + GAP * 2) / 2, cy - (CAP_H * 2 + GAP) / 2
        self.cap(x0 + kw + GAP, y0, kw, up, 'up')
        y1 = y0 + CAP_H + GAP
        self.cap(x0, y1, kw, left, 'left')
        self.cap(x0 + kw + GAP, y1, kw, down, 'down')
        self.cap(x0 + 2 * (kw + GAP), y1, kw, right, 'right')

    def done(self):
        return self.image.resize((self.image.width // K, self.image.height // K), Image.BOX)


# The game writes more labels as the story goes on (Call Trico, Pet Trico, Brandish Mirror, Contemplate;
# Pick Up/Grab then has two lines below it), so no key may sit above or under a label on the right.
# Those keys stand in one column at the panel's right edge, each level with its label (Shift with the
# middle of the three);
# the move keys stay below Contemplate.
# Only for the --png preview: where the game writes its labels (text, x, y, anchor), late in the story.
LABELS = [('Pause', 588, 177, 'rm'), ('Call Trico', 793, 177, 'lm'), ('Jump', 852, 258, 'lm'),
          ('Pick Up/Grab', 838, 316, 'lm'), ('Pet Trico', 838, 350, 'lm'), ('Brandish Mirror', 838, 385, 'lm'),
          ('Crouch', 855, 462, 'lm'), ('Tackle/Throw', 785, 518, 'lm'), ('Move', 455, 563, 'mm'),
          ('Contemplate (Hold)', 455, 598, 'mm'), ('Move Camera', 695, 563, 'mm'),
          ('Equip/Unequip Mirror', 280, 292, 'rm'), ('Back', 153, 655, 'lm')]


def keys_width(d, keys):
    return sum((30 if k.startswith('Mouse') else max(CAP_MIN, d.width(k, 16) + 18)) for k in keys) \
        + (18 + 2 * 3) * (len(keys) - 1)              # the '/' and the gaps around it, as keys()


def render(labels=False, mirror=False):
    # The Xbox picture (pad untouched) with the DEFAULT keys (src/runtime_pad.c, tlg_run.py
    # DEFAULT_KEYS) next to the label words.
    base = xbox.render_controls(mirror)
    d = Draw(base.size)

    def left(x, y, keys):                # a row of keys that starts at x
        d.keys(x + keys_width(d, keys) / 2, y, keys)

    left(590 - keys_width(d, ['Enter']), 210, ['Enter'])  # under "Pause" (ends at 590)
    column = xbox.C_PANEL[2] - 18
    rows = [(258, ['Q', 'Mouse Left']), (348, ['Shift']), (462, ['Space']), (518, ['E', 'Mouse Middle'])]
    if mirror:
        rows.append((177, ['3', 'Mouse Right']))           # Call Trico
        keys = ['J', 'L']                                  # under "Equip/Unequip Mirror" (ends at 280)
        left(280 - keys_width(d, keys), 336, keys)
    for y, keys in rows:                                   # beside Jump, Pick Up/Grab, Crouch, Tackle/Throw
        left(column - keys_width(d, keys), y, keys)
    d.cluster(P(112, 88)[0], 660, 'W', 'A', 'S', 'D')      # under "Move" and "Contemplate (Hold)"
    d.mouse(695 - 15, 600, 30, 46, arrows=True)            # under "Move Camera"
    _, _, x1, y1 = xbox.C_PANEL
    d.text(NOTE, 19, x1 - 30, y1 - 30, fill=(200, 200, 200, 255), anchor='rm')
    if labels:
        for text, lx, ly, anchor in LABELS:
            d.text(text, 26, lx, ly, fill=(150, 150, 150, 255), anchor=anchor)
    out = base.copy()
    out.alpha_composite(d.done())
    # Grey only (the BC7 writer keeps one channel): the drawing is grey and white anyway.
    grey = out.convert('L')
    return Image.merge('RGBA', (grey, grey, grey, out.getchannel('A')))


def main():
    args = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    args.add_argument('--out', default=str(xbox.ROOT / 'gpu' / 'assets' / 'pad_kbm_controls.dds'))
    args.add_argument('--png', help='also write a preview PNG here')
    args.add_argument('--labels', action='store_true', help="preview: draw stand-ins for the game's labels")
    args = args.parse_args()
    for name, mirror in (('', False), ('_mirror', True)):
        image = render(mirror=mirror)
        if args.png:
            png = Path(args.png)
            (render(True, mirror) if args.labels else image).save(str(png.with_name(png.stem + name + '.png')))
        out = Path(args.out)
        out = out.with_name(out.stem + name + '.dds')
        out.write_bytes(xbox.dds(image))
        print(f'{out}: {out.stat().st_size} bytes, {image.width}x{image.height}')


if __name__ == '__main__':
    main()
