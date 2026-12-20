# PSD and GIF files built by their formats, for write_image_corpus.py, as Blender writes neither: Photoshop's flattened image data (raw or
# PackBits) after empty colour mode, resource and layer sections, and a GIF89a of one image with a global colour table, LZW-coded
import struct


def packbits(row):
    # PackBits as Photoshop writes it: runs of 3 or more as (1 - n, byte), the rest as (n - 1, bytes), at most 128 at a time
    out = bytearray()
    i = 0
    while i < len(row):
        run = 1
        while i + run < len(row) and row[i + run] == row[i] and run < 128:
            run += 1
        if run >= 3:
            out += bytes([257 - run, row[i]])
            i += run
            continue
        start = i
        while i < len(row) and i - start < 128:
            if i + 2 < len(row) and row[i] == row[i + 1] == row[i + 2]:
                break
            i += 1
        out += bytes([i - start - 1]) + bytes(row[start:i])
    return bytes(out)


def psd(width, height, mode, depth, planes, rle, layers=None):
    # planes: a list per channel of row-major samples; mode 1 grey, 3 RGB. With layers, a layer section of that many empty layers, a
    # negative count saying the composite's channel after its colour is its transparency, as Photoshop marks it
    out = b'8BPS' + struct.pack('>H6xHIIHH', 1, len(planes), height, width, depth, mode)
    out += struct.pack('>II', 0, 0)
    if layers is None:
        out += struct.pack('>I', 0)
    else:
        record = struct.pack('>iiiiH', 0, 0, 0, 0, 0) + b'8BIMnorm' + bytes([255, 0, 0, 0])
        extra = struct.pack('>II', 0, 0) + b'\x00\x00\x00\x00'
        record += struct.pack('>I', len(extra)) + extra
        info = struct.pack('>h', layers) + record * abs(layers)
        info += b'\x00' * ((-len(info)) % 4)
        section = struct.pack('>I', len(info)) + info + struct.pack('>I', 0)
        out += struct.pack('>I', len(section)) + section
    size = depth // 8
    rows = []
    for plane in planes:
        for y in range(height):
            values = plane[y * width:(y + 1) * width]
            rows.append(b''.join(struct.pack('>H', v) for v in values) if size == 2 else bytes(values))
    if rle:
        packed = [packbits(row) for row in rows]
        out += struct.pack('>H', 1) + b''.join(struct.pack('>H', len(p)) for p in packed) + b''.join(packed)
    else:
        out += struct.pack('>H', 0) + b''.join(rows)
    return out


def lzw(indices, min_code):
    # GIF's LZW: a clear code first, codes growing to 12 bits, a clear code again when the table fills
    clear, end = 1 << min_code, (1 << min_code) + 1
    bits, buffer, out = 0, 0, bytearray()

    def emit(code, width):
        nonlocal bits, buffer
        buffer |= code << bits
        bits += width
        while bits >= 8:
            out.append(buffer & 0xFF)
            buffer >>= 8
            bits -= 8

    def reset():
        return {bytes([i]): i for i in range(clear)}, end + 1, min_code + 1

    table, next_code, width = reset()
    emit(clear, width)
    current = b''
    for index in indices:
        candidate = current + bytes([index])
        if candidate in table:
            current = candidate
            continue
        emit(table[current], width)
        if next_code < 4096:
            table[candidate] = next_code
            next_code += 1
            if next_code > (1 << width) and width < 12:
                width += 1
        else:
            emit(clear, width)
            table, next_code, width = reset()
        current = bytes([index])
    if current:
        emit(table[current], width)
    emit(end, width)
    if bits:
        out.append(buffer & 0xFF)
    return bytes(out)


def gif(width, height, palette, indices, transparent=None, interlaced=False):
    # One image with a global colour table of 2^n entries; with interlacing the rows are stored in GIF's four passes
    size = 1
    while (1 << size) < len(palette):
        size += 1
    table = b''.join(bytes(c) for c in palette) + bytes(3 * ((1 << size) - len(palette)))
    out = b'GIF89a' + struct.pack('<HHBBB', width, height, 0x80 | 0x70 | (size - 1), 0, 0) + table
    # A graphic control extension, its transparency flag set for a transparent index: Blender's reader loads none without one
    out += b'\x21\xF9\x04' + struct.pack('<BHB', 1 if transparent is not None else 0, 0, transparent or 0) + b'\x00'
    rows = list(range(height))
    if interlaced:
        rows = list(range(0, height, 8)) + list(range(4, height, 8)) + list(range(2, height, 4)) + list(range(1, height, 2))
    ordered = [i for y in rows for i in indices[y * width:(y + 1) * width]]
    min_code = max(2, size)
    data = lzw(ordered, min_code)
    out += b',' + struct.pack('<HHHHB', 0, 0, width, height, 0x40 if interlaced else 0) + bytes([min_code])
    for i in range(0, len(data), 255):
        chunk = data[i:i + 255]
        out += bytes([len(chunk)]) + chunk
    return out + b'\x00;'
