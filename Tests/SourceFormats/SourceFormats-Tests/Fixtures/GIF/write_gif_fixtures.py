# Writes the GIF fixtures with a writer of its own, so LZW at every code width (clear codes, a table filled to 4096 and kept), interlacing,
# global and local palettes, transparency and every disposal method are covered, and gif_fixtures.json with what each frame must read
# as: the canvas composed up to it, RGBA top row first, transparent where nothing has been drawn, as a CRC-32. Blender reads each file's
# first frame too, through FFmpeg, and must give the same colours wherever the frame is opaque (all but the GIF87a one, which can't have the
# graphic control extension Blender's reader needs).
# Run in Blender 5.2: blender --background --factory-startup --python write_gif_fixtures.py -- <fixture folder>
import sys, os, json, zlib, struct
import numpy as np
import bpy

OUT = sys.argv[sys.argv.index('--') + 1]


def lzw_encode(indices, min_code_size, clear_every=None, defer_clear=False, emitted=None):
    """GIF's LZW: codes from min_code_size + 1 bits up to 12, a clear code first and whenever clear_every codes have been added; with
    defer_clear the table fills to 4096 and is kept, its codes staying 12 bits, until the stream ends"""
    clear, end = 1 << min_code_size, (1 << min_code_size) + 1
    out, acc, nbits = bytearray(), 0, 0
    width = min_code_size + 1

    def emit(code):
        nonlocal acc, nbits
        if emitted is not None:
            emitted.add(code)
        acc |= code << nbits
        nbits += width
        while nbits >= 8:
            out.append(acc & 255)
            acc >>= 8
            nbits -= 8

    def reset():
        return {(i,): i for i in range(clear)}, end + 1

    table, next_code = reset()
    emit(clear)
    added = 0
    prefix = (indices[0],)
    for index in indices[1:]:
        candidate = prefix + (index,)
        if candidate in table:
            prefix = candidate
            continue
        emit(table[prefix])
        if next_code < 4096:
            table[candidate] = next_code
            next_code += 1
            added += 1
            if next_code > (1 << width) and width < 12:
                width += 1
        prefix = (index,)
        if (clear_every and added >= clear_every) or (next_code >= 4096 and not defer_clear):
            emit(clear)
            table, next_code = reset()
            width = min_code_size + 1
            added = 0
    emit(table[prefix])
    # Decoders widen their codes as the table reaches a power of two whether or not an entry follows, as giflib's encoder does here
    if next_code >= (1 << width) and width < 12:
        width += 1
    emit(end)
    if nbits:
        out.append(acc & 255)
    blocks = bytearray([min_code_size])
    for i in range(0, len(out), 255):
        chunk = out[i:i + 255]
        blocks += bytes([len(chunk)]) + chunk
    return bytes(blocks + b'\x00')


def table_full_noise(width, height, seed):
    """Noise of 0 to 254 with the string of LZW entry 4095, the last a table holds, put back after the table fills, between 255s"""
    flat = [int(v) for v in np.random.default_rng(seed).integers(0, 255, width * height)]
    table = {(i,): i for i in range(256)}
    next_code, prefix, filled_at, last = 258, (flat[0],), None, None
    for i in range(1, len(flat)):
        candidate = prefix + (flat[i],)
        if candidate in table:
            prefix = candidate
            continue
        table[candidate] = next_code
        if next_code == 4095:
            filled_at, last = i, candidate
            break
        next_code += 1
        prefix = (flat[i],)
    at = filled_at + 20
    flat[at:at + len(last) + 2] = [255] + list(last) + [255]
    return np.array(flat[:width * height]).reshape(height, width)


def colour_table(colours):
    size = 1
    while (1 << (size + 1)) < len(colours):
        size += 1
    padded = list(colours) + [(0, 0, 0)] * ((1 << (size + 1)) - len(colours))
    return size, b''.join(bytes(c) for c in padded)


def interlace_order(height):
    return [y for start, step in ((0, 8), (4, 8), (2, 4), (1, 2)) for y in range(start, height, step)]


class Frame:
    def __init__(self, left, top, indices, palette=None, transparent=None, disposal=0, interlaced=False, clear_every=None, defer_clear=False,
                 min_code_size=None):
        self.left, self.top, self.indices, self.palette = left, top, np.array(indices), palette
        self.transparent, self.disposal, self.interlaced = transparent, disposal, interlaced
        self.clear_every, self.defer_clear, self.min_code_size = clear_every, defer_clear, min_code_size


def gif(width, height, global_palette, frames, background=0, version=b'89a', extras=b''):
    out = bytearray(b'GIF' + version)
    flags = 0
    table = b''
    if global_palette is not None:
        size, table = colour_table(global_palette)
        flags = 0x80 | (7 << 4) | size
    out += struct.pack('<HHBBB', width, height, flags, background, 0) + table + extras
    for frame in frames:
        # Every GIF89a frame gets a graphic control extension, as Blender's reader loads none without one
        if version == b'89a':
            packed = (frame.disposal << 2) | (1 if frame.transparent is not None else 0)
            out += bytes([0x21, 0xF9, 4, packed]) + struct.pack('<H', 10) + bytes([frame.transparent or 0, 0])
        h, w = frame.indices.shape
        local = b''
        flags = 0x40 if frame.interlaced else 0
        bits = max(2, int(frame.indices.max()).bit_length())
        if frame.palette is not None:
            size, local = colour_table(frame.palette)
            flags |= 0x80 | size
            bits = max(bits, size + 1)
        out += b'\x2C' + struct.pack('<HHHHB', frame.left, frame.top, w, h, flags) + local
        rows = interlace_order(h) if frame.interlaced else range(h)
        stream = [int(v) for y in rows for v in frame.indices[y]]
        out += lzw_encode(stream, frame.min_code_size or bits, frame.clear_every, frame.defer_clear)
    return bytes(out + b'\x3B')


def compose(width, height, global_palette, frames, upto):
    """The canvas after frame upto: transparent to start, each frame drawn over it where its pixels aren't transparent, and before the
    next, its area cleared to transparent (disposal 2) or put back as it was before it (disposal 3)"""
    canvas = np.zeros((height, width, 4), dtype=np.int64)
    for number, frame in enumerate(frames[:upto + 1]):
        before = canvas.copy()
        palette = np.array(frame.palette if frame.palette is not None else global_palette)
        h, w = frame.indices.shape
        for y in range(h):
            for x in range(w):
                cy, cx = frame.top + y, frame.left + x
                if cy >= height or cx >= width:
                    continue
                index = int(frame.indices[y, x])
                if index == frame.transparent:
                    continue
                canvas[cy, cx, :3] = palette[index] if index < len(palette) else (0, 0, 0)
                canvas[cy, cx, 3] = 255
        if number < upto:
            if frame.disposal == 2:
                canvas[frame.top:frame.top + h, frame.left:frame.left + w] = 0
            elif frame.disposal == 3:
                canvas = before
    return canvas


def blender_first_frame(path):
    """Blender's (FFmpeg's) reading of the first frame, as RGBA bytes top row first"""
    image = bpy.data.images.load(path)
    image.colorspace_settings.name = 'Non-Color'
    width, height = image.size
    px = np.round(np.array(image.pixels[:]).reshape(height, width, 4) * 255).astype(np.int64)[::-1]
    bpy.data.images.remove(image)
    return px


FIXTURES = {}


def save(name, width, height, global_palette, frames, **kwargs):
    path = os.path.join(OUT, name)
    with open(path, 'wb') as f:
        f.write(gif(width, height, global_palette, frames, **kwargs))
    entry = {'width': width, 'height': height, 'frames': []}
    if kwargs.get('version', b'89a') == b'89a':
        theirs = blender_first_frame(path)
        first = compose(width, height, global_palette, frames, 0)
        opaque = first[..., 3] == 255
        if theirs.shape != first.shape or not np.array_equal(theirs[opaque][:, :3], first[opaque][:, :3]):
            raise RuntimeError(f'{name}: Blender reads other colours in its first frame')
    for number in range(len(frames)):
        canvas = compose(width, height, global_palette, frames, number)
        transparent = bool((canvas[..., 3] == 0).any())
        entry['frames'].append({'crc': zlib.crc32(canvas.astype(np.uint8).tobytes()) & 0xFFFFFFFF, 'channels': 4 if transparent else 3})
    FIXTURES[name] = entry


def main():
    os.makedirs(OUT, exist_ok=True)
    rng = np.random.default_rng(5)
    palette = [((i * 37) & 255, (i * 91 + 7) & 255, (i * 53 + 128) & 255) for i in range(256)]
    W, H = 41, 27
    y, x = np.meshgrid(np.arange(H), np.arange(W), indexing='ij')
    picture = ((x * 7 + y * 3) ^ (y * x // 5)) & 255
    picture[5:9, 3:30] = 17

    save('global256.gif', W, H, palette, [Frame(0, 0, picture)])
    save('interlaced.gif', W, H, palette, [Frame(0, 0, picture, interlaced=True)])
    small = (picture % 5).astype(np.int64)
    save('palette5_local.gif', W, H, None, [Frame(0, 0, small, palette=[(255, 0, 0), (0, 255, 0), (0, 0, 255), (255, 255, 0), (9, 9, 9)])])
    save('transparent.gif', W, H, palette, [Frame(0, 0, np.where(picture % 7 == 0, 200, picture), transparent=200)])
    save('min_code_2_bits.gif', W, H, [(0, 0, 0), (255, 255, 255), (128, 0, 0), (0, 128, 0)], [Frame(0, 0, picture % 4)])
    # Noise that fills the table, then its last entry's string between two 255s, which the noise never holds, so the longest match there
    # can only be entry 4095 and a decoder that stops the table a code short shows it
    noise = table_full_noise(120, 90, 9)
    emitted = set()
    lzw_encode([int(v) for v in noise.reshape(-1)], 8, defer_clear=True, emitted=emitted)
    if 4095 not in emitted:
        raise RuntimeError('the full table noise never uses code 4095')
    save('table_full_deferred.gif', 120, 90, palette, [Frame(0, 0, noise, defer_clear=True)])
    noise = rng.integers(0, 256, (90, 120))
    save('table_cleared_often.gif', 120, 90, palette, [Frame(0, 0, noise, clear_every=300)])
    save('gif87a.gif', W, H, palette, [Frame(0, 0, picture)], version=b'87a')

    # Frames: a partial first frame on a larger canvas, then each disposal method, a local palette and transparency over earlier frames
    a = Frame(4, 3, picture[:20, :30], disposal=1)
    b = Frame(10, 6, (picture[:12, :18] + 50) % 256, disposal=2, transparent=60)
    c = Frame(0, 0, np.full((10, 10), 3), palette=[(10, 20, 30), (40, 50, 60), (70, 80, 90), (200, 100, 0)], disposal=3)
    d = Frame(20, 10, np.where(picture[:15, :15] % 3 == 0, 99, picture[:15, :15]), transparent=99, interlaced=True)
    save('animated_disposal.gif', W, H, palette, [a, b, c, d])

    with open(os.path.join(OUT, 'gif_fixtures.json'), 'w', newline='\n') as f:
        json.dump(FIXTURES, f, indent=1, sort_keys=True)
        f.write('\n')
    print(len(FIXTURES), 'fixtures')


main()
