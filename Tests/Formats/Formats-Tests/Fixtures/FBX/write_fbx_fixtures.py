# Writes binary FBX fixtures and what Blender's FBX parser (io_scene_fbx/parse_fbx.py) reads from them, as canonical JSON:
#   types_<version>.fbx   one tree of every property type, through Blender's binary FBX writer (encode_bin.py) at each version from 6100 to
#                         7700: scalars, strings with FBX's name separators, raw blocks, arrays small enough to stay raw and large enough
#                         to be deflated, empty arrays, nodes without properties or children, and nesting
#   blender_scene.fbx     Blender's own export of a small scene: meshes, a material, a camera, a light, an armature and an animation
# types.json holds the tree Blender reads from every one of the types files alike, and blender_scene.json the scene's. Each holds the node tree: a node's name, its properties as [type, value] and its children. Integers and floats are
# numbers, bools true or false, a char its byte, strings and raw blocks their bytes in hex. Run with Blender 5.2:
#   blender -b --factory-startup --python write_fbx_fixtures.py -- <fixture folder>
import array
import json
import math
import os
import sys

import bpy

sys.path.append(os.path.join(os.path.dirname(bpy.__file__), '..', '..', 'addons_core'))
from io_scene_fbx import encode_bin, parse_fbx  # noqa: E402

folder = sys.argv[sys.argv.index('--') + 1]


def canonical(element):
    props = []
    for value, kind in zip(element.props, element.props_type):
        code = chr(kind)
        if code in 'SR':
            value = bytes(value).hex()
        elif code == 'C':
            value = value[0]
        elif code == 'B':
            value = bool(value)
        elif code in 'bcilfd':
            value = [bool(v) if code == 'b' else v for v in value]
            value = [int(v) for v in value] if code == 'b' else value
        props.append([code, value])
    return {'name': element.id.decode('latin-1'), 'props': props, 'children': [canonical(child) for child in element.elems]}


def read(path):
    root, version = parse_fbx.parse(path)
    return version, [canonical(child) for child in root.elems]


def write_json(name, value):
    with open(os.path.join(folder, name), 'w') as file:
        json.dump(value, file, separators=(',', ':'))


def element(parent, name):
    child = encode_bin.FBXElem(name.encode())
    parent.elems.append(child)
    return child


def build_types_tree():
    root = encode_bin.FBXElem(b'')
    header = element(root, 'FBXHeaderExtension')
    element(header, 'FBXHeaderVersion').add_int32(1003)
    element(header, 'Creator').add_string(b'DXR fixture writer')

    scalars = element(root, 'Scalars')
    every = element(scalars, 'Every')
    every.add_int8(-7)
    every.add_int16(-12345)
    every.add_bool(True)
    every.add_bool(False)
    every.add_char(b'Y')
    every.add_int32(-2000000000)
    every.add_int64(-9000000000000000000)
    every.add_float32(3.25)
    every.add_float32(-1.0e-30)
    every.add_float64(math.pi)
    every.add_float64(-2.5e300)
    every.add_string(b'Cube\x00\x01Model')
    every.add_string(b'')
    every.add_string_unicode('café → 木')
    every.add_bytes(bytes(range(256)))
    every.add_bytes(b'')

    arrays = element(root, 'Arrays')
    for size in (0, 3, 40, 1000):
        node = element(arrays, 'Size%d' % size)
        node.add_bool_array(array.array('b', [i % 3 == 0 for i in range(size)]))
        node.add_byte_array(array.array('B', [(i * 37) % 256 for i in range(size)]))
        node.add_int32_array(array.array(encode_bin.data_types.ARRAY_INT32, [(-1) ** i * i * 1234567 for i in range(size)]))
        node.add_int64_array(array.array(encode_bin.data_types.ARRAY_INT64, [(-1) ** i * i * 123456789012345 for i in range(size)]))
        node.add_float32_array(array.array(encode_bin.data_types.ARRAY_FLOAT32, [i * 0.5 - 7.25 for i in range(size)]))
        node.add_float64_array(array.array(encode_bin.data_types.ARRAY_FLOAT64, [math.sin(i) * 1000.0 for i in range(size)]))

    nesting = element(root, 'Nesting')
    current = nesting
    for depth in range(20):
        current = element(current, 'Level%d' % depth)
        current.add_int32(depth)
    element(nesting, 'Empty')
    element(nesting, 'NoProperties').elems.append(encode_bin.FBXElem(b'Child'))
    element(root, 'AnimationStack').add_string(b'Take\x00\x01AnimStack')
    element(root, 'Last').add_int32(1)
    return root


versions = (6100, 7100, 7200, 7300, 7400, 7500, 7700)
trees = []
for version in versions:
    path = os.path.join(folder, 'types_%d.fbx' % version)
    encode_bin.write(path, build_types_tree(), version)
    read_version, tree = read(path)
    assert read_version == version
    trees.append(tree)
assert all(tree == trees[0] for tree in trees)
write_json('types.json', {'versions': list(versions), 'nodes': trees[0]})

# Blender's own export of a scene with a little of everything
bpy.ops.mesh.primitive_ico_sphere_add(subdivisions=1, location=(0, 0, 1))
monkey = bpy.context.object
monkey.data.materials.append(bpy.data.materials.new('Skin'))
bpy.ops.mesh.primitive_cube_add(location=(3, 0, 0))
bpy.ops.object.camera_add(location=(0, -6, 2))
bpy.ops.object.light_add(type='SPOT', location=(2, -2, 4))
bpy.ops.object.armature_add(location=(-3, 0, 0))
armature = bpy.context.object
armature.keyframe_insert('location', frame=1)
armature.location.z = 2
armature.keyframe_insert('location', frame=10)
path = os.path.join(folder, 'blender_scene.fbx')
bpy.ops.export_scene.fbx(filepath=path, bake_anim=True)
version, tree = read(path)
write_json('blender_scene.json', {'versions': [version], 'nodes': tree})
print('DONE')
