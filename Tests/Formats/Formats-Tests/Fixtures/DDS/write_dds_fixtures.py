# Writes DDS files of blocks with random bits, sixteen of each mode a block's low bits can choose, and what OpenImageIO decodes them to:
#   bc7.dds       BC7 modes 0 to 7, as RGBA bytes in bc7.bin
#   bc6h_u.dds    BC6H's fourteen modes, unsigned, as RGB halves in bc6h_u.bin
#   bc6h_s.dds    the same blocks, signed, as RGB halves in bc6h_s.bin
# The reserved modes, which decoders give different colours, are left out. A row of the picture is one mode. Run with Blender 5.2's Python:
#   python -I write_dds_fixtures.py <fixture folder>
import os
import random
import struct
import sys

import numpy
import OpenImageIO as oiio

folder = sys.argv[1]
BLOCKS_PER_MODE = 16
BC7_UNORM = 98
BC6H_UF16 = 95
BC6H_SF16 = 96

# A BC6H block's mode is its low 2 bits, 0 or 1, or its low 5
BC6H_MODES = [(0, 2), (1, 2)] + [(mode, 5) for mode in (2, 6, 10, 14, 18, 22, 26, 30, 3, 7, 11, 15)]
BC7_MODES = [(1 << mode, mode + 1) for mode in range(8)]


def make_blocks(modes, seed):
    generator = random.Random(seed)
    data = b''
    for mode, bits in modes:
        for _ in range(BLOCKS_PER_MODE):
            value = generator.getrandbits(128)
            data += ((value >> bits << bits) | mode).to_bytes(16, 'little')
    return data


def write_dds(name, dxgi_format, rows, data):
    width, height = BLOCKS_PER_MODE * 4, rows * 4
    header = struct.pack('<4s7I44x', b'DDS ', 124, 0x81007, height, width, len(data), 0, 0)
    header += struct.pack('<2I4s5I', 32, 4, b'DX10', 0, 0, 0, 0, 0)
    header += struct.pack('<5I', 0x1000, 0, 0, 0, 0)
    header += struct.pack('<5I', dxgi_format, 3, 0, 1, 0)
    path = os.path.join(folder, name)
    with open(path, 'wb') as file:
        file.write(header + data)
    return path


def decode(path, name, kind, channels):
    image = oiio.ImageInput.open(path)
    if image is None:
        raise RuntimeError(oiio.geterror())
    pixels = image.read_image(0, 0, 0, channels, kind)
    if pixels is None:
        raise RuntimeError(image.geterror())
    print(name, image.spec().format, pixels.shape, pixels.dtype)
    with open(os.path.join(folder, name), 'wb') as file:
        file.write(numpy.ascontiguousarray(pixels).tobytes())


bc7 = make_blocks(BC7_MODES, 7)
bc6h = make_blocks(BC6H_MODES, 6)
decode(write_dds('bc7.dds', BC7_UNORM, len(BC7_MODES), bc7), 'bc7.bin', oiio.UINT8, 4)
decode(write_dds('bc6h_u.dds', BC6H_UF16, len(BC6H_MODES), bc6h), 'bc6h_u.bin', oiio.HALF, 3)
decode(write_dds('bc6h_s.dds', BC6H_SF16, len(BC6H_MODES), bc6h), 'bc6h_s.bin', oiio.HALF, 3)
