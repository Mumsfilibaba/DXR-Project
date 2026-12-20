# The image corpus the AssetCore Corpus test imports, and what each image should decode to, read by Blender's own decoders (libpng,
# libjpeg-turbo, its TGA, BMP and Radiance code, and OpenImageIO for PSD and GIF), none of them stb_image, which the texture factory uses:
#   PngSuite/  Willem van Schaik's PngSuite (PngSuite.LICENSE): every image, the damaged ones refused; before 3.21a the two whose only fault is a chunk's CRC, which stb_image
#              doesn't check; the other damaged ones (x*) are to be refused
#   blender_*  a 61x37 image with alpha written by Blender: JPEG in colour and grey, TGA in RLE, raw and grey, BMP in colour and with a
#              palette, PNG at 16 bits and in grey, and a Radiance HDR of values up to 8
#   psd_*      PSDs built by the format: RGB raw and PackBits, and RGB at 16 bits raw; and RGB at 16 bits in PackBits, as Photoshop writes
#              its flattened image, and grey, which stb_image refuses until 3.21's PSD reader. None has a fourth channel: a flattened PSD's
#              is transparency only when its layer section says so, which stb_image doesn't read (3.21)
#   gif_*      GIFs built by the format: a palette with a transparent index, and interlaced
# images.json lists each image's size, its source's bits per sample and its check: "crc" for the CRC-32 of the RGBA8 the factory should
# give (a 16-bit sample's top 8 bits, as stb_image keeps them), "near" for lossy JPEG with Blender's RGBA8 in hex and the difference
# allowed, "masked" the same with no difference allowed and no colour compared where a pixel is transparent, which decoders fill
# differently (stb_image with 0, OpenImageIO with white), "float" for HDR with Blender's floats, and "refused", with "until" and the CRC
# for a valid file refused until a later step.
# Run with Blender: blender -b --factory-startup --python write_image_corpus.py -- <unpacked PngSuite-2017jul19 folder> <this folder>
import json
import os
import shutil
import struct
import sys
import zlib

import bpy

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import image_builders as builders

# Every PngSuite image is kept: since 3.21a the PNG reader checks chunk CRCs, so the two whose only fault is a CRC are refused too
SKIPPED = set()
# How far a JPEG decode may differ from libjpeg-turbo's, per channel out of 255: none, as the JPEG reader computes its IDCT, upsampling and
# colour conversion as libjpeg-turbo does
JPEG_TOLERANCE = 0


def decode(path):
    # Blender's reading of an image as rows of RGBA floats, top row first, without colour management
    image = bpy.data.images.load(path)
    image.colorspace_settings.name = 'Non-Color'
    width, height = image.size
    pixels = list(image.pixels[:])
    rows = [pixels[y * width * 4:(y + 1) * width * 4] for y in range(height)]
    bpy.data.images.remove(image)
    return width, height, [v for row in reversed(rows) for v in row]


def expected_rgba8(values, bits):
    if bits == 16:
        return bytes((round(v * 65535) >> 8) & 0xFF for v in values)
    return bytes(round(min(max(v, 0.0), 1.0) * 255) for v in values)


def entry(folder, name, bits, check, until=None):
    # A valid file the factory refuses until a later step reads it keeps that step and the CRC it should decode to then
    path = os.path.join(folder, name)
    item = {'file': name.replace(os.sep, '/'), 'bits': bits, 'check': check}
    if until:
        width, height, values = decode(path)
        item.update({'until': until, 'width': width, 'height': height, 'crc': zlib.crc32(expected_rgba8(values, bits))})
    if check == 'refused':
        return item
    width, height, values = decode(path)
    item['width'], item['height'] = width, height
    if check == 'crc':
        item['crc'] = zlib.crc32(expected_rgba8(values, bits))
    elif check in ('near', 'masked'):
        item['tolerance'] = JPEG_TOLERANCE if check == 'near' else 0
        item['pixels'] = expected_rgba8(values, bits).hex()
    else:
        item['pixels'] = [round(v, 6) for v in values]
    return item


def blender_images(folder):
    width, height = 61, 37
    image = bpy.data.images.new('corpus', width, height, alpha=True)
    hdr = bpy.data.images.new('corpus_hdr', 16, 9, alpha=False, float_buffer=True)
    pixels, wide = [], []
    for y in range(height):
        for x in range(width):
            pixels += [x / (width - 1), y / (height - 1), ((x * 7 + y * 13) % 17) / 16, 0.2 + 0.8 * (((x // 4) + (y // 3)) % 2)]
    for y in range(9):
        for x in range(16):
            wide += [x / 2.0, y / 8.0 * 3.0, 0.01 * (x + y * 16), 1.0]
    image.pixels = pixels
    hdr.pixels = wide
    scene = bpy.context.scene
    scene.view_settings.view_transform = 'Standard'
    scene.view_settings.look = 'None'
    written = [('blender_rgb.jpg', 'JPEG', 'RGB', None, 8, 'near'), ('blender_grey.jpg', 'JPEG', 'BW', None, 8, 'near'),
               ('blender_rle.tga', 'TARGA', 'RGBA', None, 8, 'crc'), ('blender_raw.tga', 'TARGA_RAW', 'RGB', None, 8, 'crc'),
               ('blender_grey.tga', 'TARGA_RAW', 'BW', None, 8, 'crc'), ('blender_rgb.bmp', 'BMP', 'RGB', None, 8, 'crc'),
               ('blender_palette.bmp', 'BMP', 'BW', None, 8, 'crc'), ('blender_rgba16.png', 'PNG', 'RGBA', '16', 16, 'crc'),
               ('blender_grey.png', 'PNG', 'BW', '8', 8, 'crc'), ('blender.hdr', 'HDR', 'RGB', None, 32, 'float')]
    items = []
    for name, file_format, mode, depth, bits, check in written:
        settings = scene.render.image_settings
        settings.file_format = file_format
        settings.color_mode = mode
        if depth:
            settings.color_depth = depth
        if file_format == 'JPEG':
            settings.quality = 90
        (hdr if file_format == 'HDR' else image).save_render(os.path.join(folder, name), scene=scene)
        items.append(entry(folder, name, bits, check))
    return items


def built_images(folder):
    width, height = 29, 17
    red = [(x * 19 + y * 7) % 256 for y in range(height) for x in range(width)]
    green = [(x * 3 + y * 29) % 256 for y in range(height) for x in range(width)]
    blue = [200 if (x + y) % 3 else 10 for y in range(height) for x in range(width)]
    palette = [((i * 30) % 256, (i * 70) % 256, (i * 110) % 256) for i in range(11)]
    indices = [(x + y * 2) % 11 for y in range(height) for x in range(width)]
    cutout = [0 if (x * 3 + y * 5) % 7 < 2 else 255 for y in range(height) for x in range(width)]
    wide = [[min(65535, v * 257 + 3) for v in red], [v * 257 for v in green], [v * 251 for v in blue]]
    files = [('psd_rgb_raw.psd', builders.psd(width, height, 3, 8, [red, green, blue], False), 8, 'crc', None),
             ('psd_rgb_rle.psd', builders.psd(width, height, 3, 8, [red, green, blue], True), 8, 'crc', None),
             ('psd_rgb16_raw.psd', builders.psd(width, height, 3, 16, wide, False), 16, 'crc', None),
             ('psd_rgb16_rle.psd', builders.psd(width, height, 3, 16, wide, True), 16, 'crc', None),
             ('psd_grey.psd', builders.psd(width, height, 1, 8, [red], True), 8, 'crc', None),
             # Four channels: transparency where the layer count is negative, alpha only 0 or 255 so no matte is in question, and a
             # fourth channel left out where it's positive
             ('psd_rgba_raw.psd', builders.psd(width, height, 3, 8, [red, green, blue, cutout], False, -1), 8, 'masked', None),
             ('psd_rgba_rle.psd', builders.psd(width, height, 3, 8, [red, green, blue, cutout], True, -1), 8, 'masked', None),
             ('psd_rgba16_raw.psd', builders.psd(width, height, 3, 16, wide + [[v * 257 for v in cutout]], False, -1), 16, 'masked', None),
             ('psd_rgba16_rle.psd', builders.psd(width, height, 3, 16, wide + [[v * 257 for v in cutout]], True, -1), 16, 'masked', None),
             ('psd_greyalpha.psd', builders.psd(width, height, 1, 8, [red, cutout], True, -1), 8, 'masked', None),
             ('psd_rgb_fourth_channel.psd', builders.psd(width, height, 3, 8, [red, green, blue, cutout], True, 1), 8, 'crc', None),
             ('gif_palette.gif', builders.gif(width, height, palette, indices, transparent=4), 8, 'masked', None),
             ('gif_interlaced.gif', builders.gif(width, height, palette, indices, interlaced=True), 8, 'crc', None)]
    items = []
    for name, data, bits, check, until in files:
        with open(os.path.join(folder, name), 'wb') as file:
            file.write(data)
        items.append(entry(folder, name, bits, check, until))
    return items


def png_suite(source, folder):
    target = os.path.join(folder, 'PngSuite')
    os.makedirs(target, exist_ok=True)
    shutil.copyfile(os.path.join(source, 'PngSuite.LICENSE'), os.path.join(target, 'PngSuite.LICENSE'))
    items = []
    for name in sorted(os.listdir(source)):
        if not name.endswith('.png') or name == 'PngSuite.png' or name in SKIPPED:
            continue
        shutil.copyfile(os.path.join(source, name), os.path.join(target, name))
        bits = int(name[6:8]) if name[6:8].isdigit() else 8
        items.append(entry(folder, os.path.join('PngSuite', name), bits, 'refused' if name.startswith('x') else 'crc'))
    return items


if __name__ == '__main__':
    args = sys.argv[sys.argv.index('--') + 1:]
    source, folder = args[0], args[1]
    items = png_suite(source, folder) + blender_images(folder) + built_images(folder)
    with open(os.path.join(folder, 'images.json'), 'w') as file:
        json.dump({'images': items}, file, indent=1)
    print('WROTE', len(items))
