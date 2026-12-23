# Builds points.vdb by OpenVDB's layout, as nothing Blender has writes point data grids, and reads it back with the openvdb module Blender
# bundles (OpenVDB 13) to check OpenVDB reads it; points.json beside it holds every point's attributes as they were encoded and OpenVDB's
# reading of the grids.
#   "points"  a point data grid without Blosc in two leaves of a 0.5-voxel transform: 7 points with P as 16-bit fixed point, N as unit
#             vectors, Cd as halves, id as int32, density as floats, name as strings, the groups "inside" and "odd", and weights as floats
#             with a stride of 3; one descriptor shared by both leaves, its header asking to skip bytes after it; voxel offsets in Blosc
#   "mixed"   a point data grid under zlib whose two leaves have descriptors of their own: the first leaf with P as full floats and a
#             uniform density, the second with a density per point and temperature as doubles; voxel offsets stored raw
#   "paged"   a point data grid under Blosc, as OpenVDB writes by default, in three leaves: every attribute in paged streams, pages raw,
#             padded to 128 bytes or Blosc compressed; P as 8-bit fixed point, Cd as unit range bytes, N as unit vectors, density as halves,
#             id as int64, a uniform age, name as strings, ten groups over two group arrays and weights with a stride of 2
# points_openvdb.vdb is OpenVDB's own writing of the three grids, under its default Blosc compression with its own page layout, beside a
# 4x4x4 float grid "density", so a file holds voxels and points both.
# points_damaged.vdb holds two grids with what no writer writes, left out or warned of by the import, and isn't read back with OpenVDB:
#   "loose"   3 points whose P has no constant stride, so nothing says which values are whose
#   "wide"    two leaves of 2 points, the first with weights of 2^31 values a point, "none" of none and "broad" of 2^30, and a group array
#             of 2 values a point under the groups "near", its first bit, and "far", bit 2^35, in an array the leaf doesn't have; the second
#             with P alone
# points_odd.vdb holds more of them, for what a point cloud asset can't hold and what a warning says:
#   "codecs"  two leaves of a point, the first with P as 8-bit fixed point at a corner of its voxel, the second with it as floats
#   "unread"  P in a codec there isn't, and "loose" as above, each left out for a reason of its own
#   "long"    a point with an attribute named 65537 letters a and one named 65536 letters b, a string of 65537 letters under "name" and
#             "ok" under "kind", and it in a group named 65537 letters g and in "kept"
#   and a grid whose name is 65537 letters n
#   "twice"   three leaves of a point, each with two int32 attributes named "mark" (11 and 12, 21 and 22, 31 and 32), "step" with a stride
#             of 1 in the first leaf and 2 in the others, and two groups named "flag", the point in the first alone
# points_many.vdb holds "many", a point in the one group "only", which the import's test lists 65536 more beside
# Run with Blender's Python: <Blender>/5.2/python/bin/python.exe -I write_points_fixture.py <fixture folder>
import json
import math
import os
import struct
import sys
import zlib

import openvdb as vdb

# AttributeArray flags and serialization flags
CONSTANT_STRIDE = 8
WRITE_STRIDED, WRITE_UNIFORM, WRITE_PAGED = 1, 2, 8
COMPRESS_ZIP, COMPRESS_ACTIVE_MASK, COMPRESS_BLOSC = 1, 2, 4
BLOSC_MINIMUM_BYTES, BLOSC_PAD_BYTES = 48, 128


def f32(value):
    return struct.unpack('<f', struct.pack('<f', value))[0]


def string(text):
    data = text.encode('latin-1')
    return struct.pack('<I', len(data)) + data


def metadata(values):
    out = struct.pack('<I', len(values))
    for name, kind, data in values:
        out += string(name) + string(kind) + struct.pack('<I', len(data)) + data
    return out


def lz4_compress(data):
    # A greedy LZ4 block: matches of 4 bytes or more found through a table of the last position of each 4 bytes; the last match starts
    # 12 bytes or more before the end and the last 5 bytes are literals, as the block format asks
    out = bytearray()

    def length_bytes(value):
        while value >= 255:
            out.append(255)
            value -= 255
        out.append(value)

    def emit(literals, offset=None, length=0):
        token = min(len(literals), 15) << 4
        if offset is not None:
            token |= min(length - 4, 15)
        out.append(token)
        if len(literals) >= 15:
            length_bytes(len(literals) - 15)
        out.extend(literals)
        if offset is not None:
            out.extend(struct.pack('<H', offset))
            if length - 4 >= 15:
                length_bytes(length - 4 - 15)

    size = len(data)
    table = {}
    anchor = index = 0
    while index + 12 <= size:
        key = data[index:index + 4]
        previous = table.get(key)
        table[key] = index
        if previous is not None and index - previous <= 65535:
            length = 4
            while index + length < size - 5 and data[previous + length] == data[index + length]:
                length += 1
            emit(data[anchor:index], index - previous, length)
            index += length
            anchor = index
        else:
            index += 1
    emit(data[anchor:])
    return bytes(out)


def blosc_compress(data):
    # OpenVDB's bloscCompress: nothing at 48 bytes or fewer, input under 128 bytes padded with zeros to 128, byte shuffle of 4-byte
    # elements, LZ4 in one block without splitting, and nothing when the result isn't smaller than the input
    if len(data) <= BLOSC_MINIMUM_BYTES:
        return None
    padded = data + bytes(BLOSC_PAD_BYTES - len(data)) if len(data) < BLOSC_PAD_BYTES else data
    size = len(padded)
    count = size // 4
    shuffled = bytearray(padded)
    for byte in range(4):
        for element in range(count):
            shuffled[byte * count + element] = padded[element * 4 + byte]
    stream = lz4_compress(bytes(shuffled))
    if len(stream) >= size:
        return None
    flags = 0x01 | 0x10 | (1 << 5)
    chunk = struct.pack('<BBBBIII', 2, 1, flags, 4, size, size, 16 + 4 + 4 + len(stream)) + struct.pack('<i', 20)
    chunk += struct.pack('<i', len(stream)) + stream
    return chunk if len(chunk) < len(data) else None


def unit_vec(x, y, z):
    # QuantizedUnitVec::pack
    data = 0
    if x < 0:
        data |= 0x8000
        x = -x
    if y < 0:
        data |= 0x4000
        y = -y
    if z < 0:
        data |= 0x2000
        z = -z
    w = 126.0 / (x + y + z)
    xbits, ybits = int(x * w), int(y * w)
    if xbits > 63:
        xbits, ybits = 127 - xbits, 127 - ybits
    return data | (xbits << 7) | ybits


def unit_vec_unpack(data):
    xbits, ybits = (data & 0x1F80) >> 7, data & 0x007F
    if xbits + ybits > 126:
        xbits, ybits = 127 - xbits, 127 - ybits
    x, y, z = float(xbits), float(ybits), float(126 - xbits - ybits)
    w = f32(1.0 / math.sqrt(x * x + y * y + z * z))
    v = [f32(c * w) for c in (x, y, z)]
    return [-v[0] if data & 0x8000 else v[0], -v[1] if data & 0x4000 else v[1], -v[2] if data & 0x2000 else v[2]]


def fixed_decode(code, bits):
    return f32(f32(float(code)) / f32(float((1 << bits) - 1)))


def fixed_encode(value, bits):
    top = (1 << bits) - 1
    return 0 if value < 0 else top if value >= 1 else int(f32(value) * top)


def half(value):
    return struct.pack('<e', value)


def half_round(value):
    return struct.unpack('<e', half(value))[0]


class Array:
    # One leaf's attribute array: its storage bytes (one value when uniform), its point count and stride
    def __init__(self, storage, size, stride=1, uniform=False, flags=CONSTANT_STRIDE):
        self.storage, self.size, self.stride, self.uniform, self.flags = storage, size, stride, uniform, flags

    def metadata(self, paged):
        serialization = (WRITE_STRIDED if self.stride != 1 else 0) | (WRITE_UNIFORM if self.uniform else 0) | (WRITE_PAGED if paged else 0)
        out = struct.pack('<QBBI', 2 + 4 + len(self.storage), self.flags, serialization, self.size)
        if self.stride != 1:
            out += struct.pack('<I', self.stride)
        return out

    def buffer(self):
        # writeBuffers without Blosc: a uniform value raw, otherwise a 0 byte (not Blosc compressed) and the values
        return self.storage if self.uniform else b'\x00' + self.storage


class Leaf:
    def __init__(self, origin, counts, attributes, groups, meta, arrays):
        self.origin, self.counts = origin, counts
        self.attributes, self.groups, self.meta, self.arrays = attributes, groups, meta, arrays

    def descriptor(self):
        out = struct.pack('<Q', len(self.attributes))
        for _, kind, codec in self.attributes:
            out += string(kind) + string(codec)
        for index, (name, _, _) in enumerate(self.attributes):
            out += string(name) + struct.pack('<Q', index)
        out += struct.pack('<Q', len(self.groups))
        for name, offset in self.groups:
            out += string(name) + struct.pack('<Q', offset)
        return out + metadata(self.meta)

    def mask_and_offsets(self):
        mask = bytearray(64)
        ends = []
        end = 0
        for voxel in range(512):
            end += self.counts.get(voxel, 0)
            ends.append(end)
            if self.counts.get(voxel, 0):
                mask[voxel >> 3] |= 1 << (voxel & 7)
        return bytes(mask), struct.pack('<512I', *ends)


def topology(leaves, compression):
    # A root child at the origin, its first lower node and the leaves, every internal node's values stored with none active: under the
    # active mask nothing is written, and zlib and Blosc still write the block's size, 0
    def empty_values():
        return b'\x00' + (struct.pack('<q', 0) if compression & (COMPRESS_ZIP | COMPRESS_BLOSC) else b'')

    out = struct.pack('<i', 1) + struct.pack('<I', 0) + struct.pack('<II', 0, 1) + struct.pack('<iii', 0, 0, 0)
    upper_child = bytearray(4096)
    upper_child[0] = 1
    out += bytes(upper_child) + bytes(4096) + empty_values()
    lower_child = bytearray(512)
    for leaf in leaves:
        bit = ((leaf.origin[0] >> 3) << 8) | ((leaf.origin[1] >> 3) << 4) | (leaf.origin[2] >> 3)
        lower_child[bit >> 3] |= 1 << (bit & 7)
    out += bytes(lower_child) + bytes(512) + empty_values()
    for leaf in leaves:
        out += leaf.mask_and_offsets()[0]
    return out


def grid_data(name, transform, leaves, compression, shared, header_skip=b'', blosc_offsets=True):
    # The leaves are in buffer order (sorted by origin within the one lower node)
    out = struct.pack('<I', compression) + metadata([('class', 'string', b'unknown'), ('name', 'string', name.encode())]) + transform
    out += topology(leaves, compression)
    block = len(out)
    paged = bool(compression & COMPRESS_BLOSC)
    count = max(len(leaf.attributes) for leaf in leaves)
    out += struct.pack('<H', 4 + 2 * count)

    # Pass 0: each leaf's voxel offset buffer size, 0xFFFF for raw
    offsets = []
    for leaf in leaves:
        mask, data = leaf.mask_and_offsets()
        chunk = blosc_compress(data) if blosc_offsets else None
        offsets.append((mask, data, chunk))
        out += struct.pack('<H', len(chunk) if chunk else 0xFFFF)

    # Pass 1: the descriptor (once when shared, with the header's skipped bytes) and each leaf's attribute metadata
    for index, leaf in enumerate(leaves):
        if not shared:
            out += b'\x00' + leaf.descriptor()
        elif index == 0:
            header = 1 | (2 if header_skip else 0)
            out += bytes([header]) + leaf.descriptor()
            if header_skip:
                out += struct.pack('<Q', len(header_skip)) + header_skip
        for array in leaf.arrays:
            out += array.metadata(paged)

    # Attribute passes: each attribute's leaves in order through one page each (paged), or each leaf's buffer in the data pass
    pages = []
    for attribute in range(count):
        data = b''.join(leaf.arrays[attribute].storage for leaf in leaves if attribute < len(leaf.arrays))
        chunk = blosc_compress(data) if paged else None
        pages.append((data, chunk))
        if paged:
            out += struct.pack('<ii', len(chunk), len(data)) if chunk else struct.pack('<i', -len(data))

    # Voxel offsets: the mask, the buffer size again and the buffer
    for mask, data, chunk in offsets:
        out += mask + (struct.pack('<H', len(chunk)) + chunk if chunk else struct.pack('<H', 0xFFFF) + data)

    for attribute in range(count):
        if paged:
            data, chunk = pages[attribute]
            out += chunk if chunk else data
        else:
            for leaf in leaves:
                if attribute < len(leaf.arrays):
                    out += leaf.arrays[attribute].buffer()
    return out, block


def write_file(path, grids):
    header = struct.pack('<qIIIB', 0x56444220, 225, 13, 0, 1) + b'01234567-89ab-cdef-0123-456789abcdef'
    out = bytearray(header + metadata([]) + struct.pack('<i', len(grids)))
    for name, data, block in grids:
        out += string(name) + string('Tree_ptdataidx32_5_4_3') + string('')
        grid_offset = len(out) + 24
        out += struct.pack('<qqq', grid_offset, grid_offset + block, grid_offset + len(data))
        out += data
    with open(path, 'wb') as file:
        file.write(out)


def scale_map(voxel):
    values = [voxel] * 3 + [voxel] * 3 + [1.0 / voxel] * 3 + [1.0 / (voxel * voxel)] * 3 + [0.5 / voxel] * 3
    return string('UniformScaleMap') + struct.pack('<15d', *values)


def voxel_index(coord):
    return ((coord[0] & 7) << 6) | ((coord[1] & 7) << 3) | (coord[2] & 7)


def counts_of(points):
    counts = {}
    for p in points:
        counts[voxel_index(p['voxel'])] = counts.get(voxel_index(p['voxel']), 0) + 1
    return counts


def by_voxel(points):
    return sorted(points, key=lambda p: voxel_index(p['voxel']))


def build_points():
    # 16-bit fixed point positions, unit vectors, half colours, int32 ids, float densities, strings, two groups and strided weights
    attributes = [('P', 'vec3s', 'fxpt16'), ('N', 'vec3s', 'uvec'), ('Cd', 'vec3s', 'trnc'), ('id', 'int32', 'null'), ('density', 'float', 'null'),
                  ('name', 'uint32', 'str'), ('groups', 'uint8', 'grp'), ('weights', 'float', 'null')]
    groups = [('inside', 0), ('odd', 1)]
    meta = [('string:0', 'string', b'smoke'), ('string:1', 'string', b'fire')]
    names = ['', 'smoke', 'fire']
    source = [((0, 0, 0), (1, 2, 3), (0.1, -0.2, 0.3), (1.0, 0.0, 0.0), (0.5, 0.25, 1.0), 10, 0.75, 1, 1),
              ((0, 0, 0), (1, 2, 3), (-0.4, 0.4, 0.0), (0.0, 1.0, 0.0), (0.0, 1.0, 0.5), 11, 1.5, 2, 2),
              ((0, 0, 0), (5, 0, 7), (0.0, 0.0, 0.0), (-0.6, 0.0, 0.8), (1.0, 1.0, 1.0), 12, 2.25, 0, 3),
              ((8, 8, 0), (9, 10, 4), (0.25, 0.25, -0.25), (0.0, 0.0, -1.0), (0.2, 0.4, 0.6), 13, 0.5, 1, 0),
              ((8, 8, 0), (9, 10, 4), (-0.25, -0.25, 0.25), (0.5773, 0.5773, 0.5773), (0.3, 0.3, 0.3), 14, 3.0, 2, 1),
              ((8, 8, 0), (9, 10, 4), (0.45, -0.45, 0.45), (0.0, -1.0, 0.0), (0.9, 0.1, 0.0), 15, 4.5, 0, 2),
              ((8, 8, 0), (15, 15, 7), (0.0, 0.5, -0.5), (1.0, 0.0, 0.0), (0.0, 0.0, 0.0), 16, 0.125, 1, 3)]
    leaves, expected = [], []
    for origin in ((0, 0, 0), (8, 8, 0)):
        here = by_voxel([{'origin': s[0], 'voxel': s[1], 'source': s} for s in source if s[0] == origin])
        data = {name: bytearray() for name, _, _ in attributes}
        for p in here:
            s = p['source']
            codes = [fixed_encode(c + 0.5, 16) for c in s[2]]
            packed = unit_vec(*s[3])
            weights = [s[6], s[6] * 2.0, -s[6]]
            data['P'] += struct.pack('<3H', *codes)
            data['N'] += struct.pack('<H', packed)
            data['Cd'] += b''.join(half(c) for c in s[4])
            data['id'] += struct.pack('<i', s[5])
            data['density'] += struct.pack('<f', s[6])
            data['name'] += struct.pack('<I', s[7])
            data['groups'] += struct.pack('<B', s[8])
            data['weights'] += struct.pack('<3f', *weights)
            offset = [f32(fixed_decode(c, 16) - 0.5) for c in codes]
            expected.append({'grid': 'points', 'voxel': list(s[1]), 'world': [(s[1][axis] + offset[axis]) * 0.5 for axis in range(3)],
                             'N': unit_vec_unpack(packed), 'Cd': [half_round(c) for c in s[4]], 'id': s[5], 'density': s[6],
                             'name': names[s[7]], 'inside': bool(s[8] & 1), 'odd': bool(s[8] & 2), 'weights': weights})
        arrays = [Array(bytes(data[name]), len(here), 3 if name == 'weights' else 1) for name, _, _ in attributes]
        leaves.append(Leaf(origin, counts_of(here), attributes, groups, meta, arrays))
    return leaves, expected


def build_mixed():
    # Two descriptors: the first leaf has P and a uniform density, the second adds a density per point and temperature as doubles
    first_points = [((0, 0, 0), (0.0, 0.0, 0.0)), ((0, 0, 0), (0.25, -0.25, 0.1)), ((3, 1, 0), (-0.5, 0.5, 0.49))]
    second_points = [((8, 0, 0), (0.1, 0.2, 0.3), 1.25, 300.5), ((12, 7, 7), (-0.3, 0.0, 0.3), 2.5, 412.25)]
    expected = []
    first = by_voxel([{'voxel': v, 'P': p} for v, p in first_points])
    p_bytes = b''.join(struct.pack('<3f', *p['P']) for p in first)
    for p in first:
        expected.append({'grid': 'mixed', 'voxel': list(p['voxel']), 'world': [p['voxel'][axis] + f32(p['P'][axis]) for axis in range(3)],
                         'density': 0.625})
    leaf_a = Leaf((0, 0, 0), counts_of(first), [('P', 'vec3s', 'null'), ('density', 'float', 'null')], [], [],
                  [Array(p_bytes, len(first)), Array(struct.pack('<f', 0.625), len(first), uniform=True)])
    second = by_voxel([{'voxel': v, 'P': p, 'density': d, 'temperature': t} for v, p, d, t in second_points])
    for p in second:
        expected.append({'grid': 'mixed', 'voxel': list(p['voxel']), 'world': [p['voxel'][axis] + f32(p['P'][axis]) for axis in range(3)],
                         'density': p['density'], 'temperature': p['temperature']})
    leaf_b = Leaf((8, 0, 0), counts_of(second), [('P', 'vec3s', 'null'), ('density', 'float', 'null'), ('temperature', 'double', 'null')], [], [],
                  [Array(b''.join(struct.pack('<3f', *p['P']) for p in second), len(second)),
                   Array(b''.join(struct.pack('<f', p['density']) for p in second), len(second)),
                   Array(b''.join(struct.pack('<d', p['temperature']) for p in second), len(second))])
    return [leaf_a, leaf_b], expected


def build_paged():
    # Three leaves of a 0.25-voxel transform, every attribute paged under Blosc
    attributes = [('P', 'vec3s', 'fxpt8'), ('Cd', 'vec3s', 'ufxpt8'), ('N', 'vec3s', 'uvec'), ('density', 'float', 'trnc'), ('id', 'int64', 'null'),
                  ('age', 'float', 'null'), ('name', 'uint32', 'str'), ('groupsA', 'uint8', 'grp'), ('groupsB', 'uint8', 'grp'),
                  ('weights', 'float', 'null')]
    groups = [('g%d' % offset, offset) for offset in range(10)]
    meta = [('string:0', 'string', b'spark'), ('string:1', 'string', b'ember'), ('string:2', 'string', b'ash')]
    names = ['', 'spark', 'ember', 'ash']
    leaves, expected = [], []
    serial = 0
    for origin in ((0, 0, 0), (0, 8, 0), (8, 0, 8)):
        here = []
        for n in range(24):
            voxel = (origin[0] + (n * 3) % 8, origin[1] + (n * 5) % 8, origin[2] + (n * 7) % 8)
            here.append({'voxel': voxel, 'n': serial})
            serial += 1
        here = by_voxel(here)
        data = {name: bytearray() for name, _, _ in attributes}
        for p in here:
            n = p['n']
            position = [((n * 37) % 255) / 255.0 - 0.5, ((n * 91) % 255) / 255.0 - 0.5, ((n * 53) % 255) / 255.0 - 0.5]
            colour = [(n % 7) / 6.0, (n % 5) / 4.0, (n % 3) / 2.0]
            normal = [math.cos(n * 0.7) * math.sin(n * 0.3 + 0.2), math.sin(n * 0.7) * math.sin(n * 0.3 + 0.2), math.cos(n * 0.3 + 0.2)]
            density = 0.5 + n * 0.25
            # g0-g7 scattered over the first group array; g8 for every point and g9 for the last four, so the second array's
            # page (72 bytes) compresses once padded to 128
            membership = ((n * 2654435761) & 0xFF) | 1 << 8 | (1 << 9 if n >= 68 else 0)
            codes = [fixed_encode(c + 0.5, 8) for c in position]
            colour_codes = [fixed_encode(c, 8) for c in colour]
            packed = unit_vec(*normal)
            data['P'] += bytes(codes)
            data['Cd'] += bytes(colour_codes)
            data['N'] += struct.pack('<H', packed)
            data['density'] += half(density)
            data['id'] += struct.pack('<q', 1 << 40 | n)
            data['name'] += struct.pack('<I', n % 4)
            data['groupsA'] += struct.pack('<B', membership & 0xFF)
            data['groupsB'] += struct.pack('<B', membership >> 8)
            data['weights'] += struct.pack('<2f', n * 0.5, -n * 0.25)
            offset = [f32(fixed_decode(c, 8) - 0.5) for c in codes]
            expected.append({'grid': 'paged', 'voxel': list(p['voxel']),
                             'world': [(p['voxel'][axis] + offset[axis]) * 0.25 for axis in range(3)],
                             'Cd': [fixed_decode(c, 8) for c in colour_codes], 'N': unit_vec_unpack(packed), 'density': half_round(density),
                             'id': 1 << 40 | n, 'age': 1.5, 'name': names[n % 4], 'groups': ['g%d' % g for g in range(10) if membership >> g & 1],
                             'weights': [n * 0.5, -n * 0.25]})
        arrays = []
        for name, _, _ in attributes:
            if name == 'age':
                arrays.append(Array(struct.pack('<f', 1.5), len(here), uniform=True))
            else:
                arrays.append(Array(bytes(data[name]), len(here), 2 if name == 'weights' else 1))
        leaves.append(Leaf(origin, counts_of(here), attributes, groups, meta, arrays))
    return leaves, expected


def write_damaged(path):
    centre = struct.pack('<3f', 0.0, 0.0, 0.0)
    position = ('P', 'vec3s', 'null')
    loose = [Leaf((0, 0, 0), {0: 3}, [position], [], [], [Array(centre, 3, uniform=True, flags=0)])]
    value = struct.pack('<f', 1.0)
    attributes = [position, ('weight', 'float', 'null'), ('none', 'float', 'null'), ('broad', 'float', 'null'), ('groups', 'uint8', 'grp')]
    arrays = [Array(centre, 2, uniform=True), Array(value, 2, 1 << 31, uniform=True), Array(value, 2, 0, uniform=True),
              Array(value, 2, 1 << 30, uniform=True), Array(b'\x01\x00\x01\x01', 2, 2)]
    wide = [Leaf((0, 0, 0), {0: 2}, attributes, [('near', 0), ('far', 1 << 35)], [], arrays),
            Leaf((8, 0, 0), {0: 2}, [position], [], [], [Array(centre, 2, uniform=True)])]
    grids = []
    for name, leaves in (('loose', loose), ('wide', wide)):
        data, block = grid_data(name, scale_map(1.0), leaves, COMPRESS_ACTIVE_MASK, shared=False, blosc_offsets=False)
        grids.append((name, data, block))
    write_file(path, grids)


def write_odd(folder):
    centre = struct.pack('<3f', 0.0, 0.0, 0.0)
    position = ('P', 'vec3s', 'null')
    placed = Array(centre, 1, uniform=True)
    codecs = [Leaf((0, 0, 0), {0: 1}, [('P', 'vec3s', 'fxpt8')], [], [], [Array(b'\x00\xff\x00', 1, uniform=True)]),
              Leaf((8, 0, 0), {0: 1}, [position], [], [], [placed])]
    unread = [Leaf((0, 0, 0), {0: 1}, [('P', 'vec3s', 'fxpt96')], [], [], [placed])]
    loose = [Leaf((0, 0, 0), {0: 3}, [position], [], [], [Array(centre, 3, uniform=True, flags=0)])]
    limit = 1 << 16
    attributes = [position, ('a' * (limit + 1), 'float', 'null'), ('b' * limit, 'float', 'null'), ('name', 'uint32', 'str'), ('kind', 'uint32', 'str'),
                  ('groups', 'uint8', 'grp')]
    value = struct.pack('<f', 1.0)
    arrays = [placed, Array(value, 1, uniform=True), Array(value, 1, uniform=True), Array(struct.pack('<I', 1), 1, uniform=True),
              Array(struct.pack('<I', 2), 1, uniform=True), Array(b'\x03', 1, uniform=True)]
    strings = [('string:0', 'string', b'x' * (limit + 1)), ('string:1', 'string', b'ok')]
    long = [Leaf((0, 0, 0), {0: 1}, attributes, [('g' * (limit + 1), 0), ('kept', 1)], strings, arrays)]
    many = [Leaf((0, 0, 0), {0: 1}, [position, ('groups', 'uint8', 'grp')], [('only', 0)], [], [placed, Array(b'\x01', 1, uniform=True)])]
    marked = [position, ('mark', 'int32', 'null'), ('mark', 'int32', 'null'), ('step', 'float', 'null'), ('groups', 'uint8', 'grp')]
    twice = []
    for index in range(3):
        marks = [Array(struct.pack('<i', (index + 1) * 10 + which), 1, uniform=True) for which in (1, 2)]
        twice.append(Leaf((index * 8, 0, 0), {0: 1}, marked, [('flag', 0), ('flag', 1)], [],
                          [placed] + marks + [Array(value, 1, stride=1 if index == 0 else 2, uniform=True), Array(b'\x01', 1, uniform=True)]))
    files = (('points_odd.vdb', (('codecs', codecs), ('unread', unread), ('loose', loose), ('long', long), ('n' * (limit + 1), [codecs[1]]),
                                 ('twice', twice))),
             ('points_many.vdb', (('many', many),)))
    for path, named in files:
        grids = []
        for name, leaves in named:
            data, block = grid_data(name, scale_map(1.0), leaves, COMPRESS_ACTIVE_MASK, shared=False, blosc_offsets=False)
            grids.append((name, data, block))
        write_file(os.path.join(folder, path), grids)


def build(folder):
    points_leaves, points_expected = build_points()
    points_data, points_block = grid_data('points', scale_map(0.5), points_leaves, COMPRESS_ACTIVE_MASK, shared=True, header_skip=b'skip!')
    mixed_leaves, mixed_expected = build_mixed()
    mixed_data, mixed_block = grid_data('mixed', scale_map(1.0), mixed_leaves, COMPRESS_ZIP | COMPRESS_ACTIVE_MASK, shared=False,
                                        blosc_offsets=False)
    paged_leaves, paged_expected = build_paged()
    paged_data, paged_block = grid_data('paged', scale_map(0.25), paged_leaves, COMPRESS_BLOSC | COMPRESS_ACTIVE_MASK, shared=True)

    path = os.path.join(folder, 'points.vdb')
    write_file(path, [('points', points_data, points_block), ('mixed', mixed_data, mixed_block), ('paged', paged_data, paged_block)])

    # OpenVDB's reading, with delayed loading off so every buffer and page is read: each grid's leaves, voxels and voxel end offsets
    os.environ['OPENVDB_DISABLE_DELAYED_LOAD'] = '1'
    loaded, _ = vdb.readAll(path)
    grids = []
    for grid in loaded:
        offsets = [[list(item.min), item.value] for item in grid.citerOnValues()]
        grids.append({'name': grid.name, 'value_type': grid.valueTypeName, 'leaves': grid.leafCount(), 'active_voxels': grid.activeVoxelCount(),
                      'offsets': offsets})
    with open(os.path.join(folder, 'points.json'), 'w') as file:
        json.dump({'points': points_expected + mixed_expected + paged_expected, 'openvdb': grids}, file, indent=1)

    write_damaged(os.path.join(folder, 'points_damaged.vdb'))
    write_odd(folder)

    density = vdb.FloatGrid()
    density.name = 'density'
    density.fill((0, 0, 0), (3, 3, 3), 1.0)
    vdb.write(os.path.join(folder, 'points_openvdb.vdb'), grids=loaded + [density])


if __name__ == '__main__':
    build(sys.argv[1])
    print('DONE')
