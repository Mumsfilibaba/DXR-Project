# Writes meshopt_plain.glb, meshopt_ext.glb and meshopt_khr.glb: one scene Blender exports uncompressed, with EXT_meshopt_compression (the
# vertex codec's version 0) and with KHR_meshopt_compression (version 1). The scene has a sphere with normals, tangents, UVs and colours, a
# grid of enough vertices for several codec blocks, loose edges, whose indices are a sequence rather than triangles, and an animation of
# rotation (the quaternion filter), translation and scale. meshopt_views.json holds what Blender's own importer decodes from each compressed
# buffer view, its bytes in base64. Run with Blender 5.2:
#   blender -b --factory-startup --python write_gltf_meshopt_fixtures.py -- <fixture folder>
import base64
import json
import logging
import math
import os
import sys

import bpy

folder = sys.argv[sys.argv.index('--') + 1]


def build_scene():
    bpy.ops.wm.read_factory_settings(use_empty=True)
    bpy.ops.mesh.primitive_ico_sphere_add(subdivisions=2, radius=1.5, location=(0, 0, 0))
    sphere = bpy.context.active_object
    sphere.name = 'Sphere'
    bpy.ops.object.shade_smooth()
    bpy.ops.mesh.uv_texture_add()
    colours = sphere.data.color_attributes.new('Col', 'BYTE_COLOR', 'CORNER')
    for index, value in enumerate(colours.data):
        value.color = ((index * 7 % 11) / 10, (index * 3 % 13) / 12, (index * 5 % 17) / 16, 1.0)
    material = bpy.data.materials.new('Painted')
    sphere.data.materials.append(material)

    bpy.ops.mesh.primitive_grid_add(x_subdivisions=24, y_subdivisions=20, size=8, location=(5, 0, 0))
    grid = bpy.context.active_object
    grid.name = 'Grid'
    for vertex in grid.data.vertices:
        vertex.co.z = math.sin(vertex.co.x * 1.3) * math.cos(vertex.co.y * 0.7)

    mesh = bpy.data.meshes.new('Wire')
    mesh.from_pydata([(0, 0, 0), (1, 0, 0), (1, 1, 0), (0, 1, 0), (0.5, 0.5, 1)], [(0, 1), (1, 2), (2, 3), (3, 0), (0, 4), (2, 4)], [])
    wire = bpy.data.objects.new('Wire', mesh)
    bpy.context.collection.objects.link(wire)

    spinner = bpy.data.objects.new('Spinner', None)
    bpy.context.collection.objects.link(spinner)
    spinner.rotation_mode = 'QUATERNION'
    for frame in range(1, 21):
        spinner.location = (frame * 0.1, math.sin(frame * 0.3), 0.0)
        spinner.rotation_quaternion = (math.cos(frame * 0.15), math.sin(frame * 0.15) * 0.6, math.sin(frame * 0.15) * 0.8, 0.0)
        spinner.scale = (1.0 + frame * 0.05, 1.0, 1.0 - frame * 0.02)
        spinner.keyframe_insert('location', frame=frame)
        spinner.keyframe_insert('rotation_quaternion', frame=frame)
        spinner.keyframe_insert('scale', frame=frame)


def export(name, extension):
    options = dict(filepath=os.path.join(folder, name), export_format='GLB', export_tangents=True, export_animations=True,
                   export_force_sampling=True, export_optimize_animation_size=False, use_mesh_edges=True)
    if extension:
        options.update(export_meshopt_compression_enable=True, export_meshopt_extension=extension)
    bpy.ops.export_scene.gltf(**options)


def decode_views(name):
    from io_scene_gltf2.io.imp.gltf2_io_gltf import glTFImporter
    from io_scene_gltf2.io.imp.gltf2_io_binary_meshopt import MeshoptDecoder
    gltf = glTFImporter(os.path.join(folder, name), {'import_user_extensions': [], 'loglevel': logging.CRITICAL})
    gltf.read()
    views = []
    for index, view in enumerate(gltf.data.buffer_views):
        extensions = view.extensions or {}
        key = 'EXT_meshopt_compression' if 'EXT_meshopt_compression' in extensions else 'KHR_meshopt_compression'
        if key not in extensions:
            continue
        settings = extensions[key]
        decoded = bytes(MeshoptDecoder.get_buffer_view(gltf, index))
        compressed = gltf.load_buffer(settings['buffer']) if settings['buffer'] not in gltf.buffers else None
        source = gltf.buffers[settings['buffer']]
        header = source[settings.get('byteOffset', 0)]
        views.append({'view': index, 'mode': settings['mode'], 'filter': settings.get('filter', 'NONE'), 'byteStride': settings['byteStride'],
                      'count': settings['count'], 'header': header, 'decoded': base64.b64encode(decoded).decode('ascii')})
    return views


build_scene()
export('meshopt_plain.glb', None)
export('meshopt_ext.glb', 'EXT_meshopt_compression')
export('meshopt_khr.glb', 'KHR_meshopt_compression')

result = {}
for name in ('meshopt_ext.glb', 'meshopt_khr.glb'):
    result[name] = decode_views(name)
    summary = sorted(set((view['mode'], view['filter'], hex(view['header'])) for view in result[name]))
    print('decoded', name, len(result[name]), 'views', summary)

with open(os.path.join(folder, 'meshopt_views.json'), 'w') as file:
    json.dump(result, file, indent=1)
