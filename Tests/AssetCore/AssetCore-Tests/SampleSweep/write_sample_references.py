# References for the opt-in SampleSweep test, made by Blender's own readers from third-party sample packages, so they're written beside the
# packages rather than committed: every TIFF under the roots as libtiff (through OpenImageIO) decodes it, the CRC-32 of the RGBA8 the
# texture factory should give, a 16-bit sample rounded to 8 bits as the factory rounds it; and every DWAA or DWAB OpenEXR as OpenEXR decodes
# it, its RGBA as 32-bit floats, top row first, in <number>_<name>.f32 beside references.json.
# Run with Blender: blender -b --factory-startup --python write_sample_references.py -- <output folder> <root> [<root> ...]
# then point DXR_SAMPLE_REFERENCES at the output folder.
import json
import os
import struct
import sys
import zlib

import bpy
import numpy

# OpenEXR's compression attribute values for DWAA and DWAB
DWA_COMPRESSIONS = {8, 9}


def exr_compression(path):
    # The header's "compression" attribute, a byte, or None for a file that isn't OpenEXR
    with open(path, 'rb') as file:
        data = file.read(65536)
    if data[:4] != b'\x76\x2f\x31\x01':
        return None
    position = 8
    while position < len(data) and data[position] != 0:
        name_end = data.index(b'\0', position)
        type_end = data.index(b'\0', name_end + 1)
        size = struct.unpack('<i', data[type_end + 1:type_end + 5])[0]
        value = type_end + 5
        if data[position:name_end] == b'compression':
            return data[value]
        position = value + size
    return None


def decode(path):
    image = bpy.data.images.load(path)
    image.colorspace_settings.name = 'Non-Color'
    width, height = image.size
    pixels = numpy.empty(width * height * 4, dtype=numpy.float32)
    image.pixels.foreach_get(pixels)
    bpy.data.images.remove(image)
    return width, height, numpy.flipud(pixels.reshape(height, width, 4))


if __name__ == '__main__':
    args = sys.argv[sys.argv.index('--') + 1:]
    output, roots = args[0], args[1:]
    os.makedirs(output, exist_ok=True)
    references = []
    for root in roots:
        for folder, _, names in os.walk(root):
            for name in sorted(names):
                path = os.path.join(folder, name)
                lower = name.lower()
                if lower.endswith(('.tif', '.tiff')):
                    width, height, pixels = decode(path)
                    rgba8 = numpy.rint(numpy.clip(pixels, 0.0, 1.0) * 255.0).astype(numpy.uint8)
                    references.append({'file': os.path.abspath(path).replace('\\', '/'), 'kind': 'tiff', 'width': width, 'height': height,
                                       'crc': zlib.crc32(rgba8.tobytes())})
                    print('TIFF', path, width, height)
                elif lower.endswith('.exr') and exr_compression(path) in DWA_COMPRESSIONS:
                    width, height, pixels = decode(path)
                    raw = '%04d_%s.f32' % (len(references), os.path.splitext(name)[0])
                    pixels.astype('<f4').tofile(os.path.join(output, raw))
                    references.append({'file': os.path.abspath(path).replace('\\', '/'), 'kind': 'dwa', 'width': width, 'height': height, 'raw': raw})
                    print('DWA', path, width, height)
    with open(os.path.join(output, 'references.json'), 'w') as file:
        json.dump({'references': references}, file, indent=1)
    print('WROTE', len(references))
