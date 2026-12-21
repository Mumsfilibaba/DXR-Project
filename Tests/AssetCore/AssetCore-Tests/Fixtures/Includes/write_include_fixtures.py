# Include fixtures: one scene written by Blender 5.2's OBJ, FBX, glTF, USD and Alembic exporters, for the model import's include checkboxes.
# Crate is a cube whose material Painted has a base colour and an emissive texture, moved over ten frames; Floor a plane of the untextured
# Plain; Arm a cylinder skinned to the two bones of Rig, whose lower bone bends over the frames, which FBX writes as an animation stack beside the crate's for each of the two; Lamp a point
# light; Eye a camera; and Wave a grid a Wave modifier deforms over the frames, which Alembic and USD write as points that change. The FBX
# is written Y-up and again Z-up, its axes saying so
# Run with Blender: blender -b --factory-startup --python write_include_fixtures.py -- <this folder>
import bpy, os, sys

folder = sys.argv[sys.argv.index('--') + 1]


def image(name, rgba):
    img = bpy.data.images.new(name, 4, 4)
    img.pixels = list(rgba) * 16
    img.filepath_raw = os.path.join(folder, name + '.png')
    img.file_format = 'PNG'
    img.save()
    return img


def active(name, material):
    obj = bpy.context.active_object
    obj.name = name
    obj.data.name = name
    obj.data.materials.append(material)
    return obj


def build():
    bpy.ops.wm.read_factory_settings(use_empty=True)
    scene = bpy.context.scene
    scene.frame_start, scene.frame_end = 1, 10
    scene.frame_set(1)

    painted = bpy.data.materials.new('Painted')
    painted.use_nodes = True
    nodes, links = painted.node_tree.nodes, painted.node_tree.links
    principled = nodes['Principled BSDF']
    base = nodes.new('ShaderNodeTexImage')
    base.image = image('paint', (0.8, 0.3, 0.2, 1.0))
    glow = nodes.new('ShaderNodeTexImage')
    glow.image = image('glow', (1.0, 0.9, 0.5, 1.0))
    links.new(base.outputs['Color'], principled.inputs['Base Color'])
    links.new(glow.outputs['Color'], principled.inputs['Emission Color'])
    principled.inputs['Emission Strength'].default_value = 1.0

    plain = bpy.data.materials.new('Plain')
    plain.use_nodes = True
    plain.node_tree.nodes['Principled BSDF'].inputs['Base Color'].default_value = (0.2, 0.4, 0.6, 1.0)

    bpy.ops.mesh.primitive_cube_add(size=1, location=(0, 0, 0.5))
    crate = active('Crate', painted)
    crate.keyframe_insert('location', frame=1)
    crate.location.x = 2
    crate.keyframe_insert('location', frame=10)

    bpy.ops.mesh.primitive_plane_add(size=4, location=(0, 0, 0))
    active('Floor', plain)

    # Two bones, the cylinder's lower half weighted to the first and its upper half to the second
    rig_data = bpy.data.armatures.new('Rig')
    rig = bpy.data.objects.new('Rig', rig_data)
    rig.location = (3, 0, 0)
    scene.collection.objects.link(rig)
    bpy.context.view_layer.objects.active = rig
    bpy.ops.object.mode_set(mode='EDIT')
    upper = rig_data.edit_bones.new('Upper')
    upper.head, upper.tail = (0, 0, 0), (0, 0, 1)
    lower = rig_data.edit_bones.new('Lower')
    lower.head, lower.tail = (0, 0, 1), (0, 0, 2)
    lower.parent = upper
    bpy.ops.object.mode_set(mode='OBJECT')
    bpy.ops.mesh.primitive_cylinder_add(vertices=8, radius=0.2, depth=2, location=(3, 0, 1))
    arm = active('Arm', plain)
    groups = {name: arm.vertex_groups.new(name=name) for name in ('Upper', 'Lower')}
    for vertex in arm.data.vertices:
        groups['Upper' if vertex.co.z < 0 else 'Lower'].add([vertex.index], 1.0, 'REPLACE')
    modifier = arm.modifiers.new('Rig', 'ARMATURE')
    modifier.object = rig
    arm.parent = rig
    arm.matrix_parent_inverse = rig.matrix_world.inverted()
    bend = rig.pose.bones['Lower']
    bend.keyframe_insert('rotation_quaternion', frame=1)
    bend.rotation_quaternion = (0.92388, 0.38268, 0.0, 0.0)
    bend.keyframe_insert('rotation_quaternion', frame=10)

    lamp = bpy.data.objects.new('Lamp', bpy.data.lights.new('Lamp', 'POINT'))
    lamp.location = (0, 3, 3)
    scene.collection.objects.link(lamp)
    eye = bpy.data.objects.new('Eye', bpy.data.cameras.new('Eye'))
    eye.location = (0, -6, 2)
    eye.rotation_euler = (1.3, 0, 0)
    scene.collection.objects.link(eye)

    bpy.ops.mesh.primitive_grid_add(x_subdivisions=6, y_subdivisions=6, size=2, location=(-3, 0, 0))
    wave = active('Wave', plain)
    wave.modifiers.new('Wave', 'WAVE').height = 0.3


build()
bpy.ops.wm.obj_export(filepath=os.path.join(folder, 'includes.obj'), export_materials=True, path_mode='RELATIVE')
build()
bpy.ops.export_scene.fbx(filepath=os.path.join(folder, 'includes.fbx'), path_mode='RELATIVE', bake_anim=True)
build()
bpy.ops.export_scene.fbx(filepath=os.path.join(folder, 'includes_zup.fbx'), path_mode='RELATIVE', bake_anim=False, axis_forward='Y', axis_up='Z')
build()
bpy.ops.export_scene.gltf(filepath=os.path.join(folder, 'includes.glb'), export_format='GLB', export_cameras=True, export_lights=True)
build()
bpy.ops.wm.usd_export(filepath=os.path.join(folder, 'includes.usda'), export_animation=True)
build()
bpy.ops.wm.alembic_export(filepath=os.path.join(folder, 'includes.abc'), start=1, end=10)
