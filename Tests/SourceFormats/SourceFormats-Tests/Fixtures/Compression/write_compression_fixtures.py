# Writes streams compressed by zlib and by Zstandard's own library, for the tests to decode:
#   deflate.streams  zlib, raw DEFLATE and gzip streams: at every level, with every strategy, small windows, no memory for long blocks,
#                    flushed in the middle, and gzip members with each optional header field and one after another
#   zstd.streams     Zstandard frames: at levels from -50 to 22, with every strategy, with and without checksum, content size and a window of
#                    their own, flushed into small blocks, with matches from far back, one after another and between skippable ones, one made
#                    here of sequences that take more bits than the library's own do, and one that needs a dictionary, which has to be refused
# Each file is a 32-bit count, then for each stream its kind (0 zlib, 1 raw DEFLATE, 2 gzip, 3 Zstandard, 4 Zstandard to refuse), the length
# of its name, the name, and in 32 bits each the size of its content, the content's CRC-32 and the stream's size, then the stream.
# The contents aren't kept, as their size and CRC-32 tell whether they decode. Each stream was decompressed here again by the library that
# made it before it was written.
#
# Usage: <Blender>/5.2/python/bin/python.exe -I write_compression_fixtures.py
# Written by Blender 5.2's Python, with zlib 1.3.1 and python-zstandard 0.25.0, which holds Zstandard 1.5.7
import gzip
import io
import os
import random
import struct
import zlib

import zstandard

FOLDER = os.path.dirname(os.path.abspath(__file__))

ZLIB, RAW, GZIP, ZSTD, ZSTD_REFUSED = range(5)


def make_text(seed, size):
    """Words of made-up letters, the common ones far more often, in sentences."""
    rng = random.Random(seed)
    words = ["".join(rng.choices("etaoinshrdlucmfwypvbgkjqxz", weights=range(26, 0, -1), k=rng.randint(1, 11))) for _ in range(700)]
    parts, length = [], 0
    while length < size:
        sentence = " ".join(words[min(int(rng.expovariate(0.012)), 699)] for _ in range(rng.randint(3, 17))).capitalize() + ".\n"
        parts.append(sentence)
        length += len(sentence)
    return "".join(parts).encode("ascii")[:size]


def make_noise(seed, size):
    return random.Random(seed).randbytes(size)


def make_floats(seed, count):
    """A noisy ramp of 32-bit floats, as an image or an animation holds."""
    rng = random.Random(seed)
    return b"".join(struct.pack("<f", index * 0.001 + rng.random() * 0.0001) for index in range(count))


def make_records(seed, count):
    """Structures whose fields change now and then, which give short matches at a fixed distance."""
    rng = random.Random(seed)
    fields = [0, 0, 0, 0]
    out = bytearray()
    for index in range(count):
        fields[rng.randrange(4)] = rng.randrange(1 << 16)
        out += struct.pack("<IHHHHB", index, *fields, rng.choice(b"\0\0\0\1\2"))
    return bytes(out)


def make_skewed(seed, size):
    """Bytes of which each is half as common as the one before, whose codes get as long as they can."""
    rng = random.Random(seed)
    return bytes(min(int(rng.expovariate(0.69)), 40) for _ in range(size))


TEXT = make_text(1, 24000)
FLOATS = make_floats(2, 1000)
RECORDS = make_records(3, 1200)
SKEWED = make_skewed(4, 12000)
RUNS = b"".join(bytes([value]) * length for value, length in zip(make_noise(5, 60), range(1, 1800, 30)))
MIXED = TEXT[:5000] + make_noise(6, 3000) + RUNS[:9000] + RECORDS[:4000] + TEXT[2000:7000]


def write_pack(name, streams):
    with open(os.path.join(FOLDER, name), "wb") as file:
        file.write(struct.pack("<I", len(streams)))
        for kind, label, content, stream in streams:
            text = label.encode("ascii")
            file.write(struct.pack("<BB", kind, len(text)) + text)
            file.write(struct.pack("<III", len(content), zlib.crc32(content), len(stream)) + stream)
    print(name, len(streams), "streams,", os.path.getsize(os.path.join(FOLDER, name)), "bytes")


def deflate(content, level=6, wbits=15, memory=8, strategy=zlib.Z_DEFAULT_STRATEGY, flush=None, pieces=1):
    compressor = zlib.compressobj(level, zlib.DEFLATED, wbits, memory, strategy)
    out = b""
    step = -(-len(content) // pieces) or 1
    for start in range(0, len(content), step):
        out += compressor.compress(content[start:start + step])
        if flush is not None:
            out += compressor.flush(flush)
    out += compressor.flush()
    assert zlib.decompress(out, wbits) == content
    return out


def gzip_member(content, name=b"", comment=b"", extra=b"", checksum=False):
    flags = (2 if checksum else 0) | (4 if extra else 0) | (8 if name else 0) | (16 if comment else 0)
    header = struct.pack("<BBBBIBB", 0x1F, 0x8B, 8, flags, 1234567890, 2, 3)
    header += struct.pack("<H", len(extra)) + extra if extra else b""
    header += name + b"\0" if name else b""
    header += comment + b"\0" if comment else b""
    header += struct.pack("<H", zlib.crc32(header) & 0xFFFF) if checksum else b""
    return header + deflate(content, 6, -15) + struct.pack("<II", zlib.crc32(content), len(content))


def write_deflate():
    strategies = {
        "default": zlib.Z_DEFAULT_STRATEGY, "filtered": zlib.Z_FILTERED, "huffman": zlib.Z_HUFFMAN_ONLY, "rle": zlib.Z_RLE, "fixed": zlib.Z_FIXED,
    }
    streams = []
    for level in range(10):
        streams.append((ZLIB, f"text, level {level}", TEXT[:9000], deflate(TEXT[:9000], level)))
        streams.append((ZLIB, f"mixed, level {level}", MIXED, deflate(MIXED, level)) if level in (1, 4, 9) else
                       (RAW, f"records, level {level}", RECORDS, deflate(RECORDS, level, -15)) if level else
                       (RAW, "a stored block of 5 bytes", b"hello", deflate(b"hello", 0, -15)))
    for name, strategy in strategies.items():
        for label, content in (("floats", FLOATS), ("records", RECORDS), ("runs", RUNS)):
            streams.append((ZLIB, f"{label}, {name}", content, deflate(content, 6, 15, 8, strategy)))
    streams += [
        (ZLIB, "nothing", b"", deflate(b"")),
        (RAW, "nothing, raw", b"", deflate(b"", 9, -15)),
        (ZLIB, "one byte", b"x", deflate(b"x")),
        (ZLIB, "one byte 300 times", b"x" * 300, deflate(b"x" * 300)),
        (RAW, "zeros", bytes(300000), deflate(bytes(300000), 9, -15)),
        (ZLIB, "skewed", SKEWED, deflate(SKEWED, 9)),
        (ZLIB, "skewed, only codes", SKEWED, deflate(SKEWED, 9, 15, 9, zlib.Z_HUFFMAN_ONLY)),
        (ZLIB, "window of 512", TEXT[:9000], deflate(TEXT[:9000], 9, 9)),
        (ZLIB, "short blocks", MIXED, deflate(MIXED, 6, 15, 1)),
        (ZLIB, "sync flushes", TEXT[:9000], deflate(TEXT[:9000], 6, 15, 8, 0, zlib.Z_SYNC_FLUSH, 40)),
        (ZLIB, "full flushes", TEXT[:9000], deflate(TEXT[:9000], 6, 15, 8, 0, zlib.Z_FULL_FLUSH, 9)),
        (RAW, "a match from the window's start", make_noise(7, 300) + bytes(32768 - 300) + make_noise(7, 300),
         deflate(make_noise(7, 300) + bytes(32768 - 300) + make_noise(7, 300), 9, -15)),
        (GZIP, "gzip", TEXT[:4000], gzip.compress(TEXT[:4000], 9, mtime=0)),
        (GZIP, "gzip with a name", TEXT[:900], gzip_member(TEXT[:900], name=b"text.txt")),
        (GZIP, "gzip with all fields", TEXT[:900], gzip_member(TEXT[:900], b"text.txt", b"a comment", b"AB\4\0data", True)),
        (GZIP, "gzip with a checked header", TEXT[:900], gzip_member(TEXT[:900], checksum=True)),
        (GZIP, "gzip members, padded", TEXT[:1200], gzip_member(TEXT[:500]) + gzip_member(b"") + gzip_member(TEXT[500:1200], name=b"x") + bytes(64)),
    ]
    for kind, label, content, stream in streams:
        if kind == GZIP:
            assert gzip.decompress(stream) == content, label
    write_pack("deflate.streams", streams)


def zstd(content, level=3, pieces=1, size=True, dictionary=None, flush=zstandard.COMPRESSOBJ_FLUSH_BLOCK, **parameters):
    if parameters:
        params = zstandard.ZstdCompressionParameters.from_level(level, source_size=len(content), write_content_size=size, **parameters)
        compressor = zstandard.ZstdCompressor(compression_params=params)
    else:
        compressor = zstandard.ZstdCompressor(level=level, write_content_size=size, dict_data=dictionary)
    if pieces == 1 and size:
        out = compressor.compress(content)
    else:
        writer = compressor.compressobj(size=len(content) if size else -1)
        step = -(-len(content) // pieces) or 1
        out = b""
        for start in range(0, len(content), step):
            out += writer.compress(content[start:start + step])
            if pieces > 1:
                out += writer.flush(flush)
        out += writer.flush()
    decompressor = zstandard.ZstdDecompressor(dict_data=dictionary, max_window_size=1 << 31)
    assert decompressor.decompressobj().decompress(out) == content
    return out


# How many states of 64, 32 and 64 the tables without a header have for each code, the ones with -1 getting theirs from the end
LITERAL_LENGTHS = (6, [4, 3, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 1, 1, 1, 2, 2, 2, 2, 2, 2, 2, 2, 2, 3, 2, 1, 1, 1, 1, 1, -1, -1, -1, -1])
OFFSETS = (5, [1, 1, 1, 1, 1, 1, 2, 2, 2, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, -1, -1, -1, -1, -1])
MATCH_LENGTHS = (6, [1, 4, 3, 2, 2, 2, 2, 2, 2] + [1] * 37 + [-1] * 7)


def make_states(log, counts):
    """Each state's code, and where the states after it start and how many bits choose among them."""
    size = 1 << log
    codes, last = [0] * size, size - 1
    for code, count in enumerate(counts):
        if count < 0:
            codes[last] = code
            last -= 1
    position = 0
    for code, count in enumerate(counts):
        for _ in range(max(count, 0)):
            codes[position] = code
            position = (position + (size >> 1) + (size >> 3) + 3) & (size - 1)
            while position > last:
                position = (position + (size >> 1) + (size >> 3) + 3) & (size - 1)
    numbers, states = [abs(count) for count in counts], []
    for code in codes:
        bits = log + 1 - numbers[code].bit_length()
        states.append((code, (numbers[code] << bits) - size, bits))
        numbers[code] += 1
    return states


def choose_states(table, codes):
    """The states that go through these codes one after another, found from the last one back."""
    states = make_states(*table)
    chosen = [next(index for index, state in enumerate(states) if state[0] == codes[-1])]
    for code in codes[-2::-1]:
        chosen.insert(0, next(index for index, (own, start, bits) in enumerate(states) if own == code and start <= chosen[0] < start + (1 << bits)))
    return states, chosen


def make_long_weights():
    """A code whose weights, 248 of 1 and the one after them of 4, take 127 bytes, the most they can when they're coded themselves."""
    counts = [30, 2]
    states, chosen = choose_states((5, counts), [1] * 124)
    # Every other weight is of one state and every other of another, which go the same way. The last of each has none after it
    fields = [(chosen[0], 5)] * 2
    for index in range(123):
        fields += [(chosen[index + 1] - states[chosen[index]][1], states[chosen[index]][2])] * 2
    text = "1" + "".join(format(value, "0%db" % bits) for value, bits in fields)
    # A logarithm of 5, 30 of 32 in 6 bits and the 2 that are left in 2
    weights = struct.pack("<H", 31 << 4 | 3 << 10) + int(text, 2).to_bytes((len(text) + 7) // 8, "little")
    assert len(weights) == 127
    # Zstandard's own decoder refuses literals coded in more bytes than they are, which the last one's 5 bits make up for
    content = bytes(range(248)) + bytes([248]) * 700
    text = "1" + "".join(format(value, "08b") for value in range(248)) + "11111" * 700
    data = bytes([127]) + weights + int(text, 2).to_bytes((len(text) + 7) // 8, "little")
    data = struct.pack("<I", 2 | len(content) << 4 | len(data) << 14)[:3] + data + b"\0"
    out = struct.pack("<IBI", 0xFD2FB528, 0xA0, len(content)) + struct.pack("<I", 1 | 2 << 1 | len(data) << 3)[:3] + data
    assert zstandard.ZstdDecompressor().decompress(out) == content
    return content, out


def make_wide():
    """Two sequences to a block, whose numbers have 14, 21 and 15 extra bits, and 17 more choose the states after them."""
    rng = random.Random(14)
    content, blocks = bytearray(), []
    for value in range(17):
        content += bytes([65 + value]) * 131072
        blocks.append((1, 131072, bytes([65 + value])))
    for _ in range(3):
        sequences = [(rng.randrange(16384, 32768 - 9000), rng.randrange(2097152, 2228224), rng.randrange(32771, 32771 + 9000)) for _ in range(2)]
        tables = [choose_states(table, [code] * 2) for table, code in ((LITERAL_LENGTHS, 33), (OFFSETS, 21), (MATCH_LENGTHS, 51))]
        fields = [(chosen[0], table[0]) for (_, chosen), table in zip(tables, (LITERAL_LENGTHS, OFFSETS, MATCH_LENGTHS))]
        for index, (literals, offset, match) in enumerate(sequences):
            content += b"*" * literals
            for _ in range(match):
                content.append(content[-offset])
            fields += [(offset + 3 - (1 << 21), 21), (match - 32771, 15), (literals - 16384, 14)]
            if index == 0:
                # The next states of the literals, the match and then the offset
                fields += [(chosen[1] - states[chosen[0]][1], states[chosen[0]][2]) for states, chosen in (tables[0], tables[2], tables[1])]
        # Read from the end back, after the highest bit set
        text = "1" + "".join(format(value, "0%db" % bits) for value, bits in fields)
        stream = int(text, 2).to_bytes((len(text) + 7) // 8, "little")
        total = sum(literals for literals, _, _ in sequences)
        data = struct.pack("<I", 1 | 3 << 2 | total << 4)[:3] + b"*" + bytes([2, 0]) + stream
        blocks.append((2, len(data), data))
    out = struct.pack("<IBI", 0xFD2FB528, 0xA0, len(content))
    for index, (kind, size, data) in enumerate(blocks):
        out += struct.pack("<I", (index == len(blocks) - 1) | kind << 1 | size << 3)[:3] + data
    assert zstandard.ZstdDecompressor().decompress(out) == content
    return bytes(content), out


def write_zstd():
    long_text = make_text(8, 180000)
    long_mixed = make_records(9, 8000) + TEXT + make_floats(10, 2000) + RECORDS + make_skewed(11, 40000) + TEXT[::-1]
    far_noise = make_noise(12, 700)
    far = far_noise + bytes(3000000) + far_noise + TEXT[:3000] + bytes(500000) + far_noise[100:600] + TEXT[:2000]
    strategies = {
        "fast": zstandard.STRATEGY_FAST, "dfast": zstandard.STRATEGY_DFAST, "greedy": zstandard.STRATEGY_GREEDY, "lazy": zstandard.STRATEGY_LAZY,
        "lazy2": zstandard.STRATEGY_LAZY2, "btlazy2": zstandard.STRATEGY_BTLAZY2, "btopt": zstandard.STRATEGY_BTOPT,
        "btultra": zstandard.STRATEGY_BTULTRA, "btultra2": zstandard.STRATEGY_BTULTRA2,
    }
    streams = []
    for level in (-50, -5, -1, 1, 2, 3, 5, 7, 9, 12, 15, 17, 19, 20, 22):
        streams.append((ZSTD, f"text, level {level}", TEXT[:9000], zstd(TEXT[:9000], level)))
        streams.append((ZSTD, f"mixed, level {level}", MIXED, zstd(MIXED, level, write_checksum=True)))
    for name, strategy in strategies.items():
        for label, content in (("floats", FLOATS), ("records", RECORDS), ("runs", RUNS)):
            streams.append((ZSTD, f"{label}, {name}", content, zstd(content, 3, strategy=strategy)))
    for size in list(range(1, 20)) + [31, 32, 33, 63, 64, 65, 127, 255, 256, 257, 600, 1023, 1024]:
        streams.append((ZSTD, f"{size} bytes of text", TEXT[:size], zstd(TEXT[:size], 19, write_checksum=True)))
        streams.append((ZSTD, f"{size} skewed bytes", SKEWED[:size], zstd(SKEWED[:size], 1)))
    streams += [
        (ZSTD, "nothing", b"", zstd(b"")),
        (ZSTD, "nothing, checked and without its size", b"", zstd(b"", 3, 1, False, write_checksum=True)),
        (ZSTD, "one byte 100000 times", b"x" * 100000, zstd(b"x" * 100000)),
        (ZSTD, "zeros over blocks", bytes(400000), zstd(bytes(400000), 1, write_checksum=True)),
        (ZSTD, "noise", make_noise(13, 3000), zstd(make_noise(13, 3000), 19)),
        (ZSTD, "skewed", SKEWED, zstd(SKEWED, 19)),
        (ZSTD, "long text, level 1", long_text, zstd(long_text, 1)),
        (ZSTD, "long text, level 19, without its size", long_text, zstd(long_text, 19, 1, False, write_checksum=True)),
        (ZSTD, "long mixed, level 7", long_mixed, zstd(long_mixed, 7)),
        (ZSTD, "long mixed, level 22", long_mixed, zstd(long_mixed, 22, write_checksum=True)),
        (ZSTD, "small blocks", MIXED, zstd(MIXED, 5, 60)),
        (ZSTD, "small blocks, without their size", TEXT, zstd(TEXT, 19, 90, False, write_checksum=True)),
        (ZSTD, "a small window", TEXT, zstd(TEXT, 9, 1, False, window_log=10)),
        (ZSTD, "matches from far back", far, zstd(far, 19, 1, True, window_log=23, write_checksum=True)),
        (ZSTD, "matches from far back, long distance", far, zstd(far, 3, 1, False, window_log=27, enable_ldm=True)),
    ]
    skippable = struct.pack("<II", 0x184D2A50, 11) + b"skipped too" + struct.pack("<II", 0x184D2A5F, 0)
    streams += [
        (ZSTD, "two frames", TEXT[:7000], zstd(TEXT[:3000]) + zstd(TEXT[3000:7000], 19, write_checksum=True)),
        (ZSTD, "frames between skippable ones", TEXT[:900], skippable + zstd(TEXT[:400]) + skippable + zstd(TEXT[400:900]) + skippable),
        (ZSTD, "a skippable frame alone", b"", skippable),
        (ZSTD, "sequences of 67 bits", *make_wide()),
        (ZSTD, "weights of 127 bytes", *make_long_weights()),
    ]
    samples = [TEXT[start:start + 200] for start in range(0, 24000, 40)]
    dictionary = zstandard.train_dictionary(4096, samples, dict_id=4711)
    streams.append((ZSTD_REFUSED, "with a dictionary", TEXT[:1000], zstd(TEXT[:1000], 3, dictionary=dictionary)))
    write_pack("zstd.streams", streams)


write_deflate()
write_zstd()
