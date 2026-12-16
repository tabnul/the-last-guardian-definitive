"""The game's music for the launcher's Soundtrack page, read from the player's own game folder
(nothing of the game is shipped).

The music sits in game/sounds/bgm/ inside the trico_*.psarc archives: per stage a sound bank
(<bank>_sbuf.data: a 16-byte CDAT wrapper around Sony's SXDF header) and for most stages a stream
file (<bank>_stream.scs, SXDS) with the audio itself. Each WAVE entry of the bank is one piece of
music in ATRAC9, 4 or 6 channels at 48 kHz (the game mixes the layers live). The layout follows
vgmstream's SXD reader (src/meta/sndx.c, which names this game as one that keeps some audio in the
header file). The same piece often sits in several stage banks; it is listed once.

There are no track titles in the game. Some pieces have a working name in their bank
(bgm_tc_140_sleep_to_stand, M_AD_B02_A, ...), reached as NAME -> request (REQD) -> tone (TONE)
or sequence (SEQD) -> wave; readable() turns such a name into a title. The soldier fight music is
layers the game mixes live, shared by many fights: those pieces are marked 'fight' and counted
('layer'). The rest are played by number from the game code and keep their stage and number.
"""

import game_image
import hashlib
import json
import lzma
import os
from pathlib import Path
import re
import struct
import zlib

INDEX_VERSION = 4

# Bank code (bgm_st04_fa) -> a readable stage name. Only labels: the list itself always comes from
# the banks in the game folder, and a bank with an unknown code is listed under its code.
STAGES = {
    'op': 'Opening', 'tc': "Trico's Cave", 'ca': 'Canyon', 'fa': 'First Antenna', 'at': 'Attacked',
    'fb': 'Falling Bridge', 'al': 'Alone', 'lt': 'Large Tower', 'fb2': 'Falling Bridge 2', 'pi': 'The Pit',
    'cc': 'Column Corridor', 'tn': 'The Nest', 'ff': 'First Flight', 'ch': 'Condor Clash',
    'sf': 'Second Flight', 'sd': "Soldiers' Den", 'ed': 'Ending',
}


class Psarc:
    """One PSARC archive: its file names, and reads of a whole file or a byte range of one."""

    def __init__(self, path):
        self.file = path.open('rb')  # a Path, or game_image.EntryPath inside a .zar
        magic, _, _, self.comp, toc_len, entry_size, count, self.block, _ = struct.unpack(
            '>4sHH4sIIIII', self.file.read(32))
        if magic != b'PSAR':
            raise ValueError(f'{path}: not a PSARC archive')
        toc = self.file.read(toc_len - 32)
        self.entries = []
        for i in range(count):
            e = toc[i * entry_size:(i + 1) * entry_size]
            self.entries.append((struct.unpack('>I', e[16:20])[0], int.from_bytes(e[20:25], 'big'),
                                 int.from_bytes(e[25:30], 'big')))
        width = 2 if self.block <= 0x10000 else 3 if self.block <= 0x1000000 else 4
        rest = toc[count * entry_size:]
        self.blocks = [int.from_bytes(rest[i:i + width], 'big') for i in range(0, len(rest) - width + 1, width)]
        # The name list is entry 0; each name's entry is found by the MD5 of the upper-case name
        # (the update archives do not keep the entries in name order).
        md5 = {toc[i * entry_size:i * entry_size + 16]: i for i in range(count)}
        names = [n for n in re.split('[\n\0]', self._read(0, 0, None).decode('utf-8', 'replace')) if n]
        self.names = {}
        for n in names:
            index = md5.get(hashlib.md5(n.upper().encode()).digest())
            if index is not None:
                self.names[n.lower()] = index

    def close(self):
        self.file.close()

    def _read(self, entry, start, length):
        first, size, offset = self.entries[entry]
        end = size if length is None else min(size, start + length)
        skip = start // self.block
        pos = offset + sum(self.blocks[first + i] or self.block for i in range(skip))
        out = bytearray()
        got = skip * self.block
        self.file.seek(pos)
        while got < end:
            z = self.blocks[first + (got // self.block)]
            want = min(self.block, size - got)
            data = self.file.read(z or self.block)
            if not data:
                raise ValueError('archive entry runs past the end of the file')
            if z == 0 or z == want:
                out += data[:want]
            elif self.comp == b'zlib':
                out += zlib.decompress(data)
            else:
                out += lzma.LZMADecompressor(lzma.FORMAT_ALONE).decompress(data)
            got += want
        lead = start - skip * self.block
        return bytes(out[lead:lead + (end - start)])

    def read(self, name, start=0, length=None):
        return self._read(self.names[name], start, length)

    def size(self, name):
        return self.entries[self.names[name]][1]


def _archive_paths(game_dir):
    """Every trico_*.psarc of the game folder. Sorted by name, an update archive (trico_001p) comes
    right after the one it updates ('.' sorts before 'p'), so its files win."""
    try:
        return game_image.root_files(game_dir, 'trico_*.psarc')
    except (OSError, RuntimeError, ValueError):
        return []


def _open_archives(game_dir):
    """name -> (archive, its file name) for every bgm file; a later (update) archive wins."""
    found, opened = {}, []
    for path in _archive_paths(game_dir):
        try:
            archive = Psarc(path)
        except (OSError, ValueError, struct.error, zlib.error, lzma.LZMAError, IndexError):
            continue   # unreadable archive: the music in the others is still listed
        opened.append(archive)
        for n in archive.names:
            if n.startswith('game/sounds/bgm/'):
                found[n] = (archive, path.name)
    return found, opened


def _chunks(head, start):
    at = start
    while at + 8 <= len(head):
        tag, size = head[at:at + 4], struct.unpack_from('<I', head, at + 4)[0]
        yield tag, at + 8, size
        at += 8 + size


def _tone_programs(head, body):
    """TONE chunk: per program a list of splits (id, [(wave, key low, key high), ...])."""
    programs = []
    for p in range(struct.unpack_from('<I', head, body + 4)[0]):
        e = body + 8 + p * 16
        _, _, count, rel = struct.unpack_from('<IIII', head, e)
        splits = []
        for s in range(count):
            se = e + 12 + rel + s * 16
            _, split_id, _, _, regions, rel2 = struct.unpack_from('<IHHHHI', head, se)
            r0 = se + 12 + rel2
            splits.append((split_id, [struct.unpack_from('<4xIHH', head, r0 + 12 * r)
                                      for r in range(regions)]))
        programs.append(splits)
    return programs


def _sequence_keys(head, seqd):
    """SEQD chunk: per sequence the keys its notes play on program 0. A sequence is byte code;
    a note is 0xA4 and five values (each a length byte, then that many bytes read as decimal
    digits, 0x01 0x28 = 128): sequence, 0, program 128, key, 4096."""
    keys = []
    for i in range(struct.unpack_from('<I', head, seqd + 4)[0]):
        e = seqd + 8 + 4 * i + struct.unpack_from('<I', head, seqd + 8 + 4 * i)[0]
        length, rel = struct.unpack_from('<II', head, e + 12)
        code = head[e + 16 + rel:e + 16 + rel + length]
        found, o = set(), code.find(b'\xa4')
        while o >= 0:
            values, p = [], o + 1
            for _ in range(5):
                n = code[p] if p < len(code) else 99
                digits = code[p + 1:p + 1 + n].hex()
                if n > 4 or p + 1 + n > len(code) or (digits and not digits.isdigit()):
                    break
                values.append(int(digits) if digits else 0)
                p += 1 + n
            if len(values) == 5 and values[2] == 128:
                found.add(values[3])
            o = code.find(b'\xa4', o + 1)
        keys.append(found)
    return keys


def _request_waves(head, reqd, programs, sequences):
    """REQD chunk: request number -> (the waves it plays, 0 for a tone / 1 for a sequence). A tone
    request plays program 0 at key param + 32 (its extra tags do not change that: the staff roll
    request, with a tag 6, lands on the one 6-channel piece of the ending bank); a sequence request
    starts sequence param, whose notes play keys of program 0, often several waves mixed live."""
    found = {}
    if not programs:
        return found
    count = struct.unpack_from('<I', head, reqd + 4)[0]
    for i in range(count):
        e = reqd + 8 + 4 * i + struct.unpack_from('<I', head, reqd + 8 + 4 * i)[0]
        kind, param = struct.unpack_from('<II', head, e + 4)
        if kind == 0x40000002 and param < len(sequences):
            keys, how = sequences[param], 1
        elif kind == 0x40000001:
            keys, how = {param + 32}, 0
        else:
            continue
        hits = frozenset(w for _, regions in programs[0] for w, lo, hi in regions
                         for key in keys if lo <= key <= hi)
        if hits:
            found[i] = (hits, how)
    return found


def _bank_waves(head):
    """The pieces of one bank header: dicts with the stream details, wave number -> cue name
    (NAME gives a request number; REQD and TONE lead from there to the wave), and the waves a
    soldier fight plays."""
    cues, waves, chunks = {}, [], {}
    for tag, body, size in _chunks(head, 0x60):
        chunks[tag] = body
        if tag == b'NAME' and body + 8 <= len(head):
            for i in range(struct.unpack_from('<h', head, body + 4)[0]):
                e = body + 8 + i * 12
                if e + 12 > len(head):
                    break
                rel, _, cue = struct.unpack_from('<iII', head, e)
                end = head.find(b'\0', e + rel)
                if end > e + rel:
                    cues.setdefault(cue, head[e + rel:end].decode('ascii', 'replace'))
        elif tag == b'WAVE':
            count = struct.unpack_from('<i', head, body + 4)[0]
            for i in range(count):
                table = body + 8 + 4 * i
                e = table + struct.unpack_from('<i', head, table)[0]
                if e + 0x28 > len(head):
                    break
                flags, codec, channels = struct.unpack_from('<IBB', head, e)
                rate, = struct.unpack_from('<i', head, e + 8)
                samples, = struct.unpack_from('<i', head, e + 0x14)
                stream_size, stream_offset = struct.unpack_from('<II', head, e + 0x24 - 4)
                config = None
                for x in range(e + 0x28, min(body + size, len(head)) - 8, 4):
                    if struct.unpack_from('>I', head, x)[0] in (0x0A010000, 0x0A010600):
                        config = struct.unpack_from('<I', head, x + 4)[0]
                        break
                if codec != 0x42 or not config or rate <= 0 or samples <= 0:
                    continue   # only ATRAC9 music; nothing else is in the bgm banks
                external = bool(flags & 2)
                waves.append({'wave': i, 'channels': channels, 'rate': rate, 'samples': samples,
                              'size': stream_size, 'external': external, 'config': config,
                              'offset': stream_offset if external else e + 0x24 + stream_offset})
    names, fight = {}, set()
    if b'TONE' in chunks and b'REQD' in chunks:
        sequences = _sequence_keys(head, chunks[b'SEQD']) if b'SEQD' in chunks else []
        picks = _request_waves(head, chunks[b'REQD'], _tone_programs(head, chunks[b'TONE']),
                               sequences)
        # a direct pick names its wave before a sequence that starts on the same wave
        for request, (hits, _) in sorted(picks.items(), key=lambda p: p[1][1]):
            name = cues.get(request, '')
            # Soldier fight names (bgm_at_sld_01, sld03_Victorious_B_Loop) sit on layers that
            # several fights share and do not agree across banks: they only mark a fight layer.
            if re.search(r'(?:^|_)sld', name.lower()):
                fight |= hits
            elif len(name) > 2 and len(hits) == 1:   # two-letter names (Tp, Hn) say nothing
                names.setdefault(next(iter(hits)), name)
    return waves, names, fight


def scan(game_dir, cache_dir):
    """All pieces of music, each once, in story order: dicts with stage, number, name, seconds and
    where the audio is. Kept in cache_dir/soundtrack.json until the archives change."""
    stamp = []
    for path in _archive_paths(game_dir):
        st = path.stat()
        stamp.append([path.name, st.st_size, int(st.st_mtime)])
    cache = Path(cache_dir) / 'soundtrack.json'
    try:
        saved = json.loads(cache.read_text(encoding='utf-8'))
        if saved.get('version') == INDEX_VERSION and saved.get('stamp') == stamp:
            return saved['tracks']
    except (OSError, ValueError, KeyError):
        pass
    found, opened = _open_archives(game_dir)
    tracks, seen = [], {}
    try:
        # by file name, not path: the banks sit in several folders, and a shared piece belongs to
        # the first stage that plays it
        banks = sorted((n for n in found if n.endswith('_sbuf.data')), key=lambda n: n.rsplit('/', 1)[-1])
        for bank in banks:
            try:
                _scan_bank(found, bank, tracks, seen)
            except (OSError, ValueError, KeyError, IndexError, struct.error, zlib.error, lzma.LZMAError):
                continue   # a bank laid out differently is left out instead of failing the list
    finally:
        for archive in opened:
            archive.close()
    for track in tracks:
        if len(track.get('also', [])) >= 2:
            track['name'] = ''   # a layer shared by many fights: its bank names do not agree
    tracks.sort(key=lambda t: (t['stage_no'], t['stage'], t['number']))
    layer = 0
    for track in tracks:   # unnamed fight layers are counted through the whole list
        if track['fight'] and not track['name']:
            layer += 1
            track['layer'] = layer
    try:
        cache.parent.mkdir(parents=True, exist_ok=True)
        cache.write_text(json.dumps({'version': INDEX_VERSION, 'stamp': stamp, 'tracks': tracks}),
                         encoding='utf-8')
    except OSError:
        pass
    return tracks


def _head_size(archive, bank):
    """Bytes of the bank up to its DATA chunk (the audio kept in the bank, always last). The
    tables before it can run past several MB when WAVE holds audio too (First Antenna, Alone)."""
    shift = 16 if archive.read(bank, 0, 4) == b'CDAT' else 0
    at, size = shift + 0x60, archive.size(bank)
    while at + 8 <= size:
        tag, length = archive.read(bank, at, 4), struct.unpack('<I', archive.read(bank, at + 4, 4))[0]
        if tag == b'DATA':
            break
        at += 8 + length
    return min(at, size)


def _scan_bank(found, bank, tracks, seen):
    """Adds the pieces of one bank that are not listed yet."""
    archive, archive_name = found[bank]
    head = archive.read(bank, 0, _head_size(archive, bank))
    body = head[16:] if head[:4] == b'CDAT' else head
    shift = len(head) - len(body)
    if body[:4] != b'SXDF':
        return
    waves, names, fight = _bank_waves(body)
    stem = bank.rsplit('/', 1)[-1][:-len('_sbuf.data')]
    code = re.match(r'bgm_st(\d+)_([a-z0-9]+?)(?:_(\d+))?$', stem)
    if code:
        stage_no, stage_code, part = int(code.group(1)), code.group(2), code.group(3)
        stage = STAGES.get(stage_code, stage_code.upper())
        if part:
            stage += f' {int(part)}'
    else:   # a bank named differently: listed after the stages, under its file name
        stage_no, stage = 999, stem
    stream = bank.replace('_sbuf.data', '_stream.scs')
    number = 0
    for w in waves:
        if w['external']:
            if stream not in found:
                continue
            src, src_archive, offset = stream, found[stream][1], w['offset']
            sample = found[stream][0].read(stream, offset, 4096)
        else:
            src, src_archive, offset = bank, archive_name, w['offset'] + shift
            sample = archive.read(bank, offset, 4096)
        key = hashlib.md5(sample + struct.pack('<ii', w['samples'], w['size'])).hexdigest()
        if key in seen:
            also = seen[key].setdefault('also', [])
            if stage != seen[key]['stage'] and stage not in also:
                also.append(stage)
            if not seen[key]['name']:
                seen[key]['name'] = names.get(w['wave'], '')
            seen[key]['fight'] = seen[key]['fight'] or w['wave'] in fight
            continue
        number += 1
        track = {'stage_no': stage_no, 'stage': stage, 'number': number,
                 'name': names.get(w['wave'], ''), 'fight': w['wave'] in fight,
                 'seconds': round(w['samples'] / w['rate'], 1),
                 'archive': src_archive, 'file': src, 'offset': offset, 'size': w['size'],
                 'channels': w['channels'], 'rate': w['rate'], 'samples': w['samples'],
                 'config': w['config']}
        seen[key] = track
        tracks.append(track)


def extract(game_dir, track, out_path):
    """Writes one piece as an ATRAC9 .at9 file (RIFF/WAVE, the layout the music tool reads)."""
    archive = Psarc(game_image.game_path(game_dir, track['archive']))
    try:
        data = archive.read(track['file'], track['offset'], track['size'])
    finally:
        archive.close()
    channels, rate, config = track['channels'], track['rate'], track['config']
    # ATRAC9 config (LibAtrac9 ReadConfigData): sync byte 0xFE, then 4 bits sample rate, 3 bits
    # channel layout, 1 bit, 11 bits frame bytes - 1, 2 bits log2 frames per superframe, 6 unused.
    word = config & 0xFFFFFF
    frame_bytes = ((word >> 8) & 0x7FF) + 1
    superframe = frame_bytes << ((word >> 6) & 3)
    channel_masks = {1: 0x4, 2: 0x3, 4: 0x33, 6: 0x3F, 8: 0x63F}
    fmt = struct.pack('<HHIIHHHHI', 0xFFFE, channels, rate, rate * superframe // 1024 or rate,
                      superframe, 0, 34, 256, channel_masks.get(channels, 0))
    fmt += bytes.fromhex('d2425e47a8c88f49aaba86cf4b3d1e0f')[:16]   # KSDATAFORMAT_SUBTYPE_ATRAC9
    fmt += struct.pack('<I', 1) + struct.pack('>I', config) + b'\0' * 4
    fact = struct.pack('<III', track['samples'], 0, 0)
    body = (b'WAVE' + b'fmt ' + struct.pack('<I', len(fmt)) + fmt + b'fact' + struct.pack('<I', len(fact)) +
            fact + b'data' + struct.pack('<I', len(data)) + data)
    out_path = Path(out_path)
    out_path.parent.mkdir(parents=True, exist_ok=True)
    tmp = out_path.with_suffix('.tmp')
    tmp.write_bytes(b'RIFF' + struct.pack('<I', len(body)) + body)
    os.replace(tmp, out_path)
    return out_path


# Parts of the bank cue names, as words. bgm = background music, then the stage code, then a
# cutscene number (bgm_ca_030) or a few words. Names that start with M_ (or are not bgm_ at all)
# are the composer's own file names.
WORDS = {
    'sleep_to_stand': 'From Sleep to Standing', 'next_stage': 'Into the Next Stage',
    'mirror': 'The Mirror', 'antenna': 'The Antenna', 'go_to_tower': 'To the Tower',
    'trigger_room': 'The Trigger Room', 'outdoor': 'Outdoors', 'boy': 'The Boy',
    'arico': 'Arico', 'care_boy': 'Caring for the Boy', 'condor_clash': 'Condor Clash',
    'endingabc': 'The Ending (A, B and C)', 'enter_tower': 'Into the Tower',
    'staffroll': 'Staff Roll', '1st_instruction': 'The First Command',
}
NAMES = {   # the composer's file names that no rule reads well
    'm_ad_a02_v10_a': 'AD A02, A', 'm_ad_a02_v10_b': 'AD A02, B',
    'm_ad_b02_a': 'AD B02, A', 'm_ad_b02_b1': 'AD B02, B1', 'm_ad_b02_b2': 'AD B02, B2',
    'm_ad_b02_b_restart01': 'AD B02, B (restart)', 'm_ad_b02_c': 'AD B02, C',
    'm_ad_b02_d': 'AD B02, D', 'm_ad_b02_d_restart01': 'AD B02, D (restart)',
    'm_ad_b02_e': 'AD B02, E',
    'sf_100_a': 'Scene 100, A', 'sf_100_b': 'Scene 100, B', 'sf_100_c': 'Scene 100, C',
}


def readable(name):
    """A bank cue name as a title ('bgm_ca_030_02' -> 'Scene 030, part 2'); '' for no name."""
    key = name.lower()
    if key in NAMES:
        return NAMES[key]
    rest = re.sub(r'^bgm_(?:fb2|[a-z]{2})_', '', key) if key.startswith('bgm_') else key
    m = re.fullmatch(r'(\d{3})_to_(\d{3})', rest)
    if m:
        return f'Scenes {m.group(1)} to {m.group(2)}'
    m = re.fullmatch(r'(\d{3})(?:_(\d\d))?(?:_(.+))?', rest)
    if m:   # a cutscene number, maybe a part and words
        text = f'Scene {m.group(1)}'
        if m.group(2) and m.group(2) != '01':
            text += f', part {int(m.group(2))}'
        return text + (f': {words(m.group(3))}' if m.group(3) else '')
    if re.fullmatch(r'[a-z]', rest) and key.startswith('bgm_op_'):
        return f'Opening {rest.upper()}'
    return words(rest) if key.startswith('bgm_') else name.replace('_', ' ')


def words(part):
    m = re.fullmatch(r'(.+?)_?(\d\d)', part)
    base, number = (m.group(1), int(m.group(2))) if m else (part, 1)
    text = WORDS.get(base, base.replace('_', ' ').capitalize())
    return text + (f' {number}' if number > 1 else '')


def title(track):
    text = f"{track['stage']}, piece {track['number']}"
    if track.get('name'):
        text += f": {readable(track['name'])}"
    return text
