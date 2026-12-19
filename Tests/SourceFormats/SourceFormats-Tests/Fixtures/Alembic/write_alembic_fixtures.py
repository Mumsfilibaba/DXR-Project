# Writes blender_scene.abc, Blender's Alembic export of a cube moving over ten frames, a subdivided sphere and a camera, and
# blender_scene.json, its Ogawa tree as read here by the format's own rules: a 16-byte header of "Ogawa", a byte that is 0xFF once the
# writer has finished, a 16-bit big-endian version and the root group's offset; groups of a 64-bit child count and 64-bit entries, data blocks flagged
# by the top bit; data blocks of a 64-bit size and their bytes. Each data block is written as its size and CRC-32, each group as its
# children, with its offset so the reader's view can be matched. Run with Blender 5.2:
#   blender -b --factory-startup --python write_alembic_fixtures.py -- <fixture folder>
import json
import os
import struct
import sys
import zlib

import bpy

folder = sys.argv[sys.argv.index('--') + 1]
bpy.ops.wm.read_factory_settings(use_empty=True)
scene = bpy.context.scene
scene.frame_start, scene.frame_end = 1, 10
bpy.ops.mesh.primitive_cube_add(location=(0, 0, 0))
cube = bpy.context.object
cube.keyframe_insert('location', frame=1)
cube.location.x = 3
cube.keyframe_insert('location', frame=10)
bpy.ops.mesh.primitive_uv_sphere_add(segments=8, ring_count=6, location=(0, 3, 0))
bpy.ops.object.camera_add(location=(0, -8, 2))
path = os.path.join(folder, 'blender_scene.abc')
bpy.ops.wm.alembic_export(filepath=path, start=1, end=10)

with open(path, 'rb') as file:
    data = file.read()

assert data[:5] == b'Ogawa'
frozen = data[5] == 0xFF
version = struct.unpack_from('>H', data, 6)[0]
root = struct.unpack_from('<Q', data, 8)[0]


def walk(offset, is_data):
    if is_data:
        if offset == 0:
            return {'data': 0, 'crc': 0}
        size = struct.unpack_from('<Q', data, offset)[0]
        return {'data': size, 'crc': zlib.crc32(data[offset + 8:offset + 8 + size])}
    if offset == 0:
        return {'offset': 0, 'children': []}
    count = struct.unpack_from('<Q', data, offset)[0]
    children = []
    for index in range(count):
        entry = struct.unpack_from('<Q', data, offset + 8 + index * 8)[0]
        children.append(walk(entry & 0x7FFFFFFFFFFFFFFF, bool(entry >> 63)))
    return {'offset': offset, 'children': children}


with open(os.path.join(folder, 'blender_scene.json'), 'w') as file:
    json.dump({'frozen': frozen, 'version': version, 'size': len(data), 'root': walk(root, False)}, file, separators=(',', ':'))
print('DONE')
