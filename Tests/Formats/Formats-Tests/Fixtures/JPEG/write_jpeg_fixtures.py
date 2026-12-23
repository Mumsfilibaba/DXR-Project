# Writes the JPEG fixtures and jpeg_fixtures.json, which says what each must decode to. Most are written by an encoder of its own here, so
# every process, layout and marker the reader takes is covered: baseline, extended and progressive Huffman, arithmetic, 12-bit and
# lossless, restarts, odd sampling, Adobe RGB, CMYK and YCCK, Exif and ICC. A few more come from OpenImageIO's libjpeg-turbo writer.
# What an 8-bit DCT fixture decodes to is libjpeg-turbo's decode (through OpenImageIO, so its integer IDCT and fancy upsampling), as a
# CRC-32 of RGBA bytes; a lossless one must give back its samples; a 12-bit one, which OpenImageIO can't read, is checked against a
# floating-point decode of its own coefficients within a tolerance, written beside it as <name>.ref (16-bit RGBA, little-endian).
# Run with Blender 5.2's Python, which has OpenImageIO 3.1 and numpy: python -I write_jpeg_fixtures.py <fixture folder>
import sys, os, json, zlib, struct
import numpy as np
import OpenImageIO as oiio

OUT = sys.argv[1]

ZIGZAG = [0, 1, 8, 16, 9, 2, 3, 10, 17, 24, 32, 25, 18, 11, 4, 5, 12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6, 7, 14, 21, 28,
          35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51, 58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63]

# Annex K.1's example tables, natural order
LUMA_QUANT = [16, 11, 10, 16, 24, 40, 51, 61, 12, 12, 14, 19, 26, 58, 60, 55, 14, 13, 16, 24, 40, 57, 69, 56, 14, 17, 22, 29, 51, 87, 80, 62,
              18, 22, 37, 56, 68, 109, 103, 77, 24, 35, 55, 64, 81, 104, 113, 92, 49, 64, 78, 87, 103, 121, 120, 101, 72, 92, 95, 98, 112, 100, 103, 99]
CHROMA_QUANT = [17, 18, 24, 47, 99, 99, 99, 99, 18, 21, 26, 66, 99, 99, 99, 99, 24, 26, 56, 99, 99, 99, 99, 99, 47, 66, 99, 99, 99, 99, 99, 99] + [99] * 32

# Annex K.3's tables: code lengths per length 1 to 16, then the symbols
STD_DC_LUMA = ([0, 1, 5, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0], list(range(12)))
STD_DC_CHROMA = ([0, 3, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0], list(range(12)))
STD_AC_LUMA = ([0, 2, 1, 3, 3, 2, 4, 3, 5, 5, 4, 4, 0, 0, 1, 0x7d], [
    0x01, 0x02, 0x03, 0x00, 0x04, 0x11, 0x05, 0x12, 0x21, 0x31, 0x41, 0x06, 0x13, 0x51, 0x61, 0x07, 0x22, 0x71, 0x14, 0x32, 0x81, 0x91, 0xa1,
    0x08, 0x23, 0x42, 0xb1, 0xc1, 0x15, 0x52, 0xd1, 0xf0, 0x24, 0x33, 0x62, 0x72, 0x82, 0x09, 0x0a, 0x16, 0x17, 0x18, 0x19, 0x1a, 0x25, 0x26,
    0x27, 0x28, 0x29, 0x2a, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49, 0x4a, 0x53, 0x54, 0x55, 0x56,
    0x57, 0x58, 0x59, 0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a, 0x83, 0x84, 0x85,
    0x86, 0x87, 0x88, 0x89, 0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9a, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7, 0xa8, 0xa9, 0xaa,
    0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3, 0xc4, 0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6,
    0xd7, 0xd8, 0xd9, 0xda, 0xe1, 0xe2, 0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf1, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8, 0xf9,
    0xfa])
STD_AC_CHROMA = ([0, 2, 1, 2, 4, 4, 3, 4, 7, 5, 4, 4, 0, 1, 2, 0x77], [
    0x00, 0x01, 0x02, 0x03, 0x11, 0x04, 0x05, 0x21, 0x31, 0x06, 0x12, 0x41, 0x51, 0x07, 0x61, 0x71, 0x13, 0x22, 0x32, 0x81, 0x08, 0x14, 0x42,
    0x91, 0xa1, 0xb1, 0xc1, 0x09, 0x23, 0x33, 0x52, 0xf0, 0x15, 0x62, 0x72, 0xd1, 0x0a, 0x16, 0x24, 0x34, 0xe1, 0x25, 0xf1, 0x17, 0x18, 0x19,
    0x1a, 0x26, 0x27, 0x28, 0x29, 0x2a, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49, 0x4a, 0x53, 0x54, 0x55,
    0x56, 0x57, 0x58, 0x59, 0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a, 0x82, 0x83,
    0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9a, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7, 0xa8,
    0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3, 0xc4, 0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4,
    0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda, 0xe2, 0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8, 0xf9,
    0xfa])

# Table D.2's estimation states: Qe, next index after an LPS, after an MPS, and whether an LPS switches the more probable symbol
QE = [(0x5a1d, 1, 1, 1), (0x2586, 14, 2, 0), (0x1114, 16, 3, 0), (0x080b, 18, 4, 0), (0x03d8, 20, 5, 0), (0x01da, 23, 6, 0), (0x00e5, 25, 7, 0),
      (0x006f, 28, 8, 0), (0x0036, 30, 9, 0), (0x001a, 33, 10, 0), (0x000d, 35, 11, 0), (0x0006, 9, 12, 0), (0x0003, 10, 13, 0), (0x0001, 12, 13, 0),
      (0x5a7f, 15, 15, 1), (0x3f25, 36, 16, 0), (0x2cf2, 38, 17, 0), (0x207c, 39, 18, 0), (0x17b9, 40, 19, 0), (0x1182, 42, 20, 0), (0x0cef, 43, 21, 0),
      (0x09a1, 45, 22, 0), (0x072f, 46, 23, 0), (0x055c, 48, 24, 0), (0x0406, 49, 25, 0), (0x0303, 51, 26, 0), (0x0240, 52, 27, 0), (0x01b1, 54, 28, 0),
      (0x0144, 56, 29, 0), (0x00f5, 57, 30, 0), (0x00b7, 59, 31, 0), (0x008a, 60, 32, 0), (0x0068, 62, 33, 0), (0x004e, 63, 34, 0), (0x003b, 32, 35, 0),
      (0x002c, 33, 9, 0), (0x5ae1, 37, 37, 1), (0x484c, 64, 38, 0), (0x3a0d, 65, 39, 0), (0x2ef1, 67, 40, 0), (0x261f, 68, 41, 0), (0x1f33, 69, 42, 0),
      (0x19a8, 70, 43, 0), (0x1518, 72, 44, 0), (0x1177, 73, 45, 0), (0x0e74, 74, 46, 0), (0x0bfb, 75, 47, 0), (0x09f8, 77, 48, 0), (0x0861, 78, 49, 0),
      (0x0706, 79, 50, 0), (0x05cd, 48, 51, 0), (0x04de, 50, 52, 0), (0x040f, 50, 53, 0), (0x0363, 51, 54, 0), (0x02d4, 52, 55, 0), (0x025c, 53, 56, 0),
      (0x01f8, 54, 57, 0), (0x01a4, 55, 58, 0), (0x0160, 56, 59, 0), (0x0125, 57, 60, 0), (0x00f6, 58, 61, 0), (0x00cb, 59, 62, 0), (0x00ab, 61, 63, 0),
      (0x008f, 61, 32, 0), (0x5b12, 65, 65, 1), (0x4d04, 80, 66, 0), (0x412c, 81, 67, 0), (0x37d8, 82, 68, 0), (0x2fe8, 83, 69, 0), (0x293c, 84, 70, 0),
      (0x2379, 86, 71, 0), (0x1edf, 87, 72, 0), (0x1aa9, 87, 73, 0), (0x174e, 72, 74, 0), (0x1424, 72, 75, 0), (0x119c, 74, 76, 0), (0x0f6b, 74, 77, 0),
      (0x0d51, 75, 78, 0), (0x0bb6, 77, 79, 0), (0x0a40, 77, 48, 0), (0x5832, 80, 81, 1), (0x4d1c, 88, 82, 0), (0x438e, 89, 83, 0), (0x3bdd, 90, 84, 0),
      (0x34ee, 91, 85, 0), (0x2eae, 92, 86, 0), (0x299a, 93, 87, 0), (0x2516, 86, 71, 0), (0x5570, 88, 89, 1), (0x4ca9, 95, 90, 0), (0x44d9, 96, 91, 0),
      (0x3e22, 97, 92, 0), (0x3824, 99, 93, 0), (0x32b4, 99, 94, 0), (0x2e17, 93, 86, 0), (0x56a8, 95, 96, 1), (0x4f46, 101, 97, 0), (0x47e5, 102, 98, 0),
      (0x41cf, 103, 99, 0), (0x3c3d, 104, 100, 0), (0x375e, 99, 93, 0), (0x5231, 105, 102, 0), (0x4c0f, 106, 103, 0), (0x4639, 107, 104, 0),
      (0x415e, 103, 99, 0), (0x5627, 105, 106, 1), (0x50e7, 108, 107, 0), (0x4b85, 109, 103, 0), (0x5597, 110, 109, 0), (0x504f, 111, 107, 0),
      (0x5a10, 110, 111, 1), (0x5522, 112, 109, 0), (0x59eb, 112, 111, 1), (0x5a1d, 113, 113, 0)]


def picture(width, height, channels, maximum, seed):
    """Gradients and rings with some noise, so blocks have both smooth and busy parts"""
    rng = np.random.default_rng(seed)
    y, x = np.meshgrid(np.arange(height), np.arange(width), indexing='ij')
    planes = []
    for c in range(channels):
        wave = np.sin((x * (0.21 + 0.07 * c)) + y * 0.13) * 0.35 + np.cos(np.hypot(x - width * 0.4, y - height * 0.6) * (0.4 + 0.1 * c)) * 0.25
        ramp = (x / max(width - 1, 1)) * (0.5 - 0.2 * c) + (y / max(height - 1, 1)) * (0.2 + 0.15 * c)
        value = 0.5 + wave * 0.8 + (ramp - 0.35) + rng.normal(0, 0.04, (height, width))
        planes.append(np.clip(np.round(value * maximum), 0, maximum))
    return np.stack(planes, axis=-1).astype(np.int64)


def to_ycbcr(rgb, maximum):
    center = (maximum + 1) / 2
    r, g, b = rgb[..., 0].astype(float), rgb[..., 1].astype(float), rgb[..., 2].astype(float)
    yy = 0.299 * r + 0.587 * g + 0.114 * b
    cb = -0.168736 * r - 0.331264 * g + 0.5 * b + center
    cr = 0.5 * r - 0.418688 * g - 0.081312 * b + center
    return np.clip(np.round(np.stack([yy, cb, cr], axis=-1)), 0, maximum).astype(np.int64)


class Component:
    def __init__(self, ident, h, v, quant, dc=0, ac=0):
        self.id, self.h, self.v, self.quant, self.dc, self.ac = ident, h, v, quant, dc, ac


class Frame:
    """Component planes at their sampling, padded to whole MCUs by repeating the edge, and their quantized DCT blocks"""

    def __init__(self, planes, components, precision, lossless=False):
        self.components, self.precision, self.lossless = components, precision, lossless
        self.height, self.width = planes[0].shape
        self.hmax = max(c.h for c in components)
        self.vmax = max(c.v for c in components)
        size = 1 if lossless else 8
        self.mcus_wide = -(-self.width // (self.hmax * size))
        self.mcus_high = -(-self.height // (self.vmax * size))
        self.samples, self.blocks = [], []
        for plane, comp in zip(planes, components):
            # Downsample by averaging, as an encoder would; the samples the image takes, then padded
            fh, fv = self.hmax // comp.h, self.vmax // comp.v
            sw, sh = -(-self.width * comp.h // self.hmax), -(-self.height * comp.v // self.vmax)
            full = np.pad(plane, ((0, sh * fv - plane.shape[0]), (0, sw * fh - plane.shape[1])), mode='edge').astype(float)
            sampled = np.round(full.reshape(sh, fv, sw, fh).mean(axis=(1, 3))).astype(np.int64)
            bw, bh = self.mcus_wide * comp.h * size, self.mcus_high * comp.v * size
            sampled = np.pad(sampled, ((0, bh - sh), (0, bw - sw)), mode='edge')
            self.samples.append((sampled, sw, sh))
            if not lossless:
                self.blocks.append(dct_blocks(sampled, comp.quant, precision))


_DCT = np.array([[(np.sqrt(0.5) if u == 0 else 1.0) * np.cos((2 * x + 1) * u * np.pi / 16) for x in range(8)] for u in range(8)]) * 0.5


def dct_blocks(samples, quant, precision):
    """The plane's 8 x 8 blocks, level-shifted, transformed and quantized, as [row][column][64] in natural order"""
    center = 1 << (precision - 1)
    rows, cols = samples.shape[0] // 8, samples.shape[1] // 8
    q = np.array(quant, dtype=float).reshape(8, 8)
    out = np.zeros((rows, cols, 64), dtype=np.int64)
    for by in range(rows):
        for bx in range(cols):
            block = samples[by * 8:by * 8 + 8, bx * 8:bx * 8 + 8].astype(float) - center
            coefficients = _DCT @ block @ _DCT.T
            out[by, bx] = np.round(coefficients / q).astype(np.int64).reshape(64)
    return out


def float_decode(blocks, quant, precision):
    """The blocks back into samples with a floating-point IDCT, for the 12-bit fixtures' tolerance check"""
    center, maximum = 1 << (precision - 1), (1 << precision) - 1
    rows, cols = blocks.shape[0], blocks.shape[1]
    q = np.array(quant, dtype=float).reshape(8, 8)
    out = np.zeros((rows * 8, cols * 8))
    for by in range(rows):
        for bx in range(cols):
            coefficients = blocks[by, bx].reshape(8, 8) * q
            out[by * 8:by * 8 + 8, bx * 8:bx * 8 + 8] = _DCT.T @ coefficients @ _DCT + center
    return np.clip(np.round(out), 0, maximum)


class Bits:
    """Huffman-coded bits, most significant first, with a 0x00 after every 0xFF and 1-bits to pad"""

    def __init__(self):
        self.data, self.acc, self.count = bytearray(), 0, 0

    def put(self, value, length):
        for i in range(length - 1, -1, -1):
            self.acc = (self.acc << 1) | ((value >> i) & 1)
            self.count += 1
            if self.count == 8:
                self.data.append(self.acc)
                if self.acc == 0xFF:
                    self.data.append(0)
                self.acc, self.count = 0, 0

    def flush(self):
        if self.count:
            self.put((1 << (8 - self.count)) - 1, 8 - self.count)
        return bytes(self.data)


def category(value):
    return 0 if value == 0 else int(abs(value)).bit_length()


def value_bits(value, size):
    return value if value >= 0 else value + (1 << size) - 1


class Huffman:
    """A table from counts and symbols, with each symbol's code"""

    def __init__(self, counts, symbols):
        self.counts, self.symbols, self.codes = counts, symbols, {}
        code, index = 0, 0
        for length in range(1, 17):
            for _ in range(counts[length - 1]):
                self.codes[symbols[index]] = (code, length)
                code += 1
                index += 1
            code <<= 1

    def put(self, bits, symbol):
        code, length = self.codes[symbol]
        bits.put(code, length)

    def segment(self, tclass, index):
        return bytes([(tclass << 4) | index]) + bytes(self.counts) + bytes(self.symbols)


def optimal_huffman(frequencies):
    """Annex K.2's code lengths for the symbols used, limited to 16 bits, as an optimizing encoder would make them"""
    freq = dict(frequencies)
    freq[256] = 1  # the reserved symbol, so no code is all ones
    size = {s: 0 for s in freq}
    others = {s: -1 for s in freq}
    live = dict(freq)
    while True:
        candidates = sorted(live.items(), key=lambda item: (item[1], -item[0]))
        if len(candidates) < 2:
            break
        (v1, f1), (v2, f2) = candidates[0], candidates[1]
        if candidates[0][1] == candidates[1][1]:
            # ties broken toward the larger symbol as Figure K.1 does
            v1, v2 = sorted([v1, v2], reverse=True)
        live[v1] = f1 + f2
        del live[v2]
        while True:
            size[v1] += 1
            if others[v1] == -1:
                break
            v1 = others[v1]
        others[v1] = v2
        while True:
            size[v2] += 1
            if others[v2] == -1:
                break
            v2 = others[v2]
    bits = [0] * 33
    for s, n in size.items():
        if n:
            bits[n] += 1
    for i in range(32, 16, -1):
        while bits[i] > 0:
            j = i - 2
            while bits[j] == 0:
                j -= 1
            bits[i] -= 2
            bits[i - 1] += 1
            bits[j + 1] += 2
            bits[j] -= 1
    i = 16
    while bits[i] == 0:
        i -= 1
    bits[i] -= 1
    ordered = [s for s in sorted(freq, key=lambda s: (size[s], s)) if s != 256 and size[s] > 0]
    return Huffman(bits[1:17], ordered)


class Arithmetic:
    """Annex D's encoder, kept in exact integers: the code value and interval grow with each renormalization, so carries need no
    bookkeeping, and the final value is the number in the interval with the most trailing zeros"""

    def __init__(self):
        self.c, self.a, self.shifts = 0, 0x10000, 0

    def encode(self, stats, index, bit):
        state = stats[index]
        qe, nlps, nmps, switch = QE[state & 0x7F]
        mps = state >> 7
        self.a -= qe
        if bit != mps:
            if self.a >= qe:
                self.c += self.a
                self.a = qe
            stats[index] = ((mps ^ switch) << 7) | nlps
        else:
            if self.a >= 0x8000:
                return
            if self.a < qe:
                self.c += self.a
                self.a = qe
            stats[index] = (mps << 7) | nmps
        while self.a < 0x8000:
            self.a <<= 1
            self.c <<= 1
            self.shifts += 1

    def finish(self):
        low, high = self.c, self.c + self.a - 1
        value = high
        for k in range(high.bit_length(), -1, -1):
            candidate = (high >> k) << k
            if candidate >= low:
                value = candidate
                break
        total = 16 + self.shifts
        nbytes = -(-total // 8)
        value <<= nbytes * 8 - total
        raw = value.to_bytes(nbytes, 'big') if nbytes else b''
        raw = raw.rstrip(b'\x00')
        out = bytearray()
        for byte in raw:
            out.append(byte)
            if byte == 0xFF:
                out.append(0)
        return bytes(out)


def marker(code, payload=b''):
    return bytes([0xFF, code]) + (struct.pack('>H', len(payload) + 2) + payload if payload is not None else b'')


def dqt(index, table, wide=False):
    zig = [table[ZIGZAG[i]] for i in range(64)]
    return marker(0xDB, bytes([(1 if wide else 0) << 4 | index]) + (b''.join(struct.pack('>H', v) for v in zig) if wide else bytes(zig)))


def sof(code, frame):
    body = struct.pack('>BHHB', frame.precision, frame.height, frame.width, len(frame.components))
    for comp in frame.components:
        body += bytes([comp.id, (comp.h << 4) | comp.v, comp.quant_index])
    return marker(code, body)


def sos(comps, ss, se, ah, al):
    body = bytes([len(comps)]) + b''.join(bytes([c.id, (c.dc << 4) | c.ac]) for c in comps) + bytes([ss, se, (ah << 4) | al])
    return marker(0xDA, body)


def block_order(frame, comp_indices):
    """Each block in scan order, as (MCU number, component index, block row, block column)"""
    order = []
    if len(comp_indices) > 1:
        for my in range(frame.mcus_high):
            for mx in range(frame.mcus_wide):
                for ci in comp_indices:
                    comp = frame.components[ci]
                    for v in range(comp.v):
                        for h in range(comp.h):
                            order.append((my * frame.mcus_wide + mx, ci, my * comp.v + v, mx * comp.h + h))
    else:
        ci = comp_indices[0]
        _, sw, sh = frame.samples[ci]
        bw, bh = -(-sw // 8), -(-sh // 8)
        for by in range(bh):
            for bx in range(bw):
                order.append((by * bw + bx, ci, by, bx))
    return order


class Scan:
    def __init__(self, comps, ss=0, se=63, ah=0, al=0):
        self.comps, self.ss, self.se, self.ah, self.al = comps, ss, se, ah, al


def huffman_symbols(frame, scan, order):
    """The symbols a Huffman DCT scan codes over the blocks given, in order, as (MCU, component, [(kind, table, symbol, extra bits,
    length)]) with per-block end-of-band codes in progressive AC scans; DC predictions start from zero"""
    events = []
    predictors = {}
    for mcu, ci, by, bx in order:
        comp = frame.components[ci]
        coefficients = frame.blocks[ci][by, bx]
        items = []
        if scan.ss == 0 and scan.ah == 0:
            value = coefficients[0] >> scan.al if scan.al else coefficients[0]
            diff = int(value - predictors.get(ci, 0))
            predictors[ci] = value
            size = category(diff)
            items.append(('dc', comp.dc, size, value_bits(diff, size), size))
            if scan.se > 0:
                items += ac_sequential(coefficients, 1, scan.se, comp.ac)
        elif scan.ss == 0:
            items.append(('bits', None, None, int(coefficients[0] >> scan.al) & 1, 1))
        elif scan.ah == 0:
            items += ac_first(coefficients, scan.ss, scan.se, scan.al, comp.ac)
        else:
            items += ac_refine(coefficients, scan.ss, scan.se, scan.al, comp.ac)
        events.append((mcu, ci, items))
    return events


def magnitude(value, al):
    return -((-value) >> al) if value < 0 else value >> al


def ac_sequential(coefficients, ss, se, table):
    items, run = [], 0
    for k in range(ss, se + 1):
        value = int(coefficients[ZIGZAG[k]])
        if value == 0:
            run += 1
            continue
        while run > 15:
            items.append(('ac', table, 0xF0, 0, 0))
            run -= 16
        size = category(value)
        items.append(('ac', table, (run << 4) | size, value_bits(value, size), size))
        run = 0
    if run:
        items.append(('ac', table, 0x00, 0, 0))
    return items


def ac_first(coefficients, ss, se, al, table):
    items, run = [], 0
    for k in range(ss, se + 1):
        value = magnitude(int(coefficients[ZIGZAG[k]]), al)
        if value == 0:
            run += 1
            continue
        while run > 15:
            items.append(('ac', table, 0xF0, 0, 0))
            run -= 16
        size = category(value)
        items.append(('ac', table, (run << 4) | size, value_bits(value, size), size))
        run = 0
    if run:
        items.append(('ac', table, 0x00, 0, 0))  # EOB, a run of one block
    return items


def ac_refine(coefficients, ss, se, al, table):
    """Section G.1.2.3: new coefficients of magnitude 1 placed by their runs of zeros, with the correction bits of those already
    non-zero buffered until the next code"""
    absolute = [abs(int(coefficients[ZIGZAG[k]])) >> al for k in range(64)]
    signs = [int(coefficients[ZIGZAG[k]]) < 0 for k in range(64)]
    last_new = max([k for k in range(ss, se + 1) if absolute[k] == 1] or [-1])
    items, run, buffered = [], 0, []
    for k in range(ss, se + 1):
        value = absolute[k]
        if value == 0:
            run += 1
            continue
        while run > 15 and k <= last_new:
            items.append(('ac', table, 0xF0, 0, 0))
            items += [('bits', None, None, b, 1) for b in buffered]
            buffered, run = [], run - 16
        if value > 1:
            buffered.append(value & 1)
            continue
        items.append(('ac', table, (run << 4) | 1, 0 if signs[k] else 1, 1))
        items += [('bits', None, None, b, 1) for b in buffered]
        buffered, run = [], 0
    if run or buffered:
        items.append(('ac', table, 0x00, 0, 0))
        items += [('bits', None, None, b, 1) for b in buffered]
    return items


def restart_intervals(frame, scan, restart):
    """The scan's blocks in order, split where a restart marker goes"""
    order = block_order(frame, scan.comps)
    if not restart:
        return [order]
    intervals = {}
    for entry in order:
        intervals.setdefault(entry[0] // restart, []).append(entry)
    return [intervals[key] for key in sorted(intervals)]


def huffman_scan(frame, scan, tables, restart):
    """A Huffman DCT scan's entropy-coded data, an RST marker after each restart interval but the last, predictions starting again
    after each; tables maps ('dc' or 'ac', index) to a table"""
    out = bytearray()
    intervals = restart_intervals(frame, scan, restart)
    for number, interval in enumerate(intervals):
        bits = Bits()
        for _, _, items in huffman_symbols(frame, scan, interval):
            for kind, table, symbol, extra, length in items:
                if kind == 'bits':
                    bits.put(extra, 1)
                else:
                    tables[(kind, table)].put(bits, symbol)
                    if length:
                        bits.put(extra, length)
        out += bits.flush()
        if number + 1 < len(intervals):
            out += bytes([0xFF, 0xD0 + number % 8])
    return bytes(out)


def collect_frequencies(frame, scan, restart):
    freq = {}
    for interval in restart_intervals(frame, scan, restart):
        for _, _, items in huffman_symbols(frame, scan, interval):
            for kind, table, symbol, _, _ in items:
                if kind != 'bits':
                    freq.setdefault((kind, table), {}).setdefault(symbol, 0)
                    freq[(kind, table)][symbol] += 1
    return freq


def arithmetic_scan(frame, scan, progressive, conditioning, restart):
    """An arithmetic-coded DCT scan per Annex F (sequential) and G.1.3 (progressive), statistics as the decoder keeps them"""
    order = block_order(frame, scan.comps)
    out = bytearray()
    coder = Arithmetic()
    dc_stats = {t: [0] * 64 for t in range(4)}
    ac_stats = {t: [0] * 256 for t in range(4)}
    fixed = [113]
    predictors, contexts = {}, {}

    def reset():
        for ci in scan.comps:
            comp = frame.components[ci]
            if not progressive or (scan.ss == 0 and scan.ah == 0):
                dc_stats[comp.dc] = [0] * 64
                predictors[ci], contexts[ci] = 0, 0
            if not progressive or scan.ss != 0:
                ac_stats[comp.ac] = [0] * 256

    def encode_dc(comp, ci, diff):
        stats, table = dc_stats[comp.dc], comp.dc
        low, high = conditioning.get(('dc', table), (0, 1))
        base = contexts[ci]
        if diff == 0:
            coder.encode(stats, base, 0)
            contexts[ci] = 0
            return
        coder.encode(stats, base, 1)
        sign = 1 if diff < 0 else 0
        coder.encode(stats, base + 1, sign)
        index = base + 2 + sign
        m = abs(diff) - 1
        if m == 0:
            coder.encode(stats, index, 0)
            mag = 0
        else:
            coder.encode(stats, index, 1)
            mag = 1
            index = 20
            while m >= (mag << 1):
                coder.encode(stats, index, 1)
                mag <<= 1
                index += 1
            coder.encode(stats, index, 0)
        if mag < ((1 << low) >> 1):
            contexts[ci] = 0
        elif mag > ((1 << high) >> 1):
            contexts[ci] = 12 + sign * 4
        else:
            contexts[ci] = 4 + sign * 4
        index += 14
        bit = mag >> 1
        while bit:
            coder.encode(stats, index, 1 if m & bit else 0)
            bit >>= 1

    def encode_ac(comp, values, ss, se):
        stats, k1 = ac_stats[comp.ac], conditioning.get(('ac', comp.ac), 5)
        last = 0
        for k in range(se, ss - 1, -1):
            if values[k]:
                last = k
                break
        k = ss
        while k <= se:
            index = 3 * (k - 1)
            if last < k:
                coder.encode(stats, index, 1)
                return
            coder.encode(stats, index, 0)
            while values[k] == 0:
                coder.encode(stats, index + 1, 0)
                index += 3
                k += 1
            coder.encode(stats, index + 1, 1)
            value = values[k]
            coder.encode(fixed, 0, 1 if value < 0 else 0)
            m = abs(value) - 1
            index += 2
            if m == 0:
                coder.encode(stats, index, 0)
                mag = 0
            else:
                coder.encode(stats, index, 1)
                if m == 1:
                    coder.encode(stats, index, 0)
                    mag = 1
                else:
                    coder.encode(stats, index, 1)
                    mag = 2
                    index = 189 if k <= k1 else 217
                    while m >= (mag << 1):
                        coder.encode(stats, index, 1)
                        mag <<= 1
                        index += 1
                    coder.encode(stats, index, 0)
            index += 14
            bit = mag >> 1
            while bit:
                coder.encode(stats, index, 1 if m & bit else 0)
                bit >>= 1
            k += 1

    def encode_ac_refine(comp, coefficients, ss, se, al):
        stats = ac_stats[comp.ac]
        absolute = [abs(int(coefficients[ZIGZAG[k]])) for k in range(64)]
        signs = [int(coefficients[ZIGZAG[k]]) < 0 for k in range(64)]
        end = 0
        for k in range(se, 0, -1):
            if absolute[k] >> al:
                end = k
                break
        previous_end = 0
        for k in range(end, 0, -1):
            if absolute[k] >> (al + 1):
                previous_end = k
                break
        k = ss
        while k <= end:
            index = 3 * (k - 1)
            if k > previous_end:
                coder.encode(stats, index, 0)
            while True:
                m = absolute[k] >> al
                if m:
                    if m >> 1:
                        coder.encode(stats, index + 2, m & 1)
                    else:
                        coder.encode(stats, index + 1, 1)
                        coder.encode(fixed, 0, 1 if signs[k] else 0)
                    break
                coder.encode(stats, index + 1, 0)
                index += 3
                k += 1
            k += 1
        if k <= se:
            coder.encode(stats, 3 * (k - 1), 1)

    reset()
    current = -1
    number = 0
    for mcu, ci, by, bx in order:
        if restart and mcu != current and mcu > 0 and mcu % restart == 0:
            out += coder.finish() + bytes([0xFF, 0xD0 + number % 8])
            number += 1
            coder = Arithmetic()
            reset()
        current = mcu
        comp = frame.components[ci]
        coefficients = frame.blocks[ci][by, bx]
        if not progressive:
            value = int(coefficients[0])
            encode_dc(comp, ci, value - predictors[ci])
            predictors[ci] = value
            encode_ac(comp, [0] + [int(coefficients[ZIGZAG[k]]) for k in range(1, 64)], 1, 63)
        elif scan.ss == 0 and scan.ah == 0:
            value = int(coefficients[0]) >> scan.al
            encode_dc(comp, ci, value - predictors[ci])
            predictors[ci] = value
        elif scan.ss == 0:
            coder.encode(fixed, 0, (int(coefficients[0]) >> scan.al) & 1)
        elif scan.ah == 0:
            encode_ac(comp, [0] + [magnitude(int(coefficients[ZIGZAG[k]]), scan.al) for k in range(1, 64)], scan.ss, scan.se)
        else:
            encode_ac_refine(comp, coefficients, scan.ss, scan.se, scan.al)
    out += coder.finish()
    return bytes(out)


def lossless_scan(frame, comp_indices, predictor, pt, table, restart_rows):
    """Annex H: each sample's difference from its prediction, Huffman coded with the given table (one for every component here)"""
    interleaved = len(comp_indices) > 1
    shifted = {ci: frame.samples[ci][0] >> pt for ci in comp_indices}
    initial = 1 << (frame.precision - pt - 1)
    rows = frame.mcus_high if interleaved else frame.samples[comp_indices[0]][2]
    cols = frame.mcus_wide if interleaved else frame.samples[comp_indices[0]][1]

    def predict(ci, y, x, first_row):
        s = shifted[ci]
        if first_row:
            return initial if x == 0 else int(s[y, x - 1])
        if x == 0:
            return int(s[y - 1, 0])
        a, b, c = int(s[y, x - 1]), int(s[y - 1, x]), int(s[y - 1, x - 1])
        return [None, a, b, c, a + b - c, a + ((b - c) >> 1), b + ((a - c) >> 1), (a + b) >> 1][predictor]

    differences = []
    for row in range(rows):
        restart_here = restart_rows and row > 0 and row % restart_rows == 0
        first_of_interval = row == 0 or restart_here
        mcu_items = []
        for col in range(cols):
            items = []
            for ci in comp_indices:
                comp = frame.components[ci]
                nv, nh = (comp.v, comp.h) if interleaved else (1, 1)
                for v in range(nv):
                    for h in range(nh):
                        y, x = row * nv + v, col * nh + h
                        pred = predict(ci, y, x, first_of_interval and v == 0)
                        diff = (int(shifted[ci][y, x]) - pred) & 0xFFFF
                        if diff >= 0x8000:
                            diff -= 0x10000
                        items.append(diff)
            mcu_items.append(items)
        differences.append((restart_here, mcu_items))

    freq = {}
    for _, mcus in differences:
        for items in mcus:
            for diff in items:
                size = 16 if diff == -32768 else category(diff)
                freq[size] = freq.get(size, 0) + 1
    huffman = optimal_huffman(freq) if table is None else table
    out, bits, number = bytearray(), Bits(), 0
    for restart_here, mcus in differences:
        if restart_here:
            out += bits.flush() + bytes([0xFF, 0xD0 + number % 8])
            number += 1
            bits = Bits()
        for items in mcus:
            for diff in items:
                if diff == -32768:
                    huffman.put(bits, 16)
                    continue
                size = category(diff)
                huffman.put(bits, size)
                if size:
                    bits.put(value_bits(diff, size), size)
    out += bits.flush()
    return huffman, bytes(out)


def app_markers(jfif=False, adobe=None, exif_orientation=None, icc=None):
    out = b''
    if jfif:
        out += marker(0xE0, b'JFIF\x00\x01\x01\x00\x00\x01\x00\x01\x00\x00')
    if exif_orientation is not None:
        tiff = b'MM\x00\x2a' + struct.pack('>I', 8) + struct.pack('>H', 2)
        tiff += struct.pack('>HHI', 0x010F, 2, 4) + b'DXR\x00'
        tiff += struct.pack('>HHIHH', 0x0112, 3, 1, exif_orientation, 0) + struct.pack('>I', 0)
        out += marker(0xE1, b'Exif\x00\x00' + tiff)
    if icc is not None:
        pieces = [icc[i:i + 100] for i in range(0, len(icc), 100)]
        for index, piece in enumerate(pieces):
            out += marker(0xE2, b'ICC_PROFILE\x00' + bytes([index + 1, len(pieces)]) + piece)
    if adobe is not None:
        out += marker(0xEE, b'Adobe' + struct.pack('>HHHB', 100, 0, 0, adobe))
    return out


def dct_file(frame, code, scans, arithmetic=False, restart=0, conditioning=None, std_tables=False, wide_quant=False, apps=b'',
             noninterleaved_dqt=False):
    """A DCT frame and its scans; Huffman tables are Annex K's when std_tables (and then left out of the file) or optimal ones"""
    quants = sorted(set((c.quant_index, tuple(c.quant)) for c in frame.components))
    out = b'\xFF\xD8' + apps
    for index, table in quants:
        out += dqt(index, list(table), wide_quant)
    out += sof(code, frame)
    if restart:
        out += marker(0xDD, struct.pack('>H', restart))
    progressive = code in (0xC2, 0xCA)
    if arithmetic and conditioning:
        body = b''
        for (kind, table), value in sorted(conditioning.items()):
            if kind == 'dc':
                body += bytes([table, (value[1] << 4) | value[0]])
            else:
                body += bytes([0x10 | table, value])
        out += marker(0xCC, body)
    for scan in scans:
        comps = [frame.components[ci] for ci in scan.comps]
        if arithmetic:
            data = arithmetic_scan(frame, scan, progressive, conditioning or {}, restart)
        else:
            tables = {}
            if std_tables:
                for c in comps:
                    tables[('dc', c.dc)] = Huffman(*(STD_DC_LUMA if c.dc == 0 else STD_DC_CHROMA))
                    tables[('ac', c.ac)] = Huffman(*(STD_AC_LUMA if c.ac == 0 else STD_AC_CHROMA))
            else:
                freq = collect_frequencies(frame, scan, restart)
                body = b''
                for (kind, table), symbols in sorted(freq.items()):
                    tables[(kind, table)] = optimal_huffman(symbols)
                    body += tables[(kind, table)].segment(0 if kind == 'dc' else 1, table)
                if body:
                    out += marker(0xC4, body)
            data = huffman_scan(frame, scan, tables, restart)
        out += sos(comps, scan.ss, scan.se, scan.ah, scan.al) + data
    return out + b'\xFF\xD9'


def rgba_crc(pixels, maximum):
    """CRC-32 of the decode as the reader gives it: RGBA bytes, or 16-bit little-endian RGBA past 8 bits"""
    h, w = pixels.shape[:2]
    if pixels.shape[2] == 1:
        pixels = np.repeat(pixels, 3, axis=2)
    alpha = np.full((h, w, 1), maximum, dtype=np.int64)
    rgba = np.concatenate([pixels.astype(np.int64), alpha], axis=2)
    data = rgba.astype(np.uint8 if maximum <= 255 else '<u2').tobytes()
    return zlib.crc32(data) & 0xFFFFFFFF


def libjpeg_decode(path):
    inp = oiio.ImageInput.open(path)
    if not inp:
        raise RuntimeError(oiio.geterror())
    spec = inp.spec()
    pixels = inp.read_image(0, 0, 0, spec.nchannels, 'uint8')
    inp.close()
    return pixels.astype(np.int64)


FIXTURES = {}


def save(name, data, expect):
    with open(os.path.join(OUT, name), 'wb') as f:
        f.write(data)
    FIXTURES[name] = expect


def ycbcr_frame(width, height, factors, seed, precision=8, quant_scale=1.0):
    maximum = (1 << precision) - 1
    rgb = picture(width, height, 3, maximum, seed)
    ycc = to_ycbcr(rgb, maximum)
    scale = 16 if precision == 12 else 1
    lq = [max(1, int(round(q * quant_scale * scale / 4))) for q in LUMA_QUANT]
    cq = [max(1, int(round(q * quant_scale * scale / 4))) for q in CHROMA_QUANT]
    comps = []
    for index, (h, v) in enumerate(factors):
        comp = Component(index + 1, h, v, lq if index == 0 else cq, 0 if index == 0 else 1, 0 if index == 0 else 1)
        comp.quant_index = 0 if index == 0 else 1
        comps.append(comp)
    return Frame([ycc[..., i] for i in range(3)], comps, precision)


def grey_frame(width, height, seed, precision=8):
    maximum = (1 << precision) - 1
    grey = picture(width, height, 1, maximum, seed)[..., 0]
    scale = 16 if precision == 12 else 1
    comp = Component(1, 1, 1, [max(1, q * scale // 4) for q in LUMA_QUANT])
    comp.quant_index = 0
    return Frame([grey], [comp], precision)


def expect_libjpeg(name):
    pixels = libjpeg_decode(os.path.join(OUT, name))
    return {'width': int(pixels.shape[1]), 'height': int(pixels.shape[0]), 'channels': int(pixels.shape[2]), 'crc': rgba_crc(pixels, 255),
            'check': 'libjpeg-turbo'}


def write_dct(name, frame, code, scans, **kwargs):
    save(name, dct_file(frame, code, scans, **kwargs), None)
    FIXTURES[name] = expect_libjpeg(name)


def write_dct12(name, frame, code, scans, colour, **kwargs):
    """A 12-bit fixture, unsubsampled: the samples a floating-point decode of its own coefficients gives, with a tolerance that allows
    the integer IDCT's and the colour conversion's rounding"""
    save(name, dct_file(frame, code, scans, **kwargs), None)
    planes = []
    for ci, comp in enumerate(frame.components):
        decoded = float_decode(frame.blocks[ci], comp.quant, 12)
        fh, fv = frame.hmax // comp.h, frame.vmax // comp.v
        planes.append(np.repeat(np.repeat(decoded, fv, axis=0), fh, axis=1)[:frame.height, :frame.width])
    if colour:
        y, cb, cr = planes[0], planes[1] - 2048, planes[2] - 2048
        rgb = np.stack([y + 1.402 * cr, y - 0.34414 * cb - 0.71414 * cr, y + 1.772 * cb], axis=-1)
    else:
        rgb = np.repeat(planes[0][..., None], 3, axis=2)
    rgb = np.clip(np.round(rgb), 0, 4095).astype('<u2')
    rgba = np.concatenate([rgb, np.full(rgb.shape[:2] + (1,), 4095, dtype='<u2')], axis=2)
    with open(os.path.join(OUT, name + '.ref'), 'wb') as f:
        f.write(rgba.tobytes())
    FIXTURES[name] = {'width': frame.width, 'height': frame.height, 'channels': 3 if colour else 1, 'check': 'near', 'tolerance': 4}


def main():
    os.makedirs(OUT, exist_ok=True)

    # OpenImageIO's libjpeg-turbo writer: its progressive script (spectral selection, successive approximation, runs of end-of-band
    # codes across blocks) and the subsampling it offers
    for name, attrs, channels in [('oiio_progressive.jpg', {'jpeg:progressive': 1}, 3), ('oiio_progressive_grey.jpg', {'jpeg:progressive': 1}, 1),
                                  ('oiio_422.jpg', {'jpeg:subsampling': '4:2:2'}, 3), ('oiio_411.jpg', {'jpeg:subsampling': '4:1:1'}, 3)]:
        pixels = picture(123, 77, channels, 255, len(name)).astype(np.uint8)
        spec = oiio.ImageSpec(123, 77, channels, 'uint8')
        spec.attribute('CompressionQuality', 85)
        for key, value in attrs.items():
            spec.attribute(key, value)
        out = oiio.ImageOutput.create(os.path.join(OUT, name))
        if not (out.open(os.path.join(OUT, name), spec) and out.write_image(pixels)):
            raise RuntimeError(oiio.geterror())
        out.close()
        FIXTURES[name] = expect_libjpeg(name)

    # Huffman, with this encoder's optimal tables unless Annex K's are taken (and then left out, as Motion JPEG leaves them)
    write_dct('baseline_440_restart_std.jpg', ycbcr_frame(53, 41, [(1, 2), (1, 1), (1, 1)], 1), 0xC0, [Scan([0, 1, 2])], restart=3, std_tables=True,
              apps=app_markers(jfif=True))
    write_dct('extended_mixed_noninterleaved.jpg', ycbcr_frame(45, 38, [(2, 2), (2, 1), (1, 2)], 2), 0xC1, [Scan([0]), Scan([1]), Scan([2])],
              wide_quant=True, apps=app_markers(jfif=True))
    write_dct('baseline_4x2.jpg', ycbcr_frame(70, 35, [(4, 2), (1, 1), (1, 1)], 3), 0xC0, [Scan([0, 1, 2])], restart=2, apps=app_markers(jfif=True))
    progression = [Scan([0, 1, 2], 0, 0, 0, 1), Scan([0], 1, 5, 0, 2), Scan([2], 1, 63, 0, 1), Scan([1], 1, 63, 0, 1), Scan([0], 6, 63, 0, 2),
                   Scan([0], 1, 63, 2, 1), Scan([0, 1, 2], 0, 0, 1, 0), Scan([2], 1, 63, 1, 0), Scan([1], 1, 63, 1, 0), Scan([0], 1, 63, 1, 0)]
    write_dct('progressive_restart.jpg', ycbcr_frame(67, 51, [(2, 2), (1, 1), (1, 1)], 4), 0xC2, progression, restart=5, apps=app_markers(jfif=True))
    write_dct('progressive_grey.jpg', grey_frame(61, 37, 5), 0xC2, [Scan([0], 0, 0, 0, 2), Scan([0], 0, 0, 2, 1), Scan([0], 1, 9, 0, 1),
              Scan([0], 10, 63, 0, 0), Scan([0], 0, 0, 1, 0), Scan([0], 1, 9, 1, 0)])

    # Adobe's markers: RGB without a transform, and CMYK and YCCK as Photoshop writes them, inverted
    rgb = picture(44, 30, 3, 255, 6)
    frame = Frame([rgb[..., i] for i in range(3)], [Component(ord('R'), 1, 1, LUMA_QUANT), Component(ord('G'), 1, 1, LUMA_QUANT),
                                                  Component(ord('B'), 1, 1, LUMA_QUANT)], 8)
    for comp in frame.components:
        comp.quant_index = 0
    write_dct('adobe_rgb.jpg', frame, 0xC0, [Scan([0, 1, 2])], apps=app_markers(adobe=0))
    cmyk = picture(40, 33, 4, 255, 7)
    frame = Frame([cmyk[..., i] for i in range(4)], [Component(i + 1, 1, 1, LUMA_QUANT) for i in range(4)], 8)
    for comp in frame.components:
        comp.quant_index = 0
    write_dct('adobe_cmyk.jpg', frame, 0xC0, [Scan([0, 1, 2, 3])], apps=app_markers(adobe=0))
    cmy = picture(42, 34, 3, 255, 8)
    ycc = to_ycbcr(255 - cmy, 255)
    k = picture(42, 34, 1, 255, 9)[..., 0]
    comps = [Component(1, 2, 2, LUMA_QUANT), Component(2, 1, 1, CHROMA_QUANT, 1, 1), Component(3, 1, 1, CHROMA_QUANT, 1, 1), Component(4, 2, 2, LUMA_QUANT)]
    for index, comp in enumerate(comps):
        comp.quant_index = 0 if index in (0, 3) else 1
    write_dct('adobe_ycck.jpg', Frame([ycc[..., 0], ycc[..., 1], ycc[..., 2], k], comps, 8), 0xC0, [Scan([0, 1, 2, 3])], apps=app_markers(adobe=2))

    # Exif's orientation and an ICC profile in three pieces, kept by the reader
    icc = bytes((i * 37 + 11) & 255 for i in range(250))
    write_dct('exif_icc_grey.jpg', grey_frame(30, 20, 10), 0xC0, [Scan([0])], apps=app_markers(jfif=True, exif_orientation=6, icc=icc))
    FIXTURES['exif_icc_grey.jpg'].update({'orientation': 6, 'icc_crc': zlib.crc32(icc) & 0xFFFFFFFF, 'icc_size': len(icc)})

    # Arithmetic coding: sequential with its own conditioning and restarts, and progressive with refinement
    write_dct('arithmetic_sequential.jpg', ycbcr_frame(59, 43, [(2, 2), (1, 1), (1, 1)], 11), 0xC9, [Scan([0, 1, 2])], arithmetic=True, restart=4,
              conditioning={('dc', 0): (1, 4), ('dc', 1): (0, 2), ('ac', 0): 3, ('ac', 1): 9}, apps=app_markers(jfif=True))
    write_dct('arithmetic_progressive.jpg', ycbcr_frame(51, 39, [(2, 1), (1, 1), (1, 1)], 12), 0xCA, progression, arithmetic=True, restart=3,
              apps=app_markers(jfif=True))
    write_dct('arithmetic_grey.jpg', grey_frame(35, 29, 13), 0xC9, [Scan([0])], arithmetic=True, apps=app_markers(jfif=True))

    # 12 bits: extended Huffman, progressive and arithmetic
    write_dct12('extended12_444.jpg', ycbcr_frame(41, 27, [(1, 1), (1, 1), (1, 1)], 14, precision=12), 0xC1, [Scan([0, 1, 2])], True, wide_quant=True,
                apps=app_markers(jfif=True))
    write_dct12('progressive12_grey.jpg', grey_frame(37, 25, 15, precision=12), 0xC2, [Scan([0], 0, 0, 0, 1), Scan([0], 1, 63, 0, 2),
                Scan([0], 0, 0, 1, 0), Scan([0], 1, 63, 2, 1), Scan([0], 1, 63, 1, 0)], False, wide_quant=True)
    write_dct12('arithmetic12_444.jpg', ycbcr_frame(33, 26, [(1, 1), (1, 1), (1, 1)], 16, precision=12), 0xC9, [Scan([0, 1, 2])], True,
                arithmetic=True, wide_quant=True, apps=app_markers(jfif=True))

    # Lossless: every predictor, point transforms, restarts by MCU rows, sampling, and 8, 12 and 16 bits; each must decode exactly
    for name, precision, channels, factors, scans, restart_rows in [
            ('lossless8_rgb_predictors.jpg', 8, 3, [(1, 1)] * 3, [([0], 1, 0), ([1], 4, 0), ([2], 7, 0)], 0),
            ('lossless8_grey_p2.jpg', 8, 1, [(1, 1)], [([0], 2, 0)], 0),
            ('lossless8_grey_p3.jpg', 8, 1, [(1, 1)], [([0], 3, 1)], 4),
            ('lossless12_grey_p6.jpg', 12, 1, [(1, 1)], [([0], 6, 0)], 3),
            ('lossless16_grey_p5.jpg', 16, 1, [(1, 1)], [([0], 5, 2)], 0),
            ('lossless16_grey_halves.jpg', 16, 1, [(1, 1)], [([0], 1, 0)], 0),
            ('lossless8_rgb_sampled.jpg', 8, 3, [(2, 2), (1, 1), (2, 1)], [([0, 1, 2], 4, 0)], 2)]:
        maximum = (1 << precision) - 1
        source = picture(39, 26, channels, maximum, precision * 7 + channels)
        if name == 'lossless16_grey_halves.jpg':
            # Half the range from one sample to the next, the one difference of 16 bits, which is coded without any
            source = np.resize(np.array([0, 32768, 0, 32768, 65535, 32767, 1, 32769, 5], np.int64), source.shape)
        comps = [Component(i + 1, h, v, None) for i, (h, v) in enumerate(factors)]
        for comp in comps:
            comp.quant_index = 0
        frame = Frame([source[..., i] for i in range(channels)], comps, precision, lossless=True)
        out = b'\xFF\xD8' + sof(0xC3, frame)
        if restart_rows:
            columns = frame.mcus_wide if len(scans[0][0]) > 1 else frame.samples[scans[0][0][0]][1]
            out += marker(0xDD, struct.pack('>H', restart_rows * columns))
        decoded_planes = {}
        for comp_indices, predictor, pt in scans:
            huffman, data = lossless_scan(frame, comp_indices, predictor, pt, None, restart_rows)
            for ci in comp_indices:
                frame.components[ci].dc = 0
                sampled, sw, sh = frame.samples[ci]
                decoded_planes[ci] = ((sampled >> pt) << pt)
            out += marker(0xC4, huffman.segment(0, 0)) + sos([frame.components[ci] for ci in comp_indices], predictor, 0, 0, pt) + data
        out += b'\xFF\xD9'
        save(name, out, None)
        # What it decodes to: each component's samples back, upsampled by replication (no fancy upsampling without a DCT), RGB as is
        planes = []
        for ci, comp in enumerate(frame.components):
            fh, fv = frame.hmax // comp.h, frame.vmax // comp.v
            planes.append(np.repeat(np.repeat(decoded_planes[ci], fv, axis=0), fh, axis=1)[:frame.height, :frame.width])
        pixels = np.stack(planes, axis=-1)
        FIXTURES[name] = {'width': frame.width, 'height': frame.height, 'channels': channels, 'crc': rgba_crc(pixels, maximum), 'check': 'exact',
                          'precision': precision}

    # Cut short: the rest of the image is left as libjpeg leaves it
    whole = dct_file(ycbcr_frame(48, 40, [(2, 2), (1, 1), (1, 1)], 17), 0xC0, [Scan([0, 1, 2])], apps=app_markers(jfif=True))
    save('truncated.jpg', whole[:len(whole) * 2 // 3], None)
    try:
        FIXTURES['truncated.jpg'] = expect_libjpeg('truncated.jpg')
        FIXTURES['truncated.jpg']['warnings'] = True
    except RuntimeError as error:
        print('truncated.jpg:', error)
        del FIXTURES['truncated.jpg']

    with open(os.path.join(OUT, 'jpeg_fixtures.json'), 'w', newline='\n') as f:
        json.dump(FIXTURES, f, indent=1, sort_keys=True)
        f.write('\n')
    print(len(FIXTURES), 'fixtures')


main()
