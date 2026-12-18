# Writes the TIFF fixtures through OpenImageIO, each 37 x 21 pixels whose samples come from a formula the tests compute again:
# 8-bit (x * 7 + y * 13 + c * 61 + 5) & 255, for channel c of pixel (x, y). Run with Blender 5.2's Python, which has OpenImageIO 3.1
# and libtiff 4.7: python -I write_tiff_fixtures.py <fixture folder> [name...]
import sys, os
import numpy as np
import OpenImageIO as oiio

WIDTH, HEIGHT = 37, 21


def pattern8(channels):
    y, x, c = np.meshgrid(np.arange(HEIGHT), np.arange(WIDTH), np.arange(channels), indexing='ij')
    return ((x * 7 + y * 13 + c * 61 + 5) & 255).astype(np.uint8)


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
}

folder, names = sys.argv[1], sys.argv[2:] or list(FIXTURES)
for name in names:
    channels, make, attributes = FIXTURES[name]
    pixels = make()
    spec = oiio.ImageSpec(WIDTH, HEIGHT, len(channels), oiio.TypeDesc(oiio.BASETYPE.UINT8) if pixels.dtype == np.uint8 else oiio.TypeDesc(pixels.dtype.name))
    spec.channelnames = channels
    spec.alpha_channel = channels.index('A') if 'A' in channels else -1
    spec.attribute('compression', attributes.get('compression', 'none'))
    spec.attribute('tiff:write_exif', 0)
    spec.attribute('DateTime', '2026:12:18 00:00:00')
    for key, value in attributes.items():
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
    back = check.read_image(format=pixels.dtype.name if pixels.dtype != np.uint8 else 'uint8')
    check.close()
    if not np.array_equal(back.reshape(pixels.shape), pixels):
        raise RuntimeError(name + " doesn't read back as written")
    print(path)
print('DONE')
