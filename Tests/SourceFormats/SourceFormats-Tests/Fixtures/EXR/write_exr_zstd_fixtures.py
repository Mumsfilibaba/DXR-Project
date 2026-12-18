# Writes <name>_zstd.exr from each uncompressed fixture named on the command line, <name>_none.exr, through OpenEXR 3.5's own Python
# bindings, the first release with ZSTD (Blender 5.2's OpenEXR 3.4 writes ZIP when asked for it). Every attribute and sample is kept, only the
# compression changes, and each file is read back to check it holds the same samples. Run with Python 3.11 or later and the OpenEXR package
# (pip install OpenEXR==3.5.5): python write_exr_zstd_fixtures.py <fixture folder> <name>...
import sys, os
import numpy as np
import OpenEXR

folder = sys.argv[1]
for name in sys.argv[2:]:
    source = os.path.join(folder, name + '_none.exr')
    target = os.path.join(folder, name + '_zstd.exr')
    with OpenEXR.File(source) as f:
        header = dict(f.header())
        channels = {key: channel.pixels.copy() for key, channel in f.channels().items()}

    # Writing hands the arrays to OpenEXR, so the check compares against copies
    expected = {key: pixels.copy() for key, pixels in channels.items()}
    header['compression'] = OpenEXR.ZSTD_COMPRESSION
    with OpenEXR.File(header, channels) as f:
        f.write(target)

    with OpenEXR.File(target) as f:
        if f.header()['compression'] != OpenEXR.ZSTD_COMPRESSION:
            raise RuntimeError(target + " isn't ZSTD")
        for key, channel in f.channels().items():
            if not np.array_equal(channel.pixels, expected[key]):
                raise RuntimeError(target + ' changed channel ' + key)
    print(target)
print('DONE')
