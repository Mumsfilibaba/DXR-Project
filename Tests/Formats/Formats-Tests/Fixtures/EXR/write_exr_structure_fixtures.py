# Writes the fixtures for a file's structure through OpenEXR 3.5's own Python bindings, and the luminance/chroma ones, which they can't
# write (they refuse subsampled channels), byte by byte. Each colour channel c of picture k holds ((x * 3 + y * 5 + c * 7 + k * 11) % 16) / 16 at
# pixel (x, y) from the data window's corner:
#   multipart_views.exr     parts left (view left, k 0) and right (view right, k 1), R, G, B, ZIP; diffuse (tiled 16 x 8, diffuse.R, G, B,
#                           k 2) and depth (Z only), 20 x 12
#   multiview_single.exr    one part viewing left and right: R, G, B (k 0), right.R, G, B (k 1), spec.R, G, B (k 3),
#                           spec.right.R, G, B (k 4), and albedo.R, G, B (k 5), which only the default view has
#   windows_inside.exr      RGBA (k 0) over data x 4..11, y 2..7 inside the display window 0..15, 0..9
#   windows_outside.exr     RGBA (k 0) over data x -2..9, y -1..6 beyond the display window 0..7, 0..5
#   chromaticities_aces.exr RGB in ACES AP0 primaries with its adopted neutral: red, green, blue, white and 18% grey, then black
#   chromaticities_xyz.exr  RGB that are CIE X, Y and Z, white E and no adopted neutral: D65 white and the Rec. 709 primaries
#   envmap_cube.exr         a cube map, faces 4 x 4 stacked +X, -X, +Y, -Y, +Z, -Z, face f all ((f + 1) / 8, 1 - f / 8, f / 16)
#   yc_rec709.exr           Y with RY and BY at half resolution both ways, 38 x 24 from the origin (OpenImageIO, which makes the
#                           references, converts no other), uncompressed
#   yc_aces_alpha.exr       the same with alpha, its luminance weighted by ACES AP0 primaries
# Run with Python 3.11 or later and the OpenEXR package (pip install OpenEXR==3.5.5): python write_exr_structure_fixtures.py <output folder>
import sys, os, struct
import numpy as np
import OpenEXR

out = sys.argv[1]
AP0 = (0.7347, 0.2653, 0.0, 1.0, 0.0001, -0.0770, 0.32168, 0.33767)

def pattern(w, h, k, channels=3):
    y, x = np.mgrid[0:h, 0:w]
    return np.stack([((x * 3 + y * 5 + c * 7 + k * 11) % 16) / 16.0 for c in range(channels)], axis=-1).astype(np.float16)

def header(compression=OpenEXR.ZIP_COMPRESSION, **extra):
    h = {'compression': compression, 'type': OpenEXR.scanlineimage}
    h.update(extra)
    return h

def windows(data_min, data_max, display_min, display_max):
    return {'dataWindow': (np.array(data_min, np.int32), np.array(data_max, np.int32)),
            'displayWindow': (np.array(display_min, np.int32), np.array(display_max, np.int32))}

def split(name_prefix, pixels):
    return {name_prefix + c: pixels[:, :, i].copy() for i, c in enumerate('RGBA'[:pixels.shape[2]])}

def write(name, h, channels):
    with OpenEXR.File(h, channels) as f:
        f.write(os.path.join(out, name))

# Parts, one per view, a tiled one and one without colour
tiles = OpenEXR.TileDescription()
tiles.xSize, tiles.ySize, tiles.mode, tiles.roundingMode = 16, 8, OpenEXR.ONE_LEVEL, OpenEXR.ROUND_DOWN
parts = [
    OpenEXR.Part(header(view='left'), {'RGB': pattern(20, 12, 0)}, 'left'),
    OpenEXR.Part(header(view='right'), {'RGB': pattern(20, 12, 1)}, 'right'),
    OpenEXR.Part(header(type=OpenEXR.tiledimage, tiles=tiles), split('diffuse.', pattern(20, 12, 2)), 'diffuse'),
    OpenEXR.Part(header(), {'Z': np.full((12, 20), 7.5, np.float32)}, 'depth'),
]
with OpenEXR.File(parts) as f:
    f.write(os.path.join(out, 'multipart_views.exr'))

channels = {}
for prefix, k in (('', 0), ('right.', 1), ('spec.', 3), ('spec.right.', 4), ('albedo.', 5)):
    channels.update(split(prefix, pattern(20, 12, k)))
write('multiview_single.exr', header(OpenEXR.PIZ_COMPRESSION, multiView=['left', 'right']), channels)

write('windows_inside.exr', header(**windows((4, 2), (11, 7), (0, 0), (15, 9))), split('', pattern(8, 6, 0, 4)))
write('windows_outside.exr', header(**windows((-2, -1), (9, 6), (0, 0), (7, 5))), split('', pattern(12, 8, 0, 4)))

colours = np.array([[[1, 0, 0], [0, 1, 0], [0, 0, 1], [1, 1, 1], [0.18, 0.18, 0.18], [0, 0, 0]]], np.float32)
write('chromaticities_aces.exr', header(chromaticities=AP0, adoptedNeutral=(0.32168, 0.33767)), split('', colours))

# Rec. 709's D65 white and primaries as XYZ, from ImfChromaticities' RGBtoXYZ for Rec. 709
rec709_to_xyz = np.array([[0.412391, 0.212639, 0.019331], [0.357584, 0.715169, 0.119195], [0.180481, 0.072192, 0.950532]], np.float32)
xyz = np.array([[[1, 1, 1], [1, 0, 0], [0, 1, 0], [0, 0, 1]]], np.float32) @ rec709_to_xyz
write('chromaticities_xyz.exr', header(chromaticities=(1.0, 0.0, 0.0, 1.0, 0.0, 0.0, 1 / 3, 1 / 3)), split('', xyz.astype(np.float32)))

faces = np.concatenate([np.tile(np.array([(f + 1) / 8, 1 - f / 8, f / 16], np.float16), (4, 4, 1)) for f in range(6)], axis=0)
write('envmap_cube.exr', header(envmap=OpenEXR.ENVMAP_CUBE), split('', faces))

# Luminance and chroma, written byte by byte: RGB with a saturated block for OpenEXR's saturation fix, as Y, (R - Y) / Y and (B - Y) / Y,
# the chroma at every other pixel and line
def write_luminance_chroma(name, x0, y0, w, h, chromaticities, alpha):
    rx, ry, gx, gy, bx, by, wx, wy = chromaticities
    X, Z = wx / wy, (1 - wx - wy) / wy
    d = rx * (by - gy) + bx * (gy - ry) + gx * (ry - by)
    sr = (X * (by - gy) - gx * (by - 1 + by * (X + Z)) + bx * (gy - 1 + gy * (X + Z))) / d
    sg = (X * (ry - by) + rx * (by - 1 + by * (X + Z)) - bx * (ry - 1 + ry * (X + Z))) / d
    sb = (X * (gy - ry) - rx * (gy - 1 + gy * (X + Z)) + gx * (ry - 1 + ry * (X + Z))) / d
    weights = np.array([sr * ry, sg * gy, sb * by]) / (sr * ry + sg * gy + sb * by)

    y, x = np.mgrid[0:h, 0:w]
    rgb = np.stack([0.2 + 0.6 * x / w, 0.1 + 0.8 * y / h, 0.1 + 0.5 * ((x + y) % 7) / 7], axis=-1)
    rgb[6:14, 10:20] = (4.0, 0.05, 0.02)
    lum = (rgb @ weights).astype(np.float16)
    ry_ = ((rgb[..., 0] - lum) / lum).astype(np.float16)[::2, ::2]
    by_ = ((rgb[..., 2] - lum) / lum).astype(np.float16)[::2, ::2]
    a = (0.25 + 0.75 * (x % 5) / 4).astype(np.float16)

    names = (['A'] if alpha else []) + ['BY', 'RY', 'Y']
    def attribute(n, t, v):
        return n.encode() + b'\0' + t.encode() + b'\0' + struct.pack('<i', len(v)) + v
    chlist = b''.join(n.encode() + b'\0' + struct.pack('<iB3xii', 1, 0, 2 if n in ('BY', 'RY') else 1, 2 if n in ('BY', 'RY') else 1) for n in names) + b'\0'
    box = struct.pack('<4i', x0, y0, x0 + w - 1, y0 + h - 1)
    head = struct.pack('<ii', 20000630, 2) + attribute('channels', 'chlist', chlist) + attribute('chromaticities', 'chromaticities', struct.pack('<8f', *chromaticities)) + \
        attribute('compression', 'compression', b'\0') + attribute('dataWindow', 'box2i', box) + attribute('displayWindow', 'box2i', box) + \
        attribute('lineOrder', 'lineOrder', b'\0') + attribute('pixelAspectRatio', 'float', struct.pack('<f', 1)) + \
        attribute('screenWindowCenter', 'v2f', struct.pack('<2f', 0, 0)) + attribute('screenWindowWidth', 'float', struct.pack('<f', 1)) + b'\0'
    chunks = []
    for row in range(h):
        data = b''
        for n in names:
            if n == 'A':
                data += a[row].tobytes()
            elif n == 'Y':
                data += lum[row].tobytes()
            elif (y0 + row) % 2 == 0:
                data += (by_ if n == 'BY' else ry_)[row // 2].tobytes()
        chunks.append(struct.pack('<ii', y0 + row, len(data)) + data)
    offset = len(head) + 8 * h
    table = b''
    for chunk in chunks:
        table += struct.pack('<Q', offset)
        offset += len(chunk)
    with open(os.path.join(out, name), 'wb') as f:
        f.write(head + table + b''.join(chunks))

write_luminance_chroma('yc_rec709.exr', 0, 0, 38, 24, (0.64, 0.33, 0.30, 0.60, 0.15, 0.06, 0.3127, 0.3290), False)
write_luminance_chroma('yc_aces_alpha.exr', 0, 0, 38, 24, AP0, True)
print('DONE')
