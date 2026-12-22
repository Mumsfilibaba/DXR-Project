# Writes fbx_objects.json: what Blender's FBX importer (io_scene_fbx/import_fbx.py) makes of FBX files' objects, through its own
# functions: the global settings and time units, a CRC-32 of the object table and of the connections, and models' transforms, local and
# geometric, from blen_read_object_transform_preprocess and blen_read_object_transform_do, with their world transforms composed as Blender
# composes them where the inherit type can't change them. Every model of blender_scene.fbx is written, and about 100 of each sample scene's.
# Run with Blender 5.2:
#   blender -b --factory-startup --python write_fbx_object_fixtures.py -- <engine folder> <fixture folder>
import json
import os
import struct
import sys
import zlib

import bpy
from mathutils import Matrix

sys.path.append(os.path.join(os.path.dirname(bpy.__file__), '..', '..', 'addons_core'))
from io_scene_fbx import import_fbx, parse_fbx  # noqa: E402
from io_scene_fbx.fbx_utils import FBX_KTIME_V7, FBX_KTIME_V8, FBX_TIMECODE_DEFINITION_TO_KTIME_PER_SECOND  # noqa: E402

engine, folder = sys.argv[sys.argv.index('--') + 1:sys.argv.index('--') + 3]
FILES = [os.path.join(folder, 'blender_scene.fbx')] + [os.path.join(engine, 'Assets', 'Scenes', p) for p in (
    'Bistro/BistroExterior.fbx', 'Bistro/BistroInterior.fbx', 'Bistro/BistroInterior_Wine.fbx', 'EmeraldSquare/EmeraldSquare_Day.fbx',
    'EmeraldSquare/EmeraldSquare_Dusk.fbx', 'SunTemple/SunTemple.fbx')]
nil = parse_fbx.FBXElem(b'', (), (), ())


def flat(matrix):
    # Blender's matrices are for column vectors; transposed they're the row-vector matrices the reader gives. Its matrices hold floats,
    # so nine significant digits keep every value
    return [float('%.9g' % matrix[c][r]) for r in range(4) for c in range(4)]


def describe(path):
    root, version = parse_fbx.parse(path)
    find = import_fbx.elem_find_first

    templates = {}
    definitions = find(root, b'Definitions')
    for definition in (definitions.elems if definitions else ()):
        if definition.id == b'ObjectType':
            for template in definition.elems:
                if template.id == b'PropertyTemplate':
                    templates[(definition.props[0], template.props[0])] = template

    def template_get(key):
        found = templates.get(key, nil)
        return found if found is not nil else templates.get((key[0], key[1][1:]), nil)

    settings = find(root, b'GlobalSettings')
    settings_props = (find(settings, b'Properties70'), nil) if settings else (nil, nil)
    get_int = import_fbx.elem_props_get_integer
    get_num = import_fbx.elem_props_get_number
    get_enum = import_fbx.elem_props_get_enum
    result = {'version': version, 'settings': {
        'UpAxis': get_int(settings_props, b'UpAxis', 1), 'UpAxisSign': get_int(settings_props, b'UpAxisSign', 1),
        'FrontAxis': get_int(settings_props, b'FrontAxis', 2), 'FrontAxisSign': get_int(settings_props, b'FrontAxisSign', 1),
        'CoordAxis': get_int(settings_props, b'CoordAxis', 0), 'CoordAxisSign': get_int(settings_props, b'CoordAxisSign', 1),
        'UnitScaleFactor': get_num(settings_props, b'UnitScaleFactor', 1.0), 'TimeMode': get_enum(settings_props, b'TimeMode', 0),
        'CustomFrameRate': get_num(settings_props, b'CustomFrameRate', -1.0)}}

    # The time units as Blender's importer finds them
    units = FBX_KTIME_V8 if version >= 8000 else FBX_KTIME_V7
    header = find(root, b'FBXHeaderExtension')
    if header and import_fbx.elem_prop_first(find(header, b'FBXHeaderVersion'), default=0) >= 1004:
        flags = find(header, b'OtherFlags')
        definition = find(flags, b'TCDefinition') if flags else None
        if definition:
            units = FBX_TIMECODE_DEFINITION_TO_KTIME_PER_SECOND.get(import_fbx.elem_prop_first(definition), FBX_KTIME_V8)
    result['timeUnits'] = units

    # The object table and the connections between objects it has, hashed
    objects = find(root, b'Objects')
    table = {0: None}
    crc = 0
    for element in objects.elems:
        uuid = import_fbx.elem_uuid(element)
        name, _ = import_fbx.elem_split_name_class(element)
        sub_class = element.props[2] if len(element.props) > 2 else b''
        table[uuid] = element
        crc = zlib.crc32(struct.pack('<qI', uuid, len(name)) + name + struct.pack('<I', len(element.id)) + element.id + struct.pack('<I', len(sub_class)) + sub_class, crc)
    result['objects'] = len(objects.elems)
    result['objectsCrc'] = crc

    crc = 0
    count = 0
    parents = {}
    for link in find(root, b'Connections').elems:
        kind = link.props[0]
        values = list(link.props[1:])
        child = values.pop(0)
        child_prop = values.pop(0) if kind[0:1] == b'P' else b''
        parent = values.pop(0)
        parent_prop = values.pop(0) if kind[1:2] == b'P' else b''
        if child not in table or parent not in table:
            continue
        count += 1
        crc = zlib.crc32(struct.pack('<qq', child, parent) + struct.pack('<I', len(child_prop)) + child_prop + struct.pack('<I', len(parent_prop)) + parent_prop, crc)
        if kind == b'OO' and table[child] is not None and table[child].id == b'Model' and (parent == 0 or table[parent].id == b'Model'):
            parents.setdefault(child, parent)
    result['connections'] = count
    result['connectionsCrc'] = crc

    # Models' transforms through Blender's own functions; a world transform composed as Blender composes them, kept only where every model
    # up the chain inherits as RSrs or the scales up the chain are uniform, where the inherit type changes nothing
    model_template = template_get((b'Model', b'KFbxNode'))
    models = [(uuid, element) for uuid, element in table.items() if element is not None and element.id == b'Model']
    stride = max(1, len(models) // 100) if 'blender_scene' not in path else 1
    local = {}

    def transform(uuid):
        if uuid not in local:
            element = table[uuid]
            props = (find(element, b'Properties70'), find(model_template, b'Properties70', nil))
            data = import_fbx.blen_read_object_transform_preprocess(props, element, Matrix(), True)
            _, base, geometric = import_fbx.blen_read_object_transform_do(data)
            inherit = get_enum(props, b'InheritType', 0)
            local[uuid] = (base, geometric, inherit, list(data.sca))
        return local[uuid]

    def world(uuid):
        base, _, inherit, scale = transform(uuid)
        parent = parents.get(uuid, 0)
        if parent == 0:
            return base, True
        parent_world, comparable = world(parent)
        uniform = max(scale) - min(scale) <= 1e-6 * max(abs(v) for v in scale) if inherit != 1 else True
        parent_scale = parent_world.to_scale()
        uniform_parent = max(parent_scale) - min(parent_scale) <= 1e-6 * max(abs(v) for v in parent_scale)
        return parent_world @ base, comparable and (inherit == 1 or (inherit == 0 and uniform_parent)) and uniform is not None

    samples = []
    for index, (uuid, element) in enumerate(models):
        if index % stride:
            continue
        base, geometric, inherit, _ = transform(uuid)
        world_matrix, comparable = world(uuid)
        samples.append({'id': uuid, 'local': flat(base), 'geometric': flat(geometric), 'inherit': inherit,
                        'world': flat(world_matrix) if comparable else None})
    result['models'] = samples
    return result


result = {}
for path in FILES:
    if os.path.exists(path):
        key = os.path.relpath(path, engine).replace('\\', '/')
        result[key] = describe(path)
        print(key, result[key]['objects'], result[key]['connections'], len(result[key]['models']))

with open(os.path.join(folder, 'fbx_objects.json'), 'w') as file:
    json.dump(result, file, separators=(',', ':'))
print('DONE')
