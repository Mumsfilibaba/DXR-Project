# Round-trip fixture for 3.19: one glTF Blender 5.2 writes with a vertex-coloured quad whose material multiplies its base colour by the colours,
# emits light and lets half of it through at an IOR of 1.33, and roundtrip.json with what Blender's own importer reads back from it
# Run with Blender: blender -b --factory-startup --python write_roundtrip_fixture.py -- <this folder>
import bpy, json, os, sys

folder = sys.argv[sys.argv.index('--') + 1]
CORNERS = [(1.0, 0.0, 0.0, 1.0), (0.0, 1.0, 0.0, 1.0), (0.0, 0.0, 1.0, 1.0), (0.25, 0.5, 0.75, 1.0)]

bpy.ops.wm.read_factory_settings(use_empty=True)
mesh = bpy.data.meshes.new('Panel')
mesh.from_pydata([(0, 0, 0), (1, 0, 0), (1, 1, 0), (0, 1, 0)], [], [(0, 1, 2, 3)])
colours = mesh.color_attributes.new('Col', 'BYTE_COLOR', 'CORNER')
for index, colour in enumerate(CORNERS):
    colours.data[index].color = colour
mesh.color_attributes.active_color = colours
material = bpy.data.materials.new('Lamp')
material.use_nodes = True
tree = material.node_tree
principled = tree.nodes['Principled BSDF']
node = tree.nodes.new('ShaderNodeVertexColor')
node.layer_name = 'Col'
tree.links.new(node.outputs['Color'], principled.inputs['Base Color'])
principled.inputs['Emission Color'].default_value = (1.0, 0.75, 0.5, 1.0)
principled.inputs['Emission Strength'].default_value = 4.0
principled.inputs['Transmission Weight'].default_value = 0.5
principled.inputs['IOR'].default_value = 1.33
mesh.materials.append(material)
obj = bpy.data.objects.new('Panel', mesh)
bpy.context.scene.collection.objects.link(obj)
obj.select_set(True)
bpy.ops.export_scene.gltf(filepath=os.path.join(folder, 'roundtrip.glb'), export_format='GLB', export_vertex_color='ACTIVE')

bpy.ops.wm.read_factory_settings(use_empty=True)
bpy.ops.import_scene.gltf(filepath=os.path.join(folder, 'roundtrip.glb'))
read = bpy.data.materials['Lamp']
principled = next(n for n in read.node_tree.nodes if n.type == 'BSDF_PRINCIPLED')
panel = next(o for o in bpy.context.scene.objects if o.type == 'MESH').data
reading = {
    'colours': sorted({tuple(round(v, 3) for v in item.color) for a in panel.color_attributes for item in a.data}),
    'emission': [round(c * principled.inputs['Emission Strength'].default_value, 4) for c in principled.inputs['Emission Color'].default_value[:3]],
    'transmission': round(principled.inputs['Transmission Weight'].default_value, 4),
    'ior': round(principled.inputs['IOR'].default_value, 4),
}
with open(os.path.join(folder, 'roundtrip.json'), 'w') as file:
    json.dump(reading, file, indent=1)
