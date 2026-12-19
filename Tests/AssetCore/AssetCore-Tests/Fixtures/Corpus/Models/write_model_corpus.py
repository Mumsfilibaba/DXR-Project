# The model corpus the AssetCore Corpus test imports, and Blender's reading of each file as the reference:
#   blender_scene.obj, Blender/blender_scene.gltf and blender_scene.glb  a scene Blender writes three ways: a textured crate, a ball parented
#              to it, a floor of one seven-sided face, a camera, a point light and a sun (OBJ keeps the meshes and materials alone)
#   Khronos/   Khronos glTF samples (README.md for their licences and attribution)
# models.json lists, for each file, what Blender's importer reads of it: the objects with meshes, the triangles of their faces, the bounds of
# the vertices those faces use in the file's own Y-up space, each material's name, base colour and (for glTF) metallic and roughness when no
# texture drives them (only those the file declares, not one Blender adds), the cameras and lights, and whether a mesh is skinned, whose
# bind pose Blender doesn't keep.
# Run with Blender: blender -b --factory-startup --python write_model_corpus.py -- <this folder>
import json
import os
import struct
import sys

import bpy
from mathutils import Vector

# Files the importer refuses until a later step, with why: UnlitTest requires KHR_materials_unlit, which the importer reads (as lit) only when
# a file doesn't require it
REFUSED = {'Khronos/UnlitTest.glb': ('KHR_materials_unlit', '3.18')}
# Files the importer reads but the model factory refuses until a later step: a mesh of points alone stops the whole import
FACTORY_REFUSED = {'Khronos/MeshPrimitiveModes/MeshPrimitiveModes.gltf': ('has no vertices', '3.18')}

KHRONOS = ['AlphaBlendModeTest.glb', 'BoxVertexColors.glb', 'EmissiveStrengthTest.glb', 'MetalRoughSpheresNoTextures.glb', 'MultiUVTest.glb',
           'OrientationTest.glb', 'TextureCoordinateTest.glb', 'UnlitTest.glb', 'VertexColorTest.glb', 'Cameras/Cameras.gltf',
           'MeshPrimitiveModes/MeshPrimitiveModes.gltf', 'SimpleSkin/SimpleSkin.gltf', 'SimpleSparseAccessor/SimpleSparseAccessor.gltf',
           'TextureTransformTest/TextureTransformTest.gltf']


def material(name, colour, metallic, roughness, image=None):
    result = bpy.data.materials.new(name)
    result.use_nodes = True
    principled = result.node_tree.nodes['Principled BSDF']
    principled.inputs['Base Color'].default_value = (*colour, 1.0)
    principled.inputs['Metallic'].default_value = metallic
    principled.inputs['Roughness'].default_value = roughness
    if image:
        texture = result.node_tree.nodes.new('ShaderNodeTexImage')
        texture.image = image
        result.node_tree.links.new(texture.outputs['Color'], principled.inputs['Base Color'])
    return result


def build_scene(folder):
    bpy.ops.wm.read_factory_settings(use_empty=True)
    wood = bpy.data.images.new('wood', 8, 8)
    wood.pixels = [v for i in range(64) for v in ((0.4 + 0.05 * (i % 8), 0.25, 0.1, 1.0))]
    wood.filepath_raw = os.path.join(folder, 'wood.png')
    wood.file_format = 'PNG'
    wood.save()

    bpy.ops.mesh.primitive_cube_add(size=2.0, location=(1.0, 2.0, 0.5), rotation=(0.0, 0.0, 0.5235988), scale=(1.0, 1.0, 0.5))
    crate = bpy.context.active_object
    crate.name = 'Crate'
    crate.data.materials.append(material('Wood', (1.0, 1.0, 1.0), 0.0, 0.6, wood))

    bpy.ops.mesh.primitive_uv_sphere_add(segments=12, ring_count=6, radius=0.5, location=(0.0, 0.0, 0.0))
    ball = bpy.context.active_object
    ball.name = 'Ball'
    ball.data.materials.append(material('Chrome', (0.8, 0.8, 0.9), 1.0, 0.2))
    ball.parent = crate
    ball.location = (0.0, 0.0, 2.0)

    bpy.ops.mesh.primitive_circle_add(vertices=7, radius=3.0, fill_type='NGON', location=(0.0, 0.0, 0.0))
    floor = bpy.context.active_object
    floor.name = 'Floor'
    floor.data.materials.append(material('Paint', (0.2, 0.5, 0.1), 0.0, 0.9))

    bpy.ops.object.camera_add(location=(6.0, -6.0, 4.0), rotation=(1.1, 0.0, 0.785))
    bpy.context.active_object.name = 'Shot'
    bpy.ops.object.light_add(type='POINT', location=(2.0, -1.0, 3.0))
    bpy.context.active_object.name = 'Lamp'
    bpy.ops.object.light_add(type='SUN', location=(0.0, 0.0, 10.0))
    bpy.context.active_object.name = 'Sun'

    bpy.ops.wm.obj_export(filepath=os.path.join(folder, 'blender_scene.obj'), export_materials=True, path_mode='RELATIVE')
    os.makedirs(os.path.join(folder, 'Blender'), exist_ok=True)
    bpy.ops.export_scene.gltf(filepath=os.path.join(folder, 'Blender', 'blender_scene.gltf'), export_format='GLTF_SEPARATE', export_cameras=True, export_lights=True)
    bpy.ops.export_scene.gltf(filepath=os.path.join(folder, 'blender_scene.glb'), export_format='GLB', export_cameras=True, export_lights=True)


def gltf_materials(path):
    # The materials a glTF declares, so a material Blender's importer adds (DefaultMaterial, for vertex colours without one) isn't counted
    with open(path, 'rb') as file:
        data = file.read()
    if data[:4] == b'glTF':
        length = struct.unpack('<I', data[12:16])[0]
        data = data[20:20 + length]
    return [item.get('name') for item in json.loads(data.decode('utf-8')).get('materials', [])]


def read(folder, name):
    # Blender's reading of a file: its mesh objects' faces in the file's Y-up space, (x, z, -y) of Blender's Z-up
    bpy.ops.wm.read_factory_settings(use_empty=True)
    path = os.path.join(folder, name)
    if name.endswith('.obj'):
        bpy.ops.wm.obj_import(filepath=path)
    else:
        bpy.ops.import_scene.gltf(filepath=path)
    triangles, meshes, skinned = 0, 0, False
    low, high = [float('inf')] * 3, [float('-inf')] * 3
    used = []
    for obj in bpy.context.scene.objects:
        # Blender's own helpers, such as the sphere it shapes bones with, aren't the file's
        if obj.type != 'MESH' or any(c.name == 'glTF_not_exported' for c in obj.users_collection):
            continue
        meshes += 1
        skinned = skinned or any(m.type == 'ARMATURE' for m in obj.modifiers)
        mesh = obj.data
        mesh.calc_loop_triangles()
        triangles += len(mesh.loop_triangles)
        corners = {i for t in mesh.loop_triangles for i in t.vertices}
        for index in corners:
            p = obj.matrix_world @ mesh.vertices[index].co
            q = (p.x, p.z, -p.y)
            low = [min(a, b) for a, b in zip(low, q)]
            high = [max(a, b) for a, b in zip(high, q)]
        for slot in obj.material_slots:
            if slot.material and slot.material not in used:
                used.append(slot.material)
    declared = None if name.endswith('.obj') else gltf_materials(path)
    materials = []
    for item in used:
        if declared is not None and item.name not in declared:
            continue
        entry = {'name': item.name}
        principled = item.node_tree.nodes.get('Principled BSDF') if item.use_nodes and item.node_tree else None
        if principled:
            for key, socket in (('base', 'Base Color'), ('metallic', 'Metallic'), ('roughness', 'Roughness')):
                value = principled.inputs[socket]
                if not value.is_linked:
                    entry[key] = list(value.default_value)[:3] if key == 'base' else value.default_value
        materials.append(entry)
    return {'file': name.replace(os.sep, '/'), 'mesh_objects': meshes, 'triangles': triangles, 'skinned': skinned,
            'bounds': [low, high] if triangles else None, 'materials': materials,
            'images': len([i for i in bpy.data.images if i.users and i.type == 'IMAGE']),
            'cameras': len([o for o in bpy.context.scene.objects if o.type == 'CAMERA']),
            'lights': len([o for o in bpy.context.scene.objects if o.type == 'LIGHT'])}


if __name__ == '__main__':
    folder = sys.argv[sys.argv.index('--') + 1]
    build_scene(folder)
    files = ['blender_scene.obj', 'Blender/blender_scene.gltf', 'blender_scene.glb'] + ['Khronos/' + name for name in KHRONOS]
    models = [read(folder, name) for name in files]
    for model in models:
        if model['file'] in REFUSED:
            model['refused'], model['until'] = REFUSED[model['file']]
        if model['file'] in FACTORY_REFUSED:
            model['factory_refused'], model['until'] = FACTORY_REFUSED[model['file']]
    with open(os.path.join(folder, 'models.json'), 'w') as file:
        json.dump({'models': models}, file, indent=1)
    print('WROTE', len(models))
