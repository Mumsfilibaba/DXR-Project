# Writes deep_<layout>_<codec>.exr through Blender's OpenImageIO, which writes deep data with OpenEXR itself: 11 x 7 pixels over x 3..13 and
# y -2..4, scanline or in 4 x 4 tiles, uncompressed or in ZIPS (OpenImageIO writes ZIPS when asked for RLE or ZIP on deep data, so a tile's
# several lines stand in for ZIP's 16 a chunk). Pixel (x, y) from the data window's corner holds (x + 2y) % 4 samples, front to back;
# sample s has half A (s + 1) / 4, R ((x + s) % 4) / 4, G ((y + s) % 4) / 4 and B s / 4, uint ID x * 100 + y * 10 + s and float Z
# 1 + 2s + (x % 3) / 4. Run with: blender -b --factory-startup --python write_exr_deep_fixtures.py -- <output folder>
import sys, os
import OpenImageIO as oiio
out = sys.argv[sys.argv.index('--') + 1]
W, H, X0, Y0 = 11, 7, 3, -2
NAMES = ('A', 'B', 'G', 'ID', 'R', 'Z')
FORMATS = ('half', 'half', 'half', 'uint', 'half', 'float')

def sample_values(x, y, s):
    return {'A': (s + 1) / 4, 'R': ((x + s) % 4) / 4, 'G': ((y + s) % 4) / 4, 'B': s / 4, 'ID': x * 100 + y * 10 + s, 'Z': 1 + 2 * s + (x % 3) / 4}

def write(name, codec, tiled):
    spec = oiio.ImageSpec(W, H, len(NAMES), 'half')
    spec.x, spec.y = X0, Y0
    spec.full_x, spec.full_y, spec.full_width, spec.full_height = X0, Y0, W, H
    spec.channelnames = NAMES
    spec.channelformats = FORMATS
    spec.deep = True
    spec.attribute('compression', codec)
    if tiled:
        spec.tile_width, spec.tile_height = 4, 4

    deep = oiio.DeepData()
    deep.init(spec)
    for y in range(H):
        for x in range(W):
            deep.set_samples(y * W + x, (x + 2 * y) % 4)
    for y in range(H):
        for x in range(W):
            for s in range((x + 2 * y) % 4):
                values = sample_values(x, y, s)
                for c, n in enumerate(NAMES):
                    if n == 'ID':
                        deep.set_deep_value_uint(y * W + x, c, s, int(values[n]))
                    else:
                        deep.set_deep_value(y * W + x, c, s, float(values[n]))

    path = os.path.join(out, name)
    output = oiio.ImageOutput.create(path)
    if not output.open(path, spec) or not output.write_deep_image(deep):
        raise RuntimeError(output.geterror())
    output.close()

for codec in ('none', 'zips'):
    write('deep_scanline_%s.exr' % codec, codec, False)
    write('deep_tiled_%s.exr' % codec, codec, True)
print('DONE')
