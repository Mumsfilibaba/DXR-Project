# Writes FBX deformer and animation fixtures:
#   blender_rig.fbx       Blender's export of a cylinder skinned to a three-bone armature, with a shape key, both animated
#   blender_animation.fbx the armature and its animation alone, as a separate animation file holds them
#   fbx_animation.json    what Blender's parser and importer functions read of it: each skin's geometry, type and clusters (bone, indices,
#                         weights, Transform and TransformLink), each blend shape's channels (DeformPercent, FullWeights, shapes), the bind
#                         pose, and each stack's span, layers, curve nodes (target, property, channel defaults) and curves' keys
#   curves.fbx            a binary FBX, through Blender's FBX writer, of curves of every interpolation: constant, constant-next, linear,
#                         cubic with stored slopes, weighted cubic, and each extrapolation
#   curves.json           each curve's value at many times, worked out here from FBX's documented rules: a cubic segment a Bezier whose
#                         handles reach each weight's share of the segment along the slopes (per second), weights default to a third
# Run with Blender 5.2:
#   blender -b --factory-startup --python write_fbx_animation_fixtures.py -- <fixture folder>
import array
import json
import math
import os
import struct
import sys

import bpy

sys.path.append(os.path.join(os.path.dirname(bpy.__file__), '..', '..', 'addons_core'))
from io_scene_fbx import encode_bin, import_fbx, parse_fbx  # noqa: E402
from io_scene_fbx.data_types import ARRAY_FLOAT32, ARRAY_INT32, ARRAY_INT64  # noqa: E402

folder = sys.argv[sys.argv.index('--') + 1]
nil = parse_fbx.FBXElem(b'', (), (), ())
KTIME = 46186158000

# The rig, as in the USD skinning fixture
bpy.ops.wm.read_factory_settings(use_empty=True)
scene = bpy.context.scene
scene.frame_start, scene.frame_end = 1, 10
bpy.ops.mesh.primitive_cylinder_add(vertices=6, radius=0.3, depth=3.0, location=(0, 0, 1.5))
mesh = bpy.context.object
bpy.ops.object.armature_add(location=(0, 0, 0))
rig = bpy.context.object
bpy.ops.object.mode_set(mode='EDIT')
bones = rig.data.edit_bones
bones[0].name, bones[0].head, bones[0].tail = 'Root', (0, 0, 0), (0, 0, 1)
mid = bones.new('Mid')
mid.head, mid.tail, mid.parent = (0, 0, 1), (0, 0, 2), bones[0]
tip = bones.new('Tip')
tip.head, tip.tail, tip.parent = (0, 0, 2), (0, 0, 3), mid
bpy.ops.object.mode_set(mode='OBJECT')
mesh.select_set(True)
rig.select_set(True)
bpy.context.view_layer.objects.active = rig
bpy.ops.object.parent_set(type='ARMATURE_AUTO')
mesh.shape_key_add(name='Basis')
bulge = mesh.shape_key_add(name='Bulge')
for vertex in bulge.data:
    vertex.co.x *= 1.5
for frame, value in ((1, 0.0), (10, 1.0)):
    bulge.value = value
    bulge.keyframe_insert('value', frame=frame)
for frame, angle in ((1, 0), (5, 40), (10, -20)):
    pose_bone = rig.pose.bones['Mid']
    pose_bone.rotation_mode = 'XYZ'
    pose_bone.rotation_euler = (math.radians(angle), 0, 0)
    pose_bone.keyframe_insert('rotation_euler', frame=frame)
rig_path = os.path.join(folder, 'blender_rig.fbx')
bpy.ops.export_scene.fbx(filepath=rig_path, bake_anim=True, add_leaf_bones=False)
# The armature's animation alone, as a separate animation file holds it
bpy.ops.export_scene.fbx(filepath=os.path.join(folder, 'blender_animation.fbx'), object_types={'ARMATURE'}, bake_anim=True, add_leaf_bones=False)


def matrix(element, name):
    found = import_fbx.elem_find_first(element, name)
    return list(import_fbx.elem_prop_first(found)) if found else None


root, _ = parse_fbx.parse(rig_path)
find = import_fbx.elem_find_first
templates = {}
for definition in find(root, b'Definitions').elems:
    for template in definition.elems:
        if definition.id == b'ObjectType' and template.id == b'PropertyTemplate':
            templates[definition.props[0]] = template
table = {import_fbx.elem_uuid(e): e for e in find(root, b'Objects').elems}
children = {}
for link in find(root, b'Connections').elems:
    if link.props_type[1:3] == b'LL':
        children.setdefault(link.props[2], []).append((link.props[1], link.props[3].decode() if len(link.props) > 3 else ''))


def kids(uuid, kind, sub=None, prop=''):
    return [c for c, p in children.get(uuid, []) if c in table and table[c].id == kind and (sub is None or table[c].props[2] == sub) and p == prop]


def props_of(element, kind):
    return (find(element, b'Properties70'), find(templates.get(kind, nil), b'Properties70', nil))


result = {'skins': [], 'blendShapes': [], 'poses': [], 'stacks': []}
for uuid, element in table.items():
    if element.id == b'Deformer' and element.props[2] == b'Skin':
        geometry = next(p for p, c in ((p, c) for p, cs in children.items() for c, _ in cs) if c == uuid)
        clusters = []
        for cluster in kids(uuid, b'Deformer', b'Cluster'):
            data = table[cluster]
            clusters.append({'id': cluster, 'model': kids(cluster, b'Model')[0], 'indices': list(import_fbx.elem_prop_first(find(data, b'Indexes')) or []),
                             'weights': list(import_fbx.elem_prop_first(find(data, b'Weights')) or []),
                             'transform': matrix(data, b'Transform'), 'transformLink': matrix(data, b'TransformLink')})
        result['skins'].append({'id': uuid, 'geometry': geometry, 'clusters': clusters})
    elif element.id == b'Deformer' and element.props[2] == b'BlendShape':
        channels = []
        for channel in kids(uuid, b'Deformer', b'BlendShapeChannel'):
            data = table[channel]
            channels.append({'id': channel, 'deformPercent': import_fbx.elem_props_get_number(props_of(data, b'Deformer'), b'DeformPercent', 0.0),
                             'fullWeights': list(import_fbx.elem_prop_first(find(data, b'FullWeights')) or []), 'shapes': kids(channel, b'Geometry', b'Shape')})
        result['blendShapes'].append({'id': uuid, 'channels': channels})
    elif element.id == b'Pose':
        nodes = [{'model': import_fbx.elem_prop_first(find(node, b'Node')), 'matrix': matrix(node, b'Matrix')} for node in element.elems if node.id == b'PoseNode']
        result['poses'].append({'id': uuid, 'type': element.props[2].decode(), 'nodes': nodes})
    elif element.id == b'AnimationStack':
        props = props_of(element, b'AnimationStack')
        layers = []
        for layer in kids(uuid, b'AnimationLayer'):
            nodes = []
            for node in kids(layer, b'AnimationCurveNode'):
                data = table[node]
                target = next(((p, prop) for p, cs in children.items() for c, prop in cs if c == node and prop), (0, ''))
                channels = []
                for prop in data.elems[0].elems if data.elems and data.elems[0].id == b'Properties70' else ():
                    channel = prop.props[0].decode()
                    curve = [c for c, p in children.get(node, []) if p == channel]
                    entry = {'name': channel, 'default': prop.props[4], 'curve': curve[0] if curve else 0}
                    if curve:
                        curve_data = table[curve[0]]
                        entry['times'] = list(import_fbx.elem_prop_first(find(curve_data, b'KeyTime')))
                        entry['values'] = list(import_fbx.elem_prop_first(find(curve_data, b'KeyValueFloat')))
                    channels.append(entry)
                nodes.append({'id': node, 'target': target[0], 'property': target[1], 'channels': channels})
            layers.append({'id': layer, 'nodes': nodes})
        result['stacks'].append({'id': uuid, 'localStart': import_fbx.elem_props_get_integer(props, b'LocalStart', 0),
                                 'localStop': import_fbx.elem_props_get_integer(props, b'LocalStop', 0), 'layers': layers})

with open(os.path.join(folder, 'fbx_animation.json'), 'w') as file:
    json.dump(result, file, separators=(',', ':'))

# Curves of every interpolation, through Blender's FBX writer
CONSTANT, LINEAR, CUBIC, CONSTANT_NEXT, WEIGHTED_RIGHT, WEIGHTED_LEFT = 0x2, 0x4, 0x8, 0x100, 0x01000000, 0x02000000


def pack_weights(right, left):
    return struct.unpack('<f', struct.pack('<I', int(round(right * 9999)) | (int(round(left * 9999)) << 16)))[0]


CURVES = [
    # name, keys as (seconds, value), attributes as (flags, right slope, next left slope, right weight, next left weight, keys sharing it),
    # pre- and post-extrapolation as (type, repetitions) or None
    ('Constant', [(0, 1), (1, 3), (2, 2)], [(CONSTANT, 0, 0, 1 / 3, 1 / 3, 3)], None, None),
    ('ConstantNext', [(0, 1), (1, 3), (2, 2)], [(CONSTANT | CONSTANT_NEXT, 0, 0, 1 / 3, 1 / 3, 3)], None, None),
    ('Linear', [(0, 0), (0.5, 2), (2, -1)], [(LINEAR, 0, 0, 1 / 3, 1 / 3, 3)], None, None),
    ('Cubic', [(0, 0), (1, 1), (3, 0)], [(CUBIC, 2.0, -1.0, 1 / 3, 1 / 3, 1), (CUBIC, 0.5, 3.0, 1 / 3, 1 / 3, 2)], None, None),
    ('Weighted', [(0, 0), (2, 4)], [(CUBIC | WEIGHTED_RIGHT | WEIGHTED_LEFT, 6.0, 0.0, 0.1, 0.6, 2)], None, None),
    ('Mixed', [(0, 1), (1, 2), (2, 0), (3, 3)], [(LINEAR, 0, 0, 1 / 3, 1 / 3, 1), (CUBIC, -1.0, 2.0, 1 / 3, 1 / 3, 1), (CONSTANT, 0, 0, 1 / 3, 1 / 3, 2)], None, None),
    ('Repeat', [(0, 0), (1, 1)], [(LINEAR, 0, 0, 1 / 3, 1 / 3, 2)], ('R', -1), ('R', -1)),
    ('Mirror', [(0, 0), (1, 1)], [(LINEAR, 0, 0, 1 / 3, 1 / 3, 2)], ('M', -1), ('M', -1)),
    ('KeepSlope', [(0, 0), (1, 2)], [(LINEAR, 0, 0, 1 / 3, 1 / 3, 2)], ('K', -1), ('K', -1)),
]


def bezier(p0, p1, p2, p3, u):
    v = 1 - u
    return v * v * v * p0 + 3 * v * v * u * p1 + 3 * v * u * u * p2 + u * u * u * p3


def evaluate(keys, attributes, pre, post, t):
    flat = []
    for attribute in attributes:
        flat += [attribute] * attribute[5]
    first, last = keys[0], keys[-1]
    span = last[0] - first[0]
    if t < first[0] or t > last[0]:
        rule = (post if t > last[0] else pre) or ('C', -1)
        beyond = t - last[0] if t > last[0] else first[0] - t
        if rule[0] == 'K':
            slope = (keys[-1][1] - keys[-2][1]) / (keys[-1][0] - keys[-2][0]) if t > last[0] else (keys[1][1] - keys[0][1]) / (keys[1][0] - keys[0][0])
            return last[1] + slope * beyond if t > last[0] else first[1] - slope * beyond
        if rule[0] in 'RM':
            cycles = int(beyond // span)
            offset = beyond - cycles * span
            forward = rule[0] == 'R' or cycles % 2 == 1
            if t > last[0]:
                mapped = first[0] + offset if forward else last[0] - offset
            else:
                mapped = last[0] - offset if forward else first[0] + offset
            return evaluate(keys, attributes, pre, post, mapped)
        return last[1] if t > last[0] else first[1]
    index = max(i for i in range(len(keys)) if keys[i][0] <= t)
    if index == len(keys) - 1:
        return last[1]
    (t0, v0), (t1, v1) = keys[index], keys[index + 1]
    flags, right, left, wr, wl, _ = flat[index]
    s = (t - t0) / (t1 - t0)
    if flags & CONSTANT:
        return v1 if flags & CONSTANT_NEXT else v0
    if flags & LINEAR:
        return v0 + (v1 - v0) * s
    wr = wr if flags & WEIGHTED_RIGHT else 1 / 3
    wl = wl if flags & WEIGHTED_LEFT else 1 / 3
    dt = t1 - t0
    low, high, u = 0.0, 1.0, s
    if abs(wr - 1 / 3) > 1e-9 or abs(wl - 1 / 3) > 1e-9:
        for _ in range(200):
            u = 0.5 * (low + high)
            if bezier(0, wr, 1 - wl, 1, u) < s:
                low = u
            else:
                high = u
    return bezier(v0, v0 + right * wr * dt, v1 - left * wl * dt, v1, u)


def element(parent, name):
    child = encode_bin.FBXElem(name.encode())
    parent.elems.append(child)
    return child


curves_root = encode_bin.FBXElem(b'')
header = element(curves_root, 'FBXHeaderExtension')
element(header, 'FBXHeaderVersion').add_int32(1003)
element(header, 'FBXVersion').add_int32(7400)
objects = element(curves_root, 'Objects')
expected = {}
for index, (name, keys, attributes, pre, post) in enumerate(CURVES):
    curve = element(objects, 'AnimationCurve')
    curve.add_int64(1000 + index)
    curve.add_string(name.encode() + b'\x00\x01AnimCurve')
    curve.add_string(b'')
    element(curve, 'Default').add_float64(float(keys[0][1]))
    element(curve, 'KeyVer').add_int32(4009)
    element(curve, 'KeyTime').add_int64_array(array.array(ARRAY_INT64, [int(round(k[0] * KTIME)) for k in keys]))
    element(curve, 'KeyValueFloat').add_float32_array(array.array(ARRAY_FLOAT32, [float(k[1]) for k in keys]))
    element(curve, 'KeyAttrFlags').add_int32_array(array.array(ARRAY_INT32, [a[0] for a in attributes]))
    data = []
    for flags, right, left, wr, wl, _ in attributes:
        data += [float(right), float(left), pack_weights(wr, wl), 0.0]
    element(curve, 'KeyAttrDataFloat').add_float32_array(array.array(ARRAY_FLOAT32, data))
    element(curve, 'KeyAttrRefCount').add_int32_array(array.array(ARRAY_INT32, [a[5] for a in attributes]))
    for side, rule in (('Pre-Extrapolation', pre), ('Post-Extrapolation', post)):
        if rule:
            node = element(curve, side)
            element(node, 'Type').add_char(rule[0].encode())
            element(node, 'Repetition').add_int32(rule[1])
    # Weights pack to 16 bits, so they're compared as the file holds them
    attributes = [(f, r, l, int(round(wr * 9999)) / 9999, int(round(wl * 9999)) / 9999, n) for f, r, l, wr, wl, n in attributes]
    keys = [(k[0], struct.unpack('<f', struct.pack('<f', k[1]))[0]) for k in keys]
    times = [keys[0][0] - 1.75 + i * 0.125 for i in range(int((keys[-1][0] - keys[0][0] + 3.5) / 0.125) + 1)]
    expected[name] = [[int(round(t * KTIME)), evaluate(keys, attributes, pre, post, round(t * KTIME) / KTIME)] for t in times]
element(curves_root, 'Connections')
encode_bin.write(os.path.join(folder, 'curves.fbx'), curves_root, 7400)
with open(os.path.join(folder, 'curves.json'), 'w') as file:
    json.dump(expected, file, indent=1)
print('DONE')
