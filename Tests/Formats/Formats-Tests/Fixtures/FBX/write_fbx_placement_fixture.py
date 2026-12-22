# Writes blender_placement.fbx, Blender's export of a mesh of two quads whose materials move, turn and tile their textures, placed by two
# objects, and a copy of the mesh with other materials; and fbx_placement.json, for each object the mesh's corners as [x, y, z, u, v], where
# u and v are the coordinate its material's texture is read at. Those come from Cycles, which bakes the coordinate reaching each image
# texture node to a colour, both in the scene as it's made and as Blender's own FBX importer reads it back; the two must agree. Which UV map a
# texture reads isn't in the file, as Blender's exporter doesn't write it. Run with Blender 5.2:
#   blender -b --factory-startup --python write_fbx_placement_fixture.py -- <fixture folder> <scratch folder>
import json
import math
import os
import sys

import bpy

folder, scratch = sys.argv[sys.argv.index('--') + 1:sys.argv.index('--') + 3]
bpy.ops.wm.read_factory_settings(use_empty=True)

# Emission is clamped at zero, so coordinates are baked with this added
OFFSET = 16.0


def make_material(name, location=(0.0, 0.0, 0.0), rotation=0.0, scale=(1.0, 1.0, 1.0)):
    image = bpy.data.images.new(name, 4, 4)
    image.filepath_raw = os.path.join(scratch, name + '.png')
    image.file_format = 'PNG'
    image.save()
    material = bpy.data.materials.new(name)
    material.use_nodes = True
    tree = material.node_tree
    texture = tree.nodes.new('ShaderNodeTexImage')
    texture.image = image
    tree.links.new(texture.outputs['Color'], tree.nodes['Principled BSDF'].inputs['Base Color'])
    mapping = tree.nodes.new('ShaderNodeMapping')
    mapping.vector_type = 'TEXTURE'
    mapping.inputs['Location'].default_value = location
    mapping.inputs['Rotation'].default_value = (0.0, 0.0, rotation)
    mapping.inputs['Scale'].default_value = scale
    tree.links.new(mapping.outputs['Vector'], texture.inputs['Vector'])
    source = tree.nodes.new('ShaderNodeTexCoord')
    tree.links.new(source.outputs['UV'], mapping.inputs['Vector'])
    return material


def bake_coordinates():
    scene = bpy.context.scene
    scene.render.engine = 'CYCLES'
    scene.cycles.device = 'CPU'
    scene.cycles.samples = 1
    scene.render.bake.target = 'VERTEX_COLORS'
    results = {}
    restore = []
    for material in bpy.data.materials:
        if not material.node_tree:
            continue
        tree = material.node_tree
        texture = next(node for node in tree.nodes if node.type == 'TEX_IMAGE')
        output = next(node for node in tree.nodes if node.type == 'OUTPUT_MATERIAL')
        surface = output.inputs['Surface'].links[0].from_socket
        add = tree.nodes.new('ShaderNodeVectorMath')
        add.inputs[1].default_value = (OFFSET, OFFSET, OFFSET)
        if texture.inputs['Vector'].links:
            tree.links.new(texture.inputs['Vector'].links[0].from_socket, add.inputs[0])
        else:
            source = tree.nodes.new('ShaderNodeTexCoord')
            tree.links.new(source.outputs['UV'], add.inputs[0])
        emission = tree.nodes.new('ShaderNodeEmission')
        tree.links.new(add.outputs[0], emission.inputs['Color'])
        tree.links.new(emission.outputs[0], output.inputs['Surface'])
        restore.append((tree, surface, output, add, emission))

    for item in sorted((o for o in scene.objects if o.type == 'MESH'), key=lambda o: o.name):
        mesh = item.data
        baked = mesh.color_attributes.new('Baked', 'FLOAT_COLOR', 'CORNER')
        mesh.color_attributes.active_color = baked
        bpy.ops.object.select_all(action='DESELECT')
        item.select_set(True)
        bpy.context.view_layer.objects.active = item
        bpy.ops.object.bake(type='EMIT')
        baked = mesh.color_attributes['Baked']
        results[item.name] = [[*mesh.vertices[loop.vertex_index].co, baked.data[loop.index].color[0] - OFFSET, baked.data[loop.index].color[1] - OFFSET] for loop in mesh.loops]
        mesh.color_attributes.remove(baked)

    for tree, surface, output, add, emission in restore:
        tree.links.new(surface, output.inputs['Surface'])
        tree.nodes.remove(add)
        tree.nodes.remove(emission)
    return results


mesh = bpy.data.meshes.new('Sheet')
mesh.from_pydata([(0, 0, 0), (1, 0, 0), (1, 1, 0), (0, 1, 0), (2, 0, 0), (2, 1, 0)], [], [(0, 1, 2, 3), (1, 4, 5, 2)])
layer = mesh.uv_layers.new(name='UVMap')
for index, uv in enumerate([(0, 0), (1, 0), (1, 1), (0, 1), (0.25, 0), (0.75, 0.125), (0.75, 1), (0.25, 0.875)]):
    layer.data[index].uv = uv

plain = make_material('Plain')
moved = make_material('Moved', (0.25, 0.5, 0.0), math.radians(30.0), (0.5, 0.25, 1.0))
flipped = make_material('Flipped', (1.0, 0.0, 0.0), 0.0, (-1.0, 2.0, 1.0))
tiled = make_material('Tiled', (0.0, 0.0, 0.0), 0.0, (0.25, 0.25, 1.0))
mesh.polygons[1].material_index = 1
other = mesh.copy()
mesh.materials.append(moved)
mesh.materials.append(flipped)
other.materials.append(plain)
other.materials.append(tiled)

sheet = bpy.data.objects.new('Sheet', mesh)
twin = bpy.data.objects.new('Twin', other)
copy = bpy.data.objects.new('Copy', mesh)
for index, item in enumerate((sheet, twin, copy)):
    item.location = (0.0, 2.0 * index, 0.0)
    bpy.context.collection.objects.link(item)

made = bake_coordinates()
path = os.path.join(folder, 'blender_placement.fbx')
bpy.ops.object.select_all(action='SELECT')
bpy.ops.export_scene.fbx(filepath=path, use_selection=True, path_mode='STRIP', bake_anim=False)

bpy.ops.wm.read_factory_settings(use_empty=True)
bpy.ops.import_scene.fbx(filepath=path)
read = bake_coordinates()
for name, corners in made.items():
    for left, right in zip(corners, read[name]):
        if any(abs(a - b) > 1.0e-4 for a, b in zip(left, right)):
            print('DIFFERS', name, left, right)

with open(os.path.join(folder, 'fbx_placement.json'), 'w') as file:
    json.dump({name: [[round(value, 5) for value in corner] for corner in corners] for name, corners in made.items()}, file, indent=1)
print('DONE', {name: len(corners) for name, corners in read.items()})
