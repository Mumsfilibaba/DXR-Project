# Writes the TGA fixtures with a writer of its own, so every image type, depth, colour map, origin and footer is covered, and
# tga_fixtures.json with what each must read as: width, height, channels and a CRC-32 of its RGBA bytes, top row first, worked out from
# the pixels written. OpenImageIO 3.1, through Blender's Python, reads each too, as unassociated alpha, and must give the
# same colours, and the same alpha wherever its rules and the reader's agree: it takes no alpha from a 16-bit pixel's attribute bit or a
# colour map, and takes every 32-bit pixel's fourth byte as alpha whatever the extension area says.
# Run with Blender 5.2's Python, which has OpenImageIO and numpy: python -I write_tga_fixtures.py <fixture folder>
import sys, os, json, zlib, struct
import numpy as np
import OpenImageIO as oiio

OUT = sys.argv[1]
WIDTH, HEIGHT = 23, 13


def pixels(channels, seed):
    """RGBA bytes with an alpha that varies, so lost or misread alpha shows"""
    rng = np.random.default_rng(seed)
    y, x = np.meshgrid(np.arange(HEIGHT), np.arange(WIDTH), indexing='ij')
    image = np.stack([(x * 11 + y * 3) & 255, (x * 5 + y * 17 + 40) & 255, (x * 23 + y * 7 + 90) & 255, (x * 9 + y * 29 + 7) & 255], axis=-1)
    # runs of equal pixels, so RLE has repeats to code as well as literals
    image[2:5, 3:15] = image[2, 3]
    image[8, :] = image[8, 0]
    image = image ^ (rng.integers(0, 2, image.shape) * (image > 200))
    return image[..., :channels].astype(np.int64)


def expand5(value):
    """A 5-bit channel to 8 bits by repeating its top bits, as OpenImageIO and Blender expand it"""
    return (value << 3) | (value >> 2)


def as16(rgba, alpha_bit):
    """What 16-bit pixels read as: each channel cut to 5 bits and expanded, alpha from the attribute bit or opaque"""
    out = expand5(rgba >> 3)
    out[..., 3] = np.where(rgba[..., 3] >= 128, 255, 0) if alpha_bit else 255
    return out


def pack16(rgba, alpha_bit):
    r, g, b = rgba[..., 0] >> 3, rgba[..., 1] >> 3, rgba[..., 2] >> 3
    a = (rgba[..., 3] >= 128).astype(np.int64) if alpha_bit else np.zeros_like(r)
    return (a << 15) | (r << 10) | (g << 5) | b


def encode_pixel(value, depth):
    """A pixel or map entry as stored: BGR(A) bytes, or a little-endian 16-bit 5-5-5"""
    if depth in (15, 16):
        return struct.pack('<H', int(value))
    if depth == 8:
        return bytes([int(value)])
    return bytes(int(v) for v in value)


def rows_in_order(image, descriptor):
    """The image's rows and columns in the order the descriptor's origin stores them"""
    if not descriptor & 0x20:
        image = image[::-1]
    if descriptor & 0x10:
        image = image[:, ::-1]
    return image


def rle(units, crossing):
    """RLE packets over the stored pixels, runs of 2 or more repeated; with crossing, packets run on past the end of a row"""
    out = bytearray()
    rows = [units] if crossing else [units[i:i + WIDTH] for i in range(0, len(units), WIDTH)]
    for row in rows:
        i = 0
        while i < len(row):
            run = 1
            while i + run < len(row) and run < 128 and row[i + run] == row[i]:
                run += 1
            if run >= 2:
                out.append(0x80 | (run - 1))
                out += row[i]
                i += run
                continue
            start = i
            while i < len(row) and i - start < 128 and not (i + 1 < len(row) and row[i + 1] == row[i]):
                i += 1
            if i == start:
                i += 1
            out.append(i - start - 1)
            for unit in row[start:i]:
                out += unit
    return bytes(out)


def tga(image_type, depth, descriptor, units, colour_map=None, map_depth=0, map_first=0, image_id=b'', extension=None, crossing=False):
    header = struct.pack('<BBBHHBHHHHBB', len(image_id), 1 if colour_map is not None else 0, image_type, map_first,
                         len(colour_map) if colour_map is not None else 0, map_depth, 0, 0, WIDTH, HEIGHT, depth, descriptor)
    out = header + image_id
    if colour_map is not None:
        out += b''.join(colour_map)
    out += rle(units, crossing) if image_type >= 9 else b''.join(units)
    if extension is not None:
        offset = len(out)
        area = bytearray(495)
        struct.pack_into('<H', area, 0, 495)
        area[494] = extension
        out += bytes(area) + struct.pack('<II', offset, 0) + b'TRUEVISION-XFILE.\x00'
    return out


def oiio_read(path):
    config = oiio.ImageSpec()
    config.attribute('oiio:UnassociatedAlpha', 1)
    inp = oiio.ImageInput.open(path, config)
    if not inp:
        raise RuntimeError(oiio.geterror())
    spec = inp.spec()
    px = inp.read_image(0, 0, 0, spec.nchannels, 'uint8').astype(np.int64)
    inp.close()
    return px, spec


def as_rgba(px):
    """OpenImageIO's channels as RGBA: grey replicated, a missing alpha opaque"""
    channels = px.shape[2]
    if channels <= 2:
        rgb = np.repeat(px[..., :1], 3, axis=2)
        alpha = px[..., 1:2] if channels == 2 else np.full(px[..., :1].shape, 255)
    else:
        rgb = px[..., :3]
        alpha = px[..., 3:4] if channels == 4 else np.full(px[..., :1].shape, 255)
    return np.concatenate([rgb, alpha], axis=2)


FIXTURES = {}


def save(name, data, expected, channels, oiio_alpha=True, oiio_reads=None):
    """Write a fixture and record what it must read as; OpenImageIO must agree on colour, and on alpha when oiio_alpha, or read
    oiio_reads where its reading is known to differ"""
    path = os.path.join(OUT, name)
    with open(path, 'wb') as f:
        f.write(data)
    expected = expected.astype(np.int64)
    px, spec = oiio_read(path)
    theirs = as_rgba(px)
    reference = expected if oiio_reads is None else oiio_reads
    if not np.array_equal(theirs[..., :3], reference[..., :3]) or (oiio_alpha and not np.array_equal(theirs[..., 3], reference[..., 3])):
        raise RuntimeError(f'{name}: OpenImageIO reads other pixels than written')
    FIXTURES[name] = {'width': WIDTH, 'height': HEIGHT, 'channels': channels,
                      'crc': zlib.crc32(expected.astype(np.uint8).tobytes()) & 0xFFFFFFFF}


def opaque(rgba):
    out = rgba.copy()
    out[..., 3] = 255
    return out


def main():
    os.makedirs(OUT, exist_ok=True)
    rgba = pixels(4, 1)

    # True colour at 24 and 32 bits in each origin, raw and RLE (packets kept to a row, and run across rows)
    for descriptor, origin in [(0x00, 'bl'), (0x20, 'tl'), (0x10, 'br'), (0x30, 'tr')]:
        stored = rows_in_order(rgba, descriptor).reshape(-1, 4)
        save(f'rgb24_{origin}.tga', tga(2, 24, descriptor, [encode_pixel(p[[2, 1, 0]], 24) for p in stored]), opaque(rgba), 3)
        save(f'rgba32_{origin}_rle.tga', tga(10, 32, descriptor | 8, [encode_pixel(p[[2, 1, 0, 3]], 32) for p in stored], crossing=origin == 'tr'), rgba, 4)
    stored = rows_in_order(rgba, 0x20).reshape(-1, 4)
    save('rgba32_raw.tga', tga(2, 32, 0x28, [encode_pixel(p[[2, 1, 0, 3]], 32) for p in stored], image_id=b'an image ID'), rgba, 4)
    save('rgb24_rle_crossing.tga', tga(10, 24, 0x00, [encode_pixel(p[[2, 1, 0]], 24) for p in rows_in_order(rgba, 0).reshape(-1, 4)], crossing=True), opaque(rgba), 3)

    # A 32-bit image whose header gives no alpha bits: its fourth byte is alpha all the same, unless it's zero everywhere
    save('rgba32_alphabits0.tga', tga(2, 32, 0x20, [encode_pixel(p[[2, 1, 0, 3]], 32) for p in stored]), rgba, 4)
    save('rgba32_alpha_zero.tga', tga(2, 32, 0x20, [encode_pixel(np.append(p[[2, 1, 0]], 0), 32) for p in stored]), opaque(rgba), 3, oiio_alpha=False)

    # 15 and 16 bits: 5-5-5, the attribute bit alpha when the header gives one alpha bit and it isn't clear everywhere
    save('rgb15.tga', tga(2, 15, 0x20, [encode_pixel(v, 15) for v in pack16(stored.reshape(HEIGHT, WIDTH, 4), False).reshape(-1)]), as16(rgba, False), 3)
    save('rgb16.tga', tga(2, 16, 0x20, [encode_pixel(v, 16) for v in pack16(stored.reshape(HEIGHT, WIDTH, 4), True).reshape(-1)]), as16(rgba, False), 3)
    save('rgba16_alphabit.tga', tga(2, 16, 0x21, [encode_pixel(v, 16) for v in pack16(stored.reshape(HEIGHT, WIDTH, 4), True).reshape(-1)]),
         as16(rgba, True), 4, oiio_alpha=False)
    save('rgba16_alphabit_rle_bl.tga', tga(10, 16, 0x01, [encode_pixel(v, 16) for v in pack16(rows_in_order(rgba, 0), True).reshape(-1)]),
         as16(rgba, True), 4, oiio_alpha=False)
    save('rgb16_alphabit_clear.tga', tga(2, 16, 0x21, [encode_pixel(v, 16) for v in pack16(stored.reshape(HEIGHT, WIDTH, 4), False).reshape(-1)]),
         as16(rgba, False), 3)

    # Grey at 8 bits (its header's alpha bits ignored, as some writers set 8), and 16 (grey and alpha), raw and RLE
    save('grey8.tga', tga(3, 8, 0x28, [encode_pixel(p[0], 8) for p in stored]), opaque(np.repeat(rgba[..., :1], 4, axis=2)), 1)
    save('grey8_rle_bl.tga', tga(11, 8, 0x00, [encode_pixel(p[0], 8) for p in rows_in_order(rgba, 0).reshape(-1, 4)]), opaque(np.repeat(rgba[..., :1], 4, axis=2)), 1)
    grey_alpha = np.concatenate([np.repeat(rgba[..., :1], 3, axis=2), rgba[..., 3:4]], axis=2)
    save('greyalpha16.tga', tga(3, 16, 0x28, [bytes([int(p[0]), int(p[3])]) for p in stored]), grey_alpha, 2)

    # Colour maps: 8-bit indices into maps of 24, 32, 15 and 16-bit entries, one starting past entry 0, and 16-bit indices, raw and RLE
    palette = np.array([[(i * 37) & 255, (i * 91 + 13) & 255, (i * 53 + 200) & 255, (i * 29 + 60) & 255] for i in range(256)])
    indices = (rgba[..., 0] * 7 + rgba[..., 1] * 3) % 200 + 3
    flat = rows_in_order(indices[..., None], 0x20).reshape(-1)
    looked_up = palette[indices]
    save('map8_bgr24.tga', tga(1, 8, 0x20, [bytes([int(i)]) for i in flat], [encode_pixel(p[[2, 1, 0]], 24) for p in palette], 24), opaque(looked_up), 3)
    save('map8_bgra32_rle.tga', tga(9, 8, 0x28, [bytes([int(i)]) for i in flat], [encode_pixel(p[[2, 1, 0, 3]], 32) for p in palette], 32), looked_up, 4,
         oiio_alpha=False)
    save('map8_rgb15_first3.tga', tga(1, 8, 0x20, [bytes([int(i)]) for i in flat], [encode_pixel(v, 15) for v in pack16(palette[3:][None], False)[0]], 15,
         map_first=3), as16(looked_up, False), 3)
    save('map8_rgb16.tga', tga(1, 8, 0x20, [bytes([int(i)]) for i in flat], [encode_pixel(v, 16) for v in pack16(palette[None], False)[0]], 16),
         as16(looked_up, False), 3)
    wide = np.array([palette[i % 256] for i in range(512)])
    save('map16_bgr24.tga', tga(1, 16, 0x20, [struct.pack('<H', int(i) + 300) for i in flat], [encode_pixel(p[[2, 1, 0]], 24) for p in wide], 24),
         opaque(wide[indices + 300]), 3)

    # TGA 2.0's extension area: 0, 1 and 2 say the fourth byte isn't alpha, 3 that it is, and 4 that colour is premultiplied by it
    pixels32 = [encode_pixel(p[[2, 1, 0, 3]], 32) for p in stored]
    for attribute in (0, 1, 2, 3):
        save(f'rgba32_attribute{attribute}.tga', tga(2, 32, 0x28, pixels32, extension=attribute), rgba if attribute == 3 else opaque(rgba),
             4 if attribute == 3 else 3, oiio_alpha=attribute == 3)
    premultiplied = rgba.copy()
    premultiplied[..., :3] = (rgba[..., :3] * rgba[..., 3:4] + 127) // 255
    unpremultiplied = premultiplied.copy()
    alpha = premultiplied[..., 3:4]
    unpremultiplied[..., :3] = np.where(alpha > 0, np.minimum((premultiplied[..., :3] * 255 + alpha // 2) // np.maximum(alpha, 1), 255), 0)
    save('rgba32_attribute4.tga', tga(2, 32, 0x28, [encode_pixel(p[[2, 1, 0, 3]], 32) for p in rows_in_order(premultiplied, 0x20).reshape(-1, 4)],
         extension=4), unpremultiplied, 4, oiio_reads=premultiplied)

    with open(os.path.join(OUT, 'tga_fixtures.json'), 'w', newline='\n') as f:
        json.dump(FIXTURES, f, indent=1, sort_keys=True)
        f.write('\n')
    print(len(FIXTURES), 'fixtures')


main()
