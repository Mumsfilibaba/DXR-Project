# Writes blender_textures.fbx, Blender's export of two materials with image textures embedded in the file, and fbx_materials.json, what
# Blender's FBX importer reads of materials, textures and videos through its own functions: each material's shading model, the properties
# blen_read_material reads (with the Phong template, as Blender takes it, and without any template), and the textures connected to its
# properties; each texture's file names, UV set, wrap modes, translation, rotation and scaling, and its video; and each video's embedded
# content as its length and CRC-32. For blender_textures.fbx and the corners.fbx that write_fbx_geometry_fixtures.py writes everything, and up
# to 40 of each of the sample scenes'. Run with Blender 5.2:
#   blender -b --factory-startup --python write_fbx_material_fixtures.py -- <engine folder> <fixture folder> <scratch folder>
import json
import os
import sys
import zlib

import bpy

sys.path.append(os.path.join(os.path.dirname(bpy.__file__), '..', '..', 'addons_core'))
from io_scene_fbx import import_fbx, parse_fbx  # noqa: E402

engine, folder, scratch = sys.argv[sys.argv.index('--') + 1:sys.argv.index('--') + 4]
nil = parse_fbx.FBXElem(b'', (), (), ())

# Two materials, each an image texture on its base colour, one also on its roughness through a mapping node
bpy.ops.wm.read_factory_settings(use_empty=True)
for index, (name, colour) in enumerate((('Brick', (0.8, 0.3, 0.2, 1.0)), ('Moss', (0.2, 0.6, 0.3, 1.0)))):
    image = bpy.data.images.new(name + 'Image', 8, 8)
    image.generated_color = colour
    image.filepath_raw = os.path.join(scratch, name + '.png')
    image.file_format = 'PNG'
    image.save()
    material = bpy.data.materials.new(name)
    material.use_nodes = True
    shader = material.node_tree.nodes['Principled BSDF']
    texture = material.node_tree.nodes.new('ShaderNodeTexImage')
    texture.image = image
    material.node_tree.links.new(texture.outputs['Color'], shader.inputs['Base Color'])
    if index == 1:
        material.node_tree.links.new(texture.outputs['Alpha'], shader.inputs['Roughness'])
    bpy.ops.mesh.primitive_plane_add(location=(index * 3, 0, 0))
    bpy.context.object.data.materials.append(material)
textures_path = os.path.join(folder, 'blender_textures.fbx')
bpy.ops.export_scene.fbx(filepath=textures_path, path_mode='COPY', embed_textures=True)

PROPERTIES = (('DiffuseColor', 3), ('SpecularFactor', 1), ('Shininess', 1), ('TransparencyFactor', 1), ('Opacity', 1), ('TransparentColor', 3),
              ('ReflectionFactor', 1), ('BumpFactor', 1), ('EmissiveFactor', 1), ('EmissiveColor', 3))


def describe(path, everything):
    root, _ = parse_fbx.parse(path)
    find = import_fbx.elem_find_first
    templates = {}
    definitions = find(root, b'Definitions')
    for definition in (definitions.elems if definitions else ()):
        for template in definition.elems:
            if definition.id == b'ObjectType' and template.id == b'PropertyTemplate':
                templates[(definition.props[0], template.props[0])] = template

    def template_get(key):
        found = templates.get(key, nil)
        return found if found is not nil else templates.get((key[0], key[1][1:]), nil)

    table = {import_fbx.elem_uuid(e): e for e in find(root, b'Objects').elems}
    links = {}
    videos = {}
    for link in find(root, b'Connections').elems:
        if link.props_type[1:3] == b'LL' and link.props[1] in table and link.props[2] in table:
            child, parent = table[link.props[1]], table[link.props[2]]
            if link.props[0] == b'OP' and child.id in (b'Texture', b'LayeredTexture', b'ProceduralTexture'):
                links.setdefault(link.props[2], []).append([link.props[1], link.props[3].decode('utf-8', 'replace')])
            if link.props[0] == b'OO' and child.id == b'Video' and parent.id == b'Texture':
                videos.setdefault(link.props[2], link.props[1])

    material_template = template_get((b'Material', b'KFbxSurfacePhong'))
    texture_template = template_get((b'Texture', b'KFbxFileTexture'))
    result = {'materials': [], 'textures': [], 'videos': []}
    for uuid, element in table.items():
        if element.id == b'Material' and (everything or len(result['materials']) < 40):
            own = (find(element, b'Properties70'), nil)
            props = (own[0], find(material_template, b'Properties70', nil))
            entry = {'id': uuid, 'shading': (import_fbx.elem_find_first_string(element, b'ShadingModel') or '').lower(), 'links': links.get(uuid, []),
                     'templated': {}, 'own': {}}
            for name, size in PROPERTIES:
                key = name.encode()
                getter = import_fbx.elem_props_get_color_rgb if size == 3 else import_fbx.elem_props_get_number
                entry['templated'][name] = list(getter(props, key, None) or []) if size == 3 else getter(props, key, None)
                entry['own'][name] = list(getter(own, key, None) or []) if size == 3 else getter(own, key, None)
            result['materials'].append(entry)
        elif element.id == b'Texture' and (everything or len(result['textures']) < 40):
            props = (find(element, b'Properties70'), find(texture_template, b'Properties70', nil))
            result['textures'].append({
                'id': uuid, 'fileName': import_fbx.elem_find_first_string(element, b'FileName') or import_fbx.elem_find_first_string(element, b'Filename') or '',
                'relativeFileName': import_fbx.elem_find_first_string(element, b'RelativeFilename') or '',
                'uvSet': import_fbx.elem_props_find_first(props, b'UVSet') and props_string(props, b'UVSet'),
                'wrapU': import_fbx.elem_props_get_enum(props, b'WrapModeU', 0), 'wrapV': import_fbx.elem_props_get_enum(props, b'WrapModeV', 0),
                'translation': list(import_fbx.elem_props_get_vector_3d(props, b'Translation', (0.0, 0.0, 0.0))),
                'rotation': list(import_fbx.elem_props_get_vector_3d(props, b'Rotation', (0.0, 0.0, 0.0))),
                'scaling': list(import_fbx.elem_props_get_vector_3d(props, b'Scaling', (1.0, 1.0, 1.0))), 'video': videos.get(uuid, 0)})
        elif element.id == b'Video' and (everything or len(result['videos']) < 40):
            content = import_fbx.elem_find_first_bytes(element, b'Content') or b''
            result['videos'].append({'id': uuid, 'contentSize': len(content), 'contentCrc': zlib.crc32(content)})
    return result


def props_string(props, key):
    found = import_fbx.elem_props_find_first(props, key)
    return found.props[4].decode('utf-8', 'replace') if found and len(found.props) > 4 else ''


result = {}
for path, everything in [(textures_path, True), (os.path.join(folder, 'corners.fbx'), True)] + [(os.path.join(engine, 'Assets', 'Scenes', p), False) for p in (
        'Bistro/BistroExterior.fbx', 'EmeraldSquare/EmeraldSquare_Day.fbx', 'SunTemple/SunTemple.fbx')]:
    if os.path.exists(path):
        key = os.path.relpath(path, engine).replace('\\', '/')
        result[key] = describe(path, everything)
        print(key, len(result[key]['materials']), len(result[key]['textures']), len(result[key]['videos']))

with open(os.path.join(folder, 'fbx_materials.json'), 'w') as file:
    json.dump(result, file, separators=(',', ':'))
print('DONE')
