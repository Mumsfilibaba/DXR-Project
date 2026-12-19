# Writes Blender's Alembic exports of a small scene, each <name>.abc with <name>.json beside it:
#   blender_scene      a cube moving over frames 1-10 at 24 fps with custom properties, a sphere parented to it and a camera
#   blender_subframes  the same scene over frames 1-4 at 30 fps with 3 transform and 2 geometry samples a frame, which Blender writes
#                      as cyclic time samplings
#   blender_still      the same scene at frame 5 only, at 25 fps
# Each JSON holds three readings of its archive:
#   "root" and the keys beside it: the Ogawa tree, by the format's own rules: a 16-byte header of "Ogawa", a byte that is 0xFF once the
#       writer has finished, a 16-bit big-endian version and the root group's offset; groups of a 64-bit child count and 64-bit entries,
#       data blocks flagged by the top bit; data blocks of a 64-bit size and their bytes. Each data block is written as its size and
#       CRC-32, each group as its children, with its offset so the reader's view can be matched
#   "alembic": the archive read here by Alembic's layout: the format and library versions, archive metadata, time samplings with their
#       sample counts, indexed metadata, and every object and property header
#   "scene": what Blender was asked to write, which the test checks the archive against on its own
# Run with Blender 5.2:
#   blender -b --factory-startup --python write_alembic_fixtures.py -- <fixture folder>
import json
import os
import struct
import sys
import zlib

POD_NAMES = ['bool', 'uint8', 'int8', 'uint16', 'int16', 'uint32', 'int32', 'uint64', 'int64', 'float16', 'float32', 'float64',
             'string', 'wstring']
ACYCLIC_TIME_PER_CYCLE = sys.float_info.max / 32.0


def build_scene(fps, start, end):
    import bpy
    bpy.ops.wm.read_factory_settings(use_empty=True)
    scene = bpy.context.scene
    scene.render.fps, scene.render.fps_base = fps, 1.0
    scene.frame_start, scene.frame_end = start, end
    bpy.ops.mesh.primitive_cube_add(location=(0, 0, 0))
    cube = bpy.context.object
    cube['weight'] = 2.5
    cube['count'] = 7
    cube['label'] = 'box'
    cube['vector'] = [1.0, 2.0, 3.0]
    cube.keyframe_insert('location', frame=start)
    cube.location.x = 3
    cube.keyframe_insert('location', frame=end)
    bpy.ops.mesh.primitive_uv_sphere_add(segments=8, ring_count=6, location=(0, 3, 0))
    sphere = bpy.context.object
    sphere.parent = cube
    bpy.ops.object.camera_add(location=(0, -8, 2))
    return {'objects': {o.name: (o.parent.name if o.parent else None) for o in bpy.data.objects},
            'meshes': {o.name: o.data.name for o in bpy.data.objects if o.type == 'MESH'}}


def export(folder, name, fps, start, end, xsamples=1, gsamples=1, sh_open=0.0, sh_close=1.0):
    import bpy
    objects = build_scene(fps, start, end)
    path = os.path.join(folder, name + '.abc')
    bpy.ops.wm.alembic_export(filepath=path, start=start, end=end, xsamples=xsamples, gsamples=gsamples, sh_open=sh_open,
                              sh_close=sh_close, init_scene_frame_range=False)
    scene = {'fps': fps, 'start': start, 'end': end, 'xsamples': xsamples, 'gsamples': gsamples, 'sh_open': sh_open,
             'sh_close': sh_close, 'application': 'Blender'}
    scene.update(objects)
    return path, scene


def ogawa_tree(data):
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

    assert data[:5] == b'Ogawa'
    return {'frozen': data[5] == 0xFF, 'version': struct.unpack_from('>H', data, 6)[0], 'size': len(data),
            'root': walk(struct.unpack_from('<Q', data, 8)[0], False)}


def read_alembic(data):
    def children(offset):
        if offset == 0:
            return []
        count = struct.unpack_from('<Q', data, offset)[0]
        result = []
        for index in range(count):
            entry = struct.unpack_from('<Q', data, offset + 8 + index * 8)[0]
            result.append((entry & 0x7FFFFFFFFFFFFFFF, bool(entry >> 63)))
        return result

    def block(child):
        offset, is_data = child
        assert is_data
        if offset == 0:
            return b''
        size = struct.unpack_from('<Q', data, offset)[0]
        return data[offset + 8:offset + 8 + size]

    def metadata(text):
        # Pairs split at ';' and then at the first '='; the first of a repeated key is kept, and a pair without '=' ends the string
        result = {}
        position = 0
        while True:
            pair = text.find(';', position)
            assign = text.find('=', position)
            if assign == -1 and pair != -1:
                break
            if pair != -1 and assign > pair:
                break
            if assign != -1:
                key = text[position:assign]
                value = text[assign + 1:pair if pair != -1 else len(text)]
                result.setdefault(key, value)
            if pair == -1:
                break
            position = pair + 1
        return result

    root = children(struct.unpack_from('<Q', data, 8)[0])
    assert [is_data for _, is_data in root[:6]] == [True, True, False, True, True, True]
    file_version = struct.unpack('<i', block(root[0]))[0]
    library_version = struct.unpack('<i', block(root[1]))[0]
    archive_metadata = metadata(block(root[3]).decode('utf-8'))

    samplings = []
    buffer = block(root[4])
    position = 0
    while position < len(buffer):
        max_samples, per_cycle, count = struct.unpack_from('<IdI', buffer, position)
        position += 16
        times = list(struct.unpack_from('<%dd' % count, buffer, position))
        position += 8 * count
        kind = 'acyclic' if per_cycle == ACYCLIC_TIME_PER_CYCLE else ('uniform' if count == 1 else 'cyclic')
        samplings.append({'max_samples': max_samples, 'time_per_cycle': per_cycle if kind != 'acyclic' else None, 'times': times,
                          'type': kind})

    indexed = [{}]
    buffer = block(root[5])
    position = 0
    while position < len(buffer):
        size = buffer[position]
        indexed.append(metadata(buffer[position + 1:position + 1 + size].decode('utf-8')))
        position += 1 + size

    def hinted(buffer, position, hint):
        size = (1, 2, 4)[hint]
        return int.from_bytes(buffer[position:position + size], 'little'), position + size

    def properties(group):
        entries = children(group)
        if not entries or not entries[-1][1]:
            return []
        buffer = block(entries[-1])
        result = []
        position = 0
        while position < len(buffer):
            info = struct.unpack_from('<I', buffer, position)[0]
            position += 4
            kind = info & 3
            hint = (info >> 2) & 3
            header = {'type': ('compound', 'scalar', 'array', 'array')[kind]}
            if kind != 0:
                header['pod'] = POD_NAMES[(info >> 4) & 15]
                header['extent'] = (info >> 12) & 0xFF
                header['scalar_like'] = bool(kind & 1)
                header['homogeneous'] = bool(info & 0x400)
                header['samples'], position = hinted(buffer, position, hint)
                if info & 0x200:
                    header['first_changed'], position = hinted(buffer, position, hint)
                    header['last_changed'], position = hinted(buffer, position, hint)
                elif info & 0x800:
                    header['first_changed'], header['last_changed'] = 0, 0
                else:
                    header['first_changed'], header['last_changed'] = 1, header['samples'] - 1
                header['time_sampling'] = 0
                if info & 0x100:
                    header['time_sampling'], position = hinted(buffer, position, hint)
            size, position = hinted(buffer, position, hint)
            header['name'] = buffer[position:position + size].decode('utf-8')
            position += size
            index = (info >> 20) & 0xFF
            if index == 0xFF:
                size, position = hinted(buffer, position, hint)
                header['metadata'] = metadata(buffer[position:position + size].decode('utf-8'))
                position += size
            else:
                header['metadata'] = indexed[index]
            if kind == 0:
                header['properties'] = properties(entries[len(result)][0])
            result.append(header)
        return result

    def obj(group, name, full_name, meta):
        entries = children(group)
        result = {'name': name, 'full_name': full_name, 'metadata': meta, 'children': [], 'properties': []}
        if entries and not entries[0][1]:
            result['properties'] = properties(entries[0][0])
        if entries and entries[-1][1]:
            buffer = block(entries[-1])
            if len(buffer) >= 32:
                result['properties_hash'] = buffer[-32:-16].hex()
                result['children_hash'] = buffer[-16:].hex()
            buffer = buffer[:-32] if len(buffer) > 32 else b''
            position = 0
            while position < len(buffer):
                size = struct.unpack_from('<I', buffer, position)[0]
                child_name = buffer[position + 4:position + 4 + size].decode('utf-8')
                position += 4 + size
                index = buffer[position]
                position += 1
                if index == 0xFF:
                    size = struct.unpack_from('<I', buffer, position)[0]
                    child_meta = metadata(buffer[position + 4:position + 4 + size].decode('utf-8'))
                    position += 4 + size
                else:
                    child_meta = indexed[index]
                child_full = ('' if full_name == '/' else full_name) + '/' + child_name
                result['children'].append(obj(entries[len(result['children']) + 1][0], child_name, child_full, child_meta))
        return result

    return {'file_version': file_version, 'library_version': library_version, 'metadata': archive_metadata,
            'time_samplings': samplings, 'indexed_metadata': indexed, 'top': obj(root[2][0], 'ABC', '/', archive_metadata)}


def write(folder, path, scene):
    with open(path, 'rb') as file:
        data = file.read()
    result = ogawa_tree(data)
    result['alembic'] = read_alembic(data)
    result['scene'] = scene
    with open(os.path.splitext(path)[0] + '.json', 'w') as file:
        json.dump(result, file, separators=(',', ':'))


if __name__ == '__main__':
    folder = sys.argv[sys.argv.index('--') + 1]
    write(folder, *export(folder, 'blender_scene', 24, 1, 10))
    write(folder, *export(folder, 'blender_subframes', 30, 1, 4, xsamples=3, gsamples=2, sh_open=-0.25, sh_close=0.25))
    write(folder, *export(folder, 'blender_still', 25, 5, 5))
    print('DONE')
