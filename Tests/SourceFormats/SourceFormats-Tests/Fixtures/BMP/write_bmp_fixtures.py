# Writes the BMP fixtures with a writer of its own, so every header, depth, compression, bitfield layout and row order is covered, and
# bmp_fixtures.json with what each must read as: width, height, channels and a CRC-32 of its RGBA bytes, top row first, worked out from
# the pixels written. OpenImageIO 3.1, through Blender's Python, reads each too and must give the same pixels, except where its rules
# differ from the reader's: it reads no 2-bit bitmaps, doesn't decode OS/2's RLE24 or read its headers cut short, takes no alpha from a bitfield, misreads 32-bit
# bitfields as BGRA, and keeps a 32-bit pixel's unused byte as alpha even when it's zero everywhere.
# Run with Blender 5.2's Python, which has OpenImageIO and numpy: python -I write_bmp_fixtures.py <fixture folder>
import sys, os, io, json, zlib, struct, tempfile
import numpy as np
import OpenImageIO as oiio

OUT = sys.argv[1]
WIDTH, HEIGHT = 37, 11


def picture(seed):
    rng = np.random.default_rng(seed)
    y, x = np.meshgrid(np.arange(HEIGHT), np.arange(WIDTH), indexing='ij')
    image = np.stack([(x * 13 + y * 5) & 255, (x * 3 + y * 23 + 60) & 255, (x * 29 + y * 11 + 120) & 255, (x * 17 + y * 31 + 9) & 255], axis=-1)
    return (image ^ (rng.integers(0, 2, image.shape) * 64)).astype(np.int64)


def expand(value, width):
    """A field of width bits to 8 by repeating its bits, or cut to its top 8"""
    if width >= 8:
        return value >> (width - 8)
    out, bits = 0, 0
    while bits < 8:
        out = (out << width) | value
        bits += width
    return out >> (bits - 8)


def stored_rows(image, top_down):
    return image if top_down else image[::-1]


def bmp(info, palette, pixels, masks_after=b''):
    """The file: its header, the info header, bitfields after a BITMAPINFOHEADER, the palette and the pixels"""
    offset = 14 + len(info) + len(masks_after) + len(palette)
    return b'BM' + struct.pack('<IHHI', offset + len(pixels), 0, 0, offset) + info + masks_after + palette + pixels


def info_header(size, width, height, bits, compression, colours=0, masks=None, extra=b''):
    body = struct.pack('<IiiHHIIiiII', size, width, height, 1, bits, compression, 0, 2835, 2835, colours, 0)
    if size >= 52:
        body += struct.pack('<IIII', *(masks + (0,) * (4 - len(masks))))[:12 if size == 52 else 16]
    if size >= 108:
        body += extra + b'\x00' * (size - len(body) - len(extra))
    return body


def pad_rows(rows):
    return b''.join(row + b'\x00' * ((-len(row)) % 4) for row in rows)


def pack_indices(indices, bits):
    """A row of palette indices, most significant bits first"""
    out, acc, count = bytearray(), 0, 0
    for index in indices:
        acc = (acc << bits) | int(index)
        count += bits
        if count == 8:
            out.append(acc)
            acc, count = 0, 0
    if count:
        out.append(acc << (8 - count))
    return bytes(out)


def oiio_read(path):
    config = oiio.ImageSpec()
    config.attribute('oiio:UnassociatedAlpha', 1)
    inp = oiio.ImageInput.open(path, config)
    if not inp:
        return None
    spec = inp.spec()
    px = inp.read_image(0, 0, 0, spec.nchannels, 'uint8').astype(np.int64)
    inp.close()
    if spec.nchannels == 3:
        px = np.concatenate([px, np.full(px.shape[:2] + (1,), 255)], axis=2)
    return px


FIXTURES = {}


def save(name, data, expected, channels, oiio_reads='same'):
    """oiio_reads: 'same', 'colour' (only its colours must agree), 'refuses', or 'differs' (its reading isn't compared)"""
    path = os.path.join(OUT, name)
    with open(path, 'wb') as f:
        f.write(data)
    expected = expected.astype(np.int64)
    theirs = oiio_read(path)
    if oiio_reads == 'refuses':
        if theirs is not None:
            raise RuntimeError(f'{name}: OpenImageIO reads it after all')
    elif oiio_reads != 'differs':
        if theirs is None:
            raise RuntimeError(f'{name}: OpenImageIO refuses it')
        compare = 3 if oiio_reads == 'colour' else 4
        if theirs.shape != expected.shape or not np.array_equal(theirs[..., :compare], expected[..., :compare]):
            raise RuntimeError(f'{name}: OpenImageIO reads other pixels than written')
    FIXTURES[name] = {'width': int(expected.shape[1]), 'height': int(expected.shape[0]), 'channels': channels,
                      'crc': zlib.crc32(expected.astype(np.uint8).tobytes()) & 0xFFFFFFFF}


def opaque(image):
    out = image.copy()
    out[..., 3] = 255
    return out


def rle_encode(rows, bits):
    """RLE8 or RLE4 rows of indices: runs, absolute stretches of 3 or more, a delta over every stretch of 4 or more zeros, an end of line
    where a row ends in zeros, and the end of the bitmap; what deltas and ends of line skip must be index 0"""
    out = bytearray()
    per_byte = 2 if bits == 4 else 1
    for y, row in enumerate(rows):
        x, width = 0, len(row)
        while x < width:
            if all(v == 0 for v in row[x:]):
                break
            zeros = 0
            while x + zeros < width and row[x + zeros] == 0:
                zeros += 1
            if zeros >= 4 and x + zeros < width:
                out += bytes([0, 2, zeros, 0])
                x += zeros
                continue
            run = 1
            while x + run < width and run < 255 and (row[x + run] == row[x] if bits == 8 else row[x + run] == row[x + (run & 1)]):
                run += 1
            if run >= 3 or x + run >= width:
                byte = row[x] if bits == 8 else (row[x] << 4) | (row[x + 1] if run > 1 else 0)
                out += bytes([run, byte])
                x += run
                continue
            start = x
            while x < width and x - start < 255 and not (x + 2 < width and row[x] == row[x + 1] == row[x + 2]):
                x += 1
            count = x - start
            if count < 3:
                x = start + 1
                out += bytes([1, row[start] if bits == 8 else row[start] << 4])
                continue
            literal = bytes(row[start:x]) if bits == 8 else pack_indices(row[start:x], 4)
            out += bytes([0, count]) + literal + (b'\x00' if len(literal) % 2 else b'')
        out += bytes([0, 0]) if y + 1 < len(rows) else b''
    return bytes(out + bytes([0, 1]))


def main():
    os.makedirs(OUT, exist_ok=True)
    rgba = picture(1)

    # Palettes at 1, 2, 4 and 8 bits, an 8-bit one using only 200 of its entries, and OS/2 1.x's with 3-byte entries
    for bits in (1, 2, 4, 8):
        count = 200 if bits == 8 else 1 << bits
        palette = np.array([[(i * 71 + 3) & 255, (i * 37 + 150) & 255, (i * 13 + 40) & 255] for i in range(count)])
        indices = (rgba[..., 0] * 3 + rgba[..., 1]) % count
        rows = [pack_indices(r, bits) for r in stored_rows(indices, False)]
        table = b''.join(bytes([b, g, r, 0]) for r, g, b in palette)
        expected = np.concatenate([palette[indices], np.full((HEIGHT, WIDTH, 1), 255)], axis=2)
        save(f'pal{bits}.bmp', bmp(info_header(40, WIDTH, HEIGHT, bits, 0, count if bits == 8 else 0), table, pad_rows(rows)), expected, 3,
             'refuses' if bits == 2 else 'same')
        if bits == 8:
            os2 = struct.pack('<IHHHH', 12, WIDTH, HEIGHT, 1, 8)
            table3 = b''.join(bytes([b, g, r]) for r, g, b in palette) + b'\x00' * 3 * (256 - count)
            save('pal8_os2v1.bmp', bmp(os2, table3, pad_rows(rows)), expected, 3)

    # 24 bits either way up, and OS/2 2.x's header cut short at 16 bytes
    for top_down in (False, True):
        rows = [bytes(v for p in r for v in (p[2], p[1], p[0])) for r in stored_rows(rgba, top_down)]
        save(f'rgb24_{"topdown" if top_down else "bottomup"}.bmp', bmp(info_header(40, WIDTH, -HEIGHT if top_down else HEIGHT, 24, 0), b'', pad_rows(rows)),
             opaque(rgba), 3)
    rows = [bytes(v for p in r for v in (p[2], p[1], p[0])) for r in stored_rows(rgba, False)]
    save('rgb24_os2v2_short.bmp', bmp(struct.pack('<IiiHH', 16, WIDTH, HEIGHT, 1, 24), b'', pad_rows(rows)), opaque(rgba), 3, 'differs')

    # 32 bits without bitfields: the unused byte as alpha, unless it's zero everywhere
    rows = [bytes(v for p in r for v in (p[2], p[1], p[0], p[3])) for r in stored_rows(rgba, False)]
    save('rgb32_alpha.bmp', bmp(info_header(40, WIDTH, HEIGHT, 32, 0), b'', pad_rows(rows)), rgba, 4)
    rows = [bytes(v for p in r for v in (p[2], p[1], p[0], 0)) for r in stored_rows(rgba, False)]
    save('rgb32_zero.bmp', bmp(info_header(40, WIDTH, HEIGHT, 32, 0), b'', pad_rows(rows)), opaque(rgba), 3, 'colour')

    # Bitfields: 5-5-5 without them, 5-6-5 after a BITMAPINFOHEADER, 1-5-5-5 as ALPHABITFIELDS, 4-4-4-4 in a V3 header, 10-10-10 in a V4,
    # and BGRA in a V5 with an embedded ICC profile
    def bitfield_case(name, header, compression, bits, masks, channels, oiio_reads, masks_after=False, extra=b'', profile=None):
        widths = [bin(m).count('1') for m in masks]
        shifts = [(m & -m).bit_length() - 1 if m else 0 for m in masks]
        fields = [rgba[..., c] >> (8 - min(widths[c], 8)) if widths[c] else None for c in range(len(masks))]
        values = np.zeros((HEIGHT, WIDTH), dtype=np.int64)
        for c, field in enumerate(fields):
            if field is not None:
                values |= (field << max(widths[c] - 8, 0)) << shifts[c]
        expected = np.zeros((HEIGHT, WIDTH, 4), dtype=np.int64)
        for c in range(4):
            if c < len(masks) and masks[c]:
                expected[..., c] = np.vectorize(lambda v: expand(v, widths[c]))((values & masks[c]) >> shifts[c])
            else:
                expected[..., c] = 255
        fmt = '<H' if bits == 16 else '<I'
        rows = [b''.join(struct.pack(fmt, int(v)) for v in r) for r in stored_rows(values, False)]
        info = info_header(header, WIDTH, HEIGHT, bits, compression, masks=tuple(masks), extra=extra)
        after = b''.join(struct.pack('<I', m) for m in masks) if masks_after else b''
        pixels = pad_rows(rows)
        data = bmp(info, b'', pixels, after)
        if profile is not None:
            profile_at = len(data) - 14
            data = data[:14 + 112] + struct.pack('<II', profile_at, len(profile)) + data[14 + 120:] + profile
            data = data[:2] + struct.pack('<I', len(data)) + data[6:]
        save(name, data, expected, channels, oiio_reads)

    bitfield_case('rgb16_555.bmp', 40, 0, 16, [0x7C00, 0x03E0, 0x001F], 3, 'same')
    bitfield_case('rgb565.bmp', 40, 3, 16, [0xF800, 0x07E0, 0x001F], 3, 'same', masks_after=True)
    bitfield_case('argb1555_alphabitfields.bmp', 40, 6, 16, [0x7C00, 0x03E0, 0x001F, 0x8000], 4, 'differs', masks_after=True)
    bitfield_case('argb4444_v3.bmp', 56, 3, 16, [0x0F00, 0x00F0, 0x000F, 0xF000], 4, 'colour')
    bitfield_case('rgb10_v4.bmp', 108, 3, 32, [0x3FF00000, 0x000FFC00, 0x000003FF], 3, 'differs', extra=struct.pack('<I', 0x73524742))
    profile = bytes((i * 7 + 3) & 255 for i in range(132))
    bitfield_case('bgra32_v5_icc.bmp', 124, 3, 32, [0x00FF0000, 0x0000FF00, 0x000000FF, 0xFF000000], 4, 'differs',
                  extra=struct.pack('<I', 0x4D424544), profile=profile)
    FIXTURES['bgra32_v5_icc.bmp'].update({'icc_size': len(profile), 'icc_crc': zlib.crc32(profile) & 0xFFFFFFFF})

    # RLE8 and RLE4 with runs, absolute stretches, deltas and ends of line, and a vertical delta; OS/2's RLE24
    for bits, compression in ((8, 1), (4, 2)):
        count = 1 << bits
        palette = np.array([[(i * 53 + 11) & 255, (i * 97 + 5) & 255, (i * 31 + 200) & 255] for i in range(count)])
        indices = ((rgba[..., 0] >> 4) + (rgba[..., 2] >> 6)) % count
        indices[2, 3:20] = 5
        indices[4, 10:30] = 0
        indices[6, 20:] = 0
        indices[7, :9] = 0
        rows = [list(map(int, r)) for r in stored_rows(indices, False)]
        table = b''.join(bytes([b, g, r, 0]) for r, g, b in palette)
        expected = np.concatenate([palette[indices], np.full((HEIGHT, WIDTH, 1), 255)], axis=2)
        save(f'rle{bits}.bmp', bmp(info_header(40, WIDTH, HEIGHT, bits, compression, count), table, rle_encode(rows, bits)), expected, 3)
    palette = np.array([[10, 20, 30], [40, 50, 60], [70, 80, 90], [100, 110, 120], [130, 140, 150]])
    stream = bytes([6, 2, 0, 0, 2, 3, 0, 2, 1, 2, 3, 4, 0, 1])
    grid = np.array([[2] * 6, [3, 3, 0, 0, 0, 0], [0] * 6, [0, 0, 0, 4, 4, 4]])
    expected = np.concatenate([palette[grid[::-1]], np.full((4, 6, 1), 255)], axis=2)
    table = b''.join(bytes([b, g, r, 0]) for r, g, b in palette)
    save('rle8_vertical_delta.bmp', bmp(info_header(40, 6, 4, 8, 1, 5), table, stream), expected, 3)
    stream = bytearray()
    for row in stored_rows(rgba, False):
        x = 0
        while x < WIDTH:
            if x + 3 <= WIDTH and (row[x] == row[x + 1]).all():
                run = 1
                while x + run < WIDTH and run < 255 and (row[x + run] == row[x]).all():
                    run += 1
                stream += bytes([run, row[x][2], row[x][1], row[x][0]])
                x += run
            else:
                count = min(5, WIDTH - x)
                if count < 3:
                    stream += bytes([1, row[x][2], row[x][1], row[x][0]])
                    x += 1
                    continue
                body = bytes(v for p in row[x:x + count] for v in (p[2], p[1], p[0]))
                stream += bytes([0, count]) + body + (b'\x00' if len(body) % 2 else b'')
                x += count
        stream += bytes([0, 0])
    stream += bytes([0, 1])
    os2 = struct.pack('<IiiHHIIiiII', 64, WIDTH, HEIGHT, 1, 24, 4, 0, 0, 0, 0, 0) + b'\x00' * 24
    save('rle24_os2v2.bmp', bmp(os2, b'', bytes(stream)), opaque(rgba), 3, 'differs')

    # A PNG and a JPEG inside a bitmap, each decoded by its own reader
    for name, compression, extension in (('embedded_png.bmp', 5, '.png'), ('embedded_jpeg.bmp', 4, '.jpg')):
        handle, temp = tempfile.mkstemp(suffix=extension)
        os.close(handle)
        spec = oiio.ImageSpec(WIDTH, HEIGHT, 3, 'uint8')
        writer = oiio.ImageOutput.create(temp)
        writer.open(temp, spec)
        writer.write_image(rgba[..., :3].astype(np.uint8))
        writer.close()
        embedded = open(temp, 'rb').read()
        os.remove(temp)
        tmp_path = os.path.join(OUT, '__embedded' + extension)
        open(tmp_path, 'wb').write(embedded)
        decoded = oiio_read(tmp_path)
        os.remove(tmp_path)
        save(name, bmp(info_header(40, WIDTH, HEIGHT, 0, compression), b'', embedded), decoded, 3, 'differs')

    with open(os.path.join(OUT, 'bmp_fixtures.json'), 'w', newline='\n') as f:
        json.dump(FIXTURES, f, indent=1, sort_keys=True)
        f.write('\n')
    print(len(FIXTURES), 'fixtures')


main()
