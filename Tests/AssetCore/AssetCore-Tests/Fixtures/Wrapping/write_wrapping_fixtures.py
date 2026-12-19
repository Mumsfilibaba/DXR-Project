# Wrapping fixtures: four quads whose base colour textures wrap each of Blender's ways, Tiled repeating, Edged extending (clamping), Mirrored
# mirroring and Bordered clipping to black, written by Blender 5.2's OBJ, FBX, glTF and USD exporters, and wrapping.json with the extension
# Blender's own importer reads back from each file for each material
# Run with Blender: blender -b --factory-startup --python write_wrapping_fixtures.py -- <this folder>
import bpy, json, os, sys

folder = sys.argv[sys.argv.index('--') + 1]
MATERIALS = (('Tiled', 'REPEAT'), ('Edged', 'EXTEND'), ('Mirrored', 'MIRROR'), ('Bordered', 'CLIP'))


def build():
    bpy.ops.wm.read_factory_settings(use_empty=True)
    image = bpy.data.images.new('checker', 4, 4)
    image.pixels = [v for i in range(16) for v in ((1.0, 1.0, 1.0, 1.0) if (i + i // 4) % 2 else (0.0, 0.0, 0.0, 1.0))]
    image.filepath_raw = os.path.join(folder, 'checker.png')
    image.file_format = 'PNG'
    image.save()
    for index, (name, extension) in enumerate(MATERIALS):
        material = bpy.data.materials.new(name)
        material.use_nodes = True
        texture = material.node_tree.nodes.new('ShaderNodeTexImage')
        texture.image = image
        texture.extension = extension
        material.node_tree.links.new(texture.outputs['Color'], material.node_tree.nodes['Principled BSDF'].inputs['Base Color'])
        mesh = bpy.data.meshes.new(name)
        mesh.from_pydata([(index * 2, 0, 0), (index * 2 + 1, 0, 0), (index * 2 + 1, 1, 0), (index * 2, 1, 0)], [], [(0, 1, 2, 3)])
        mesh.uv_layers.new()
        mesh.materials.append(material)
        obj = bpy.data.objects.new(name, mesh)
        bpy.context.scene.collection.objects.link(obj)
        obj.select_set(True)


def read(name):
    bpy.ops.wm.read_factory_settings(use_empty=True)
    path = os.path.join(folder, name)
    if name.endswith('.obj'):
        bpy.ops.wm.obj_import(filepath=path)
    elif name.endswith('.fbx'):
        bpy.ops.import_scene.fbx(filepath=path)
    elif name.endswith('.glb'):
        bpy.ops.import_scene.gltf(filepath=path)
    else:
        bpy.ops.wm.usd_import(filepath=path)
    materials = {}
    for mat in bpy.data.materials:
        if not mat.users or not mat.node_tree:
            continue
        images = [n for n in mat.node_tree.nodes if n.type == 'TEX_IMAGE']
        if images:
            materials[mat.name] = images[0].extension
    return {'file': name, 'materials': materials}


for name, export in (('wrapping.obj', lambda p: bpy.ops.wm.obj_export(filepath=p, export_materials=True, path_mode='RELATIVE')),
                     ('wrapping.fbx', lambda p: bpy.ops.export_scene.fbx(filepath=p, path_mode='RELATIVE')),
                     ('wrapping.glb', lambda p: bpy.ops.export_scene.gltf(filepath=p, export_format='GLB')),
                     ('wrapping.usda', lambda p: bpy.ops.wm.usd_export(filepath=p))):
    build()
    export(os.path.join(folder, name))
readings = [read(name) for name in ('wrapping.obj', 'wrapping.fbx', 'wrapping.glb', 'wrapping.usda')]
with open(os.path.join(folder, 'wrapping.json'), 'w') as file:
    json.dump({'files': readings}, file, indent=1)
