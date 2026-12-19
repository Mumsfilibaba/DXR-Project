# Blending fixtures: four quads, Veil of alpha 0.5, Glass transmitting fully at an IOR of 1.45, Leaf cut out by a texture whose alpha is 0 or 1
# and Smoke faded by one whose alpha ramps from 0 to 1, written by Blender 5.2's OBJ, FBX, glTF and USD exporters, and blending.json with what
# Blender's own importer reads back from each file for each material: its alpha, transmission and IOR, and whether a texture drives its alpha
# Run with Blender: blender -b --factory-startup --python write_blending_fixtures.py -- <this folder>
import bpy, json, os, sys

folder = sys.argv[sys.argv.index('--') + 1]


def image(name, alphas):
    picture = bpy.data.images.new(name, 8, 8, alpha=True)
    pixels = []
    for y in range(8):
        for x in range(8):
            pixels += [0.3, 0.6, 0.2, alphas(x, y)]
    picture.pixels = pixels
    picture.filepath_raw = os.path.join(folder, name + '.png')
    picture.file_format = 'PNG'
    picture.save()
    return picture


def material(name, alpha=1.0, transmission=0.0, ior=1.5, texture=None):
    mat = bpy.data.materials.new(name)
    mat.use_nodes = True
    principled = mat.node_tree.nodes['Principled BSDF']
    principled.inputs['Alpha'].default_value = alpha
    principled.inputs['Transmission Weight'].default_value = transmission
    principled.inputs['IOR'].default_value = ior
    if texture:
        node = mat.node_tree.nodes.new('ShaderNodeTexImage')
        node.image = texture
        mat.node_tree.links.new(node.outputs['Color'], principled.inputs['Base Color'])
        mat.node_tree.links.new(node.outputs['Alpha'], principled.inputs['Alpha'])
    if alpha < 1.0 or texture:
        mat.surface_render_method = 'BLENDED'
    return mat


def build():
    bpy.ops.wm.read_factory_settings(use_empty=True)
    leaf = image('leaf', lambda x, y: 1.0 if (x + y) % 3 else 0.0)
    smoke = image('smoke', lambda x, y: x / 7.0)
    materials = [material('Veil', alpha=0.5), material('Glass', transmission=1.0, ior=1.45), material('Leaf', texture=leaf), material('Smoke', texture=smoke)]
    for index, mat in enumerate(materials):
        mesh = bpy.data.meshes.new(mat.name)
        mesh.from_pydata([(index * 2, 0, 0), (index * 2 + 1, 0, 0), (index * 2 + 1, 1, 0), (index * 2, 1, 0)], [], [(0, 1, 2, 3)])
        mesh.uv_layers.new()
        mesh.materials.append(mat)
        obj = bpy.data.objects.new(mat.name, mesh)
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
        principled = next((n for n in mat.node_tree.nodes if n.type == 'BSDF_PRINCIPLED'), None)
        if not principled:
            continue
        materials[mat.name] = {'alpha': round(principled.inputs['Alpha'].default_value, 4), 'alpha_textured': principled.inputs['Alpha'].is_linked,
                               'transmission': round(principled.inputs['Transmission Weight'].default_value, 4), 'ior': round(principled.inputs['IOR'].default_value, 4)}
    return {'file': name, 'materials': materials}


build()
bpy.ops.wm.obj_export(filepath=os.path.join(folder, 'blending.obj'), export_materials=True, path_mode='RELATIVE')
build()
bpy.ops.export_scene.fbx(filepath=os.path.join(folder, 'blending.fbx'), path_mode='RELATIVE')
build()
bpy.ops.export_scene.gltf(filepath=os.path.join(folder, 'blending.glb'), export_format='GLB')
build()
bpy.ops.wm.usd_export(filepath=os.path.join(folder, 'blending.usda'))
readings = [read(name) for name in ('blending.obj', 'blending.fbx', 'blending.glb', 'blending.usda')]
with open(os.path.join(folder, 'blending.json'), 'w') as file:
    json.dump({'files': readings}, file, indent=1)
