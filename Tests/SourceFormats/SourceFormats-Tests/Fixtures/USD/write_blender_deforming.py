# Exports blender_deforming.usda, Blender's USD export of two deforming meshes over frames 1-5 at 24 fps, with blender_deforming.json beside
# it holding Blender's own evaluation of each mesh at every frame in Blender's Z-up space: its points, its faces as counts and point indices,
# and each face corner's normal and UV
#   Grid   a grid whose shape key raises each point by its own height, rising to frame 3 and falling back, so its points move and its faces stay;
#          exported without shape keys, which Blender otherwise writes as a UsdSkel blend shape, so its points are written at every frame
#   Stack  a cube under an Array modifier whose count is the frame's number up to 4, so its faces change from frame to frame
# Run with: blender -b --factory-startup --python write_blender_deforming.py -- <fixture folder>
import json
import os
import sys

import bpy

FPS, START, END = 24, 1, 5

folder = sys.argv[sys.argv.index('--') + 1]
bpy.ops.wm.read_factory_settings(use_empty=True)
scene = bpy.context.scene
scene.render.fps, scene.render.fps_base = FPS, 1.0
scene.frame_start, scene.frame_end = START, END

bpy.ops.mesh.primitive_grid_add(x_subdivisions=3, y_subdivisions=3, size=2, location=(0, 0, 0))
grid = bpy.context.object
grid.name = 'Grid'
grid.shape_key_add(name='Basis')
raised = grid.shape_key_add(name='Raised')
for index, vertex in enumerate(raised.data):
    vertex.co.z = 0.1 * (index + 1)
for frame, value in ((START, 0.0), ((START + END) // 2, 1.0), (END, 0.0)):
    raised.value = value
    raised.keyframe_insert('value', frame=frame)

bpy.ops.mesh.primitive_cube_add(size=1, location=(0, 4, 0))
cube = bpy.context.object
cube.name = 'Stack'
array = cube.modifiers.new('Array', 'ARRAY')
array.relative_offset_displace = (1.5, 0.0, 0.0)
for frame in range(START, END + 1):
    array.count = min(frame, 4)
    array.keyframe_insert('count', frame=frame)

bpy.ops.wm.usd_export(filepath=os.path.join(folder, 'blender_deforming.usda'), export_animation=True, export_materials=False, export_shapekeys=False)

# Each mesh's evaluation at every frame, its points in its own space as the export writes them
frames = []
for frame in range(START, END + 1):
    scene.frame_set(frame)
    depsgraph = bpy.context.evaluated_depsgraph_get()
    meshes = {}
    for obj in (grid, cube):
        evaluated = obj.evaluated_get(depsgraph)
        mesh = evaluated.to_mesh()
        uvs = mesh.uv_layers.active.data
        normals = mesh.corner_normals
        meshes[obj.name] = {'points': [c for v in mesh.vertices for c in v.co],
                            'counts': [len(p.vertices) for p in mesh.polygons],
                            'indices': [i for p in mesh.polygons for i in p.vertices],
                            'normals': [c for p in mesh.polygons for l in p.loop_indices for c in normals[l].vector],
                            'uvs': [c for p in mesh.polygons for l in p.loop_indices for c in uvs[l].uv]}
        evaluated.to_mesh_clear()
    frames.append({'frame': frame, 'meshes': meshes})

with open(os.path.join(folder, 'blender_deforming.json'), 'w') as file:
    json.dump({'fps': FPS, 'start': START, 'end': END, 'frames': frames}, file, separators=(',', ':'))
print('DONE')
