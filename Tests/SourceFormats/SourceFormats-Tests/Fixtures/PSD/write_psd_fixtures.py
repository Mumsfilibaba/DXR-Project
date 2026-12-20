# Writes the PSD and PSB fixtures with a writer of its own, so every colour mode at every depth Photoshop gives it, every compression and
# prediction, and transparency marked in the layer section or a 16 or 32-bit document's Lr16 and Lr32 block are covered, and
# psd_fixtures.json with what each must read as, worked out from the samples written: RGBA bytes (1 and 8-bit), 16-bit samples or floats,
# top row first, as a CRC-32; Lab within 1 of this script's own conversion. A transparent composite is written matted against white, as
# Photoshop writes it. OpenImageIO 3.1 reads the opaque grey, RGB, CMYK, multichannel, bitmap, PackBits and PSB ones too, and must give
# the same colours (it reads no Lab, duotone or ZIP document, reads indexed ones wrongly, takes a multichannel document's fourth channel as
# alpha where its channels are all inks, and handles a matted composite its own way).
# Run with Blender 5.2's Python, which has OpenImageIO and numpy: python -I write_psd_fixtures.py <fixture folder>
import sys, os, json, zlib, struct
import numpy as np
import OpenImageIO as oiio

OUT = sys.argv[1]
W, H = 23, 13
MODES = {'bitmap': 0, 'grey': 1, 'indexed': 2, 'rgb': 3, 'cmyk': 4, 'multichannel': 7, 'duotone': 8, 'lab': 9}


def samples(channels, depth, seed):
    """Planes of samples, each varying differently, with runs PackBits can code as repeats"""
    rng = np.random.default_rng(seed)
    y, x = np.meshgrid(np.arange(H), np.arange(W), indexing='ij')
    planes = []
    for c in range(channels):
        if depth == 32:
            plane = (x * (0.07 + 0.02 * c) + y * 0.05 - c * 0.3) + rng.normal(0, 0.01, (H, W))
            plane[4, 2:15] = 0.25 + c
            planes.append(plane.astype(np.float32))
            continue
        maximum = 255 if depth == 8 else 65535
        plane = ((x * (17 + c * 11) + y * (29 + c * 7)) * (1 if depth == 8 else 257) + rng.integers(0, 3 if depth == 8 else 700, (H, W))) % (maximum + 1)
        plane[4, 2:15] = ((c * 70 + 9) % 256) * (1 if depth == 8 else 257)
        planes.append(plane.astype(np.int64))
    return planes


def packbits(row):
    out, i = bytearray(), 0
    while i < len(row):
        run = 1
        while i + run < len(row) and row[i + run] == row[i] and run < 128:
            run += 1
        if run >= 3:
            out += bytes([257 - run, row[i]])
            i += run
            continue
        start = i
        while i < len(row) and i - start < 128 and not (i + 2 < len(row) and row[i] == row[i + 1] == row[i + 2]):
            i += 1
        out += bytes([i - start - 1]) + bytes(row[start:i])
    return bytes(out)


def row_bytes(plane_row, depth):
    if depth == 1:
        out, acc, n = bytearray(), 0, 0
        for v in plane_row:
            acc = (acc << 1) | int(v)
            n += 1
            if n == 8:
                out.append(acc)
                acc, n = 0, 0
        if n:
            out.append(acc << (8 - n))
        return bytes(out)
    fmt = {8: 'B', 16: 'H', 32: 'f'}[depth]
    return struct.pack('>' + fmt * len(plane_row), *[float(v) if depth == 32 else int(v) for v in plane_row])


def predict(row, depth):
    if depth == 8:
        return bytes([row[0]] + [(row[i] - row[i - 1]) & 255 for i in range(1, len(row))])
    if depth == 16:
        v = struct.unpack('>' + 'H' * (len(row) // 2), row)
        return struct.pack('>' + 'H' * len(v), v[0], *[(v[i] - v[i - 1]) & 0xFFFF for i in range(1, len(v))])
    count = len(row) // 4
    planes = bytes(row[i * 4 + b] for b in range(4) for i in range(count))
    return bytes([planes[0]] + [(planes[i] - planes[i - 1]) & 255 for i in range(1, len(planes))])


def resources(composite=True, transparent_index=None, icc=None):
    items = []
    version = struct.pack('>I?', 1, composite) + struct.pack('>II', 0, 0) + struct.pack('>I', 1)
    items.append((1057, version))
    if transparent_index is not None:
        items.append((1047, struct.pack('>H', transparent_index)))
    if icc is not None:
        items.append((1039, icc))
    body = b''
    for ident, data in items:
        body += b'8BIM' + struct.pack('>H', ident) + b'\x00\x00' + struct.pack('>I', len(data)) + data + (b'\x00' if len(data) % 2 else b'')
    return struct.pack('>I', len(body)) + body


def layer_section(count, psb, block=None):
    """count layers in the layer info, each an empty one; with block ('Lr16' or 'Lr32') the layer info is empty and the layers are in
    that additional block instead, as Photoshop writes 16 and 32-bit documents"""
    size = '>Q' if psb else '>I'
    if count is None:
        return struct.pack(size, 0)
    record = struct.pack('>iiiiH', 0, 0, 0, 0, 0) + b'8BIMnorm' + bytes([255, 0, 0, 0])
    extra = struct.pack('>I', 0) + struct.pack('>I', 0) + b'\x00\x00\x00\x00'
    record += struct.pack('>I', len(extra)) + extra
    info = struct.pack('>h', count) + record * abs(count)
    info += b'\x00' * ((-len(info)) % 4)
    if block is None:
        section = struct.pack(size, len(info)) + info + struct.pack('>I', 0)
    else:
        section = struct.pack(size, 0) + struct.pack('>I', 0) + b'8BIM' + block.encode() + struct.pack(size if block in ('Lr16', 'Lr32') else '>I', len(info)) + info
    return struct.pack(size, len(section)) + section


def psd(mode, depth, planes, compression=0, layers=None, block=None, mode_data=b'', psb=False, composite=True, transparent_index=None, icc=None):
    header = b'8BPS' + struct.pack('>H6xHIIHH', 2 if psb else 1, len(planes), H, W, depth, MODES[mode])
    out = header + struct.pack('>I', len(mode_data)) + mode_data + resources(composite, transparent_index, icc) + layer_section(layers, psb, block)
    rows = [row_bytes(plane[y], depth) for plane in planes for y in range(H)]
    if compression == 0:
        return out + struct.pack('>H', 0) + b''.join(rows)
    if compression == 1:
        packed = [packbits(r) for r in rows]
        return out + struct.pack('>H', 1) + b''.join(struct.pack('>I' if psb else '>H', len(p)) for p in packed) + b''.join(packed)
    data = b''.join(predict(r, depth) if compression == 3 else r for r in rows)
    return out + struct.pack('>H', compression) + zlib.compress(data)


def unmatte(stored, alpha, maximum, background):
    numerator = stored * maximum - background * (maximum - alpha)
    return np.where((alpha == 0) | (numerator <= 0), 0, np.minimum((numerator + alpha // 2) // np.maximum(alpha, 1), maximum))


def matte(colour, alpha, maximum, background):
    return np.clip(np.round((colour * alpha + background * (maximum - alpha)) / maximum), 0, maximum).astype(np.int64)


def lab_to_srgb(L, a, b):
    def inverse(t):
        delta = 6.0 / 29.0
        return np.where(t > delta, t ** 3, 3 * delta * delta * (t - 4.0 / 29.0))
    fy = (L + 16) / 116
    X, Y, Z = 0.96422 * inverse(fy + a / 500), inverse(fy), 0.82521 * inverse(fy - b / 200)
    lin = [3.1338561 * X - 1.6168667 * Y - 0.4906146 * Z, -0.9787684 * X + 1.9161415 * Y + 0.0334540 * Z, 0.0719453 * X - 0.2289914 * Y + 1.4052427 * Z]
    out = []
    for v in lin:
        v = np.clip(v, 0, 1)
        out.append(np.where(v <= 0.0031308, v * 12.92, 1.055 * np.power(v, 1 / 2.4) - 0.055))
    return out


def oiio_read(path):
    config = oiio.ImageSpec()
    config.attribute('oiio:UnassociatedAlpha', 1)
    inp = oiio.ImageInput.open(path, config)
    if not inp:
        return None
    spec = inp.spec()
    px = inp.read_image(0, 0, 0, spec.nchannels, 'float')
    inp.close()
    return px


FIXTURES = {}


def save(name, data, rgba, depth, channels, oiio_colours=False, check='crc', tolerance=0):
    """rgba: H x W x 4 at the depth's range (bytes for 1 and 8, 16-bit samples, floats)"""
    path = os.path.join(OUT, name)
    with open(path, 'wb') as f:
        f.write(data)
    if oiio_colours:
        theirs = oiio_read(path)
        maximum = 1.0 if depth == 32 else (65535.0 if depth == 16 else 255.0)
        mine = rgba[..., :3] / maximum
        if theirs is None or not np.allclose(np.broadcast_to(theirs[..., :3] if theirs.shape[2] >= 3 else theirs[..., :1], mine.shape), mine, atol=1e-6):
            raise RuntimeError(f'{name}: OpenImageIO reads other colours')
    dtype = np.float32 if depth == 32 else ('<u2' if depth == 16 else np.uint8)
    entry = {'width': W, 'height': H, 'depth': depth, 'channels': channels, 'check': check}
    if check == 'crc':
        entry['crc'] = zlib.crc32(np.ascontiguousarray(rgba).astype(dtype).tobytes()) & 0xFFFFFFFF
    else:
        entry['tolerance'] = tolerance
        with open(path + '.ref', 'wb') as f:
            f.write(np.ascontiguousarray(rgba).astype(dtype).tobytes())
    FIXTURES[name] = entry


def rgba_of(r, g, b, a, maximum):
    return np.stack([r, g, b, np.broadcast_to(a, r.shape)], axis=-1)


def main():
    os.makedirs(OUT, exist_ok=True)

    # Grey and RGB at 8, 16 and 32 bits in every compression
    for depth in (8, 16, 32):
        maximum = 1.0 if depth == 32 else (255 if depth == 8 else 65535)
        for compression in (0, 1, 2, 3):
            if depth == 32 and compression == 1:
                continue
            g = samples(1, depth, depth + compression)
            agree = compression in (0, 1)
            save(f'grey{depth}_c{compression}.psd', psd('grey', depth, g, compression), rgba_of(g[0], g[0], g[0], maximum, maximum), depth, 1, agree)
            rgb = samples(3, depth, 10 + depth + compression)
            save(f'rgb{depth}_c{compression}.psd', psd('rgb', depth, rgb, compression), rgba_of(rgb[0], rgb[1], rgb[2], maximum, maximum), depth, 3, agree)

    # Transparency: matted against white and marked by a negative layer count, in the layer info or a 16 or 32-bit Lr16 or Lr32 block;
    # a positive count leaves the fourth channel out
    for depth, compression, block in ((8, 1, None), (16, 0, 'Lr16'), (8, 3, None), (16, 1, None)):
        maximum = 255 if depth == 8 else 65535
        planes = samples(4, depth, 40 + depth)
        alpha = planes[3]
        alpha[0, :] = 0
        alpha[1, :] = maximum
        stored = [matte(p, alpha, maximum, maximum) for p in planes[:3]]
        colours = [unmatte(s, alpha, maximum, maximum) for s in stored]
        save(f'rgba{depth}_c{compression}{"_" + block if block else ""}.psd', psd('rgb', depth, stored + [alpha], compression, layers=-1, block=block),
             rgba_of(colours[0], colours[1], colours[2], alpha, maximum), depth, 4)
        grey = matte(planes[0], alpha, maximum, maximum)
        save(f'greyalpha{depth}_c{compression}.psd', psd('grey', depth, [grey, alpha], compression, layers=-1, block=block),
             rgba_of(*(unmatte(grey, alpha, maximum, maximum),) * 3, alpha, maximum), depth, 2)
    planes = samples(4, 8, 50)
    save('rgba8_positive_layers.psd', psd('rgb', 8, planes, 1, layers=1), rgba_of(planes[0], planes[1], planes[2], 255, 255), 8, 3, True)
    floats = samples(4, 32, 51)
    alpha = np.clip(floats[3] / 2, 0, 1).astype(np.float32)
    alpha[0, :5] = 0
    stored = [(f * alpha + (1 - alpha)).astype(np.float32) for f in floats[:3]]
    colours = [np.where(alpha > 0, (s - (1 - alpha)) / np.where(alpha > 0, alpha, 1), 0).astype(np.float32) for s in stored]
    save('rgba32_c2_Lr32.psd', psd('rgb', 32, stored + [alpha], 2, layers=-1, block='Lr32'), rgba_of(colours[0], colours[1], colours[2], alpha, 1.0), 32, 4)

    # CMYK (inverted ink) at 8 and 16 bits, and with transparency in a fifth channel
    for depth in (8, 16):
        maximum = 255 if depth == 8 else 65535
        cmyk = samples(4, depth, 60 + depth)
        rgb = [(cmyk[i] * cmyk[3] + maximum // 2) // maximum for i in range(3)]
        save(f'cmyk{depth}_c1.psd', psd('cmyk', depth, cmyk, 1), rgba_of(rgb[0], rgb[1], rgb[2], maximum, maximum), depth, 3, True)
    cmyka = samples(5, 8, 70)
    alpha = cmyka[4]
    stored = [matte(p, alpha, 255, 255) for p in cmyka[:4]]
    ink = [unmatte(s, alpha, 255, 255) for s in stored]
    rgb = [(ink[i] * ink[3] + 127) // 255 for i in range(3)]
    save('cmyka8_c0.psd', psd('cmyk', 8, stored + [alpha], 0, layers=-1), rgba_of(rgb[0], rgb[1], rgb[2], alpha, 255), 8, 4)

    # Lab at 8 and 16 bits, and with transparency (a and b matted against neutral), within 1 of this script's conversion
    for depth, compression, transparent in ((8, 1, False), (16, 2, False), (8, 0, True)):
        maximum = 255 if depth == 8 else 65535
        lab = samples(4 if transparent else 3, depth, 80 + depth)
        planes = lab
        if transparent:
            alpha = lab[3]
            planes = [matte(lab[0], alpha, maximum, maximum), matte(lab[1], alpha, maximum, (maximum + 1) // 2), matte(lab[2], alpha, maximum, (maximum + 1) // 2), alpha]
            values = [unmatte(planes[0], alpha, maximum, maximum), unmatte(planes[1], alpha, maximum, (maximum + 1) // 2),
                      unmatte(planes[2], alpha, maximum, (maximum + 1) // 2)]
        else:
            values = lab
            alpha = maximum
        r, g, b = lab_to_srgb(values[0] * 100.0 / maximum, values[1] * 255.0 / maximum - 128, values[2] * 255.0 / maximum - 128)
        rgba = rgba_of(*[np.floor(c * maximum + 0.5).astype(np.int64) for c in (r, g, b)], alpha, maximum)
        save(f'lab{depth}_c{compression}{"_alpha" if transparent else ""}.psd', psd('lab', depth, planes, compression, layers=-1 if transparent else None),
             rgba, depth, 4 if transparent else 3, check='near', tolerance=1)

    # Bitmap (1 is black), indexed with and without a transparent index, duotone as its grey, and multichannel of 1, 3 and 5 channels
    bits = (samples(1, 8, 90)[0] > 128).astype(np.int64)
    grey = np.where(bits == 1, 0, 255)
    save('bitmap1_c1.psd', psd('bitmap', 1, [bits], 1), rgba_of(grey, grey, grey, 255, 255), 8, 1, True)
    save('bitmap1_c0.psd', psd('bitmap', 1, [bits], 0), rgba_of(grey, grey, grey, 255, 255), 8, 1, True)
    palette = [(i * 37 + 5) & 255 for i in range(256)] + [(i * 91 + 60) & 255 for i in range(256)] + [(255 - i * 13) & 255 for i in range(256)]
    index = samples(1, 8, 91)[0]
    looked = [np.array(palette[k * 256:(k + 1) * 256])[index] for k in range(3)]
    save('indexed8_c1.psd', psd('indexed', 8, [index], 1, mode_data=bytes(palette)), rgba_of(looked[0], looked[1], looked[2], 255, 255), 8, 3)
    transparent = int(index[3, 4])
    save('indexed8_transparent.psd', psd('indexed', 8, [index], 0, mode_data=bytes(palette), transparent_index=transparent),
         rgba_of(looked[0], looked[1], looked[2], np.where(index == transparent, 0, 255), 255), 8, 4)
    for depth in (8, 16):
        maximum = 255 if depth == 8 else 65535
        d = samples(1, depth, 92 + depth)
        save(f'duotone{depth}_c1.psd', psd('duotone', depth, d, 1, mode_data=b'\x00' * 40), rgba_of(d[0], d[0], d[0], maximum, maximum), depth, 1)
    for count in (1, 3, 5):
        m = samples(count, 8, 100 + count)
        rgb = (m[0], m[0], m[0]) if count == 1 else (m[0], m[1], m[2])
        save(f'multichannel{count}_c1.psd', psd('multichannel', 8, m, 1), rgba_of(*rgb, 255, 255), 8, 1 if count == 1 else 3, count < 4)

    # PSB: PackBits with 4-byte row lengths, and a long layer section with transparency; an ICC profile
    rgb = samples(3, 8, 110)
    save('rgb8_c1.psb', psd('rgb', 8, rgb, 1, psb=True), rgba_of(rgb[0], rgb[1], rgb[2], 255, 255), 8, 3, True)
    planes = samples(4, 16, 111)
    alpha = planes[3]
    stored = [matte(p, alpha, 65535, 65535) for p in planes[:3]]
    colours = [unmatte(s, alpha, 65535, 65535) for s in stored]
    save('rgba16_c3_Lr16.psb', psd('rgb', 16, stored + [alpha], 3, layers=-1, block='Lr16', psb=True), rgba_of(colours[0], colours[1], colours[2], alpha, 65535), 16, 4)
    icc = bytes((i * 11 + 3) & 255 for i in range(301))
    g = samples(1, 8, 112)
    save('grey8_icc.psd', psd('grey', 8, g, 0, icc=icc), rgba_of(g[0], g[0], g[0], 255, 255), 8, 1, True)
    FIXTURES['grey8_icc.psd'].update({'icc_size': len(icc), 'icc_crc': zlib.crc32(icc) & 0xFFFFFFFF})

    with open(os.path.join(OUT, 'psd_fixtures.json'), 'w', newline='\n') as f:
        json.dump(FIXTURES, f, indent=1, sort_keys=True)
        f.write('\n')
    print(len(FIXTURES), 'fixtures')


main()
