# Writes the TIFF fixtures through OpenImageIO, each 37 x 21 pixels whose samples come from a formula the tests compute again, for channel
# c of pixel (x, y): 8-bit (x * 7 + y * 13 + c * 61 + 5) & 255; 16-bit (x * 1031 + y * 2053 + c * 4099 + 17) & 65535, which signed
# 16-bit wraps; floats (x - 10) / 4 + y / 8 - c / 2, which halves hold exactly. Run with Blender 5.2's Python, which has OpenImageIO 3.1
# and libtiff 4.7: python -I write_tiff_fixtures.py <fixture folder> [name... | jpeg]
import sys, os
import numpy as np
import OpenImageIO as oiio

WIDTH, HEIGHT = 37, 21


def pattern8(channels):
    y, x, c = np.meshgrid(np.arange(HEIGHT), np.arange(WIDTH), np.arange(channels), indexing='ij')
    return ((x * 7 + y * 13 + c * 61 + 5) & 255).astype(np.uint8)


def pattern16(channels):
    y, x, c = np.meshgrid(np.arange(HEIGHT), np.arange(WIDTH), np.arange(channels), indexing='ij')
    return ((x * 1031 + y * 2053 + c * 4099 + 17) & 65535).astype(np.uint16)


def patternfloat(channels, dtype):
    y, x, c = np.meshgrid(np.arange(HEIGHT), np.arange(WIDTH), np.arange(channels), indexing='ij')
    return ((x - 10) * 0.25 + y * 0.125 - c * 0.5).astype(dtype)


TYPES = {'uint8': 'uint8', 'uint16': 'uint16', 'uint32': 'uint', 'int16': 'int16', 'float16': 'half', 'float32': 'float', 'float64': 'double'}

# name: channel names, the pixels and the attributes OpenImageIO writes them with
FIXTURES = {
    'grey8':       (('Y',), lambda: pattern8(1), {}),
    'greyalpha8':  (('Y', 'A'), lambda: pattern8(2), {'oiio:UnassociatedAlpha': 1}),
    'rgb8':        (('R', 'G', 'B'), lambda: pattern8(3), {}),
    'rgba8':       (('R', 'G', 'B', 'A'), lambda: pattern8(4), {'oiio:UnassociatedAlpha': 1}),
    'rgba8_assoc': (('R', 'G', 'B', 'A'), lambda: pattern8(4), {}),
    'rgb8_strips': (('R', 'G', 'B'), lambda: pattern8(3), {'tiff:RowsPerStrip': 4}),
    'rgb8_lzw':          (('R', 'G', 'B'), lambda: pattern8(3), {'compression': 'lzw'}),
    'rgba8_lzw':         (('R', 'G', 'B', 'A'), lambda: pattern8(4), {'compression': 'lzw', 'oiio:UnassociatedAlpha': 1}),
    'grey8_lzw_strips':  (('Y',), lambda: pattern8(1), {'compression': 'lzw', 'tiff:RowsPerStrip': 4}),
    'rgb8_zip':          (('R', 'G', 'B'), lambda: pattern8(3), {'compression': 'zip'}),
    'greyalpha8_zip':    (('Y', 'A'), lambda: pattern8(2), {'compression': 'zip', 'oiio:UnassociatedAlpha': 1}),
    'rgb8_packbits':     (('R', 'G', 'B'), lambda: pattern8(3), {'compression': 'packbits'}),
    'rgba8_packbits':    (('R', 'G', 'B', 'A'), lambda: pattern8(4), {'compression': 'packbits', 'oiio:UnassociatedAlpha': 1}),
    'rgb8_tiles':        (('R', 'G', 'B'), lambda: pattern8(3), {'tiles': 16}),
    'rgba8_tiles_lzw':   (('R', 'G', 'B', 'A'), lambda: pattern8(4), {'tiles': 16, 'compression': 'lzw', 'oiio:UnassociatedAlpha': 1}),
    'rgb8_planar':       (('R', 'G', 'B'), lambda: pattern8(3), {'planarconfig': 'separate'}),
    'rgb8_planar_lzw':   (('R', 'G', 'B'), lambda: pattern8(3), {'planarconfig': 'separate', 'compression': 'lzw', 'tiff:RowsPerStrip': 8}),
    'rgba8_tiles_planar_zip': (('R', 'G', 'B', 'A'), lambda: pattern8(4), {'tiles': 16, 'planarconfig': 'separate', 'compression': 'zip', 'oiio:UnassociatedAlpha': 1}),
    'rgb16':             (('R', 'G', 'B'), lambda: pattern16(3), {}),
    'grey16_lzw':        (('Y',), lambda: pattern16(1), {'compression': 'lzw'}),
    'rgba16_zip':        (('R', 'G', 'B', 'A'), lambda: pattern16(4), {'compression': 'zip', 'oiio:UnassociatedAlpha': 1}),
    'rgb16_tiles_lzw':   (('R', 'G', 'B'), lambda: pattern16(3), {'tiles': 16, 'compression': 'lzw'}),
    'grey16s':           (('Y',), lambda: pattern16(1).view(np.int16), {}),
    'rgbahalf':          (('R', 'G', 'B', 'A'), lambda: patternfloat(4, np.float16), {'oiio:UnassociatedAlpha': 1, 'tiff:half': 1}),
    'rgbfloat':          (('R', 'G', 'B'), lambda: patternfloat(3, np.float32), {}),
    'rgbfloat_zip':      (('R', 'G', 'B'), lambda: patternfloat(3, np.float32), {'compression': 'zip'}),
    'rgbafloat_lzw':     (('R', 'G', 'B', 'A'), lambda: patternfloat(4, np.float32), {'compression': 'lzw', 'oiio:UnassociatedAlpha': 1}),
    'rgbhalf_tiles_zip': (('R', 'G', 'B'), lambda: patternfloat(3, np.float16), {'tiles': 16, 'compression': 'zip', 'tiff:half': 1}),
    'rgba8_bigtiff_lzw': (('R', 'G', 'B', 'A'), lambda: pattern8(4), {'compression': 'lzw', 'tiff:bigtiff': 1, 'oiio:UnassociatedAlpha': 1}),
    'greydouble_zip':    (('Y',), lambda: patternfloat(1, np.float64), {'compression': 'zip'}),
}

folder, names = sys.argv[1], [name for name in sys.argv[2:] if name in FIXTURES] if sys.argv[2:] else list(FIXTURES)
for name in names:
    channels, make, attributes = FIXTURES[name]
    pixels = make()
    spec = oiio.ImageSpec(WIDTH, HEIGHT, len(channels), oiio.TypeDesc(TYPES[pixels.dtype.name]))
    spec.channelnames = channels
    spec.alpha_channel = channels.index('A') if 'A' in channels else -1
    spec.attribute('compression', attributes.get('compression', 'none'))
    spec.attribute('tiff:write_exif', 0)
    spec.attribute('DateTime', '2026:12:18 00:00:00')
    for key, value in attributes.items():
        if key == 'tiles':
            spec.tile_width = spec.tile_height = value
        elif key != 'compression':
            spec.attribute(key, value)
    path = os.path.join(folder, name + '.tif')
    output = oiio.ImageOutput.create(path)
    if not output.open(path, spec) or not output.write_image(pixels):
        raise RuntimeError(name + ': ' + output.geterror())
    output.close()

    # Read back through OpenImageIO, asked to leave unassociated alpha as stored
    config = oiio.ImageSpec()
    config.attribute('oiio:UnassociatedAlpha', 1)
    check = oiio.ImageInput.open(path, config)
    back = check.read_image(format=TYPES[pixels.dtype.name])
    check.close()
    if not np.array_equal(back.reshape(pixels.shape), pixels):
        raise RuntimeError(name + " doesn't read back as written")
    print(path)


# JPEG-compressed TIFFs, which this libtiff can't write: each strip or tile is a JPEG OpenImageIO's libjpeg-turbo writes, in YCbCr without
# chroma subsampling, put together into a TIFF by hand. The strips share their tables through JPEGTables, each strip keeping only its frame
# and scan; the tiles keep whole JPEGs. Beside each, <name>_libjpeg.tif holds libjpeg-turbo's own decode of the same JPEGs, uncompressed
import struct


def encode_jpeg(block, folder):
    path = os.path.join(folder, '_block.jpg')
    spec = oiio.ImageSpec(block.shape[1], block.shape[0], 3, oiio.TypeDesc('uint8'))
    spec.attribute('compression', 'jpeg:90')
    spec.attribute('jpeg:subsampling', '4:4:4')
    output = oiio.ImageOutput.create(path)
    if not output.open(path, spec) or not output.write_image(np.ascontiguousarray(block)):
        raise RuntimeError(output.geterror())
    output.close()
    data = open(path, 'rb').read()
    check = oiio.ImageInput.open(path)
    decoded = check.read_image(format='uint8')
    check.close()
    os.remove(path)
    return data, decoded


# A JPEG's tables (DQT and DHT) and the rest, without its application markers
def split_jpeg(data):
    tables, rest, at = b'', b'', 2
    while at < len(data):
        marker = data[at + 1]
        if marker == 0xDA:
            rest += data[at:]
            break
        length = struct.unpack('>H', data[at + 2:at + 4])[0]
        segment = data[at:at + 2 + length]
        if marker in (0xDB, 0xC4):
            tables += segment
        elif not 0xE0 <= marker <= 0xEF:
            rest += segment
        at += 2 + length
    return tables, rest


def write_tiff(path, entries, blocks):
    # entries: (tag, type, values or bytes); blocks become the strip or tile offsets and counts named by the two tags given
    offsets_tag, counts_tag, data = blocks
    body, offsets = b'', []
    for block in data:
        offsets.append(8 + len(body))
        body += block + (b'\0' if len(block) % 2 else b'')
    entries = entries + [(offsets_tag, 4, offsets), (counts_tag, 4, [len(block) for block in data])]
    entries.sort()
    sizes = {3: 2, 4: 4, 7: 1}
    directory = 8 + len(body)
    extra_at = directory + 2 + 12 * len(entries) + 4
    head, extra = struct.pack('<H', len(entries)), b''
    for tag, kind, values in entries:
        raw = values if kind == 7 else b''.join(struct.pack('<H' if kind == 3 else '<I', v) for v in values)
        count = len(raw) // sizes[kind]
        if len(raw) <= 4:
            head += struct.pack('<HHI', tag, kind, count) + raw.ljust(4, b'\0')
        else:
            head += struct.pack('<HHII', tag, kind, count, extra_at + len(extra))
            extra += raw + (b'\0' if len(raw) % 2 else b'')
    open(path, 'wb').write(b'II*\0' + struct.pack('<I', directory) + body + head + struct.pack('<I', 0) + extra)


def write_jpeg_fixture(folder, name, tiled):
    pixels = pattern8(3)
    size = 16
    blocks, references = [], np.zeros_like(pixels)
    across, down = ((WIDTH + size - 1) // size, (HEIGHT + size - 1) // size) if tiled else (1, (HEIGHT + size - 1) // size)
    for index in range(across * down):
        x, y = (index % across) * size, (index // across) * size
        if tiled:
            # Tiles are whole, the image's last row and column repeated past its edge
            ys = np.minimum(np.arange(y, y + size), HEIGHT - 1)
            xs = np.minimum(np.arange(x, x + size), WIDTH - 1)
            block = pixels[ys][:, xs]
        else:
            block = pixels[y:y + size]
        data, decoded = encode_jpeg(block, folder)
        rows, columns = min(size, HEIGHT - y), min(block.shape[1], WIDTH - x)
        references[y:y + rows, x:x + columns] = decoded[:rows, :columns]
        blocks.append(data)

    entries = [(256, 3, [WIDTH]), (257, 3, [HEIGHT]), (258, 3, [8, 8, 8]), (259, 3, [7]), (262, 3, [6]), (277, 3, [3]), (284, 3, [1]), (530, 3, [1, 1])]
    if tiled:
        entries += [(322, 3, [size]), (323, 3, [size])]
        write_tiff(os.path.join(folder, name + '.tif'), entries, (324, 325, blocks))
    else:
        tables = [split_jpeg(block)[0] for block in blocks]
        if any(t != tables[0] for t in tables):
            raise RuntimeError('the strips have different tables')
        strips = [b'\xFF\xD8' + split_jpeg(block)[1] for block in blocks]
        entries += [(278, 3, [size]), (347, 7, b'\xFF\xD8' + tables[0] + b'\xFF\xD9')]
        write_tiff(os.path.join(folder, name + '.tif'), entries, (273, 279, strips))

    spec = oiio.ImageSpec(WIDTH, HEIGHT, 3, oiio.TypeDesc('uint8'))
    spec.attribute('compression', 'none')
    spec.attribute('tiff:write_exif', 0)
    spec.attribute('DateTime', '2026:12:18 00:00:00')
    path = os.path.join(folder, name + '_libjpeg.tif')
    output = oiio.ImageOutput.create(path)
    if not output.open(path, spec) or not output.write_image(references):
        raise RuntimeError(output.geterror())
    output.close()
    print(os.path.join(folder, name + '.tif'))


if __name__ == '__main__' and (not sys.argv[2:] or 'jpeg' in sys.argv[2:]):
    write_jpeg_fixture(folder, 'rgb8_jpeg_strips', False)
    write_jpeg_fixture(folder, 'rgb8_jpeg_tiles', True)
    print('DONE')
