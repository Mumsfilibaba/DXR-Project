# Writes axes_*.fbx, one small scene exported by Blender under different up and forward axes and units, and fbx_axes.json, where each
# node's vertices stand in the world, in metres and Y-up as the engine imports them before any mirroring: Blender's (x, y, z) as
# (x, z, -y), the frame Blender's own Y-up export writes. Each file is read back with Blender's FBX importer, which must place the vertices
# where the scene had them, so every file means the same scene. Run with Blender 5.2:
#   blender -b --factory-startup --python write_fbx_axes_fixtures.py -- <fixture folder>
import json
import math
import os
import sys

import bpy

folder = sys.argv[sys.argv.index('--') + 1]

# (file, axis_up, axis_forward, scale_length, apply_scale_options): Blender's default Y-up, Z-up as Max and Blender write it, X-up, up -Z,
# a scene in centimetres, and units in the FBX scale (UnitScaleFactor 100, the values in metres) rather than in the values (1, centimetres)
VARIANTS = [
    ('axes_yup.fbx', 'Y', '-Z', 1.0, 'FBX_SCALE_NONE'),
    ('axes_zup.fbx', 'Z', 'Y', 1.0, 'FBX_SCALE_NONE'),
    ('axes_xup.fbx', 'X', 'Y', 1.0, 'FBX_SCALE_NONE'),
    ('axes_negzup.fbx', '-Z', '-Y', 1.0, 'FBX_SCALE_NONE'),
    ('axes_centimetres.fbx', 'Y', '-Z', 0.01, 'FBX_SCALE_NONE'),
    ('axes_metres.fbx', 'Z', 'Y', 1.0, 'FBX_SCALE_UNITS'),
]


def build_scene(scale_length):
    bpy.ops.wm.read_factory_settings(use_empty=True)
    bpy.context.scene.unit_settings.scale_length = scale_length
    mesh = bpy.data.meshes.new('Marker')
    mesh.from_pydata([(0, 0, 0), (1, 0, 0), (0, 2, 0), (0, 0, 3)], [], [(0, 1, 2), (0, 1, 3), (0, 2, 3), (1, 2, 3)])
    marker = bpy.data.objects.new('Marker', mesh)
    bpy.context.collection.objects.link(marker)
    child = bpy.data.objects.new('Child', mesh.copy())
    child.data.name = 'ChildMesh'
    bpy.context.collection.objects.link(child)
    child.parent = marker
    # In metres the same whatever the scene's unit: a unit is scale_length metres
    marker.location = (1.0 / scale_length, 2.0 / scale_length, 3.0 / scale_length)
    marker.rotation_euler = (0.3, 0.2, 0.1)
    marker.scale = (1.0 / scale_length,) * 3
    child.location = (0.5, -1.0, 2.0)
    child.rotation_euler = (0.0, math.pi / 4, 0.0)
    bpy.context.view_layer.update()


def world_vertices(scale_length):
    result = {}
    for obj in bpy.data.objects:
        if obj.type != 'MESH':
            continue
        name = obj.name.split('.')[0]
        points = []
        for vertex in obj.data.vertices:
            world = obj.matrix_world @ vertex.co * scale_length
            points.append([world.x, world.z, -world.y])
        result[name] = points
    return result


expected = None
for name, up, forward, scale_length, scale_options in VARIANTS:
    build_scene(scale_length)
    if expected is None:
        expected = world_vertices(scale_length)
    bpy.ops.export_scene.fbx(filepath=os.path.join(folder, name), object_types={'MESH'}, axis_up=up, axis_forward=forward,
                             apply_unit_scale=True, apply_scale_options=scale_options, bake_anim=False, use_mesh_modifiers=False)

    # Blender reads the file back into a scene of metres, which must hold the same vertices
    bpy.ops.wm.read_factory_settings(use_empty=True)
    bpy.ops.import_scene.fbx(filepath=os.path.join(folder, name))
    back = world_vertices(bpy.context.scene.unit_settings.scale_length)
    for node, points in expected.items():
        got = sorted(back[node])
        want = sorted(points)
        error = max(abs(a - b) for p, q in zip(got, want) for a, b in zip(p, q))
        assert len(got) == len(want) and error < 1.0e-4, (name, node, error)
    print('read back', name)

with open(os.path.join(folder, 'fbx_axes.json'), 'w') as file:
    json.dump({'Files': [variant[0] for variant in VARIANTS], 'Nodes': expected}, file, indent=1)
print('wrote', len(VARIANTS), 'files')
