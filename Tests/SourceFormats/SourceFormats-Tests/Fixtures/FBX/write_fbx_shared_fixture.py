# Writes blender_shared.fbx: two cubes sharing one mesh, as Blender's linked duplicates export as one geometry under two models, and a
# cone with a mesh of its own
# Run with Blender 5.2:
#   blender -b --factory-startup --python write_fbx_shared_fixture.py -- <fixture folder>
import os
import sys

import bpy

folder = sys.argv[sys.argv.index('--') + 1]
bpy.ops.wm.read_factory_settings(use_empty=True)

bpy.ops.mesh.primitive_cube_add(size=2.0, location=(0.0, 0.0, 0.0))
first = bpy.context.active_object
first.name = 'First'

second = first.copy()
second.name = 'Second'
second.location = (4.0, 0.0, 0.0)
bpy.context.collection.objects.link(second)

bpy.ops.mesh.primitive_cone_add(vertices=8, location=(-4.0, 0.0, 0.0))
bpy.context.active_object.name = 'Cone'

bpy.ops.export_scene.fbx(filepath=os.path.join(folder, 'blender_shared.fbx'), object_types={'MESH'}, bake_anim=False, use_mesh_modifiers=False)
