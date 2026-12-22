# Writes small fonts for the font reader's tests, and fonts.txt, what each of them has to read as:
#   maps_*.ttf      quadratic outlines (glyf), each font with another format of character map, and with metrics from another table
#   kern*.ttf       a kern table of OpenType's or Apple's
#   gpos.ttf        kerning by script from GPOS, beside a kern table that only a script without any there uses
#   cff*.otf        cubic outlines (CFF), every charstring operator, and the ways to say which glyph has which name
#   cid*.otf        outlines of several font dictionaries with subroutines and matrices of their own
#   cff2.otf        a variable font's outlines (CFF2), which read as its default instance
#   collection.ttc  two of the fonts, sharing their tables
#
# The fonts are assembled here by hand from the OpenType specification and Adobe's Technical Notes 5176 and 5177. What an outline should be is
# computed from what each point and operator means, apart from the reader, and checked against FreeType when this is run in Blender: every
# character's outline is compared with what Blender's FreeType reads from the font.
#
# fonts.txt has a line for each thing to check, after one that names the font it's of:
#   font <file> <face>                              metrics <ascent> <descent> <line gap> <typographic ones, all three>
#   style <weight> <italic> <cap height> <x height> name <id> <text>
#   map <code point> <glyph>                        variant <code point> <selector> <glyph>
#   glyph <index> <M x y, L x y, Q cx cy x y or C x0 y0 x1 y1 x y ...>, or "damaged"
#   advance <glyph> <advance> <left side bearing>   kern <left> <right> <script or -> <value>
#
# Usage: python write_font_fixtures.py, or to check them too: blender -b --factory-startup -P write_font_fixtures.py
# Written with Python 3.13 and checked with Blender 5.2
import math
import os
import struct

FOLDER = os.path.dirname(os.path.abspath(__file__))

EXPECTED = []
CHECKS = []


def u8(*values):
    return struct.pack(">%dB" % len(values), *values)


def u16(*values):
    return struct.pack(">%dH" % len(values), *(value & 0xFFFF for value in values))


def u24(value):
    return struct.pack(">I", value)[1:]


def u32(*values):
    return struct.pack(">%dI" % len(values), *values)


def expect(*words):
    EXPECTED.append(" ".join(str(word) for word in words))


# ---------------------------------------------------------------------------------------------------------------------------------------------
# Font files


def pad(data):
    return data + b"\0" * (-len(data) % 4)


def checksum(data):
    return sum(struct.unpack(">%dI" % (len(pad(data)) // 4), pad(data))) & 0xFFFFFFFF


def make_file(faces, tag):
    """The faces' tables, those that are the same bytes stored once, after a directory each, and a collection's header for more than one."""
    header = b"ttcf" + u16(1, 0) + u32(len(faces)) if len(faces) > 1 else b""
    start = len(header) + (4 * len(faces) if header else 0)
    directories = [start + sum(12 + 16 * len(face) for face in faces[:index]) for index in range(len(faces))]
    offset = start + sum(12 + 16 * len(face) for face in faces)
    stored, body, out = {}, b"", b""
    for face in faces:
        entries = b""
        for name in sorted(face):
            data = face[name]
            if data not in stored:
                stored[data] = offset + len(body)
                body += pad(data)
            entries += name + u32(checksum(data), stored[data], len(data))
        power = 1 << (len(face).bit_length() - 1)
        first = b"OTTO" if b"CFF " in face or b"CFF2" in face else tag
        out += first + u16(len(face), power * 16, power.bit_length() - 1, (len(face) - power) * 16) + entries
    return header + (u32(*directories) if header else b"") + out + body


def make_head(units, long_locations=False, style=0):
    return u16(1, 0, 1, 0) + u32(0, 0x5F0F3CF5) + u16(0, units) + b"\0" * 16 + u16(-200, -300, 1200, 1000, style, 8, 2, 1 if long_locations else 0, 0)


def make_hhea(ascent, descent, gap, num_advances):
    return u16(1, 0, ascent, descent, gap, 1000, 0, 0, 1000, 1, 0, 0, 0, 0, 0, 0, 0, num_advances)


def make_os2(version, weight, selection, typographic, windows, x_height=0, cap_height=0):
    data = u16(version, 500, weight, 5) + b"\0" * 24 + b"\0" * 10 + b"\0" * 16 + b"TEST" + u16(selection, 32, 0xFFFF, *typographic, *windows)
    assert len(data) == 78
    return data + (u32(1, 0) if version >= 1 else b"") + (u16(x_height, cap_height, 0, 32, 1) if version >= 2 else b"")


def make_name(records):
    """Records of (platform, encoding, language, name, bytes)."""
    text, out = b"", b""
    for platform, encoding, language, name, data in sorted(records):
        out += u16(platform, encoding, language, name, len(data), len(text))
        text += data
    return u16(0, len(records), 6 + len(out)) + out + text


def make_post():
    return u32(0x00030000) + b"\0" * 28


# ---------------------------------------------------------------------------------------------------------------------------------------------
# Character maps


def map_bytes(glyphs):
    return u16(0, 262, 0) + bytes(glyphs.get(code, 0) for code in range(256))


def map_segments(segments, last_offset=0):
    """Segments of (first, last, delta, glyphs), those with glyphs listing them, and the one of 0xFFFF that ends them."""
    segments = segments + [(0xFFFF, 0xFFFF, 1, None)]
    count = len(segments)
    offsets, listed = [], []
    for index, (first, last, delta, glyphs) in enumerate(segments):
        offsets.append(0 if glyphs is None else (count - index + len(listed)) * 2)
        listed += glyphs or []
    offsets[-1] = last_offset
    power = 1 << (count.bit_length() - 1)
    body = u16(count * 2, power * 2, power.bit_length() - 1, (count - power) * 2)
    body += u16(*(s[1] for s in segments)) + u16(0) + u16(*(s[0] for s in segments)) + u16(*(s[2] for s in segments)) + u16(*offsets) + u16(*listed)
    return u16(4, 6 + len(body), 0) + body


def map_trimmed(first, glyphs):
    return u16(6, 10 + 2 * len(glyphs), 0, first, len(glyphs)) + u16(*glyphs)


def map_trimmed_long(first, glyphs):
    return u16(10, 0) + u32(20 + 2 * len(glyphs), 0, first, len(glyphs)) + u16(*glyphs)


def map_groups(groups, form=12):
    return u16(form, 0) + u32(16 + 12 * len(groups), 0, len(groups)) + b"".join(u32(*group) for group in groups)


def map_variations(selectors):
    """Selectors of (selector, ranges of code points to leave alone as (first, more), mappings of code points to glyphs)."""
    records, body, start = b"", b"", 10 + 11 * len(selectors)
    for selector, left, mapped in selectors:
        left_at = mapped_at = 0
        if left:
            left_at = start + len(body)
            body += u32(len(left)) + b"".join(u24(first) + u8(more) for first, more in left)
        if mapped:
            mapped_at = start + len(body)
            body += u32(len(mapped)) + b"".join(u24(code) + u16(glyph) for code, glyph in mapped)
        records += u24(selector) + u32(left_at, mapped_at)
    return u16(14) + u32(start + len(body), len(selectors)) + records + body


def make_cmap(maps):
    """Maps of (platform, encoding, map)."""
    out, body = u16(0, len(maps)), b""
    for platform, encoding, data in maps:
        out += u16(platform, encoding) + u32(4 + 8 * len(maps) + len(body))
        body += data
    return out + body


# ---------------------------------------------------------------------------------------------------------------------------------------------
# Quadratic outlines


def number(value):
    return "%g" % round(value, 4)


def path_text(contours):
    return " ".join(" ".join([segment[0]] + [number(value) for value in segment[1:]]) for contour in contours for segment in contour)


def encode_points(contours, repeat=True):
    """A simple glyph of contours of (x, y, on the curve)."""
    points = [point for contour in contours for point in contour]
    ends, total = [], 0
    for contour in contours:
        total += len(contour)
        ends.append(total - 1)
    flags, xs, ys = [], b"", b""
    last_x = last_y = 0
    for x, y, on in points:
        flag = 1 if on else 0
        dx, dy = x - last_x, y - last_y
        last_x, last_y = x, y
        if dx == 0:
            flag |= 0x10
        elif abs(dx) < 256:
            flag |= 0x02 | (0x10 if dx > 0 else 0)
            xs += u8(abs(dx))
        else:
            xs += u16(dx)
        if dy == 0:
            flag |= 0x20
        elif abs(dy) < 256:
            flag |= 0x04 | (0x20 if dy > 0 else 0)
            ys += u8(abs(dy))
        else:
            ys += u16(dy)
        flags.append(flag)
    packed, index = b"", 0
    while index < len(flags):
        run = 1
        while repeat and index + run < len(flags) and flags[index + run] == flags[index]:
            run += 1
        packed += u8(flags[index] | 8, run - 1) if run > 1 else u8(flags[index])
        index += run
    box = [min(p[0] for p in points), min(p[1] for p in points), max(p[0] for p in points), max(p[1] for p in points)]
    instructions = b"\x4F\x4F\x4F"
    return u16(len(contours), *box) + u16(*ends) + u16(len(instructions)) + instructions + packed + xs + ys


def points_path(contours):
    """What a glyph's points draw: a curve to each control point's next point, or halfway to the control point after it."""
    out = []
    for points in contours:
        if len(points) < 2:
            continue
        # Each point off the curve, with one halfway after it where another follows
        full = []
        for index, (x, y, on) in enumerate(points):
            following = points[(index + 1) % len(points)]
            full.append((x, y, on))
            if not on and not following[2]:
                full.append(((x + following[0]) / 2, (y + following[1]) / 2, True))
        # From the first point if it's on the curve, else from the last one, or from halfway between them
        start = 0 if full[0][2] else len(full) - 1
        full = full[start:] + full[:start]
        contour, control = [("M", full[0][0], full[0][1])], None
        for x, y, on in full[1:] + full[:1]:
            if not on:
                control = (x, y)
            elif control:
                contour.append(("Q", *control, x, y))
                control = None
            elif (x, y) != contour[-1][-2:]:
                contour.append(("L", x, y))
        out.append(contour)
    return out


# A composite's flags
WORDS, OFFSETS, SCALE, MORE, SCALE_XY, MATRIX, INSTRUCTIONS, SCALED_OFFSET, UNSCALED_OFFSET = 0x1, 0x2, 0x8, 0x20, 0x40, 0x80, 0x100, 0x800, 0x1000


def encode_composite(parts):
    """Parts of (glyph, flags, numbers, scale), the scale being one, two or four numbers."""
    out = u16(-1, 0, 0, 0, 0)
    for index, (glyph, flags, numbers, scale) in enumerate(parts):
        flags |= MORE if index + 1 < len(parts) else INSTRUCTIONS
        out += u16(flags, glyph)
        out += u16(*numbers) if flags & WORDS else u8(*(value & 0xFF for value in numbers))
        out += u16(*(round(value * 16384) for value in scale))
    return out + u16(2) + b"\x4F\x4F"


def composite_points(glyphs, parts):
    out = []
    for glyph, flags, numbers, scale in parts:
        points = glyphs[glyph]
        a, b, c, d = {0: (1, 0, 0, 1), 1: (scale * 2)[:1] + (0, 0) + (scale * 2)[1:2], 2: scale[:1] + (0, 0) + scale[1:], 4: scale}[len(scale)]
        turned = [[(x * a + y * c, x * b + y * d, on) for x, y, on in contour] for contour in points]
        if flags & OFFSETS:
            move = numbers
            if flags & SCALED_OFFSET:
                move = (numbers[0] * math.hypot(a, c), numbers[1] * math.hypot(b, d))
        else:
            anchor = [p for contour in out for p in contour][numbers[0]]
            own = [p for contour in turned for p in contour][numbers[1]]
            move = (anchor[0] - own[0], anchor[1] - own[1])
        out += [[(x + move[0], y + move[1], on) for x, y, on in contour] for contour in turned]
    return out


def box_of(contours, middle=0):
    return min([point[0] for contour in contours for point in contour], default=middle)


ON, OFF = True, False
SIMPLE = {
    0: [[(50, 0, ON), (50, 700, ON), (450, 700, ON), (450, 0, ON)], [(100, 50, ON), (400, 50, ON), (400, 650, ON), (100, 650, ON)]],
    1: [[(0, 0, ON), (300, 700, ON), (600, 0, ON)]],
    # Every point off the curve, then the first one, then the last
    2: [[(100, 0, OFF), (100, 500, OFF), (500, 500, OFF), (500, 0, OFF)]],
    3: [[(20, 0, OFF), (220, 0, ON), (220, 300, OFF), (20, 300, ON)]],
    4: [],
    12: [[(-150, -250, ON), (-150, 100, OFF), (200, 400, OFF), (550, 400, ON), (900, 100, ON), (900, -250, OFF)],
         [(300, 0, ON), (300, 0, ON), (301, 90, ON), (320, 100, OFF), (340, 80, OFF), (360, 0, ON)]],
    19: [[(40, 0, ON), (140, 0, ON), (140, 100, OFF)]],
}
COMPOSITE = {
    5: [(1, OFFSETS, (10, -20), ()), (2, OFFSETS | WORDS | SCALE, (700, 300), (0.5,))],
    6: [(1, OFFSETS | SCALE_XY | SCALED_OFFSET, (100, 120), (0.5, 1.5)), (3, OFFSETS | SCALE_XY | UNSCALED_OFFSET, (-100, 20), (1.25, -0.75))],
    7: [(1, OFFSETS | WORDS | MATRIX, (400, 0), (0.0, 1.0, -0.5, 0.0)), (12, OFFSETS | MATRIX | SCALED_OFFSET, (100, 50), (0.75, 0.25, -0.5, 1.5))],
    8: [(1, OFFSETS, (0, 0), ()), (3, 0, (1, 1), ()), (2, WORDS, (4, 2), ())],
    9: [(5, OFFSETS | SCALE, (0, 100), (0.25,)), (8, OFFSETS, (5, 6), ())],
}


def make_quadratic(long_locations):
    """The glyphs' table and their places, and what they should be: a simple one's points, a composite's from the others'."""
    glyphs = dict(SIMPLE)
    for glyph in sorted(COMPOSITE):
        glyphs[glyph] = composite_points(glyphs, COMPOSITE[glyph])
    glyphs[10] = [[(77, 88, ON)], [(0, 0, ON), (0, 200, ON), (200, 200, ON), (200, 0, ON)]]
    data = {glyph: encode_points(contours) for glyph, contours in glyphs.items() if glyph not in COMPOSITE and contours}
    data.update({glyph: encode_composite(parts) for glyph, parts in COMPOSITE.items()})
    data[12] = encode_points(glyphs[12], repeat=False)
    # No contours at all, though it has a header
    data[11] = u16(0, 0, 0, 0, 0)
    glyphs[11] = []

    # Contours that end before the last one did, a glyph made of itself, of one there isn't, one cut short, and points there aren't
    broken = encode_points([SIMPLE[1][0], SIMPLE[3][0], SIMPLE[1][0]])
    data[14] = broken[:10] + u16(2, 1, 9) + broken[16:]
    data[15] = encode_composite([(15, OFFSETS, (0, 0), ())])
    data[16] = encode_composite([(500, OFFSETS, (0, 0), ())])
    # By a whole four bytes, as glyphs are filled up to them
    data[17] = encode_points(SIMPLE[1])[:-4]
    data[18] = encode_composite([(1, OFFSETS, (0, 0), ()), (1, 0, (3, 0), ())])
    data[13] = encode_composite([(1, OFFSETS, (0, 0), ()), (1, 0, (0, 3), ())])

    table, places = b"", [0]
    for glyph in range(20):
        table += data.get(glyph, b"")
        table += b"\0" * (-len(table) % 4)
        places.append(len(table))
    locations = u32(*places) if long_locations else u16(*(place // 2 for place in places))
    return table, locations, glyphs


NUM_QUADRATIC = 20
DAMAGED = (13, 14, 15, 16, 17, 18)

# The character of each glyph that isn't damaged, which draws it in Blender
CHARACTERS = {0x20: 4, 0x41: 1, 0x42: 2, 0x43: 3, 0x45: 5, 0x46: 6, 0x47: 7, 0x48: 8, 0x49: 9, 0x4A: 10, 0x4C: 12, 0x53: 19}


def expect_font(name, face, tables, codes=(), check=True):
    expect("font", name, face)
    if check:
        CHECKS.append((name, dict(codes), len(EXPECTED)))


def write(name, *faces, tag=b"\0\1\0\0"):
    with open(os.path.join(FOLDER, name), "wb") as file:
        file.write(make_file(list(faces), tag))


def make_quadratic_font(cmap, hhea, long_locations=False, units=1000, style=0, os2=None, names=(), advances=None, **more):
    table, locations, glyphs = make_quadratic(long_locations)
    advances = advances or [500, 600, 650]
    bearings = [round(box_of(glyphs.get(glyph, []), 7)) for glyph in range(NUM_QUADRATIC)]
    metrics = b"".join(u16(advance, bearing) for advance, bearing in zip(advances, bearings)) + u16(*bearings[len(advances):])
    tables = {
        b"cmap": make_cmap(cmap), b"glyf": table, b"loca": locations, b"head": make_head(units, long_locations, style),
        b"hhea": make_hhea(*hhea, len(advances)), b"hmtx": metrics, b"maxp": u32(0x00010000) + u16(NUM_QUADRATIC) + b"\0" * 26,
        b"name": make_name(names), b"post": make_post(),
    }
    if os2:
        tables[b"OS/2"] = os2
    tables.update({key.encode().replace(b"_", b" "): value for key, value in more.items()})
    return tables, glyphs, advances, bearings


def expect_quadratic(glyphs, advances, bearings):
    for glyph in range(NUM_QUADRATIC):
        expect("glyph", glyph, "damaged" if glyph in DAMAGED else path_text(points_path(glyphs[glyph])))
        expect("advance", glyph, advances[min(glyph, len(advances) - 1)], bearings[glyph])


def write_quadratic():
    groups = [(0x20, 0x20, 4), (0x41, 0x43, 1), (0x45, 0x4A, 5), (0x4C, 0x4C, 12), (0x53, 0x53, 19), (0xF044, 0xF044, 2), (0x1F600, 0x1F602, 1)]
    wrong = map_segments([(0x41, 0x42, 2 - 0x41, None)])
    variations = map_variations([(0xFE00, [(0x41, 1)], []), (0xFE0F, [], [(0x41, 3), (0x43, 19), (0x46, 500), (0x3001, 2)]), (0xE0100, [(0x43, 0)], [(0x41, 5)])])
    names = [
        (3, 1, 0x0409, 1, "Qüadratic".encode("utf-16-be")), (3, 1, 0x040C, 1, "Français".encode("utf-16-be")), (1, 0, 0, 1, b"Mac"),
        (3, 1, 0x040C, 2, "Gras".encode("utf-16-be")), (3, 1, 0x0809, 2, "Bold".encode("utf-16-be")), (0, 3, 0, 4, "Full \U0001F600".encode("utf-16-be")),
        (1, 0, 0, 4, b"Mac Full"), (3, 1, 0x0407, 6, "Nur".encode("utf-16-be")), (1, 0, 0, 6, b"Post-Script"),
    ]
    os2 = make_os2(2, 650, 1, (750, -250, 100), (900, 300), 480, 690)
    tables, glyphs, advances, bearings = make_quadratic_font(
        [(0, 3, wrong), (0, 5, variations), (3, 1, wrong), (3, 10, map_groups(groups))], (800, -200, 90), os2=os2, names=names)
    write("maps_groups.ttf", tables)
    expect_font("maps_groups.ttf", 0, tables, CHARACTERS)
    expect("metrics", 800, -200, 90, 750, -250, 100)
    expect("style", 650, 1, 690, 480)
    for name, text in ((1, "Qüadratic"), (2, "Bold"), (4, "Full \U0001F600"), (6, "Post-Script"), (3, "")):
        expect("name", name, text)
    for code, glyph in {**CHARACTERS, 0x44: 0, 0x4B: 0, 0x40: 0, 0x1F: 0, 0xF044: 2, 0x1F600: 1, 0x1F602: 3, 0x1F603: 0, 0x10FFFF: 0}.items():
        expect("map", code, glyph)
    for code, selector, glyph in ((0x41, 0xFE00, 1), (0x41, 0xFE0F, 3), (0x43, 0xFE0F, 19), (0x3001, 0xFE0F, 2), (0x46, 0xFE0F, 0), (0x42, 0xFE0F, 2), (0x41, 0xE0100, 5), (0x43, 0xE0100, 3), (0x41, 0xFE01, 1)):
        expect("variant", code, selector, glyph)
    expect_quadratic(glyphs, advances, bearings)
    collected = tables

    # Segments, one listing its glyphs and with a delta to them, and the last one's list as some fonts have it. Places of 32 bits, no OS/2 table
    segments = [(0x20, 0x20, 4 - 0x20, None), (0x41, 0x43, 0, [1, 2, 3]), (0x45, 0x4C, 4, [1, 2, 3, 4, 5, 6, -4, 8]), (0x53, 0x53, 19 - 0x53, None)]
    tables, glyphs, advances, bearings = make_quadratic_font(
        [(0, 3, map_segments(segments, 0xFFFF)), (1, 0, map_bytes({0x41: 9}))], (900, -100, 0), long_locations=True, units=2048, style=3,
        names=[(1, 0, 0, 1, b"M\x8Ac\x80"), (3, 0, 0x0409, 2, "Sym".encode("utf-16-be"))], advances=[100 + 10 * glyph for glyph in range(NUM_QUADRATIC)])
    write("maps_segments.ttf", tables)
    expect_font("maps_segments.ttf", 0, tables, CHARACTERS)
    expect("metrics", 900, -100, 0, 900, -100, 0)
    expect("style", 700, 1, 0, 0)
    expect("name", 1, "MäcÄ")
    expect("name", 2, "Sym")
    for code, glyph in {**CHARACTERS, 0x44: 0, 0x4B: 0, 0x40: 0, 0x54: 0, 0xFFFF: 0, 0x10041: 0}.items():
        expect("map", code, glyph)
    expect("variant", 0x41, 0xFE0F, 1)
    expect_quadratic(glyphs, advances, bearings)

    # A symbol font, whose characters are Windows' private ones, and whose line is OS/2's for Windows as the others are 0
    tables, glyphs, _, _ = make_quadratic_font([(3, 0, map_segments([(0xF020, 0xF020, 4 - 0xF020, None), (0xF041, 0xF043, 1 - 0xF041, None),
                                                                       (0xF141, 0xF141, 5 - 0xF141, None)]))],
                                               (0, 0, 0), os2=make_os2(1, 0, 0, (0, 0, 0), (850, 210)))
    write("maps_symbol.ttf", tables)
    expect_font("maps_symbol.ttf", 0, tables, check=False)
    expect("metrics", 850, -210, 0, 0, 0, 0)
    expect("style", 400, 0, 0, 0)
    for code, glyph in {0x41: 1, 0xF041: 1, 0x43: 3, 0x44: 0, 0x141: 0, 0xF141: 5, 0x20: 4}.items():
        expect("map", code, glyph)

    # A character map of Mac OS Roman's alone, in a font of Apple's, and OS/2's typographic line
    tables, _, _, _ = make_quadratic_font([(1, 0, map_bytes({0x41: 1, 0x8A: 2, 0xFF: 3, 0xDB: 5}))], (0, 0, 0), os2=make_os2(0, 300, 0, (700, -300, 50), (1, 2)))
    write("maps_roman.ttf", tables, tag=b"true")
    expect_font("maps_roman.ttf", 0, tables, check=False)
    expect("metrics", 700, -300, 50, 700, -300, 50)
    expect("style", 300, 0, 0, 0)
    for code, glyph in {0x41: 1, 0xE4: 2, 0x2C7: 3, 0x20AC: 5, 0x8A: 0, 0xFF: 0, 0x42: 0}.items():
        expect("map", code, glyph)

    # A run of characters, one past 16 bits, beside maps without those, all the same glyph, for a font that shows what others lack, and bytes.
    # The runs have a number after them that isn't theirs
    wrong = map_segments([(0x41, 0x42, 2 - 0x41, None)])
    for name, records, maps in (
        ("maps_run.ttf", [(0, 1, map_trimmed(0x41, [1, 2, 3, 0, 5, 500]) + u16(7))], {0x40: 0, 0x41: 1, 0x43: 3, 0x44: 0, 0x45: 5, 0x46: 0, 0x47: 0}),
        ("maps_bytes.ttf", [(0, 3, map_bytes({0x41: 1, 0xFF: 2}))], {0x41: 1, 0xFF: 2, 0x141: 0, 0x1FF: 0}),
        ("maps_long_run.ttf", [(0, 3, wrong), (0, 4, map_trimmed_long(0x1F600, [1, 2, 3]) + u16(7)), (3, 1, wrong)], {0x1F5FF: 0, 0x1F600: 1, 0x1F602: 3, 0x1F603: 0, 0x41: 0}),
        ("maps_same.ttf", [(0, 6, map_groups([(0x20, 0x7E, 1), (0x3000, 0x30FF, 2)], 13))], {0x20: 1, 0x7E: 1, 0x7F: 0, 0x3000: 2, 0x30FF: 2, 0x3100: 0})):
        tables, _, _, _ = make_quadratic_font(records, (800, -200, 0))
        write(name, tables)
        expect_font(name, 0, tables, check=False)
        for code, glyph in maps.items():
            expect("map", code, glyph)

    # Each glyph after the first two of the one before it, which are more in the end than any glyph is made of
    parts = [encode_points(SIMPLE[1])] + [encode_composite([(glyph, OFFSETS, (0, 0), ()), (glyph, OFFSETS, (1, 2), ())]) for glyph in range(13)]
    places = [0]
    for index, part in enumerate(parts):
        parts[index] = pad(part)
        places.append(places[-1] + len(parts[index]))
    tables, _, _, _ = make_quadratic_font([(0, 3, wrong)], (800, -200, 0), glyf=b"".join(parts), loca=u16(*(place // 2 for place in places)),
                                          maxp=u32(0x00010000) + u16(len(parts)) + b"\0" * 26)
    write("limits.ttf", tables)
    expect_font("limits.ttf", 0, tables, check=False)
    expect("glyph", 1, path_text(points_path(SIMPLE[1] + [[(x + 1, y + 2, on) for x, y, on in SIMPLE[1][0]]])))
    expect("glyph", 13, "damaged")
    return collected


# ---------------------------------------------------------------------------------------------------------------------------------------------
# Kerning


def pairs_body(pairs):
    power = 1 << (max(len(pairs), 1).bit_length() - 1)
    return u16(len(pairs), power * 6, power.bit_length() - 1, (len(pairs) - power) * 6) + b"".join(u16(*pair) for pair in pairs)


def classes_body(header_size, left, right, values, width):
    """Values by class, as offsets from the subtable's start: left and right are (first glyph, classes)."""
    left_at = header_size + 8
    right_at = left_at + 4 + 2 * len(left[1])
    array_at = right_at + 4 + 2 * len(right[1])
    out = u16(width * 2, left_at, right_at, array_at)
    out += u16(left[0], len(left[1])) + u16(*(array_at + row * width * 2 for row in left[1]))
    out += u16(right[0], len(right[1])) + u16(*(column * 2 for column in right[1]))
    return out + u16(*values)


def write_kern():
    hhea = (800, -200, 0)
    cmap = [(3, 1, map_segments([(0x20, 0x20, 4 - 0x20, None), (0x41, 0x43, 1 - 0x41, None)]))]

    def table(coverage, body, size=0):
        return u16(0, size or 6 + len(body), coverage) + body

    # Values add up, but one that overrides replaces them. The smallest values, those across the line and those of vertical text aren't used.
    # The first one's size is too small, as that of very many pairs is, which 16 bits can't say
    subtables = [
        table(0x0001, pairs_body([(1, 2, -50), (1, 3, -30), (2, 1, 20)]), 16),
        table(0x0201, classes_body(6, (1, [0, 1]), (2, [1, 2]), [0, -7, -9, 0, 11, 13], 3)),
        table(0x0009, pairs_body([(1, 3, -99)])),
        table(0x0003, pairs_body([(1, 2, 1000)])),
        table(0x0005, pairs_body([(1, 2, 2000)])),
        table(0x0000, pairs_body([(1, 2, 4000)])),
        table(0x0001, pairs_body([(5, 5, 3), (3, 3, 8), (3, 1, 9), (1, 1, 6), (1, 0, -70)])),
    ]
    tables, _, _, _ = make_quadratic_font(cmap, hhea, kern=u16(0, len(subtables)) + b"".join(subtables))
    write("kern.ttf", tables)
    expect_font("kern.ttf", 0, tables, check=False)
    # In classes, glyph 1 is the first row and 2 the second, and glyph 2 the second column and 3 the third
    for left, right, value in ((1, 2, -57), (1, 3, -99), (2, 1, 20), (2, 2, 11), (2, 3, 13), (3, 3, 8), (3, 1, 9), (1, 1, 6), (5, 5, 3), (5, 4, 0), (0, 0, 0), (4, 1, 0), (1, 0, -70)):
        expect("kern", left, right, "-", value)

    # Apple's, whose sizes are of 32 bits, with classes a byte each in format 3
    def apple(coverage, body):
        return u32(8 + len(body)) + u16(coverage, 0) + body

    glyph_count = 6
    indexed = u16(glyph_count) + u8(3, 3, 3, 0) + u16(0, -40, 25) + bytes([0, 1, 2, 0, 0, 0]) + bytes([0, 0, 1, 2, 0, 4]) + bytes([0, 3, 0, 0, 1, 0, 0, 2, 1])
    subtables = [
        apple(0x0000, pairs_body([(1, 2, -5), (3, 3, 4)])),
        apple(0x0002, classes_body(8, (1, [1, 0]), (2, [1]), [0, 0, 0, -6], 2)),
        apple(0x0003, indexed),
        apple(0x8000, pairs_body([(1, 2, 1000)])),
        apple(0x4000, pairs_body([(1, 2, 2000)])),
        apple(0x2000, pairs_body([(1, 2, 4000)])),
        apple(0x0001, pairs_body([(1, 2, 8000)])),
    ]
    tables, _, _, _ = make_quadratic_font(cmap, hhea, kern=u32(0x00010000, len(subtables)) + b"".join(subtables))
    write("kern_apple.ttf", tables)
    expect_font("kern_apple.ttf", 0, tables, check=False)
    # In format 3, glyph 1 is the second row with -40 in its middle column, 2 the third with 25 there, and glyph 2 is that column, 3 the last.
    # The first row has a value there isn't, 5 is a column there isn't, and there are 6 glyphs
    for left, right, value in ((1, 2, -51), (1, 3, 0), (2, 2, 25), (2, 3, -40), (3, 3, 4), (3, 2, 0), (7, 2, 0), (8, 2, 0), (1, 5, 0)):
        expect("kern", left, right, "-", value)


def coverage_list(glyphs):
    return u16(1, len(glyphs)) + u16(*glyphs)


def coverage_ranges(ranges):
    out, start = u16(2, len(ranges)), 0
    for first, last in ranges:
        out += u16(first, last, start)
        start += last - first + 1
    return out


def make_offsets(head_size, parts):
    """Offsets of parts that follow a header of this size and the offsets, and the parts."""
    at, out = head_size + 2 * len(parts), []
    for part in parts:
        out.append(at)
        at += len(part)
    return u16(*out), b"".join(parts)


def pair_glyphs(coverage, first_format, second_format, sets, count=None):
    """Sets of pairs by the coverage's glyphs, each pair (second glyph, values...), of which count says how many there are."""
    sets = [u16(len(pairs)) + b"".join(u16(*pair) for pair in pairs) for pairs in sets]
    offsets, body = make_offsets(10, sets + [coverage])
    return u16(1) + offsets[-2:] + u16(first_format, second_format, len(sets) if count is None else count) + offsets[:-2] + b"\0\0" + body


def pair_classes(coverage, first_format, second_format, left, right, num_left, num_right, values):
    records = u16(*values)
    at = 16 + len(records)
    return u16(2, at, first_format, second_format, at + len(coverage), at + len(coverage) + len(left), num_left, num_right) + records + coverage + left + right


def make_layout(scripts, features, lookups):
    """Scripts of (tag, default features or None, languages of (tag, features)), features of (tag, lookups), lookups of (type, subtables)."""
    def language(indices):
        return u16(0, 0xFFFF, len(indices)) + u16(*indices)

    parts, records = [], []
    for tag, default, languages in scripts:
        systems = ([language(default)] if default is not None else []) + [language(indices) for _, indices in languages]
        head = 4 + 6 * len(languages)
        places, at = [], head
        for system in systems:
            places.append(at)
            at += len(system)
        default_at = places.pop(0) if default is not None else 0
        parts.append(u16(default_at, len(languages)) + b"".join(name + u16(place) for (name, _), place in zip(languages, places)) + b"".join(systems))
        records.append(tag)
    script_list, at = u16(len(parts)), 2 + 6 * len(parts)
    for tag, part in zip(records, parts):
        script_list += tag + u16(at)
        at += len(part)
    script_list += b"".join(parts)

    feature_list, at, body = u16(len(features)), 2 + 6 * len(features), b""
    for tag, indices in features:
        feature_list += tag + u16(at + len(body))
        body += u16(0, len(indices)) + u16(*indices)
    feature_list += body

    tables = []
    for kind, subtables in lookups:
        offsets, body = make_offsets(6, subtables)
        tables.append(u16(kind, 0, len(subtables)) + offsets + body)
    offsets, body = make_offsets(2, tables)
    lookup_list = u16(len(tables)) + offsets + body
    return u16(1, 0, 10, 10 + len(script_list), 10 + len(script_list) + len(feature_list)) + script_list + feature_list + lookup_list


def write_gpos():
    # Glyph pairs with only an advance, and with a place and a second value around it, then classes, which end the lookup for every glyph they cover
    listed = pair_glyphs(coverage_list([1, 2]), 0x4, 0, [[(1, -11), (3, -13)], [(2, 21)]])
    placed = pair_glyphs(coverage_ranges([(3, 3), (5, 6)]), 0x7, 0x4, [[(1, 500, 600, -31, 700)], [(1, 500, 600, -51, 700), (9, 1, 2, 53, 4)], [(4, 9, 9, 64, 9)]])
    left = u16(1, 1, 2) + u16(1, 0)
    right = u16(2, 3, 2, 2, 1, 5, 6, 2, 9, 9, 3)
    classes = pair_classes(coverage_list([1, 2, 3]), 0x4, 0x1, left, right, 2, 3, [0, 0, -4, 0, -5, 0, 0, 0, -41, 0, -42, 0])
    never = pair_glyphs(coverage_list([1]), 0x4, 0, [[(1, 9999), (2, 9999), (7, 9999)]])
    unmoved = pair_glyphs(coverage_list([1]), 0x1, 0, [[(1, 777)]])
    single = u16(1, 6, 4, 55, 1, 1) + u16(1)
    behind = pair_classes(coverage_list([7]), 0x1, 0x4, u16(2, 0), u16(2, 0), 1, 1, [12, 345])
    counted = pair_glyphs(coverage_list([1, 6, 8]), 0x4, 0, [[(3, -100)], [(3, -200)], [(3, -300)]], 2)

    def extended(subtable, kind=2):
        return u16(1, kind) + u32(8) + subtable

    lookups = [
        (2, [listed, classes, never]),
        (9, [extended(placed)]),
        (1, [single]),
        (2, [counted]),
        (9, [extended(single, 1)]),
        (2, [unmoved]),
        (2, [behind]),
        (8, [never]),
        (9, [extended(never, 8)]),
    ]
    features = [(b"kern", [1, 0]), (b"kern", [3]), (b"mark", [2]), (b"kern", [0, 2, 3, 4, 5, 6, 7, 8]), (b"kern", [1])]
    scripts = [
        (b"DFLT", [2, 1], []),
        (b"cyrl", [2], []),
        (b"grek", None, [(b"ELL ", [3])]),
        (b"latn", [0, 4], [(b"TRK ", [1])]),
    ]
    kern = u16(0, 1) + u16(0, 6 + 8 + 6, 1) + pairs_body([(1, 2, -77)])
    tables, _, _, _ = make_quadratic_font([(3, 1, map_segments([(0x2D, 0x2D, 3 - 0x2D, None), (0x41, 0x43, 1 - 0x41, None)]))], (800, -200, 0), GPOS=make_layout(scripts, features, lookups), kern=kern)
    write("gpos.ttf", tables)
    expect_font("gpos.ttf", 0, tables, check=False)
    # Glyph 1 is in class 1 on the left and the others in 0, and on the right 2 is in class 1, 5 and 6 in 2, and 9 in one there isn't
    for left, right, script, value in (
        (1, 1, "latn", -11), (1, 3, "latn", -13), (2, 2, "latn", 21), (1, 2, "latn", -41), (1, 5, "latn", -42), (1, 7, "latn", 0), (2, 5, "latn", -5),
        (2, 3, "latn", 0), (3, 2, "latn", -4), (3, 1, "latn", -31), (5, 1, "latn", -51), (5, 9, "latn", 53), (6, 4, "latn", 64), (4, 1, "latn", 0), (1, 9, "latn", 0),
        (1, 3, "DFLT", -100), (1, 3, "-", -100), (1, 3, "thai", -100), (1, 1, "DFLT", 0), (1, 2, "DFLT", 0), (6, 3, "DFLT", -200), (0, 3, "DFLT", 0), (5, 3, "DFLT", 0), (8, 3, "DFLT", 0),
        (1, 3, "grek", -113), (1, 1, "grek", -11), (3, 1, "grek", 0), (7, 1, "grek", 0),
        (1, 2, "cyrl", -77), (1, 1, "cyrl", 0)):
        expect("kern", left, right, script, value)

    # Without a default script it's Latin's, not the first one, and so for a script without languages, where what follows it could be taken for one's place
    layout = make_layout([(b"cyrl", [0], []), (b"latn", [1], []), (b"geor", None, []), (b"grek", None, [(b"\0\x0eXX", [0])])], [(b"kern", [0]), (b"kern", [1])],
                         [(2, [pair_glyphs(coverage_list([1]), 0x4, 0, [[(1, value)]])]) for value in (-3, -6)])
    tables, _, _, _ = make_quadratic_font([(3, 1, map_segments([(0x41, 0x43, 1 - 0x41, None)]))], (800, -200, 0), GPOS=layout)
    write("gpos_latin.ttf", tables)
    expect_font("gpos_latin.ttf", 0, tables, check=False)
    for script, value in (("cyrl", -3), ("latn", -6), ("thai", -6), ("-", -6), ("geor", -6), ("grek", -3)):
        expect("kern", 1, 1, script, value)


# ---------------------------------------------------------------------------------------------------------------------------------------------
# Cubic outlines


def real(text):
    """A dictionary's number in decimal, a digit to every four bits."""
    codes = {"0": 0, "1": 1, "2": 2, "3": 3, "4": 4, "5": 5, "6": 6, "7": 7, "8": 8, "9": 9, ".": 10, "E": 11, "E-": 12, "-": 14}
    nibbles, index = [], 0
    while index < len(text):
        step = 2 if text[index:index + 2] == "E-" else 1
        nibbles.append(codes[text[index:index + step]])
        index += step
    nibbles.append(15)
    if len(nibbles) % 2:
        nibbles.append(15)
    return u8(30) + bytes(a << 4 | b for a, b in zip(nibbles[::2], nibbles[1::2]))


def integer(value, wide=0):
    """A number as short as it goes, or in 3 or 5 bytes."""
    if wide == 5:
        return u8(29) + struct.pack(">i", value)
    if wide != 3 and -107 <= value <= 107:
        return u8(value + 139)
    if wide != 3 and 108 <= value <= 1131:
        return u8((value - 108 >> 8) + 247, value - 108 & 0xFF)
    if wide != 3 and -1131 <= value <= -108:
        return u8((-value - 108 >> 8) + 251, -value - 108 & 0xFF)
    return u8(28) + u16(value)


def dictionary(entries):
    """Entries of (operator, numbers), a number being an integer, one written as text, or bytes."""
    out = b""
    for operator, *numbers in entries:
        for value in numbers:
            out += value if isinstance(value, bytes) else real(value) if isinstance(value, str) else integer(value)
        out += u8(12, operator & 0xFF) if operator >= 0x0C00 else u8(operator)
    return out


def index_of(items, long_count=False, size=None):
    count = u32(len(items)) if long_count else u16(len(items))
    if not items:
        return count
    total = sum(map(len, items)) + 1
    size = size or (1 if total < 256 else 2 if total < 65536 else 3)
    offsets, at = b"", 1
    for item in items + [b""]:
        offsets += at.to_bytes(size, "big")
        at += len(item)
    return count + u8(size) + offsets + b"".join(items)


OPERATORS = {
    "dotsection": 0x0C00, "hstem": 1, "vstem": 3, "vmoveto": 4, "rlineto": 5, "hlineto": 6, "vlineto": 7, "rrcurveto": 8, "callsubr": 10, "return": 11, "endchar": 14, "vsindex": 15,
    "blend": 16, "hstemhm": 18, "hintmask": 19, "cntrmask": 20, "rmoveto": 21, "hmoveto": 22, "vstemhm": 23, "rcurveline": 24, "rlinecurve": 25, "vvcurveto": 26,
    "hhcurveto": 27, "callgsubr": 29, "vhcurveto": 30, "hvcurveto": 31, "and": 0x0C03, "or": 0x0C04, "not": 0x0C05, "abs": 0x0C09, "add": 0x0C0A, "sub": 0x0C0B,
    "div": 0x0C0C, "neg": 0x0C0E, "eq": 0x0C0F, "drop": 0x0C12, "put": 0x0C14, "get": 0x0C15, "ifelse": 0x0C16, "random": 0x0C17, "mul": 0x0C18, "sqrt": 0x0C1A,
    "dup": 0x0C1B, "exch": 0x0C1C, "index": 0x0C1D, "roll": 0x0C1E, "hflex": 0x0C22, "flex": 0x0C23, "hflex1": 0x0C24, "flex1": 0x0C25,
}


def program(text):
    """A charstring from its operators' names, numbers, those with a fraction as 16.16, and bytes in hexadecimal after a #."""
    out = b""
    for word in text.split():
        if word in OPERATORS:
            code = OPERATORS[word]
            out += u8(12, code & 0xFF) if code >= 0x0C00 else u8(code)
        elif word[0] == "#":
            out += bytes.fromhex(word[1:])
        elif "." in word:
            out += u8(255) + struct.pack(">i", round(float(word) * 65536))
        else:
            out += integer(int(word))
    return out


class Pen:
    """An outline by how far each point is from the one before it."""

    def __init__(self, x=0, y=0):
        self.contours, self.x, self.y = [], x, y

    def move(self, dx, dy):
        self.close()
        self.x, self.y = self.x + dx, self.y + dy
        self.contours.append([("M", self.x, self.y)])
        return self

    def line(self, *deltas):
        for dx, dy in zip(deltas[::2], deltas[1::2]):
            self.x, self.y = self.x + dx, self.y + dy
            self.contours[-1].append(("L", self.x, self.y))
        return self

    def curve(self, *deltas):
        for at in range(0, len(deltas), 6):
            points = []
            for dx, dy in zip(deltas[at:at + 6:2], deltas[at + 1:at + 6:2]):
                self.x, self.y = self.x + dx, self.y + dy
                points += [self.x, self.y]
            self.contours[-1].append(("C", *points))
        return self

    def close(self):
        if self.contours:
            first = self.contours[-1][0]
            if self.contours[-1][-1][-2:] != first[-2:]:
                self.contours[-1].append(("L", *first[1:]))

    def done(self):
        self.close()
        return self.contours


def cff_glyphs():
    """Characters with their charstrings and what they draw, and the subroutines the charstrings call, numbered from -107."""
    local = [
        program("100 0 rlineto return"),
        program("0 100 rlineto -106 callgsubr -100 0 rlineto endchar"),
        program("-106 callsubr"),
    ]
    shared = [program("30 40 rlineto return"), program("-30 40 rlineto")]
    glyphs = {
        # Lines, the first move with a width before it
        "A": ("55 100 50 rmoveto 200 0 0 300 rlineto -200 hlineto endchar", Pen().move(100, 50).line(200, 0, 0, 300, -200, 0)),
        "B": ("70 hmoveto 100 200 -50 -100 hlineto 300 vmoveto 60 70 80 vlineto endchar",
              Pen().move(70, 0).line(100, 0, 0, 200, -50, 0, 0, -100).move(0, 300).line(0, 60, 70, 0, 0, 80)),
        "C": ("10 20 rmoveto 10 100 50 60 90 10 100 -30 70 -60 20 -90 rrcurveto endchar", Pen().move(10, 20).curve(10, 100, 50, 60, 90, 10, 100, -30, 70, -60, 20, -90)),
        "D": ("0 0 rmoveto 10 100 50 60 90 10 200 -300 rcurveline 400 0 rmoveto 100 10 20 90 -30 40 -50 60 -70 20 rlinecurve endchar",
              Pen().move(0, 0).curve(10, 100, 50, 60, 90, 10).line(200, -300).move(400, 0).line(100, 10, 20, 90).curve(-30, 40, -50, 60, -70, 20)),
        "E": ("5 10 rmoveto 7 100 20 60 90 80 -30 50 40 vvcurveto 300 0 rmoveto 50 60 70 80 vvcurveto endchar",
              Pen().move(5, 10).curve(7, 100, 20, 60, 0, 90, 0, 80, -30, 50, 0, 40).move(300, 0).curve(0, 50, 60, 70, 0, 80)),
        "F": ("5 10 rmoveto 7 100 20 60 90 80 30 -50 40 hhcurveto 0 300 rmoveto 50 60 70 80 hhcurveto endchar",
              Pen().move(5, 10).curve(100, 7, 20, 60, 90, 0, 80, 0, 30, -50, 40, 0).move(0, 300).curve(50, 0, 60, 70, 80, 0)),
        "G": ("5 10 rmoveto 50 60 70 80 hvcurveto 200 0 rmoveto 50 60 70 80 9 hvcurveto 200 0 rmoveto 50 60 70 80 -40 30 -20 -90 hvcurveto "
              "200 0 rmoveto 50 60 70 80 -40 30 -20 -90 15 hvcurveto 0 400 rmoveto 1 2 3 4 5 6 7 8 9 10 11 12 13 hvcurveto endchar",
              Pen().move(5, 10).curve(50, 0, 60, 70, 0, 80).move(200, 0).curve(50, 0, 60, 70, 9, 80).move(200, 0).curve(50, 0, 60, 70, 0, 80, 0, -40, 30, -20, -90, 0)
              .move(200, 0).curve(50, 0, 60, 70, 0, 80, 0, -40, 30, -20, -90, 15).move(0, 400).curve(1, 0, 2, 3, 0, 4, 0, 5, 6, 7, 8, 0, 9, 0, 10, 11, 13, 12)),
        "H": ("5 10 rmoveto 50 60 70 80 vhcurveto 200 0 rmoveto 50 60 70 80 9 vhcurveto 200 0 rmoveto 50 60 70 80 -40 30 -20 -90 vhcurveto "
              "200 0 rmoveto 50 60 70 80 -40 30 -20 -90 15 vhcurveto endchar",
              Pen().move(5, 10).curve(0, 50, 60, 70, 80, 0).move(200, 0).curve(0, 50, 60, 70, 80, 9).move(200, 0).curve(0, 50, 60, 70, 80, 0, -40, 0, 30, -20, 0, -90)
              .move(200, 0).curve(0, 50, 60, 70, 80, 0, -40, 0, 30, -20, 15, -90)),
        # Two curves that small sizes may flatten, in each way to write them, the last with its last number either way
        "I": ("5 10 rmoveto 50 60 7 80 90 40 30 hflex 0 100 rmoveto 50 1 60 2 70 3 80 4 90 -5 40 -6 50 flex 0 100 rmoveto 50 1 60 2 70 80 90 -5 40 hflex1 "
              "0 100 rmoveto 50 1 60 2 70 3 80 4 90 -5 40 flex1 700 0 rmoveto 1 50 2 60 3 70 4 80 -5 90 40 flex1 endchar",
              Pen().move(5, 10).curve(50, 0, 60, 7, 80, 0, 90, 0, 40, -7, 30, 0).move(0, 100).curve(50, 1, 60, 2, 70, 3, 80, 4, 90, -5, 40, -6)
              .move(0, 100).curve(50, 1, 60, 2, 70, 0, 80, 0, 90, -5, 40, 2).move(0, 100).curve(50, 1, 60, 2, 70, 3, 80, 4, 90, -5, 40, -5)
              .move(700, 0).curve(1, 50, 2, 60, 3, 70, 4, 80, -5, 90, -5, 40)),
        # Hints, and masks of as many bits as there are, some of them given with the first mask
        "J": ("44 10 20 30 40 hstemhm 1 2 3 4 5 6 7 8 9 10 11 12 13 14 hintmask #800E 100 50 rmoveto 100 0 rlineto cntrmask #150E 0 100 rlineto hintmask #0E0E 7 dotsection -40 0 rlineto endchar",
              Pen().move(100, 50).line(100, 0, 0, 100, -40, 0)),
        "K": ("10 20 hstem 30 40 vstem 0 0 rmoveto -107 callsubr -107 callgsubr -105 callsubr 500 500 rlineto", Pen().move(0, 0).line(100, 0, 30, 40, 0, 100, -30, 40, -100, 0)),
        # Numbers of every size, those of 16.16 with a fraction
        "L": ("-20 -500 rmoveto #1CFE0C #1C0400 rlineto 107 -107 rlineto 108 1131 rlineto 100.5 -200.25 rlineto endchar",
              Pen().move(-20, -500).line(-500, 1024, 107, -107, 108, 1131, 100.5, -200.25)),
        # What's computed: each line's numbers are the results
        "M": ("0 0 rmoveto 3 4 add 10 4 sub rlineto 100 8 div -7 abs rlineto 30 neg 5 6 mul rlineto 2500 sqrt 9 drop 60 rlineto 7 dup rlineto 20 30 exch rlineto "
              "1 1 and 10 mul 1 0 and 5 add rlineto 0 0 or 9 add 0 3 or 20 mul rlineto 0 not 33 mul 5 not 44 add rlineto 4 4 eq 25 mul 4 5 eq 26 add rlineto "
              "61 62 1 2 ifelse 63 64 3 2 ifelse rlineto 81 82 5 5 ifelse 83 rlineto 71 5 put 72 6 put 5 get 6 get rlineto 11 12 13 1 index drop drop rlineto 14 15 16 0 index rlineto "
              "1 2 3 4 4 1 roll rlineto 5 6 7 8 4 -1 roll rlineto endchar",
              Pen().move(0, 0).line(7, 6, 12.5, 7, -30, 30, 50, 60, 7, 7, 30, 20, 10, 5, 9, 20, 33, 44, 25, 26, 61, 64, 81, 83, 71, 72, 11, 12, 14, 15, 16, 16,
                                    4, 1, 2, 3, 6, 7, 8, 5)),
    }
    return glyphs, local, shared


# Glyphs that end their reading: too few numbers, a subroutine there isn't, one that calls itself, an operator there isn't, an accent there isn't,
# nothing divided by nothing, a number from under the first one, and more of them than there's room for
BROKEN = ["1 rmoveto endchar", "0 0 rmoveto 20 callsubr endchar", "0 0 rmoveto -104 callsubr endchar", "0 0 rmoveto 10 10 rlineto #02", "10 20 65 200 endchar", "0 0 div 5 rmoveto endchar", "1 2 30 index rmoveto endchar",
          "1 " * 520 + "0 0 rmoveto endchar", "7 32 put 0 0 rmoveto 10 20 rlineto endchar", "7 -1 put 0 0 rmoveto 10 20 rlineto endchar",
          "1 2 3 4 1 roll drop drop drop 0 0 rmoveto 10 20 rlineto endchar", "1 2 -1 0 roll drop drop 0 0 rmoveto 10 20 rlineto endchar"]

# Names' numbers and codes in Adobe's standard set and encoding
CODE_B, CODE_ACUTE, NAME_A, NAME_ACUTE, FIRST_NAME = 66, 194, 34, 125, 391


def make_charset(names, form):
    """What names the glyphs after the first have, as a list, or as ranges with how many more of a byte or of two."""
    if form == 0:
        return u8(0) + u16(*names)
    out, index = u8(form), 0
    while index < len(names):
        run = 1
        while index + run < len(names) and names[index + run] == names[index] + run and (form == 2 or run < 256):
            run += 1
        out += u16(names[index]) + (u8(run - 1) if form == 1 else u16(run - 1))
        index += run
    return out


def make_cff(charstrings, shared, top, private, local, charset=b"", extra=None, name_size=None):
    """A CFF table: header, names, top dictionary, strings and shared subroutines, then what the top dictionary has the places of."""
    def build(places):
        entries = list(top)
        if charset:
            entries.append((15, integer(places["charset"], 5)))
        entries.append((17, integer(places["charstrings"], 5)))
        if private is not None:
            entries.append((18, integer(places["private size"], 5), integer(places["private"], 5)))
        for operator, name in extra[1] if extra else ():
            entries.append((operator, integer(places[name], 5)))
        # A header with a byte more than it needs
        out = u8(1, 0, 5, 4, 0) + index_of([b"Test"], size=name_size) + index_of([dictionary(entries)]) + index_of([b"one", b"two"]) + index_of(shared)
        found = dict(places)

        def add(name, data):
            nonlocal out
            found[name] = len(out)
            out += data

        if charset:
            add("charset", charset)
        add("charstrings", index_of(charstrings))
        if private is not None:
            # Its subroutines follow it, at a place from its start
            data = dictionary(private + [(19, integer(0, 5))]) if local else dictionary(private)
            if local:
                data = dictionary(private + [(19, integer(len(data), 5))])
            found["private size"] = len(data)
            add("private", data + (index_of(local) if local else b""))
        if extra:
            extra[0](add, found, lambda: len(out))
        return out, found

    names = ["charset", "charstrings", "private", "private size", "fonts", "selection"]
    places = dict.fromkeys(names, 0)
    _, places = build(places)
    return build(places)[0]


def make_cubic_font(table, cmap, num_glyphs, version2=False, **more):
    return {b"CFF2" if version2 else b"CFF ": table, b"cmap": make_cmap([(3, 1, cmap)]), b"head": make_head(1000), b"hhea": make_hhea(800, -200, 0, 1),
            b"hmtx": u16(1000, 0) + b"\0\0" * (num_glyphs - 1), b"maxp": u32(0x00005000) + u16(num_glyphs), b"name": make_name([(3, 1, 0x409, 1, "Cubic".encode("utf-16-be"))]),
            b"post": make_post(), b"OS/2": make_os2(2, 400, 0, (800, -200, 0), (800, 200), 500, 700), **more}


def write_cubic():
    glyphs, local, shared = cff_glyphs()
    local.append(program("-104 callsubr"))
    notdef = ("0 0 rmoveto 0 700 500 0 0 -700 rlineto endchar", Pen().move(0, 0).line(0, 700, 500, 0, 0, -700))
    acute = ("200 700 rmoveto 50 100 50 0 rlineto endchar", Pen().move(200, 700).line(50, 100, 50, 0))
    # A B and an acute over it, by their codes in the standard encoding, with a width before them
    accented = ("77 30 40 %d %d endchar" % (CODE_B, CODE_ACUTE), None)
    accented_path = glyphs["B"][1].done() + Pen(30, 40).move(200, 700).line(50, 100, 50, 0).done()

    names = sorted(glyphs)
    order = [notdef] + [glyphs[name] for name in names] + [acute, accented, ("endchar", Pen())] + [(text, None) for text in BROKEN]
    acute_at, accented_at, space_at = len(names) + 1, len(names) + 2, len(names) + 3
    charstrings = [program(text) for text, _ in order]
    # A name each: A to M as they are, then the acute, and made-up ones, the accented one's being a string of the font's
    sids = [NAME_A + index for index in range(len(names))] + [NAME_ACUTE] + [FIRST_NAME + index for index in range(len(order) - len(names) - 2)]
    cmap = map_segments([(0x20, 0x20, space_at - 0x20, None), (0x41, 0x40 + len(names), 1 - 0x41, None), (0xB4, 0xB4, acute_at - 0xB4, None), (0xC1, 0xC1, accented_at - 0xC1, None)])
    codes = {0x41 + index: 1 + index for index in range(len(names))}
    codes.update({0xB4: acute_at, 0xC1: accented_at, 0x20: space_at})

    def expect_glyphs(name, first=0):
        for glyph, (_, path) in enumerate(order):
            if glyph >= first:
                expect("glyph", glyph, "damaged" if glyph > space_at else path_text(accented_path if glyph == accented_at else path.done()))

    private = [(20, 500), (21, "600.25")]
    top = [(0, 391), (0x0C07, "0.001", 0, 0, "1E-3", 0, 0)]
    table = make_cff(charstrings, shared, top, private, local, make_charset(sids, 0))
    tables = make_cubic_font(table, cmap, len(order))
    write("cff.otf", tables)
    expect_font("cff.otf", 0, tables, codes)
    expect("metrics", 800, -200, 0, 800, -200, 0)
    for code, glyph in codes.items():
        expect("map", code, glyph)
    expect_glyphs("cff.otf")
    collected = tables

    # The names as ranges, of a byte and of two, and numbered as the predefined set has them, which every glyph up to the acute is there for
    for name, form in (("cff_ranges.otf", 1), ("cff_long_ranges.otf", 2)):
        table = make_cff(charstrings, shared, [], private, local, make_charset(sids, form))
        tables = make_cubic_font(table, cmap, len(order))
        write(name, tables)
        expect_font(name, 0, tables, {0xC1: accented_at})
        expect_glyphs(name, accented_at)
    standard = [program("endchar")] * (NAME_ACUTE + 2)
    standard[NAME_A + 1], standard[NAME_ACUTE], standard[NAME_ACUTE + 1] = program(glyphs["B"][0]), program(acute[0]), program(accented[0])
    tables = make_cubic_font(make_cff(standard, shared, [], private, local), map_segments([(0xC1, 0xC1, NAME_ACUTE + 1 - 0xC1, None)]), len(standard))
    write("cff_standard.otf", tables)
    expect_font("cff_standard.otf", 0, tables, {0xC1: NAME_ACUTE + 1})
    expect("glyph", NAME_ACUTE + 1, path_text(accented_path))
    expect("glyph", 0, "")

    # Offsets of 5 bytes, one more than they can have, which the test refuses
    write("refused_offsets.otf", make_cubic_font(make_cff([program("endchar")], shared, [], private, local, name_size=5), cmap, 1))

    # So many shared subroutines that they're numbered from -1131, and others that each call the next one over and over, which would take forever
    many = [program("30 40 rlineto return")] + [program("return")] * 1238 + [program("-30 40 rlineto")]
    each = [program(("%d callsubr " % (index - 106)) * 16) for index in range(8)] + [program("return")]
    # Three more that call the one before them, the first of which draws as many lines as there are numbers, two million of them together
    each += [program("1 " * 513 + "hlineto return")] + [program(("%d callsubr " % (index - 108)) * 16 + "return") for index in range(10, 13)]
    texts = ["endchar", "100 100 rmoveto -1131 callgsubr 108 callgsubr 100 0 rlineto endchar", "0 0 rmoveto -107 callsubr endchar", "0 0 rmoveto -95 callsubr endchar"]
    # One glyph more than there are charstrings
    tables = make_cubic_font(make_cff([program(text) for text in texts], many, [], private, each), map_segments([(0x41, 0x41, 1 - 0x41, None)]), len(texts) + 1)
    write("limits.otf", tables)
    expect_font("limits.otf", 0, tables, {0x41: 1})
    expect("glyph", 1, path_text(Pen().move(100, 100).line(30, 40, -30, 40, 100, 0).done()))
    for glyph in (2, 3, 4):
        expect("glyph", glyph, "damaged")
    return collected


def transform(contours, matrix):
    a, b, c, d, x, y = matrix
    out = []
    for contour in contours:
        out.append([(segment[0], *(value for px, py in zip(segment[1::2], segment[2::2]) for value in (px * a + py * c + x, px * b + py * d + y))) for segment in contour])
    return out


def write_cid():
    """Fonts of several dictionaries, each glyph calling the first subroutine, which each dictionary has its own of."""
    text = "100 100 rmoveto -107 callsubr endchar"
    charstrings = [program(text)] * 7
    subroutines = [["300 0 0 400 rlineto return"], ["0 500 200 0 rlineto return"], ["250 250 rlineto return"]]
    lines = [(300, 0, 0, 400), (0, 500, 200, 0), (250, 250)]
    cmap = map_segments([(0x41, 0x46, 1 - 0x41, None)])
    codes = {0x41 + index: 1 + index for index in range(6)}

    def make(name, matrices, top_matrix, selection, fonts, version2=False, glyph_programs=None, expected=None, num_shared=0, **more):
        def add_fonts(add, found, length):
            dictionaries = []
            for index, commands in enumerate(subroutines[:len(matrices)]):
                data = [(22, index)] if version2 and index else []
                size = len(dictionary(data + [(19, integer(0, 5))]))
                private = dictionary(data + [(19, integer(size, 5))])
                at = length()
                add("private %d" % index, private + index_of([program(command.replace("return", "") if version2 else command) for command in commands], version2))
                entries = [(0x0C07, *matrices[index])] if matrices[index] else []
                dictionaries.append(dictionary(entries + [(18, len(private), integer(at, 5))]))
            add("fonts", index_of(dictionaries, version2))
            add("selection", selection)

        places = [(0x0C24, "fonts"), (0x0C25, "selection")]
        return add_fonts, places

    def halves(value, matrix):
        return [float(number) * value for number in matrix]

    # A range of glyphs for each dictionary, one with a matrix of half the size. FreeType draws those at 0.512 of it, and isn't asked about
    # them here nor in the next font, while Windows draws them at half the size too
    half = ("0.0005", 0, 0, "0.0005", 0, 0)
    selection = u8(3) + u16(3, 0) + u8(0) + u16(3) + u8(1) + u16(4) + u8(2) + u16(7)
    extra = make("cid.otf", [None, half, None], None, selection, 3)
    top = [(0x0C1E, 391, 392, 0), (0x0C22, 7)]
    table = make_cff(charstrings, [], top, None, None, u8(2) + u16(1, 5), extra)
    tables = make_cubic_font(table, cmap, 7)
    write("cid.otf", tables)
    expect_font("cid.otf", 0, tables, {code: glyph for code, glyph in codes.items() if glyph != 3})
    for glyph, font in enumerate((0, 0, 0, 1, 2, 2, 2)):
        path = Pen().move(100, 100).line(*lines[font]).done()
        expect("glyph", glyph, path_text(transform(path, (0.5, 0, 0, 0.5, 0, 0)) if font == 1 else path))

    # A dictionary for each glyph, their matrices and the top one's put together, and a glyph of a dictionary there isn't
    skewed = ("1", 0, "-0.25", "1", 20, 0)
    selection = u8(0) + bytes([0, 1, 0, 1, 0, 1, 9])
    extra = make("cid_matrices.otf", [("0.5", 0, 0, "0.5", 0, 0), skewed], None, selection, 2)
    top = [(0x0C1E, 391, 392, 0), (0x0C07, "0.001", 0, 0, "0.001", 0, 0), (0x0C22, 7)]
    table = make_cff(charstrings, [], top, None, None, u8(2) + u16(1, 5), extra)
    tables = make_cubic_font(table, cmap, 7)
    write("cid_matrices.otf", tables)
    expect_font("cid_matrices.otf", 0, tables, {code: glyph for code, glyph in codes.items() if glyph in (1, 3, 5)})
    for glyph in range(7):
        path = Pen().move(100, 100).line(*lines[glyph % 2]).done()
        expect("glyph", glyph, "damaged" if glyph == 6 else path_text(transform(path, (1, 0, -0.25, 1, 20, 0) if glyph % 2 else (0.5, 0, 0, 0.5, 0, 0))))

    # A variable font: numbers that vary have their changes in each region after them, which the default instance leaves out. The first data
    # is of two regions and the second of one. Its charstrings end where they end, without an operator for it, though one that has the first
    # version's ends there all the same
    programs = [
        "0 0 rmoveto 100 200 rlineto",
        "100 100 rmoveto 300 0 1 2 3 4 2 blend rlineto 0 5 6 1 blend 400 7 8 1 blend rlineto",
        "1 vsindex 100 11 1 blend 100 12 1 blend rmoveto 200 300 13 14 2 blend rlineto",
        "100 100 rmoveto -107 callsubr",
        "50 9 1 blend hmoveto -107 callsubr -107 callgsubr",
        "0 0 rmoveto 1 2 blend",
        "0 0 rmoveto 20 30 rlineto endchar",
    ]
    paths = [Pen().move(0, 0).line(100, 200), Pen().move(100, 100).line(300, 0, 0, 400), Pen().move(100, 100).line(200, 300), Pen().move(100, 100).line(300, 0, 0, 400),
             Pen().move(50, 0).line(0, 500, 200, 0, 10, 20), None, Pen().move(0, 0).line(20, 30)]
    regions = u16(1, 3) + b"".join(u16(start, peak, end) for start, peak, end in ((0, 0x4000, 0x4000), (-0x4000, -0x4000, 0), (0, 0x2000, 0x4000)))
    data = [u16(0, 0, 2, 0, 1), u16(0, 0, 1, 2)]
    store_head = 8 + 4 * len(data)
    store = u16(1) + u32(store_head) + u16(len(data)) + u32(store_head + len(regions), store_head + len(regions) + len(data[0])) + regions + b"".join(data)
    for name, selection in (("cff2.otf", u8(3) + u16(2, 0) + u8(0) + u16(4) + u8(1) + u16(7)), ("cff2_long.otf", u8(4) + u32(2, 0) + u16(0) + u32(4) + u16(1) + u32(7))):
        add_fonts, _ = make(name, [None, None], None, selection, 2, True)

        def build(places):
            top = dictionary([(0x0C07, "0.001", 0, 0, "0.001", 0, 0), (17, integer(places["charstrings"], 5)), (24, integer(places["store"], 5)),
                              (0x0C24, integer(places["fonts"], 5)), (0x0C25, integer(places["selection"], 5))])
            out = u8(2, 0, 5) + u16(len(top)) + top + index_of([program("10 20 rlineto")], True)
            found = {}

            def add(key, data):
                nonlocal out
                found[key] = len(out)
                out += data

            add("store", u16(len(store)) + store)
            add("charstrings", index_of([program(text) for text in programs], True))
            add_fonts(add, found, lambda: len(out))
            return out, found

        _, places = build(dict.fromkeys(["charstrings", "store", "fonts", "selection"], 0))
        table, _ = build(places)
        tables = make_cubic_font(table, cmap, 7, version2=True)
        write(name, tables)
        # FreeType reads the ranges of 16 bits, and not those of 32 that a font of more glyphs can have
        expect_font(name, 0, tables, {code: glyph for code, glyph in codes.items() if glyph != 5}, check=name == "cff2.otf")
        for glyph, path in enumerate(paths):
            expect("glyph", glyph, path_text(path.done()) if path else "damaged")


def write_all():
    quadratic = write_quadratic()
    write_kern()
    write_gpos()
    cubic = write_cubic()
    write_cid()
    write("collection.ttc", quadratic, cubic)
    for face, name in enumerate(("Qüadratic", "Cubic")):
        expect("font", "collection.ttc", face)
        expect("name", 1, name)
        expect("map", 0x41, 1)
        expect("map", 0x53, 0 if face else 19)
    with open(os.path.join(FOLDER, "fonts.txt"), "w", encoding="utf-8", newline="\n") as file:
        file.write("\n".join(EXPECTED) + "\n")
    print("Wrote", len(EXPECTED), "expectations")


# ---------------------------------------------------------------------------------------------------------------------------------------------
# FreeType's reading of them


def check_all(bpy):
    """Compares every character's curves with Blender's, which has them as cubic ones at a scale and a place of its own."""
    def cubic_points(contours):
        out = []
        for contour in contours:
            x, y = contour[0][1:]
            points = []
            for segment in contour[1:]:
                values = segment[1:]
                if segment[0] == "L":
                    points.append((x, y, *values, *values))
                elif segment[0] == "Q":
                    cx, cy, ex, ey = values
                    points.append(((x + 2 * cx) / 3, (y + 2 * cy) / 3, (ex + 2 * cx) / 3, (ey + 2 * cy) / 3, ex, ey))
                else:
                    points.append(values)
                x, y = values[-2:]
            out.append(points)
        return out

    def parse(text):
        contours = []
        words = text.split()
        while words:
            count = {"M": 2, "L": 2, "Q": 4, "C": 6}[words[0]]
            segment = (words[0], *map(float, words[1:count + 1]))
            words = words[count + 1:]
            if segment[0] == "M":
                contours.append([])
            contours[-1].append(segment)
        return contours

    wrong = 0
    for name, codes, start in CHECKS:
        paths = {}
        for line in EXPECTED[start:]:
            if line.startswith("font"):
                break
            if line.startswith("glyph"):
                words = line.split(" ", 2)
                paths[int(words[1])] = words[2]
        font = bpy.data.fonts.load(os.path.join(FOLDER, name))
        scale, checked, worst = None, 0, 0.0
        for code, glyph in sorted(codes.items(), key=lambda item: item[1]):
            curve = bpy.data.curves.new("t", "FONT")
            curve.font, curve.body, curve.size = font, chr(code), 1.0
            thing = bpy.data.objects.new("t", curve)
            bpy.context.scene.collection.objects.link(thing)
            bpy.context.view_layer.objects.active = thing
            thing.select_set(True)
            bpy.ops.object.convert(target="CURVE")
            theirs = [[tuple(point.co[:2]) for point in spline.bezier_points] for spline in thing.data.splines if len(spline.bezier_points) > 1]
            bpy.data.objects.remove(thing)
            ours = [[(segment[4], segment[5]) for segment in contour] for contour in cubic_points(parse(paths[glyph]))]
            ours = [[point for index, point in enumerate(contour) if point != contour[index - 1] or len(contour) == 1] for contour in ours]
            if not ours or not theirs:
                if bool(ours) != bool(theirs):
                    print("  %s U+%04X: %d contours, FreeType %d" % (name, code, len(ours), len(theirs)))
                    wrong += 1
                continue
            flat, other = [p for c in ours for p in c], [p for c in theirs for p in c]
            height = max(p[1] for p in flat) - min(p[1] for p in flat)
            scale = scale or height / (max(p[1] for p in other) - min(p[1] for p in other))
            other = [(x * scale, y * scale) for x, y in other]
            across = min(p[0] for p in flat) - min(p[0] for p in other)
            distance = max(min(math.hypot(x + across - px, y - py) for px, py in flat) for x, y in other)
            distance = max(distance, max(min(math.hypot(x + across - px, y - py) for x, y in other) for px, py in flat))
            checked += 1
            worst = max(worst, distance)
            # FreeType has points at whole units, a composite's after each glyph it's made of
            if distance > 1.5 or len(ours) != len(theirs):
                print("  %s U+%04X glyph %d: %.2f units off, %d contours, FreeType %d" % (name, code, glyph, distance, len(ours), len(theirs)))
                print("    ours  ", [[tuple(round(v, 1) for v in p) for p in c] for c in ours])
                print("    theirs", [[(round(x * scale + across, 1), round(y * scale, 1)) for x, y in c] for c in theirs])
                wrong += 1
        print("%-22s %d characters as FreeType reads them, within %.2f units" % (name, checked, worst))
    print("CHECKED:", "all as FreeType reads them" if wrong == 0 else "%d differ" % wrong)


write_all()
try:
    import bpy
except ImportError:
    bpy = None
if bpy:
    check_all(bpy)
