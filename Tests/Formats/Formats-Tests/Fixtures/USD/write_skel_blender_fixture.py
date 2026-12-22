# Writes skel_blender.usda, a rigged and animated Blender scene as Blender's USD exporter writes it: a three-bone chain bending a cylinder
# with automatic weights, a shape key animated with it, and the armature moved and turned; and skel_blender.json, the cylinder's points
# in world space at several frames as Blender itself evaluates them, with the skeleton's transform to world space at each frame as
# OpenUSD reads the exported layer. Run with: blender -b --factory-startup --python write_skel_blender_fixture.py -- <fixture folder>
import json
import math
import os
import sys

import bpy
from pxr import Usd, UsdGeom

folder = sys.argv[sys.argv.index('--') + 1]
bpy.ops.wm.read_factory_settings(use_empty=True)
scene = bpy.context.scene
scene.frame_start, scene.frame_end = 1, 20

bpy.ops.mesh.primitive_cylinder_add(vertices=8, radius=0.3, depth=3.0, location=(0, 0, 1.5))
mesh = bpy.context.object
mesh.name = 'Arm'
bpy.ops.object.mode_set(mode='EDIT')
bpy.ops.mesh.subdivide(number_cuts=5)
bpy.ops.object.mode_set(mode='OBJECT')

bpy.ops.object.armature_add(location=(0, 0, 0))
rig = bpy.context.object
rig.name = 'Rig'
bpy.ops.object.mode_set(mode='EDIT')
bones = rig.data.edit_bones
root = bones[0]
root.name, root.head, root.tail = 'Root', (0, 0, 0), (0, 0, 1)
mid = bones.new('Mid')
mid.head, mid.tail, mid.parent = (0, 0, 1), (0, 0, 2), root
tip = bones.new('Tip')
tip.head, tip.tail, tip.parent = (0, 0, 2), (0.2, 0, 3), mid
bpy.ops.object.mode_set(mode='OBJECT')

mesh.select_set(True)
rig.select_set(True)
bpy.context.view_layer.objects.active = rig
bpy.ops.object.parent_set(type='ARMATURE_AUTO')

mesh.shape_key_add(name='Basis')
bulge = mesh.shape_key_add(name='Bulge')
for vertex in bulge.data:
    vertex.co.x *= 1.5
bulge.value = 0.0
bulge.keyframe_insert('value', frame=1)
bulge.value = 1.0
bulge.keyframe_insert('value', frame=20)

for frame, angle, twist in ((1, 0, 0), (10, 45, 20), (20, -30, -40)):
    for name in ('Mid', 'Tip'):
        pose_bone = rig.pose.bones[name]
        pose_bone.rotation_mode = 'XYZ'
        pose_bone.rotation_euler = (math.radians(angle), 0, math.radians(twist))
        pose_bone.keyframe_insert('rotation_euler', frame=frame)
    root_bone = rig.pose.bones['Root']
    root_bone.location = (0, 0.1 * frame / 20, 0)
    root_bone.keyframe_insert('location', frame=frame)

rig.location = (0.5, -0.25, 0.1)
rig.rotation_euler = (0, 0, math.radians(30))

path = os.path.join(folder, 'skel_blender.usda')
bpy.ops.wm.usd_export(filepath=path, export_animation=True, export_armatures=True, export_shapekeys=True, export_materials=False)

frames = [1, 4, 10, 13, 20]
result = {'mesh': '', 'skeleton': '', 'frames': []}
stage = Usd.Stage.Open(path)
for prim in stage.Traverse():
    if prim.IsA(UsdGeom.Mesh):
        result['mesh'] = str(prim.GetPath())
    elif prim.GetTypeName() == 'Skeleton':
        result['skeleton'] = str(prim.GetPath())

for frame in frames:
    scene.frame_set(frame)
    evaluated = mesh.evaluated_get(bpy.context.evaluated_depsgraph_get())
    world = evaluated.matrix_world
    points = [c for vertex in evaluated.to_mesh().vertices for c in (world @ vertex.co)]
    evaluated.to_mesh_clear()
    skel_world = UsdGeom.XformCache(frame).GetLocalToWorldTransform(stage.GetPrimAtPath(result['skeleton']))
    result['frames'].append({'time': frame, 'points': points, 'skelToWorld': [skel_world[r][c] for r in range(4) for c in range(4)]})

with open(os.path.join(folder, 'skel_blender.json'), 'w') as file:
    json.dump(result, file, indent=1)
print('DONE')
