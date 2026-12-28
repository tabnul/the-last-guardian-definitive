"""The 8-byte check value at the end of the game's cache files (common/blob_seal.h): XXH3-64 of the
contents with seed "TLGCACHK", little-endian. Plain Python, so the list tools need no extra package.
A tool that changes bytes in a sealed file must seal it again: the game reads a file whose check
value does not match as unsealed (files from before the check value), and a key read that way has 8
bytes too many and counts as damaged."""

M = (1 << 64) - 1
SEED = 0x544C47434143484B  # "TLGCACHK"
P32_1, P32_2, P32_3 = 0x9E3779B1, 0x85EBCA77, 0xC2B2AE3D
P64_1, P64_2, P64_3 = 0x9E3779B185EBCA87, 0xC2B2AE3D27D4EB4F, 0x165667B19E3779F9
P64_4, P64_5 = 0x85EBCA77C2B2AE63, 0x27D4EB2F165667C5
PRIME_MX1, PRIME_MX2 = 0x165667919E3779F9, 0x9FB21C651E98DF25
K_SECRET = bytes.fromhex(
    'b8fe6c3923a44bbe7c01812cf721ad1cded46de9839097db7240a4a4b7b3671f'
    'cb79e64eccc0e578825ad07dccff7221b8084674f743248ee03590e6813a264c'
    '3c2852bb91c300cb88d0658b1b532ea371644897a20df94e3819ef46a9deacd8'
    'a8fa763fe39c343ff9dcbbc7c70b4f1d8a51e04bcdb45931c89f7ec9d9787364'
    'eac5ac8334d3ebc3c581a0fffa1363eb170ddd51b7f0da49d3165526' '29d4689e'
    '2b16be587d47a1fc8ff8b8d17ad031ce45cb3a8f95160428afd7fbcabb4b407e')


def _r64(b, o):
    return int.from_bytes(b[o:o + 8], 'little')


def _r32(b, o):
    return int.from_bytes(b[o:o + 4], 'little')


def _rotl(x, r):
    return ((x << r) | (x >> (64 - r))) & M


def _swap(x, n):
    return int.from_bytes(x.to_bytes(n, 'little'), 'big')


def _fold(a, b):
    p = a * b
    return (p ^ (p >> 64)) & M


def _avalanche(h):
    h ^= h >> 37
    h = (h * PRIME_MX1) & M
    return h ^ (h >> 32)


def _xxh64_avalanche(h):
    h ^= h >> 33
    h = (h * P64_2) & M
    h ^= h >> 29
    h = (h * P64_3) & M
    return h ^ (h >> 32)


def _mix16(d, i, s, j, seed):
    return _fold(_r64(d, i) ^ ((_r64(s, j) + seed) & M), _r64(d, i + 8) ^ ((_r64(s, j + 8) - seed) & M))


def _short(d, seed):
    n, s = len(d), K_SECRET
    if n > 8:
        lo = _r64(d, 0) ^ (((_r64(s, 24) ^ _r64(s, 32)) + seed) & M)
        hi = _r64(d, n - 8) ^ (((_r64(s, 40) ^ _r64(s, 48)) - seed) & M)
        return _avalanche((n + _swap(lo, 8) + hi + _fold(lo, hi)) & M)
    if n >= 4:
        seed ^= _swap(seed & 0xFFFFFFFF, 4) << 32
        h = ((_r32(d, n - 4) + (_r32(d, 0) << 32)) ^ (((_r64(s, 8) ^ _r64(s, 16)) - seed) & M)) & M
        h ^= _rotl(h, 49) ^ _rotl(h, 24)
        h = (h * PRIME_MX2) & M
        h ^= (h >> 35) + n
        h = (h * PRIME_MX2) & M
        return h ^ (h >> 28)
    if n:
        combined = (d[0] << 16) | (d[n >> 1] << 24) | d[n - 1] | (n << 8)
        return _xxh64_avalanche(combined ^ (((_r32(s, 0) ^ _r32(s, 4)) + seed) & M))
    return _xxh64_avalanche(seed ^ _r64(s, 56) ^ _r64(s, 64))


def _mid(d, seed):
    n, s = len(d), K_SECRET
    acc = (n * P64_1) & M
    if n <= 128:
        pairs = [(0, n - 16, 0)]
        if n > 32:
            pairs.append((16, n - 32, 32))
        if n > 64:
            pairs.append((32, n - 48, 64))
        if n > 96:
            pairs.append((48, n - 64, 96))
        for a, b, j in pairs:
            acc += _mix16(d, a, s, j, seed) + _mix16(d, b, s, j + 16, seed)
        return _avalanche(acc & M)
    for i in range(8):
        acc += _mix16(d, 16 * i, s, 16 * i, seed)
    acc = _avalanche(acc & M)
    end = _mix16(d, n - 16, s, 136 - 17, seed)
    for i in range(8, n // 16):
        end += _mix16(d, 16 * i, s, 16 * (i - 8) + 3, seed)
    return _avalanche((acc + end) & M)


def _long(d, seed):
    s = b''.join(((_r64(K_SECRET, i) + seed) & M).to_bytes(8, 'little') +
                 ((_r64(K_SECRET, i + 8) - seed) & M).to_bytes(8, 'little')
                 for i in range(0, 192, 16)) if seed else K_SECRET
    sk = [[_r64(s, o + 8 * i) for i in range(8)] for o in range(0, 129, 8)]  # secret per stripe offset
    acc = [P32_3, P64_1, P64_2, P64_3, P64_4, P32_2, P64_5, P32_1]
    n = len(d)

    def stripe(at, keys):
        for i in range(8):
            v = _r64(d, at + 8 * i)
            k = v ^ keys[i]
            acc[i ^ 1] = (acc[i ^ 1] + v) & M
            acc[i] = (acc[i] + (k & 0xFFFFFFFF) * (k >> 32)) & M

    per_block = (192 - 64) // 8
    block = 64 * per_block
    blocks = (n - 1) // block
    scramble = [_r64(s, 128 + 8 * i) for i in range(8)]
    for b in range(blocks):
        for j in range(per_block):
            stripe(b * block + 64 * j, sk[j])
        for i in range(8):
            a = acc[i] ^ (acc[i] >> 47) ^ scramble[i]
            acc[i] = (a * P32_1) & M
    for j in range(((n - 1) - block * blocks) // 64):
        stripe(blocks * block + 64 * j, sk[j])
    stripe(n - 64, [_r64(s, 192 - 64 - 7 + 8 * i) for i in range(8)])
    h = (n * P64_1) & M
    for i in range(4):
        h += _fold(acc[2 * i] ^ _r64(s, 11 + 16 * i), acc[2 * i + 1] ^ _r64(s, 11 + 16 * i + 8))
    return _avalanche(h & M)


def xxh3_64(data, seed=0):
    data = bytes(data)
    if len(data) <= 16:
        return _short(data, seed)
    if len(data) <= 240:
        return _mid(data, seed)
    return _long(data, seed)


def is_sealed(data):
    return len(data) >= 8 and xxh3_64(data[:-8], SEED) == int.from_bytes(data[-8:], 'little')


def unseal(data):
    """(contents, sealed?)"""
    return (data[:-8], True) if is_sealed(data) else (data, False)


def seal(data):
    return bytes(data) + xxh3_64(data, SEED).to_bytes(8, 'little')
