# Writes blender_pbr.fbx, Blender's export of Principled BSDF materials (values alone, roughness, metallic, normal and emission textures, and a
# leaf whose base colour's alpha is its alpha), and fbx_pbr.json, what Blender's own FBX importer reads back of each: base colour,
# roughness, metallic, alpha, emission colour and strength, and the image each socket's texture holds. Run with Blender 5.2:
#   blender -b --factory-startup --python write_fbx_pbr_fixtures.py -- <fixture folder> <scratch folder>
import json
import os
import sys

import bpy

folder, scratch = sys.argv[sys.argv.index('--') + 1:sys.argv.index('--') + 3]
bpy.ops.wm.read_factory_settings(use_empty=True)


def make_image(name, colour, alpha=None):
    image = bpy.data.images.new(name, 8, 8, alpha=alpha is not None)
    pixels = []
    for index in range(64):
        a = 1.0 if alpha is None else (1.0 if (index % 8) < 4 else 0.0)
        pixels.extend([colour[0], colour[1], colour[2], a])
    image.pixels = pixels
    image.filepath_raw = os.path.join(scratch, name + '.png')
    image.file_format = 'PNG'
    image.save()
    return image


def make_material(name):
    material = bpy.data.materials.new(name)
    material.use_nodes = True
    return material, material.node_tree.nodes['Principled BSDF'], material.node_tree


def link_image(tree, image, socket, non_colour=False, output='Color'):
    node = tree.nodes.new('ShaderNodeTexImage')
    node.image = image
    if non_colour:
        image.colorspace_settings.name = 'Non-Color'
    tree.links.new(node.outputs[output], socket)
    return node


materials = []

painted, shader, tree = make_material('Painted')
shader.inputs['Base Color'].default_value = (0.2, 0.4, 0.6, 1.0)
shader.inputs['Roughness'].default_value = 0.35
shader.inputs['Metallic'].default_value = 0.6
shader.inputs['Emission Color'].default_value = (1.0, 0.5, 0.25, 1.0)
shader.inputs['Emission Strength'].default_value = 2.0
materials.append(painted)

textured, shader, tree = make_material('Textured')
link_image(tree, make_image('TexturedBase', (0.8, 0.3, 0.2)), shader.inputs['Base Color'])
link_image(tree, make_image('TexturedRough', (0.5, 0.5, 0.5)), shader.inputs['Roughness'], True)
link_image(tree, make_image('TexturedMetal', (0.9, 0.9, 0.9)), shader.inputs['Metallic'], True)
normal_map = tree.nodes.new('ShaderNodeNormalMap')
link_image(tree, make_image('TexturedNormal', (0.5, 0.5, 1.0)), normal_map.inputs['Color'], True)
tree.links.new(normal_map.outputs['Normal'], shader.inputs['Normal'])
materials.append(textured)

leaf, shader, tree = make_material('Leaf')
leaf_image = make_image('LeafBase', (0.2, 0.6, 0.1), alpha=True)
node = link_image(tree, leaf_image, shader.inputs['Base Color'])
tree.links.new(node.outputs['Alpha'], shader.inputs['Alpha'])
materials.append(leaf)

for index, material in enumerate(materials):
    bpy.ops.mesh.primitive_plane_add(location=(index * 3, 0, 0))
    bpy.context.object.data.materials.append(material)

path = os.path.join(folder, 'blender_pbr.fbx')
bpy.ops.export_scene.fbx(filepath=path, path_mode='COPY', embed_textures=True)

# Read back with Blender's importer, as the import has to read it
bpy.ops.wm.read_factory_settings(use_empty=True)
bpy.ops.import_scene.fbx(filepath=path)
from bpy_extras import node_shader_utils  # noqa: E402

result = {}
for material in bpy.data.materials:
    wrap = node_shader_utils.PrincipledBSDFWrapper(material, is_readonly=True)

    def image_of(texture):
        return os.path.splitext(os.path.basename(texture.image.name))[0] if texture and texture.image else None

    result[material.name] = {
        'BaseColor': list(wrap.base_color),
        'Roughness': wrap.roughness,
        'Metallic': wrap.metallic,
        'Alpha': wrap.alpha,
        'EmissionColor': list(wrap.emission_color),
        'EmissionStrength': wrap.emission_strength,
        'BaseColorTexture': image_of(wrap.base_color_texture),
        'RoughnessTexture': image_of(wrap.roughness_texture),
        'MetallicTexture': image_of(wrap.metallic_texture),
        'NormalTexture': image_of(wrap.normalmap_texture),
        'AlphaTexture': image_of(wrap.alpha_texture),
    }

with open(os.path.join(folder, 'fbx_pbr.json'), 'w') as file:
    json.dump(result, file, indent=1)
print('wrote', sorted(result))
