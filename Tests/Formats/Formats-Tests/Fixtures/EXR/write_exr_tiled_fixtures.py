# Writes tiled_<levels>_<codec>.exr through Blender's OpenImageIO, which writes tiles with OpenEXR itself: 69 x 37 pixels over x -3..65 and
# y 5..41, in 32 x 16 tiles so the last column and row of tiles are partial, with half R, G, B and a float Z. <levels> is one (one level),
# mipdown or mipup (mipmaps whose sizes round down or up). Every level holds ((x + y * 2 + c * 5 + l * 9) % 64) / 64, ramps compression
# shrinks, at its pixel (x, y) from its corner, for channel c in R, G, B, Z order and level l. Each tiled_mipdown_dwa*_openexr.exr is
# OpenEXR's own decode of that DWA file, uncompressed. OpenImageIO can't write ripmaps; the test builds its own. Run with:
# blender -b --factory-startup --python write_exr_tiled_fixtures.py -- <output folder>
import sys, os
import numpy as np
import OpenImageIO as oiio
out = sys.argv[sys.argv.index('--') + 1]
W, H, X0, Y0, TW, TH = 69, 37, -3, 5, 32, 16
NAMES = ('R', 'G', 'B', 'Z')
FORMATS = ('half', 'half', 'half', 'float')

def level_size(n, l, up):
    d = 1 << l
    return max((n + d - 1) // d if up else n // d, 1)

def make_spec(w, h, codec, up, levels):
    spec = oiio.ImageSpec(w, h, 4, 'half')
    spec.x, spec.y = X0, Y0
    spec.full_x, spec.full_y, spec.full_width, spec.full_height = X0, Y0, W, H
    spec.channelnames = NAMES
    spec.channelformats = FORMATS
    spec.tile_width, spec.tile_height = TW, TH
    spec.attribute('compression', codec)
    spec.attribute('openexr:roundingmode', up)
    if levels:
        spec.attribute('textureformat', 'Plain Texture')
        spec.attribute('openexr:levelmode', 1)
    return spec

def pattern(w, h, l):
    y, x = np.mgrid[0:h, 0:w]
    return np.stack([((x + y * 2 + c * 5 + l * 9) % 64) / 64.0 for c in range(4)], axis=-1).astype(np.float32)

def write(name, codec, levels, up, images):
    path = os.path.join(out, name)
    o = oiio.ImageOutput.create(path)
    for l, pixels in enumerate(images):
        h, w = pixels.shape[0], pixels.shape[1]
        if not o.open(path, make_spec(w, h, codec, up, levels), 'create' if l == 0 else 'AppendMIPLevel'):
            raise RuntimeError(o.geterror())
        if not o.write_image(pixels):
            raise RuntimeError(o.geterror())
    o.close()

def level_images(levels, up):
    if not levels:
        return [pattern(W, H, 0)]
    images, l = [], 0
    while True:
        w, h = level_size(W, l, up), level_size(H, l, up)
        images.append(pattern(w, h, l))
        if w == 1 and h == 1:
            return images
        l += 1

for codec in ('none', 'zip'):
    write('tiled_one_%s.exr' % codec, codec, False, 0, level_images(False, 0))
for codec in ('none', 'rle', 'zips', 'zip', 'piz', 'dwaa', 'dwab'):
    write('tiled_mipdown_%s.exr' % codec, codec, True, 0, level_images(True, 0))
for codec in ('none', 'zip', 'piz'):
    write('tiled_mipup_%s.exr' % codec, codec, True, 1, level_images(True, 1))

for codec in ('dwaa', 'dwab'):
    i = oiio.ImageInput.open(os.path.join(out, 'tiled_mipdown_%s.exr' % codec))
    decoded, l = [], 0
    while i.seek_subimage(0, l):
        decoded.append(i.read_image(0, l, 0, 4, 'float'))
        l += 1
    i.close()
    write('tiled_mipdown_%s_openexr.exr' % codec, 'none', True, 0, decoded)
print('DONE')
