# Writes <name>_<codec>.exr from each uncompressed fixture named on the command line, <name>_none.exr, through OpenEXR 3.5's own Python
# bindings, which have the codecs Blender 5.2's OpenEXR 3.4 lacks: zstd (it writes ZIP when asked for it), htj2k256 (it writes only the
# 32-line HTJ2K) and lj2k. Every attribute and sample is kept, only the compression changes, and each file is read back to check it holds the
# same samples. LJ2K is lossy on RGB, so its file is read back to <name>_lj2k_openexr.exr instead, uncompressed and in the same pixel types:
# OpenEXR's own decode of it. lj2k_legacy is LJ2K as OpenEXR 3.5.0 and 3.5.1 wrote it, with its transfer function outside the codestream, so
# it's run with OpenEXR==3.5.1 instead, whose decode of it 3.5.5 agrees with. With --tiles, a scanline fixture is written in tiles of that size
# instead, as tiled_<name>_<codec>.exr. Run with Python 3.11 or later and the OpenEXR package (pip install OpenEXR==3.5.5):
# python write_exr_recompressed_fixtures.py <fixture folder> <codec> [--tiles <width>x<height>] <name>...
import sys, os
import numpy as np
import OpenEXR

CODECS = {'zstd': OpenEXR.ZSTD_COMPRESSION, 'htj2k256': OpenEXR.HTJ2K256_COMPRESSION, 'htj2k32': OpenEXR.HTJ2K32_COMPRESSION, 'lj2k': OpenEXR.LJ2K_COMPRESSION, 'lj2k_legacy': OpenEXR.LJ2K_COMPRESSION}

folder, codec, names = sys.argv[1], sys.argv[2], sys.argv[3:]
tiles = None
if names[0] == '--tiles':
    tiles = [int(size) for size in names[1].split('x')]
    names = names[2:]

for source_name in names:
    name = 'tiled_' + source_name if tiles else source_name
    source = os.path.join(folder, source_name + '_none.exr')
    target = os.path.join(folder, name + '_' + codec + '.exr')
    with OpenEXR.File(source) as f:
        header = dict(f.header())
        channels = {key: channel.pixels.copy() for key, channel in f.channels().items()}
    if tiles:
        header['type'] = OpenEXR.tiledimage
        description = OpenEXR.TileDescription()
        description.xSize, description.ySize = tiles
        description.mode, description.roundingMode = OpenEXR.ONE_LEVEL, OpenEXR.ROUND_DOWN
        header['tiles'] = description

    # Writing hands the arrays to OpenEXR, so the check compares against copies
    expected = {key: pixels.copy() for key, pixels in channels.items()}
    header['compression'] = CODECS[codec]
    with OpenEXR.File(header, channels) as f:
        f.write(target)

    with OpenEXR.File(target) as f:
        if f.header()['compression'] != CODECS[codec]:
            raise RuntimeError(target + " isn't " + codec)
        decoded = {key: channel.pixels.copy() for key, channel in f.channels().items()}
        decoded_header = dict(f.header())

    if not codec.startswith('lj2k'):
        for key, pixels in decoded.items():
            if not np.array_equal(pixels, expected[key]):
                raise RuntimeError(target + ' changed channel ' + key)
    else:
        for key, pixels in decoded.items():
            error = np.max(np.abs(pixels.astype(np.float64) - expected[key].astype(np.float64)))
            print('  ' + key + ' differs from the source by at most', error)
        decoded_header['compression'] = OpenEXR.NO_COMPRESSION
        decode = os.path.join(folder, name + '_' + codec + '_openexr.exr')
        with OpenEXR.File(decoded_header, decoded) as f:
            f.write(decode)
        print(decode)
    print(target)
print('DONE')
