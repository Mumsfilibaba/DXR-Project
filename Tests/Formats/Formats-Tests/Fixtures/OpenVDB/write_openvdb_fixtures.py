# Writes OpenVDB files with the openvdb module Blender bundles (OpenVDB 13), each <name>.vdb with <name>.json beside it:
#   grids   a float fog volume "density" of 10 voxels with metadata of each type Python gives (string, bool, int32, double, vec2d, vec3d,
#           vec4d), a "velocity" of float vectors, "flags" of bools, "counts" of int32, "big" of int64, "precise" of doubles, "wind" of
#           double vectors, "cells" of int vectors, "staggered" float vectors of the staggered class, a copy of density sharing its tree, two
#           grids named "dup", "half" saved with half floats, and an "empty" grid; the file's own metadata of a string, an int32, a double,
#           a bool and a vec3d
#   trees   a voxel at (1, 2, 3) under each map Python can make (uniform scale, uniform scale-translate, scale, scale-translate, affine,
#           and a frustum); "tiles", filled over a 128-voxel internal tile, a whole 4096-voxel root tile and a box across nodes;
#           "half_tiles", a 128-voxel tile and a leaf saved as half floats, whose few tile values Blosc stores raw; and a level-set sphere
#           of radius 10 with leaves on both sides of its surface
#   odd     what a NanoVDB grid can't hold as it is: "hot", floats of which two are infinite and one is missing, and a grid whose name is
#           300 letters long
#   long    what a volume asset can't list: "kept", and "long", whose vector type is 65537 letters
# Each JSON holds two readings of its file:
#   "walk": the file read here by OpenVDB's layout: the header, the file's metadata with each value's type and bytes, and each grid's
#       descriptor (unique name, type, instance parent and offsets), compression flags and metadata
#   "openvdb": what OpenVDB reads: the file's metadata, and each grid's name, value type, class, half-float flag, the grid whose tree it
#       shares, its active voxel count and bounds, its leaf and non-leaf node counts (the root among them), its metadata, where its
#       transform takes the index points (0, 0, 0), (1, 0, 0), (0, 1, 0), (0, 0, 1) and (3, -5, 7), but for a frustum, and its values: a
#       box of up to 40 voxels a side from its leaves' first corner, or around the origin for a grid without leaves, with the CRC-32 of
#       every value in it as OpenVDB reads them (x slowest, z fastest, little-endian, a bool a byte) and of every voxel's active flag as a
#       byte, and up to 64 of its values that are on, then up to 16 that are off, each with its coordinate
# Run with Blender's Python: <Blender>/5.2/python/bin/python.exe -I write_openvdb_fixtures.py <fixture folder>
import json
import os
import struct
import sys
import zlib

import numpy

import openvdb as vdb


def walk(path):
    with open(path, 'rb') as file:
        data = file.read()

    def string(offset):
        size = struct.unpack_from('<I', data, offset)[0]
        return data[offset + 4:offset + 4 + size].decode('latin-1'), offset + 4 + size

    def metadata(offset):
        count = struct.unpack_from('<I', data, offset)[0]
        offset += 4
        values = []
        for _ in range(count):
            name, offset = string(offset)
            kind, offset = string(offset)
            size = struct.unpack_from('<I', data, offset)[0]
            values.append({'name': name, 'type': kind, 'bytes': data[offset + 4:offset + 4 + size].hex()})
            offset += 4 + size
        return values, offset

    magic, version, major, minor, offsets = struct.unpack_from('<qIIIB', data, 0)
    result = {'magic': magic, 'file_version': version, 'library_version': [major, minor], 'has_grid_offsets': offsets,
              'uuid': data[21:57].decode('ascii')}
    result['metadata'], offset = metadata(57)
    count = struct.unpack_from('<i', data, offset)[0]
    offset += 4
    grids = []
    for _ in range(count):
        unique, offset = string(offset)
        kind, offset = string(offset)
        parent, offset = string(offset)
        grid_offset, block_offset, end_offset = struct.unpack_from('<qqq', data, offset)
        compression = struct.unpack_from('<I', data, grid_offset)[0]
        values, _ = metadata(grid_offset + 4)
        grids.append({'unique_name': unique, 'type': kind, 'instance_parent': parent, 'grid_offset': grid_offset,
                      'block_offset': block_offset, 'end_offset': end_offset, 'compression': compression, 'metadata': values})
        offset = end_offset
    result['grids'] = grids
    result['size'] = len(data)
    return result


def plain(value):
    if isinstance(value, (bool, int, float, str)):
        return value
    return [plain(item) for item in value]


DTYPES = {'float': (numpy.float32, ()), 'double': (numpy.float64, ()), 'int32': (numpy.int32, ()), 'int64': (numpy.int64, ()),
          'bool': (numpy.bool_, ()), 'vec3s': (numpy.float32, (3,)), 'vec3d': (numpy.float64, (3,)), 'vec3i': (numpy.int32, (3,))}


def read_values(grid):
    if grid.valueTypeName not in DTYPES:
        return None
    leaves = grid.evalLeafBoundingBox()
    corner = list(leaves[0]) if grid.leafCount() > 0 else [-4, -4, -4]
    upper = list(leaves[1]) if grid.leafCount() > 0 else [4, 4, 4]
    size = [max(1, min(40, upper[axis] - corner[axis] + 1)) for axis in range(3)]
    dtype, shape = DTYPES[grid.valueTypeName]
    array = numpy.zeros(tuple(size) + shape, dtype=dtype)
    grid.copyToArray(array, ijk=tuple(corner))
    accessor = grid.getConstAccessor()
    active = bytearray()
    for i in range(size[0]):
        for j in range(size[1]):
            for k in range(size[2]):
                active.append(1 if accessor.isValueOn((corner[0] + i, corner[1] + j, corner[2] + k)) else 0)

    def sample(iterator, limit):
        values = []
        for item in iterator:
            if len(values) == limit:
                break
            values.append({'coord': list(item.min), 'value': plain(item.value), 'count': item.count})
        return values

    return {'box': [corner, size], 'crc': zlib.crc32(array.tobytes()), 'active_crc': zlib.crc32(bytes(active)),
            'on': sample(grid.citerOnValues(), 64), 'off': sample(grid.citerOffValues(), 16)}


def read_openvdb(path):
    grids = []
    loaded, file_metadata = vdb.readAll(path)
    for grid in loaded:
        box = grid.evalActiveVoxelBoundingBox()
        shares = [other.name for other in loaded if other is not grid and grid.sharesWith(other)]
        frustum = 'frustum' in grid.name
        points = [] if frustum else [list(grid.transform.indexToWorld(p)) for p in ((0, 0, 0), (1, 0, 0), (0, 1, 0), (0, 0, 1), (3, -5, 7))]
        grids.append({'name': grid.name, 'value_type': grid.valueTypeName, 'class': str(grid.gridClass), 'half': grid.saveFloatAsHalf,
                      'shares_with': shares, 'active_voxels': grid.activeVoxelCount(), 'bbox': [list(box[0]), list(box[1])],
                      'leaves': grid.leafCount(), 'non_leaves': grid.nonLeafCount(), 'world_points': points, 'values': read_values(grid),
                      'metadata': {key: plain(value) for key, value in grid.metadata.items()}})
    return {'metadata': {key: plain(value) for key, value in file_metadata.items()}, 'grids': grids}


def fill(grid, voxels):
    accessor = grid.getAccessor()
    for coordinate, value in voxels:
        accessor.setValueOn(coordinate, value)
    return grid


def write_grids(folder):
    density = fill(vdb.FloatGrid(0.0), [((i, 2 * i, -i), 0.5 + i) for i in range(10)])
    density.name = 'density'
    density.gridClass = vdb.GridClass.FOG_VOLUME
    density.transform = vdb.createLinearTransform(voxelSize=0.25)
    for key, value in (('author', 'fixture'), ('lit', True), ('steps', 7), ('weight', 2.5), ('pair', (1.5, -2.0)),
                       ('offset', (1.0, 2.0, 3.0)), ('tint', (0.25, 0.5, 0.75, 1.0))):
        density[key] = value

    velocity = fill(vdb.Vec3SGrid((0.0, 0.0, 0.0)), [((i, 0, 0), (float(i), -1.0, 0.5)) for i in range(4)])
    velocity.name = 'velocity'
    velocity.vectorType = vdb.VectorType.CONTRAVARIANT_RELATIVE
    wind = fill(vdb.Vec3DGrid((0.0, 0.0, 0.0)), [((i, 1, 2), (0.1 * i, 1.0 / 3.0, -2.5)) for i in range(5)])
    wind.name = 'wind'
    cells = fill(vdb.Vec3IGrid((0, 0, 0)), [((0, i, 0), (i, -i, 1 << 20)) for i in range(3)])
    cells.name = 'cells'
    staggered = fill(vdb.Vec3SGrid((0.0, 0.0, 0.0)), [((1, 1, 1), (1.0, 2.0, 3.0)), ((9, 9, 9), (-1.0, 0.5, 0.25))])
    staggered.name = 'staggered'
    staggered.gridClass = vdb.GridClass.STAGGERED
    flags = fill(vdb.BoolGrid(False), [((0, 0, 0), True), ((8, 8, 8), True), ((100, -100, 50), False)])
    flags.name = 'flags'
    counts = fill(vdb.Int32Grid(-1), [((3, 3, 3), 42), ((-40, 0, 9), -7)])
    counts.name = 'counts'
    big = fill(vdb.Int64Grid(0), [((1, 2, 3), 1 << 40)])
    big.name = 'big'
    precise = fill(vdb.DoubleGrid(0.0), [((5, 5, 5), 1.0 / 3.0)])
    precise.name = 'precise'
    instance = density.copy()
    instance.name = 'density_instance'
    first = fill(vdb.Int32Grid(0), [((0, 0, 0), 1)])
    first.name = 'dup'
    second = fill(vdb.FloatGrid(0.0), [((0, 0, 0), 2.0)])
    second.name = 'dup'
    half = density.deepCopy()
    half.name = 'half'
    half.saveFloatAsHalf = True
    empty = vdb.FloatGrid(0.0)
    empty.name = 'empty'

    path = os.path.join(folder, 'grids.vdb')
    vdb.write(path, grids=[density, velocity, flags, counts, big, precise, wind, cells, staggered, instance, first, second, half, empty],
              metadata={'creator': 'write_openvdb_fixtures', 'frame': 12, 'scale': 0.5, 'final': True, 'origin': (1.0, 2.0, 3.0)})
    return path


def write_trees(folder):
    def voxel(name, transform):
        grid = fill(vdb.FloatGrid(0.0), [((1, 2, 3), 1.0)])
        grid.name = name
        grid.transform = transform
        return grid

    def made(voxel_size, *steps):
        transform = vdb.createLinearTransform(voxelSize=voxel_size)
        for step, argument in steps:
            getattr(transform, step)(*argument)
        return transform

    grids = [voxel('uniform', made(0.5)),
             voxel('uniform_translate', made(0.5, ('postTranslate', ((1.0, 2.0, 3.0),)))),
             voxel('scale', made(1.0, ('postScale', ((1.0, 2.0, 3.0),)))),
             voxel('scale_translate', made(1.0, ('postScale', ((1.0, 2.0, 3.0),)), ('postTranslate', ((4.0, 5.0, 6.0),)))),
             voxel('affine', made(0.5, ('postRotate', (0.5, vdb.Axis.Y)), ('postTranslate', ((1.0, 0.0, 0.0),)))),
             voxel('frustum', vdb.createFrustumTransform(xyzMin=(0, 0, 0), xyzMax=(10, 10, 10), taper=0.5, depth=20.0))]
    tiles = vdb.FloatGrid(0.0)
    tiles.name = 'tiles'
    tiles.fill((0, 0, 0), (127, 127, 127), 2.0, True)
    tiles.fill((4096, 0, 0), (8191, 4095, 4095), 3.0, True)
    tiles.fill((-10, -10, -10), (20, 30, 40), 4.0, True)
    half_tiles = vdb.FloatGrid(0.0)
    half_tiles.name = 'half_tiles'
    half_tiles.fill((0, 0, 0), (127, 127, 127), 2.0, True)
    half_tiles.fill((200, 0, 0), (200, 0, 0), 5.0, True)
    half_tiles.saveFloatAsHalf = True
    sphere = vdb.createLevelSetSphere(radius=10.0, center=(1.0, 2.0, 3.0), voxelSize=0.5, halfWidth=3.0)
    sphere.name = 'sphere'
    path = os.path.join(folder, 'trees.vdb')
    vdb.write(path, grids=grids + [tiles, half_tiles, sphere])
    return path


def write_odd(folder):
    hot = fill(vdb.FloatGrid(0.0), [((0, 0, 0), 1.0), ((0, 0, 1), 3.0), ((0, 1, 0), float('inf')), ((1, 0, 0), float('-inf')), ((1, 1, 1), float('nan'))])
    hot.name = 'hot'
    named = fill(vdb.FloatGrid(0.0), [((0, 0, 0), 1.0)])
    named.name = 'n' * 300
    path = os.path.join(folder, 'odd.vdb')
    vdb.write(path, grids=[hot, named])
    kept = fill(vdb.FloatGrid(0.0), [((0, 0, 0), 1.0)])
    kept.name = 'kept'
    long = fill(vdb.FloatGrid(0.0), [((0, 0, 0), 1.0)])
    long.name = 'long'
    long['vector_type'] = 'v' * ((1 << 16) + 1)
    vdb.write(os.path.join(folder, 'long.vdb'), grids=[kept, long])


if __name__ == '__main__':
    folder = sys.argv[1]
    write_odd(folder)
    for path in (write_grids(folder), write_trees(folder)):
        with open(os.path.splitext(path)[0] + '.json', 'w') as file:
            json.dump({'walk': walk(path), 'openvdb': read_openvdb(path)}, file, indent=1)
    print('DONE')
