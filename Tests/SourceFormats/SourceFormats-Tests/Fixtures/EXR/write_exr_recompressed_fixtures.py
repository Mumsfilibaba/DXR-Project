# Writes <name>_<codec>.exr from each uncompressed fixture named on the command line, <name>_none.exr, through OpenEXR 3.5's own Python
# bindings, which have the codecs Blender 5.2's OpenEXR 3.4 lacks: zstd (it writes ZIP when asked for it) and htj2k256 (it writes only the
# 32-line HTJ2K). Every attribute and sample is kept, only the compression changes, and each file is read back to check it holds the same
# samples. Run with Python 3.11 or later and the OpenEXR package (pip install OpenEXR==3.5.5):
# python write_exr_recompressed_fixtures.py <fixture folder> <codec> <name>...
import sys, os
import numpy as np
import OpenEXR

CODECS = {'zstd': OpenEXR.ZSTD_COMPRESSION, 'htj2k256': OpenEXR.HTJ2K256_COMPRESSION, 'htj2k32': OpenEXR.HTJ2K32_COMPRESSION}

folder, codec = sys.argv[1], sys.argv[2]
for name in sys.argv[3:]:
    source = os.path.join(folder, name + '_none.exr')
    target = os.path.join(folder, name + '_' + codec + '.exr')
    with OpenEXR.File(source) as f:
        header = dict(f.header())
        channels = {key: channel.pixels.copy() for key, channel in f.channels().items()}

    # Writing hands the arrays to OpenEXR, so the check compares against copies
    expected = {key: pixels.copy() for key, pixels in channels.items()}
    header['compression'] = CODECS[codec]
    with OpenEXR.File(header, channels) as f:
        f.write(target)

    with OpenEXR.File(target) as f:
        if f.header()['compression'] != CODECS[codec]:
            raise RuntimeError(target + " isn't " + codec)
        for key, channel in f.channels().items():
            if not np.array_equal(channel.pixels, expected[key]):
                raise RuntimeError(target + ' changed channel ' + key)
    print(target)
print('DONE')
