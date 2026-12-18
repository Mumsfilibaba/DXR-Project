# Writes <name>_legacy.exr from each scanline LJ2K fixture named on the command line, <name>.exr, by giving every chunk HTJ2K's magic, as
# OpenEXR 3.5.0 and 3.5.1 wrote LJ2K: OpenEXR then undoes their transfer function on the lossy channels after the codestream's own lookup
# table. No real file has both, but it takes that function over a half's and a float's bits as integers, both sides of 1 and the half's
# clamp, and OpenEXR 3.5's own decode of it is written beside it as <name>_legacy_openexr.exr, uncompressed and in the same pixel types.
# Run with Python 3.11 or later and the OpenEXR package (pip install OpenEXR==3.5.5):
# python write_exr_legacy_lj2k_fixtures.py <fixture folder> <name>...
import sys, os, struct
import OpenEXR

LJ2K = 12


# The header's attributes up to its terminating empty name, and where the offset table starts
def read_header(data):
    at, attributes = 8, {}
    while data[at] != 0:
        name_end = data.index(0, at)
        type_end = data.index(0, name_end + 1)
        size = struct.unpack_from('<i', data, type_end + 1)[0]
        value = type_end + 5
        attributes[data[at:name_end].decode()] = data[value:value + size]
        at = value + size
    return attributes, at + 1


folder = sys.argv[1]
for name in sys.argv[2:]:
    source = os.path.join(folder, name + '.exr')
    target = os.path.join(folder, name + '_legacy.exr')
    data = bytearray(open(source, 'rb').read())
    attributes, table = read_header(data)
    if attributes['compression'][0] != LJ2K or 'tiles' in attributes:
        raise RuntimeError(source + " isn't a scanline LJ2K file")

    min_x, min_y, max_x, max_y = struct.unpack('<4i', attributes['dataWindow'])
    chunks = (max_y - min_y + 256) // 256
    changed = 0
    for index in range(chunks):
        offset = struct.unpack_from('<Q', data, table + index * 8)[0]
        payload = offset + 8
        if data[payload:payload + 2] == b'HL':
            data[payload:payload + 2] = b'HT'
            changed += 1
    if changed == 0:
        raise RuntimeError(source + ' has no LJ2K-coded chunk')
    open(target, 'wb').write(data)

    with OpenEXR.File(target) as f:
        header = dict(f.header())
        channels = {key: channel.pixels.copy() for key, channel in f.channels().items()}
    header['compression'] = OpenEXR.NO_COMPRESSION
    decode = os.path.join(folder, name + '_legacy_openexr.exr')
    with OpenEXR.File(header, channels) as f:
        f.write(decode)
    print(target, changed, 'chunks')
    print(decode)
print('DONE')
