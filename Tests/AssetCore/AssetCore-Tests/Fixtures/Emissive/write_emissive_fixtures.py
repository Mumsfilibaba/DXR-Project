# Emissive fixtures: two quads, Glow with an emission colour and strength and Lamp with an emissive texture, written by Blender 5.2's OBJ,
# FBX, glTF and USD exporters, and emissive.json with what Blender's own importer reads back from each file for each material: the emission
# colour, linear, times its strength, and whether a texture feeds it
# Run with Blender: blender -b --factory-startup --python write_emissive_fixtures.py -- <this folder>
import bpy, json, os, sys

folder = sys.argv[sys.argv.index('--') + 1]
GLOW = ((1.0, 0.5, 0.25, 1.0), 3.0)
LAMP_STRENGTH = 2.0


def material(name, colour, strength, image=None):
    material = bpy.data.materials.new(name)
    material.use_nodes = True
    principled = material.node_tree.nodes['Principled BSDF']
    principled.inputs['Emission Color'].default_value = colour
    principled.inputs['Emission Strength'].default_value = strength
    if image:
        node = material.node_tree.nodes.new('ShaderNodeTexImage')
        node.image = image
        material.node_tree.links.new(node.outputs['Color'], principled.inputs['Emission Color'])
    return material


def build():
    bpy.ops.wm.read_factory_settings(use_empty=True)
    image = bpy.data.images.new('lamp', 4, 4)
    image.pixels = [0.9, 0.6, 0.2, 1.0] * 16
    image.filepath_raw = os.path.join(folder, 'lamp.png')
    image.file_format = 'PNG'
    image.save()
    for index, (name, mat) in enumerate((('Glow', material('Glow', *GLOW)), ('Lamp', material('Lamp', (1.0, 1.0, 1.0, 1.0), LAMP_STRENGTH, image)))):
        mesh = bpy.data.meshes.new(name)
        mesh.from_pydata([(index * 2, 0, 0), (index * 2 + 1, 0, 0), (index * 2 + 1, 1, 0), (index * 2, 1, 0)], [], [(0, 1, 2, 3)])
        mesh.uv_layers.new()
        mesh.materials.append(mat)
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
        if not mat.use_nodes or not mat.node_tree or not mat.users:
            continue
        principled = next((n for n in mat.node_tree.nodes if n.type == 'BSDF_PRINCIPLED'), None)
        if not principled:
            continue
        colour = principled.inputs['Emission Color']
        strength = principled.inputs['Emission Strength'].default_value
        materials[mat.name] = {'emission': [round(c * strength, 4) for c in colour.default_value[:3]], 'strength': round(strength, 4),
                               'textured': colour.is_linked}
    return {'file': name, 'materials': materials}


build()
bpy.ops.wm.obj_export(filepath=os.path.join(folder, 'emissive.obj'), export_materials=True, path_mode='RELATIVE')
build()
bpy.ops.export_scene.fbx(filepath=os.path.join(folder, 'emissive.fbx'), path_mode='RELATIVE')
build()
bpy.ops.export_scene.gltf(filepath=os.path.join(folder, 'emissive.glb'), export_format='GLB')
build()
bpy.ops.wm.usd_export(filepath=os.path.join(folder, 'emissive.usda'))
readings = [read(name) for name in ('emissive.obj', 'emissive.fbx', 'emissive.glb', 'emissive.usda')]
with open(os.path.join(folder, 'emissive.json'), 'w') as file:
    json.dump({'glow': GLOW, 'lamp_strength': LAMP_STRENGTH, 'files': readings}, file, indent=1)
