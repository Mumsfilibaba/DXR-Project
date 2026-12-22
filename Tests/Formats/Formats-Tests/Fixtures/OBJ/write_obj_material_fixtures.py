# Writes classic.obj and classic.mtl, by hand, a triangle per material of MTL's classic statements and its PBR extension, with small images
# beside them (a grey bump map and a coloured normal map among them); and blender_materials.obj and .mtl, Blender's own export of
# Principled materials. obj_materials.json holds what Blender's OBJ importer reads back from each file, per material: its base colour,
# roughness, metalness, index of refraction, alpha, emission and normal, each a value or the image that drives it, with a normal map's
# strength and the base colour's coordinate scale and offset. Run with Blender 5.2:
#   blender -b --factory-startup --python write_obj_material_fixtures.py -- <fixture folder>
import json
import os
import sys

import bpy

folder = sys.argv[sys.argv.index('--') + 1]
images = os.path.join(folder, 'images')
os.makedirs(images, exist_ok=True)


def write_image(name, colour):
    image = bpy.data.images.new(name, 4, 4, alpha=True)
    image.pixels = list(colour) * 16
    image.filepath_raw = os.path.join(images, name + '.png')
    image.file_format = 'PNG'
    image.save()


write_image('base', (0.9, 0.5, 0.2, 1.0))
write_image('grey_bump', (0.5, 0.5, 0.5, 1.0))
write_image('tangent_space', (0.5, 0.5, 1.0, 1.0))
for name in ('spec', 'rough', 'metal', 'pr', 'pm', 'emit', 'mask', 'height', 'ambient', 'normal_map'):
    write_image(name, (0.3, 0.3, 0.3, 1.0))

MTL = """newmtl Classic
Ka 0.2 0.2 0.2
Kd 0.8 0.4 0.2
Ks 0.5 0.5 0.5
Ns 250
Ni 1.45
d 0.75
illum 2
Ke 0.1 0.2 0.3
newmtl Transparent
Kd 1 1 1
Tr 0.25
newmtl Pbr
Kd 0.3 0.6 0.9
Pr 0.35
Pm 0.8
newmtl Mirror
Kd 0.5 0.5 0.5
illum 3
newmtl Mapped
Kd 0.4 0.4 0.4
map_Kd -s 2 3 1 -o 0.5 0.25 0 images/base.png
map_Ks images/spec.png
map_Ns images/rough.png
map_refl images/metal.png
map_Ke images/emit.png
map_Bump -bm 0.5 images/tangent_space.png
newmtl Extension
map_Pr images/pr.png
map_Pm images/pm.png
map_d images/mask.png
norm images/normal_map.png
newmtl Bumpy
map_Bump images/grey_bump.png
map_Ka images/ambient.png
newmtl Displaced
disp images/height.png
newmtl Empty
"""
with open(os.path.join(folder, 'classic.mtl'), 'w') as file:
    file.write(MTL)

names = [line.split()[1] for line in MTL.splitlines() if line.startswith('newmtl')]
with open(os.path.join(folder, 'classic.obj'), 'w') as file:
    file.write('mtllib classic.mtl\nv 0 0 0\nv 1 0 0\nv 0 1 0\nvt 0 0\nvt 1 0\nvt 0 1\nvn 0 0 1\n')
    for name in names:
        file.write('usemtl %s\nf 1/1/1 2/2/1 3/3/1\n' % name)

# Blender's export of Principled materials: plain values, and an image of each kind
bpy.ops.wm.read_factory_settings(use_empty=True)
specs = {
    'Painted': dict(base=(0.6, 0.3, 0.1, 1.0), roughness=0.4, metallic=0.0, ior=1.45, alpha=1.0),
    'Steel': dict(base=(0.7, 0.7, 0.75, 1.0), roughness=0.2, metallic=1.0, ior=1.5, alpha=1.0),
    'Glassy': dict(base=(0.9, 0.9, 1.0, 1.0), roughness=0.05, metallic=0.0, ior=1.5, alpha=0.4),
    'Textured': dict(base=None, roughness=None, metallic=None, ior=1.5, alpha=1.0),
}
for index, (name, spec) in enumerate(specs.items()):
    mesh = bpy.data.meshes.new(name)
    mesh.from_pydata([(index * 2, 0, 0), (index * 2 + 1, 0, 0), (index * 2, 1, 0)], [], [(0, 1, 2)])
    mesh.uv_layers.new()
    obj = bpy.data.objects.new(name, mesh)
    bpy.context.collection.objects.link(obj)
    material = bpy.data.materials.new(name)
    material.use_nodes = True
    principled = material.node_tree.nodes['Principled BSDF']
    if spec['base']:
        principled.inputs['Base Color'].default_value = spec['base']
        principled.inputs['Roughness'].default_value = spec['roughness']
        principled.inputs['Metallic'].default_value = spec['metallic']
    else:
        for socket, image in (('Base Color', 'base'), ('Roughness', 'rough'), ('Metallic', 'metal')):
            node = material.node_tree.nodes.new('ShaderNodeTexImage')
            node.image = bpy.data.images.load(os.path.join(images, image + '.png'))
            if socket != 'Base Color':
                node.image.colorspace_settings.name = 'Non-Color'
            material.node_tree.links.new(node.outputs['Color'], principled.inputs[socket])
        normal = material.node_tree.nodes.new('ShaderNodeNormalMap')
        normal.inputs['Strength'].default_value = 0.7
        node = material.node_tree.nodes.new('ShaderNodeTexImage')
        node.image = bpy.data.images.load(os.path.join(images, 'tangent_space.png'))
        node.image.colorspace_settings.name = 'Non-Color'
        material.node_tree.links.new(node.outputs['Color'], normal.inputs['Color'])
        material.node_tree.links.new(normal.outputs['Normal'], principled.inputs['Normal'])
    principled.inputs['IOR'].default_value = spec['ior']
    principled.inputs['Alpha'].default_value = spec['alpha']
    mesh.materials.append(material)
bpy.ops.wm.obj_export(filepath=os.path.join(folder, 'blender_materials.obj'), export_materials=True, path_mode='RELATIVE')


def describe(path):
    bpy.ops.wm.read_factory_settings(use_empty=True)
    bpy.ops.wm.obj_import(filepath=path)
    result = {}
    for material in bpy.data.materials:
        if not material.node_tree:
            continue
        principled = next(node for node in material.node_tree.nodes if node.type == 'BSDF_PRINCIPLED')
        info = {}
        for socket in ('Base Color', 'Roughness', 'Metallic', 'IOR', 'Alpha', 'Emission Color', 'Emission Strength', 'Normal'):
            input = principled.inputs[socket]
            if input.is_linked:
                node = input.links[0].from_node
                entry = {}
                if node.type == 'NORMAL_MAP':
                    entry['strength'] = node.inputs['Strength'].default_value
                    node = node.inputs['Color'].links[0].from_node
                entry['image'] = os.path.splitext(os.path.basename(node.image.filepath))[0]
                entry['socket'] = input.links[0].from_socket.name
                mapping = node.inputs['Vector'].links[0].from_node if node.inputs['Vector'].is_linked else None
                if mapping and mapping.type == 'MAPPING':
                    entry['offset'] = list(mapping.inputs['Location'].default_value)[:2]
                    entry['scale'] = list(mapping.inputs['Scale'].default_value)[:2]
                info[socket] = entry
            elif socket != 'Normal':
                value = input.default_value
                info[socket] = list(value)[:3] if hasattr(value, '__len__') else value
        result[material.name] = info
    return result


output = {name: describe(os.path.join(folder, name)) for name in ('classic.obj', 'blender_materials.obj')}
with open(os.path.join(folder, 'obj_materials.json'), 'w') as file:
    json.dump(output, file, indent=1)
print('wrote', {name: sorted(materials) for name, materials in output.items()})
