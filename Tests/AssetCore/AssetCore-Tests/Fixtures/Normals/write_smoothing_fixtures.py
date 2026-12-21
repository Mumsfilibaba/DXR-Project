# Smoothing fixtures: a cube without UVs, every face shaded smooth and its four top edges sharp, written by Blender 5.2's FBX exporter with
# each of its smoothing modes: by edge, the edges' sharpness; by face, each face's smooth shading; as smoothing groups, which Blender makes
# from the sharp edges; and off, normals alone
# Run with Blender: blender -b --factory-startup --python write_smoothing_fixtures.py -- <this folder>
import bpy, os, sys

folder = sys.argv[sys.argv.index('--') + 1]


def build():
    bpy.ops.wm.read_factory_settings(use_empty=True)
    bpy.ops.mesh.primitive_cube_add(size=2, calc_uvs=False)
    cube = bpy.context.active_object
    cube.name = 'Cube'
    mesh = cube.data
    while mesh.uv_layers:
        mesh.uv_layers.remove(mesh.uv_layers[0])
    for polygon in mesh.polygons:
        polygon.use_smooth = True
    for edge in mesh.edges:
        edge.use_edge_sharp = all(mesh.vertices[index].co.z > 0.5 for index in edge.vertices)


for name, mode in (('smoothing_edge.fbx', 'EDGE'), ('smoothing_face.fbx', 'FACE'), ('smoothing_groups.fbx', 'SMOOTH_GROUP'), ('smoothing_off.fbx', 'OFF')):
    build()
    bpy.ops.export_scene.fbx(filepath=os.path.join(folder, name), mesh_smooth_type=mode)
