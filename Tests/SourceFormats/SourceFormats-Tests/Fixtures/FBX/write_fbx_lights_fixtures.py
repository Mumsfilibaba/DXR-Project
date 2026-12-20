# Writes lights_*.fbx, one scene of a point, sun, spot and area light and a perspective and an orthographic camera exported by Blender
# under different axes and units, and fbx_lights.json with what Blender's own FBX importer reads back from each file: every light's and
# camera's position and the directions it looks along (-Z) and up (+Y), in metres and Y-up as the engine imports them before any
# mirroring, Blender's (x, y, z) as (x, z, -y); a light's colour, its energy, which FBX writes as a percentage, and its spot's half angles;
# a camera's vertical field of view, aspect ratio, orthographic half extents and clip planes at the scene's 1920x1080. Run with Blender
# 5.2:
#   blender -b --factory-startup --python write_fbx_lights_fixtures.py -- <fixture folder>
import json
import math
import os
import sys

import bpy
from mathutils import Vector

folder = sys.argv[sys.argv.index('--') + 1]

# (file, axis_up, axis_forward, scale_length): Blender's default Y-up, Z-up, and a scene in centimetres
VARIANTS = [
    ('lights_yup.fbx', 'Y', '-Z', 1.0),
    ('lights_zup.fbx', 'Z', 'Y', 1.0),
    ('lights_centimetres.fbx', 'Y', '-Z', 0.01),
]

WIDTH = 1920
HEIGHT = 1080


def to_engine(vector):
    return [vector.x, vector.z, -vector.y]


def build_scene(scale_length):
    bpy.ops.wm.read_factory_settings(use_empty=True)
    scene = bpy.context.scene
    scene.unit_settings.scale_length = scale_length
    scene.render.resolution_x = WIDTH
    scene.render.resolution_y = HEIGHT
    unit = 1.0 / scale_length

    def add(name, data, location, rotation):
        obj = bpy.data.objects.new(name, data)
        bpy.context.collection.objects.link(obj)
        obj.location = tuple(value * unit for value in location)
        obj.rotation_euler = rotation
        return obj

    bulb = bpy.data.lights.new('Bulb', 'POINT')
    bulb.energy = 40.0
    bulb.color = (1.0, 0.5, 0.25)
    add('Bulb', bulb, (1.0, 2.0, 3.0), (0.0, 0.0, 0.0))

    sun = bpy.data.lights.new('Sun', 'SUN')
    sun.energy = 3.0
    sun.color = (1.0, 0.9, 0.8)
    add('Sun', sun, (0.0, 0.0, 10.0), (0.6, 0.2, 1.1))

    spot = bpy.data.lights.new('Spot', 'SPOT')
    spot.energy = 200.0
    spot.color = (0.2, 0.4, 1.0)
    spot.spot_size = math.radians(60.0)
    spot.spot_blend = 0.25
    add('Spot', spot, (-2.0, 1.0, 4.0), (0.4, -0.3, 0.8))

    # FBX gives an area light no size, which the import takes as a Maya area light's 2 x 2 units
    panel = bpy.data.lights.new('Panel', 'AREA')
    panel.shape = 'SQUARE'
    panel.size = 2.0 * unit
    panel.energy = 50.0
    add('Panel', panel, (0.0, -3.0, 2.5), (math.radians(80.0), 0.0, 0.3))

    lens = bpy.data.cameras.new('Lens')
    lens.lens = 35.0
    lens.sensor_width = 36.0
    lens.clip_start = 0.1 * unit
    lens.clip_end = 250.0 * unit
    add('Lens', lens, (6.0, -7.0, 5.0), (1.1, 0.0, 0.8))

    plan = bpy.data.cameras.new('Plan')
    plan.type = 'ORTHO'
    plan.ortho_scale = 12.0 * unit
    plan.clip_start = 0.5 * unit
    plan.clip_end = 80.0 * unit
    add('Plan', plan, (0.0, 0.0, 20.0), (0.0, 0.0, 0.5))
    bpy.context.view_layer.update()


def describe(scale_length):
    scene = bpy.context.scene
    scene.render.resolution_x = WIDTH
    scene.render.resolution_y = HEIGHT
    depsgraph = bpy.context.evaluated_depsgraph_get()
    lights = {}
    cameras = {}
    for obj in bpy.data.objects:
        name = obj.name.split('.')[0]
        rotation = obj.matrix_world.to_3x3().normalized()
        frame = {
            'Position': to_engine(obj.matrix_world.translation * scale_length),
            'Forward': to_engine(rotation @ Vector((0.0, 0.0, -1.0))),
            'Up': to_engine(rotation @ Vector((0.0, 1.0, 0.0))),
        }
        if obj.type == 'LIGHT':
            light = obj.data
            frame['Type'] = light.type
            frame['Color'] = list(light.color)
            frame['Energy'] = light.energy
            if light.type == 'SPOT':
                frame['OuterConeAngle'] = light.spot_size * 0.5
                frame['InnerConeAngle'] = light.spot_size * (1.0 - light.spot_blend) * 0.5
            lights[name] = frame
        elif obj.type == 'CAMERA':
            camera = obj.data
            projection = obj.calc_matrix_camera(depsgraph, x=WIDTH, y=HEIGHT)
            frame['Orthographic'] = camera.type == 'ORTHO'
            frame['AspectRatio'] = projection[1][1] / projection[0][0]
            if camera.type == 'ORTHO':
                frame['OrthographicWidth'] = 1.0 / projection[0][0] * scale_length
                frame['OrthographicHeight'] = 1.0 / projection[1][1] * scale_length
            else:
                frame['VerticalFov'] = 2.0 * math.atan(1.0 / projection[1][1])
            frame['NearPlane'] = camera.clip_start * scale_length
            frame['FarPlane'] = camera.clip_end * scale_length
            cameras[name] = frame
    return {'Lights': lights, 'Cameras': cameras}


def close(a, b, tolerance):
    if isinstance(a, dict):
        return all(close(a[key], b[key], tolerance) for key in a if key in b)
    if isinstance(a, list):
        return len(a) == len(b) and all(close(x, y, tolerance) for x, y in zip(a, b))
    if isinstance(a, (bool, str)):
        return a == b
    return abs(a - b) <= tolerance * max(1.0, abs(a))


files = {}
for name, up, forward, scale_length in VARIANTS:
    build_scene(scale_length)
    source = describe(scale_length)
    bpy.ops.export_scene.fbx(filepath=os.path.join(folder, name), object_types={'LIGHT', 'CAMERA'}, axis_up=up,
                             axis_forward=forward, apply_unit_scale=True, apply_scale_options='FBX_SCALE_NONE', bake_anim=False,
                             use_mesh_modifiers=False)

    # Blender reads the file back into a scene of metres, and what it reads is what the import must
    bpy.ops.wm.read_factory_settings(use_empty=True)
    bpy.ops.import_scene.fbx(filepath=os.path.join(folder, name))
    back = describe(bpy.context.scene.unit_settings.scale_length)

    # Blender reads an area light as a point light, and writes an orthographic camera's scale in its own units whatever the file's, so
    # a scene in centimetres comes back with its plan camera 100 times as wide. Its one NodeAttribute template is named FbxLight but holds
    # the camera's defaults, so the panel's white, which it leaves to the template, reads as the template's 0.8 grey. The rest must come
    # back as the scene had it
    for group in ('Lights', 'Cameras'):
        for node, frame in source[group].items():
            want = dict(frame)
            if node == 'Panel':
                want.pop('Type')
                want.pop('Color')
            if node == 'Plan' and scale_length != 1.0:
                want.pop('OrthographicWidth')
                want.pop('OrthographicHeight')
            assert close(want, back[group][node], 1.0e-4), (name, node, want, back[group][node])
    files[name] = back
    print('read back', name)

with open(os.path.join(folder, 'fbx_lights.json'), 'w') as file:
    json.dump(files, file, indent=1)
print('wrote', len(VARIANTS), 'files')
