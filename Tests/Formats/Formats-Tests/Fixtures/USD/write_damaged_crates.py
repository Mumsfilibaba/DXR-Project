# Writes crate files no tool does, byte by byte: damaged ones the reader has to refuse without hanging or taking memory for what they say
# they hold, into Crates, and Compose/old_payload.usdc, whose payload is stored alone as before crate 0.8 where later ones have a list of them.
# python -I write_damaged_crates.py <fixture folder>
import os, struct, sys

INT, DICTIONARY, TOKEN, TOKENS, SPECIFIER, PAYLOAD, SPLINE = 3, 31, 11, 41, 42, 47, 59
ATTRIBUTE, PRIM, PSEUDO_ROOT = 1, 6, 7
HAS_CHILD, HAS_SIBLING, IS_PROPERTY = 1, 2, 4


def u64(value):
    return struct.pack('<Q', value)


def container(version, sections):
    out, contents = bytearray(88), []
    for name, data in sections:
        contents.append((name, len(out), len(data)))
        out += data
    at = len(out)
    out += u64(len(contents))
    for name, start, size in contents:
        out += name.ljust(16, b'\0') + struct.pack('<qq', start, size)
    out[0:8], out[8:11], out[16:24] = b'PXR-USDC', bytes(version), struct.pack('<q', at)
    return bytes(out)


class Crate:
    """A crate of version 0.2.0, whose sections aren't compressed"""

    def __init__(self):
        self.tokens, self.strings, self.fields, self.field_sets, self.specs, self.values = [''], [], [], [], [], b''

    def token(self, text):
        if text not in self.tokens:
            self.tokens.append(text)
        return self.tokens.index(text)

    def string(self, text):
        self.strings.append(self.token(text))
        return len(self.strings) - 1

    def value(self, data):
        self.values += data
        return 88 + len(self.values) - len(data)

    @staticmethod
    def rep(kind, payload, inlined=False):
        return kind << 48 | payload | (1 << 62 if inlined else 0)

    def names(self, *names):
        return self.rep(TOKENS, self.value(u64(len(names)) + b''.join(struct.pack('<I', self.token(name)) for name in names)))

    def spec(self, path, spec_type, **fields):
        self.specs.append((path, len(self.field_sets), spec_type))
        for name, rep in fields.items():
            self.fields.append((self.token(name), rep))
            self.field_sets.append(len(self.fields) - 1)
        self.field_sets.append(0xFFFFFFFF)

    def write(self, paths, tree):
        """tree makes the path tree from the offset it's at"""
        sections = [(b'VALUES', self.values)]
        characters = b''.join(token.encode() + b'\0' for token in self.tokens)
        sections.append((b'TOKENS', u64(len(self.tokens)) + u64(len(characters)) + characters))
        sections.append((b'STRINGS', u64(len(self.strings)) + b''.join(struct.pack('<I', string) for string in self.strings)))
        sections.append((b'FIELDS', u64(len(self.fields)) + b''.join(struct.pack('<IIQ', 0, token, rep) for token, rep in self.fields)))
        sections.append((b'FIELDSETS', u64(len(self.field_sets)) + b''.join(struct.pack('<I', index) for index in self.field_sets)))
        sections.append((b'SPECS', u64(len(self.specs)) + b''.join(struct.pack('<III', *spec) for spec in self.specs)))
        at = 88 + sum(len(data) for _, data in sections)
        sections.append((b'PATHS', u64(paths) + tree(at + 8)))
        return container((0, 2, 0), sections)


def header(path, token, bits):
    return struct.pack('<IIB3x', path, token, bits)


def one_prim(crate, **fields):
    """A layer of the prim /A with these fields"""
    name = crate.token('A')
    crate.spec(0, PSEUDO_ROOT, primChildren=crate.names('A'))
    crate.spec(1, PRIM, specifier=Crate.rep(SPECIFIER, 0, True), **fields)
    return crate.write(2, lambda at: header(0, 0, HAS_CHILD) + header(1, name, 0))


def lz4(data):
    """TfFastCompression's single chunk: a zero byte, then an LZ4 block of literals alone"""
    count = len(data)
    out = bytearray([0, min(count, 15) << 4])
    if count >= 15:
        count -= 15
        while count >= 255:
            out.append(255)
            count -= 255
        out.append(count)
    return bytes(out) + data


def integers(values):
    previous, codes, numbers = 0, [], b''
    for value in values:
        change, previous = value - previous, value
        codes.append(0 if change == 0 else 1)
        numbers += struct.pack('<b', change) if change else b''
    packed = bytearray((len(values) * 2 + 7) // 8)
    for index, code in enumerate(codes):
        packed[index // 4] |= code << (index % 4) * 2
    data = lz4(struct.pack('<i', 0) + bytes(packed) + numbers)
    return u64(len(data)) + data


def compressed_tokens(tokens, missing=0):
    characters = b''.join(token + b'\0' for token in tokens)
    data = lz4(characters)
    return u64(len(tokens)) + u64(len(characters) + missing) + u64(len(data)) + data


folder = sys.argv[1]
crates = os.path.join(folder, 'Crates')
os.makedirs(crates, exist_ok=True)


def save(name, data, where=crates):
    with open(os.path.join(where, name), 'wb') as file:
        file.write(data)
    print(name, len(data), 'bytes')


# Sections said to hold far more than their bytes could, one of them more than 32 bits can count
ONE_BYTE = bytes([0, 0x10, 0x41])
save('overflow.usdc', container((0, 8, 0), [(b'FIELDS', u64(536870911) + u64(3) + ONE_BYTE)]))
save('lie.usdc', container((0, 8, 0), [(b'SPECS', u64(500000000) + (u64(3) + ONE_BYTE) * 3)]))

# Paths whose tree comes back to itself: each of 64 with a child and a sibling, and an old file's sibling that's its own first header
COUNT = 64
save('path_explosion.usdc', container((0, 8, 0), [(b'TOKENS', compressed_tokens([b'', b'a'])),
                                                  (b'PATHS', u64(COUNT) + u64(COUNT) + integers(list(range(COUNT))) + integers([1] * COUNT) + integers([1] * (COUNT - 1) + [-2]))]))
loop = Crate()
loop.token('A')
save('path_loop.usdc', loop.write(2, lambda at: header(0, 0, HAS_CHILD | HAS_SIBLING) + struct.pack('<q', at) + header(1, 1, 0)))

# Blocks that end before what they're said to hold: tokens, integers without all their codes, and integers without the numbers of their codes
save('short_tokens.usdc', container((0, 8, 0), [(b'TOKENS', compressed_tokens([b'', b'a'], 3))]))
for name, data in (('short_codes.usdc', b'\0' * 5), ('short_numbers.usdc', b'\0' * 4 + b'\x55' * 16 + b'\1' * 9)):
    data = lz4(data)
    save(name, container((0, 8, 0), [(b'TOKENS', compressed_tokens([b'', b'a'])), (b'PATHS', u64(COUNT) + u64(COUNT) + u64(len(data)) + data)]))

# A prim whose path has a name no path can
path_name = Crate()
wrong_name = path_name.token('B}C')
save('path_name.usdc', path_name.write(2, lambda at: header(0, 0, HAS_CHILD) + header(1, wrong_name, 0)))

# Paths 300 prims deep, each level under the second of two siblings, in an old file's tree and in a compressed one
siblings = Crate()
names = [siblings.token(name) for name in ('P', 'L', 'S')]


def sibling_tree(at):
    out = header(0, 0, HAS_CHILD)
    for level in range(300):
        first = 1 + 3 * level
        out += header(first, names[0], HAS_CHILD | HAS_SIBLING) + struct.pack('<q', at + len(out) + 12 + 8 + 12) + header(first + 1, names[1], 0)
        out += header(first + 2, names[2], HAS_CHILD if level < 299 else 0)
    return out


save('deep_siblings.usdc', siblings.write(901, sibling_tree))
save('deep_siblings_compressed.usdc', container((0, 8, 0), [(b'TOKENS', compressed_tokens([b'', b'P', b'L', b'S'])),
                                                            (b'PATHS', u64(901) + u64(901) + integers(list(range(901))) + integers([0] + [1, 2, 3] * 300) + integers([-1] + [2, -2, -1] * 299 + [2, -2, -2]))]))

# A path 300 prims deep
deep = Crate()
name = deep.token('N')
save('deep.usdc', deep.write(301, lambda at: header(0, 0, HAS_CHILD) + b''.join(header(path, name, HAS_CHILD if path < 300 else 0) for path in range(1, 301))))

# A dictionary whose two entries are the same dictionary, 60 deep: 2^60 values
bomb = Crate()
first, second = bomb.string('a'), bomb.string('b')
LEVELS = 60
start = 88 + len(bomb.values)
nested = b''
for level in range(LEVELS):
    at = start + 40 * level
    rep = at + 32
    nested += u64(2) + struct.pack('<Iq', first, rep - (at + 12)) + struct.pack('<Iq', second, rep - (at + 24))
    nested += u64(Crate.rep(DICTIONARY, at + 40) if level + 1 < LEVELS else Crate.rep(INT, 1, True))
bomb.value(nested)
save('dictionary_bomb.usdc', one_prim(bomb, customData=Crate.rep(DICTIONARY, start)))

# Fields holding an int where the schema has something else, and one it has right; and a child whose name would be two in a path
number = Crate.rep(INT, 5, True)
wrong = Crate()
save('mistyped.usdc', one_prim(wrong, timeSamples=number, spline=number, references=number, payload=number, inheritPaths=number, variantSetNames=number, variantSelection=number,
                               typeName=number, properties=number, active=number, customData=number, kind=Crate.rep(TOKEN, wrong.token('model'), True)))
named = Crate()
save('child_name.usdc', one_prim(named, primChildren=named.names('B/C')))

# A layer that lists each of its 70 prims twice
twice = Crate()
names = ['N%d' % index for index in range(70)]
twice.spec(0, PSEUDO_ROOT, primChildren=twice.names(*names, *names))
for index in range(70):
    twice.spec(index + 1, PRIM, specifier=Crate.rep(SPECIFIER, 0, True))


def flat_tree(at):
    out = header(0, 0, HAS_CHILD)
    return out + b''.join(header(index + 1, twice.token(name), HAS_SIBLING if index < 69 else 0) for index, name in enumerate(names))


save('twice.usdc', twice.write(71, flat_tree))

# A spline whose knots are out of order, two of them at one time, and the custom data of two
knots = Crate()
flag = knots.string('at')
blob = struct.pack('<BB', 1 | 1 << 4, 0) + struct.pack('<I', 4)
for time, value in ((3, 30), (1, 10), (3, 31), (2, 20)):
    blob += struct.pack('<B6d', 0, time, value, 0, 0, 0, 0)
blob = u64(len(blob)) + blob + u64(2)
for time in (3, 1):
    blob += struct.pack('<d', time) + u64(1) + struct.pack('<Iq', flag, 8) + u64(Crate.rep(INT, time, True))
at = knots.value(blob)
attribute = knots.token('x')
knots.spec(0, PSEUDO_ROOT, primChildren=knots.names('A'))
knots.spec(1, PRIM, specifier=Crate.rep(SPECIFIER, 0, True), properties=knots.names('x'))
knots.spec(2, ATTRIBUTE, typeName=Crate.rep(TOKEN, knots.token('double'), True), spline=Crate.rep(SPLINE, at))
name = knots.token('A')
save('knots.usdc', knots.write(3, lambda at: header(0, 0, HAS_CHILD) + header(1, name, HAS_CHILD) + header(2, attribute, IS_PROPERTY)))

payload = Crate()
prim = payload.token('P')
at = payload.value(struct.pack('<II', payload.string('./old_payload_target.usda'), 2))
name = payload.token('A')
payload.spec(0, PSEUDO_ROOT, primChildren=payload.names('A'))
payload.spec(1, PRIM, specifier=Crate.rep(SPECIFIER, 0, True), payload=Crate.rep(PAYLOAD, at))
save('old_payload.usdc', payload.write(3, lambda at: header(0, 0, HAS_CHILD) + header(1, name, HAS_SIBLING) + header(2, prim, 0)), os.path.join(folder, 'Compose'))
with open(os.path.join(folder, 'Compose', 'old_payload_target.usda'), 'w', newline='\n') as file:
    file.write('#usda 1.0\n\ndef Xform "P"\n{\n    def Sphere "Ball"\n    {\n        double radius = 3\n    }\n}\n')
