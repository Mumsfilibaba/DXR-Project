# Height fixture: a quad whose material displaces by an image's colour, written by Blender 5.2's USD exporter, and height.json with whether
# Blender's own importer reads the displacement back. Blender's OBJ exporter writes no displacement and its FBX exporter writes it as Bump,
# which its importer reads as a normal map, so those formats are tested from the files' own specifications
# Run with Blender: blender -b --factory-startup --python write_height_fixtures.py -- <this folder>
import bpy, json, os, sys

folder = sys.argv[sys.argv.index('--') + 1]
bpy.ops.wm.read_factory_settings(use_empty=True)
image = bpy.data.images.new('bumps', 4, 4)
image.pixels = [v for i in range(16) for v in (i / 15.0, 0.5, 0.25, 1.0)]
image.filepath_raw = os.path.join(folder, 'bumps.png')
image.file_format = 'PNG'
image.save()
material = bpy.data.materials.new('Bumpy')
material.use_nodes = True
tree = material.node_tree
texture = tree.nodes.new('ShaderNodeTexImage')
texture.image = image
displacement = tree.nodes.new('ShaderNodeDisplacement')
tree.links.new(texture.outputs['Color'], displacement.inputs['Height'])
tree.links.new(displacement.outputs['Displacement'], tree.nodes['Material Output'].inputs['Displacement'])
mesh = bpy.data.meshes.new('Quad')
mesh.from_pydata([(0, 0, 0), (1, 0, 0), (1, 1, 0), (0, 1, 0)], [], [(0, 1, 2, 3)])
mesh.uv_layers.new()
mesh.materials.append(material)
obj = bpy.data.objects.new('Quad', mesh)
bpy.context.scene.collection.objects.link(obj)
obj.select_set(True)
bpy.ops.wm.usd_export(filepath=os.path.join(folder, 'height.usda'))

bpy.ops.wm.read_factory_settings(use_empty=True)
bpy.ops.wm.usd_import(filepath=os.path.join(folder, 'height.usda'))
read = bpy.data.materials['Bumpy']
output = next(n for n in read.node_tree.nodes if n.type == 'OUTPUT_MATERIAL')
with open(os.path.join(folder, 'height.json'), 'w') as file:
    json.dump({'file': 'height.usda', 'material': 'Bumpy', 'displaced': output.inputs['Displacement'].is_linked}, file, indent=1)
