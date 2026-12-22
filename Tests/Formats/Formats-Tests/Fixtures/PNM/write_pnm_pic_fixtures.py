# Writes the Netpbm (PBM, PGM, PPM, PAM, PFM) and Softimage PIC fixtures with a writer of its own, and pnm_pic_fixtures.json with what each
# must read as, worked out from the samples written: RGBA bytes, 16-bit samples or floats, top row first, as a CRC-32. Samples are scaled
# from the largest value to 8 or 16 bits with rounding; a PBM's 1 is black. Neither format is one Blender reads.
# Run with any Python 3 that has numpy, such as Blender 5.2's: python -I write_pnm_pic_fixtures.py <fixture folder>
import sys, os, json, zlib, struct
import numpy as np

OUT = sys.argv[1]
W, H = 19, 7
FIXTURES = {}


def samples(channels, maximum, seed):
    rng = np.random.default_rng(seed)
    y, x = np.meshgrid(np.arange(H), np.arange(W), indexing='ij')
    return np.stack([((x * (5 + c) + y * (11 + 3 * c)) * max(1, maximum // 37) + rng.integers(0, 2, (H, W))) % (maximum + 1) for c in range(channels)], axis=-1)


def scaled(values, maximum, target):
    return (values * target + maximum // 2) // maximum


def rgba(values, target, alpha=None):
    if values.shape[2] in (1, 2):
        rgb = np.repeat(values[..., :1], 3, axis=2)
        a = values[..., 1:2] if values.shape[2] == 2 else np.full(values.shape[:2] + (1,), target)
    else:
        rgb = values[..., :3]
        a = values[..., 3:4] if values.shape[2] == 4 else np.full(values.shape[:2] + (1,), target)
    return np.concatenate([rgb, a], axis=2)


def save(name, data, expected, channels, kind):
    with open(os.path.join(OUT, name), 'wb') as f:
        f.write(data)
    dtype = {'bytes': np.uint8, 'wide': '<u2', 'float': np.float32}[kind]
    FIXTURES[name] = {'width': int(expected.shape[1]), 'height': int(expected.shape[0]), 'channels': channels,
                      'crc': zlib.crc32(np.ascontiguousarray(expected).astype(dtype).tobytes()) & 0xFFFFFFFF}


def ascii_samples(values, per_line=9):
    flat = [str(int(v)) for v in values.reshape(-1)]
    lines = [' '.join(flat[i:i + per_line]) for i in range(0, len(flat), per_line)]
    return ('\n'.join(lines) + '\n').encode()


def binary_samples(values, maximum):
    flat = values.reshape(-1)
    return b''.join(struct.pack('>H', int(v)) for v in flat) if maximum > 255 else bytes(int(v) for v in flat)


def pnm():
    bits = (samples(1, 255, 1)[..., 0] > 127).astype(np.int64)
    black = np.where(bits == 1, 0, 255)[..., None]
    plain = ''.join(str(int(v)) for v in bits.reshape(-1))
    body = '\n'.join(plain[i:i + 25] for i in range(0, len(plain), 25))
    save('plain_bits_run_together.pbm', f'P1\n# a comment\n{W} {H}\n{body}\n'.encode(), rgba(black, 255), 1, 'bytes')
    packed = b''.join(bytes(int(''.join(str(int(b)) for b in row[i:i + 8]).ljust(8, '0'), 2) for i in range(0, W, 8)) for row in bits)
    save('raw.pbm', f'P4\n{W} {H}\n'.encode() + packed, rgba(black, 255), 1, 'bytes')
    for name, magic, channels, maximum in [('plain_max15.pgm', 'P2', 1, 15), ('raw_max255.pgm', 'P5', 1, 255), ('raw_max1000.pgm', 'P5', 1, 1000),
                                           ('plain_max7.ppm', 'P3', 3, 7), ('raw_max255.ppm', 'P6', 3, 255), ('raw_max65535.ppm', 'P6', 3, 65535),
                                           ('raw_max100.ppm', 'P6', 3, 100)]:
        values = samples(channels, maximum, len(name))
        target = 65535 if maximum > 255 else 255
        raster = ascii_samples(values) if magic in ('P2', 'P3') else binary_samples(values, maximum)
        header = f'{magic}\n# comment before the size\n{W}  {H}\n# and before the largest value\n{maximum}\n'.encode()
        save(name, header + raster, rgba(scaled(values, maximum, target), target), channels, 'wide' if maximum > 255 else 'bytes')
    # Two images in one file: the first is read
    values = samples(1, 255, 9)
    first = f'P5\n{W} {H}\n255\n'.encode() + binary_samples(values, 255)
    save('two_images.pgm', first + f'P5\n1 1\n255\n'.encode() + b'\x7f', rgba(values, 255), 1, 'bytes')

    # PAM: RGB with alpha, grey with alpha at 12 bits, black and white (0 black, 1 white), and a tuple type of its own taken by depth
    for name, tuple_type, depth, maximum in [('rgb_alpha.pam', 'RGB_ALPHA', 4, 255), ('grey_alpha_4095.pam', 'GRAYSCALE_ALPHA', 2, 4095),
                                             ('black_and_white.pam', 'BLACKANDWHITE', 1, 1), ('custom_depth3.pam', 'MY_OWN', 3, 200)]:
        values = samples(depth, maximum, depth * 7 + maximum)
        target = 65535 if maximum > 255 else 255
        header = f'P7\nWIDTH {W}\nHEIGHT {H}\n# a comment\nDEPTH {depth}\nMAXVAL {maximum}\nTUPLTYPE {tuple_type}\nENDHDR\n'.encode()
        save(name, header + binary_samples(values, maximum), rgba(scaled(values, maximum, target), target), depth, 'wide' if maximum > 255 else 'bytes')

    # PFM: colour little-endian (a negative scale), grey big-endian, rows bottom first
    for name, magic, channels, scale in [('colour_little.pfm', 'PF', 3, -1.0), ('grey_big.pfm', 'Pf', 1, 1.0)]:
        values = (samples(channels, 1000, 20 + channels) / 250.0 - 1.0).astype(np.float32)
        order = '<' if scale < 0 else '>'
        raster = b''.join(struct.pack(order + 'f', float(v)) for v in values[::-1].reshape(-1))
        expected = np.concatenate([np.repeat(values, 3, axis=2) if channels == 1 else values, np.ones(values.shape[:2] + (1,), np.float32)], axis=2)
        save(name, f'{magic}\n{W} {H}\n{scale}\n'.encode() + raster, expected, channels, 'float')


def pic():
    def header(width, height):
        return bytes([0x53, 0x80, 0xF6, 0x34]) + struct.pack('>f', 3.71) + b'written by write_pnm_pic_fixtures.py'.ljust(80, b'\x00') + b'PICT' + \
            struct.pack('>HHfHH', width, height, 1.0, 3, 0)

    def packets(items):
        return b''.join(bytes([1 if i + 1 < len(items) else 0, 8, kind, mask]) for i, (kind, mask) in enumerate(items))

    def channel_bytes(pixel, mask):
        return bytes(int(pixel[c]) for c in range(4) if mask & (0x80 >> c))

    def encode(row, kind, mask):
        out = bytearray()
        if kind == 0:
            for p in row:
                out += channel_bytes(p, mask)
            return out
        x = 0
        while x < len(row):
            run = 1
            same = lambda a, b: all(a[c] == b[c] for c in range(4) if mask & (0x80 >> c))
            while x + run < len(row) and same(row[x + run], row[x]) and run < (255 if kind == 1 else 65535):
                run += 1
            if kind == 1:
                out += bytes([run]) + channel_bytes(row[x], mask)
                x += run
            elif run >= 2:
                out += (bytes([128]) + struct.pack('>H', run) if run > 127 else bytes([run + 127])) + channel_bytes(row[x], mask)
                x += run
            else:
                start = x
                while x < len(row) and x - start < 128 and not (x + 1 < len(row) and same(row[x + 1], row[x])):
                    x += 1
                if x == start:
                    x += 1
                out += bytes([x - start - 1]) + b''.join(channel_bytes(p, mask) for p in row[start:x])
        return out

    for name, width, items in [('rgb_uncompressed.pic', W, [(0, 0xE0)]), ('rgb_pure_alpha_pure.pic', W, [(1, 0xE0), (1, 0x10)]),
                               ('rgba_mixed_long_runs.pic', 300, [(2, 0xF0)]), ('rg_mixed_b_uncompressed.pic', W, [(2, 0xC0), (0, 0x20)])]:
        rng = np.random.default_rng(len(name))
        image = rng.integers(0, 256, (H, width, 4))
        image[1, :] = image[1, 0]
        image[3, 2:200 if width > 200 else 12] = image[3, 2]
        image[5, ::3] = image[5, 0]
        stored = bytearray()
        for row in image:
            for kind, mask in items:
                stored += encode(row, kind, mask)
        expected = np.full((H, width, 4), 255, dtype=np.int64)
        for kind, mask in items:
            for c in range(4):
                if mask & (0x80 >> c):
                    expected[..., c] = image[..., c]
        alpha = any(mask & 0x10 for _, mask in items)
        save(name, header(width, H) + packets(items) + bytes(stored), expected, 4 if alpha else 3, 'bytes')


def main():
    os.makedirs(OUT, exist_ok=True)
    pnm()
    pic()
    with open(os.path.join(OUT, 'pnm_pic_fixtures.json'), 'w', newline='\n') as f:
        json.dump(FIXTURES, f, indent=1, sort_keys=True)
        f.write('\n')
    print(len(FIXTURES), 'fixtures')


main()
