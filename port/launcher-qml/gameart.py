"""gameart.py: the launcher's pictures, taken from the player's own copy of the game (no game file ships with the launcher).

The title logos and the 65 engraved loading pictures sit in trico_boot.psarc as GNF textures. The first time a game folder is
set, they are read out once (logos first, then the pictures) into the launcher's folder (art/ next to settings.json); later starts
use those files. A different game (another archive size or date) is read again.

    python gameart.py <game folder> [out folder]     (by hand: reads everything and prints what it wrote)
"""
import json
import re
import struct
import sys
import zlib
from array import array
from pathlib import Path

from PIL import Image

ARCHIVE = "trico_boot.psarc"
LOGOS = {   # the title menu's logos, white on transparent, 1024x256 (boot_logo/boot_sequence_* are the full-screen SIE / Japan Studio cards)
    "title_en": "game/textures/ui/menu/title_logo_effect_en.gnf",
    "title_ja": "game/textures/ui/menu/title_logo_effect.gnf",
}
LOADING = re.compile(r"^game/textures/ui/loading/(loading_\d+)\.gnf$")
MASK = "game/textures/effects/holemask_op_cl.gnf"
INK = (43, 34, 56, 255)   # the engravings' ink (#2b2238)
VERSION = 3           # bump when the output changes: the art is then read again


# ---------------------------------------------------------------- PSARC
class Psarc:
    """Read-only PSARC archive: header, table of contents, zlib blocks; entry 0 is the list of names."""

    def __init__(self, file):
        self.f = file
        magic, _ver, _comp, toc_len, ent_size, count, self.block, _flags = struct.unpack(">4sI4sIIIII", file.read(32))
        if magic != b"PSAR":
            raise ValueError("not a PSARC archive")
        toc = file.read(toc_len - 32)
        self.entries = []
        for i in range(count):
            e = toc[i * ent_size:(i + 1) * ent_size]
            self.entries.append((struct.unpack(">I", e[16:20])[0], int.from_bytes(e[20:25], "big"), int.from_bytes(e[25:30], "big")))
        width = 2 if self.block <= 0x10000 else 3 if self.block <= 0x1000000 else 4
        sizes = toc[count * ent_size:]
        self.zsizes = [int.from_bytes(sizes[i:i + width], "big") for i in range(0, len(sizes) - width + 1, width)]
        names = self.read_index(0).decode("utf-8", "replace").split("\n")
        self.names = {name: i + 1 for i, name in enumerate(names) if name}

    def read_index(self, i):
        block, size, offset = self.entries[i]
        out = bytearray()
        self.f.seek(offset)
        while len(out) < size:
            z = self.zsizes[block]; block += 1
            raw = self.f.read(z if z else self.block)
            try:
                out += zlib.decompress(raw)
            except zlib.error:          # a block stored without compression
                out += raw
        return bytes(out[:size])

    def read(self, name):
        return self.read_index(self.names[name])


# ---------------------------------------------------------------- GNF textures
BC = {35: (1, 8), 37: (3, 16), 41: (7, 16)}    # data format -> (BCn number, bytes per 4x4 block)


def gnf_image(data):
    """First mip level of a 2D GNF texture as an RGBA image. Handles BC1, BC3, BC7 and RGBA8 in the PS4's usual 2D layout:
    8x8-element tiles in Morton order, rows of tiles one pitch wide."""
    if data[:4] != b"GNF ":
        raise ValueError("not a GNF texture")
    w = struct.unpack_from("<8I", data, 16)          # the T# descriptor words
    fmt = (w[1] >> 20) & 63
    width, height = (w[2] & 0x3fff) + 1, ((w[2] >> 14) & 0x3fff) + 1
    pitch = ((w[4] >> 13) & 0x3fff) + 1
    if fmt in BC:
        n, size = BC[fmt]
        ew, eh, epitch = (width + 3) // 4, (height + 3) // 4, (pitch + 3) // 4
    elif fmt == 10:
        size, ew, eh, epitch = 4, width, height, pitch
    else:
        raise ValueError(f"texture format {fmt} not handled")
    tiles_x = (epitch + 7) // 8
    morton = [[sum((((x >> b) & 1) << (2 * b)) | (((y >> b) & 1) << (2 * b + 1)) for b in range(3)) for x in range(8)]
              for y in range(8)]
    # element index inside the texture for every element of one output row, per row-in-tile; tiles add a fixed base
    row_in_tile = [[(x // 8) * 64 + morton[y][x % 8] for x in range(ew)] for y in range(8)]
    words = size // 4
    src = memoryview(data)[256:].cast("I")
    out = array("I")
    for y in range(eh):
        base = (y // 8) * tiles_x * 64
        for i in row_in_tile[y % 8]:
            s = (base + i) * words
            out.extend(src[s:s + words])
    raw = out.tobytes()
    if fmt in BC:
        return Image.frombytes("RGBA", (ew * 4, eh * 4), raw, "bcn", n).crop((0, 0, width, height))
    return Image.frombytes("RGBA", (width, height), raw)


# ---------------------------------------------------------------- reading the game
def _stamp(archive_path):
    st = archive_path.stat()
    return {"version": VERSION, "size": st.st_size, "mtime": int(st.st_mtime)}


def is_current(out_dir, archive_path):
    try:
        return json.loads((Path(out_dir) / "art.json").read_text(encoding="utf-8")).get("stamp") == _stamp(archive_path)
    except (OSError, ValueError):
        return False


def extract(archive_path, out_dir, progress=lambda done, total, name: None):
    """Writes <out_dir>/title_en.png, title_ja.png (with transparency) and loading/loading_NN.jpg; art.json lists them.
    progress(done, total, name) after each picture. Returns the art.json contents."""
    out_dir = Path(out_dir); (out_dir / "loading").mkdir(parents=True, exist_ok=True)
    with archive_path.open("rb") as file:
        archive = Psarc(file)
        pictures = sorted((match.group(1), name) for name in archive.names if (match := LOADING.match(name)))
        total = len(LOGOS) + len(pictures)
        done = 0
        logos = {}
        for key, name in LOGOS.items():      # the logos first: the launcher shows them at once
            if name in archive.names:
                logo = gnf_image(archive.read(name))
                logo = logo.crop(logo.getchannel("A").getbbox() or (0, 0, *logo.size))
                logo.save(out_dir / f"{key}.png", optimize=True)
                ink = Image.new("RGBA", logo.size, INK)          # the same shape in the engravings' ink, for the paper
                ink.putalpha(logo.getchannel("A"))
                ink.save(out_dir / f"{key}_ink.png", optimize=True)
                logos[key] = f"{key}.png"
            done += 1; progress(done, total, key)
        mask = ""
        if MASK in archive.names:       # the loading screen's vignette: one quarter, mirrored into the four corners
            quarter = gnf_image(archive.read(MASK))
            w, h = quarter.size
            full = Image.new("RGBA", (2 * w, 2 * h))
            full.paste(quarter, (0, 0)); full.paste(quarter.transpose(Image.FLIP_LEFT_RIGHT), (w, 0))
            full.paste(quarter.transpose(Image.FLIP_TOP_BOTTOM), (0, h)); full.paste(quarter.transpose(Image.ROTATE_180), (w, h))
            full.save(out_dir / "mask.png", optimize=True)
            mask = "mask.png"
        loading, paper = [], []
        for key, name in pictures:
            picture = gnf_image(archive.read(name)).convert("RGB")
            picture.save(out_dir / "loading" / f"{key}.jpg", quality=92)
            loading.append(f"loading/{key}.jpg")
            paper.append("#%02x%02x%02x" % picture.getpixel((0, 0)))   # the game fills around the picture with this
            done += 1; progress(done, total, key)
    info = {"stamp": _stamp(archive_path), "logos": logos, "mask": mask, "loading": loading, "paper": paper}
    (out_dir / "art.json").write_text(json.dumps(info, indent=1), encoding="utf-8")
    return info


if __name__ == "__main__":
    import time
    game = Path(sys.argv[1])
    target = Path(sys.argv[2]) if len(sys.argv) > 2 else Path("art-test")
    start = time.time()
    result = extract(game / ARCHIVE, target, lambda d, t, n: print(f"{d}/{t} {n} {time.time() - start:.1f}s", flush=True))
    print(len(result["loading"]), "pictures,", ", ".join(result["logos"]), "in", target)
