# Writes range_half_none.exr and range_float_none.exr, 48 x 40 RGBA pictures whose colours go from half's smallest normal value, or 2^-100
# for float, to the highest value of their type in even steps of its exponent, uncompressed. A lossy codec that transforms samples clamps at both ends, which no other fixture
# reaches: write_exr_recompressed_fixtures.py makes the compressed copies. Run with Python 3.11 or later and the OpenEXR package
# (pip install OpenEXR==3.5.5):
# python write_exr_range_fixtures.py <fixture folder>
import sys, os
import numpy as np
import OpenEXR

WIDTH, HEIGHT = 48, 40

for name, kind in (('half', np.float16), ('float', np.float32)):
    highest = float(np.finfo(kind).max)
    lowest = 2.0 ** -14 if kind is np.float16 else 2.0 ** -100
    steps = np.linspace(0.0, 1.0, WIDTH * HEIGHT, dtype=np.float64).reshape(HEIGHT, WIDTH)
    ramp = np.minimum(lowest * (highest / lowest) ** steps, highest)
    pixels = np.empty((HEIGHT, WIDTH, 4), dtype=kind)
    pixels[..., 0] = ramp
    pixels[..., 1] = -ramp[::-1]

    # Blocks of the two ends beside each other, which the wavelet overshoots
    blocks = (np.add.outer(np.arange(HEIGHT) // 5, np.arange(WIDTH) // 6) % 2) * 2 - 1
    pixels[..., 2] = blocks * highest
    pixels[..., 3] = steps
    path = os.path.join(sys.argv[1], 'range_' + name + '_none.exr')
    with OpenEXR.File({'compression': OpenEXR.NO_COMPRESSION, 'type': OpenEXR.scanlineimage}, {'RGBA': pixels}) as f:
        f.write(path)
    print(path)
print('DONE')
