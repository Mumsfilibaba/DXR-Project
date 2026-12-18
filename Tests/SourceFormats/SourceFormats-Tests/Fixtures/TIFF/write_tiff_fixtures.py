# Writes the TIFF fixtures through OpenImageIO, each 37 x 21 pixels whose samples come from a formula the tests compute again, for channel
# c of pixel (x, y): 8-bit (x * 7 + y * 13 + c * 61 + 5) & 255; 16-bit (x * 1031 + y * 2053 + c * 4099 + 17) & 65535, which signed
# 16-bit wraps; floats (x - 10) / 4 + y / 8 - c / 2, which halves hold exactly. Run with Blender 5.2's Python, which has OpenImageIO 3.1
# and libtiff 4.7: python -I write_tiff_fixtures.py <fixture folder> [name...]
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
    'greydouble_zip':    (('Y',), lambda: patternfloat(1, np.float64), {'compression': 'zip'}),
}

folder, names = sys.argv[1], sys.argv[2:] or list(FIXTURES)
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
print('DONE')
