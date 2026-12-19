# Vertex colour fixtures: two quads whose corners hold known linear colours, one with alpha below 1 and one shared corner coloured differently
# on each side, written by Blender 5.2's OBJ, FBX, glTF, USD and Alembic exporters, and colours.json with the distinct colours Blender's own
# importer reads back from each file, linear and rounded to 1/1000. colours_cd.abc names the attribute Cd, as Houdini does, and the json
# keeps the values Blender writes for it, its byte colours' sRGB encoding, which an importer reading Cd as linear takes as they are
# Run with Blender: blender -b --factory-startup --python write_colour_fixtures.py -- <this folder>
import bpy, json, os, sys

folder = sys.argv[sys.argv.index('--') + 1]
CORNERS = [(0.2, 0.5, 0.05, 1.0), (1.0, 0.0, 0.0, 1.0), (0.0, 0.0, 0.0, 1.0), (0.0, 0.25, 1.0, 0.5),
           (0.9, 0.9, 0.1, 1.0), (0.0, 1.0, 0.0, 1.0), (0.5, 0.5, 0.5, 1.0), (0.05, 0.05, 0.05, 0.25)]


def build(name='Col'):
    bpy.ops.wm.read_factory_settings(use_empty=True)
    mesh = bpy.data.meshes.new('Quads')
    mesh.from_pydata([(0, 0, 0), (1, 0, 0), (1, 1, 0), (0, 1, 0), (2, 0, 0), (2, 1, 0)], [], [(0, 1, 2, 3), (1, 4, 5, 2)])
    attribute = mesh.color_attributes.new(name, 'BYTE_COLOR', 'CORNER')
    for index, colour in enumerate(CORNERS):
        attribute.data[index].color = colour
    mesh.color_attributes.active_color = attribute
    mesh.color_attributes.render_color_index = 0
    material = bpy.data.materials.new('Painted')
    material.use_nodes = True
    tree = material.node_tree
    node = tree.nodes.new('ShaderNodeVertexColor')
    node.layer_name = name
    tree.links.new(node.outputs['Color'], tree.nodes['Principled BSDF'].inputs['Base Color'])
    mesh.materials.append(material)
    obj = bpy.data.objects.new('Quads', mesh)
    bpy.context.scene.collection.objects.link(obj)
    bpy.context.view_layer.objects.active = obj
    obj.select_set(True)
    return sorted({tuple(round(v, 4) for v in item.color_srgb) for item in attribute.data})


def read(name):
    bpy.ops.wm.read_factory_settings(use_empty=True)
    path = os.path.join(folder, name)
    if name.endswith('.obj'):
        bpy.ops.wm.obj_import(filepath=path)
    elif name.endswith('.fbx'):
        bpy.ops.import_scene.fbx(filepath=path)
    elif name.endswith('.glb'):
        bpy.ops.import_scene.gltf(filepath=path)
    elif name.endswith('.usda'):
        bpy.ops.wm.usd_import(filepath=path)
    else:
        bpy.ops.wm.alembic_import(filepath=path)
    colours = set()
    names = []
    for obj in bpy.context.scene.objects:
        if obj.type != 'MESH':
            continue
        for attribute in obj.data.color_attributes:
            names.append(attribute.name)
            for item in attribute.data:
                colours.add(tuple(round(v, 3) for v in item.color))
    return {'file': name, 'attributes': names, 'colours': sorted(colours)}


build()
bpy.ops.wm.obj_export(filepath=os.path.join(folder, 'colours.obj'), export_colors=True, export_materials=False)
bpy.ops.export_scene.fbx(filepath=os.path.join(folder, 'colours.fbx'), colors_type='SRGB')
build()
bpy.ops.export_scene.gltf(filepath=os.path.join(folder, 'colours.glb'), export_format='GLB', export_vertex_color='ACTIVE')
build()
bpy.ops.wm.usd_export(filepath=os.path.join(folder, 'colours.usda'))
build()
bpy.ops.wm.alembic_export(filepath=os.path.join(folder, 'colours.abc'), start=1, end=1, vcolors=True)
cd_values = build('Cd')
bpy.ops.wm.alembic_export(filepath=os.path.join(folder, 'colours_cd.abc'), start=1, end=1, vcolors=True)
readings = [read(name) for name in ('colours.obj', 'colours.fbx', 'colours.glb', 'colours.usda', 'colours.abc')]
with open(os.path.join(folder, 'colours.json'), 'w') as file:
    json.dump({'corners': CORNERS, 'files': readings, 'cd_values': cd_values}, file, indent=1)
