# Bakes Blender's smoke simulation to OpenVDB caches in each of its compressions and precisions and keeps the second frame of each as
# fluid_<compression>_<bits>.vdb, with fluid_<compression>_<bits>.json beside it read as write_openvdb_fixtures.py reads its files:
#   fluid_zip_16    zlib, half floats: Blender zips the velocity grid and stores the rest raw under the active mask
#   fluid_blosc_32  Blosc, full floats
#   fluid_none_32   no compression, full floats
# The domain is a 2-unit cube at a resolution of 12 with a sphere of smoke and fire flowing in from below, over frames 1 and 2.
# Run with: blender -b --factory-startup --python write_fluid_fixtures.py -- <fixture folder> <scratch folder>
import json
import os
import shutil
import sys

import bpy

arguments = sys.argv[sys.argv.index('--') + 1:]
folder, scratch = arguments[0], arguments[1]
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from write_openvdb_fixtures import read_openvdb, walk

for compression, bits in (('ZIP', '16'), ('BLOSC', '32'), ('NONE', '32')):
    bpy.ops.wm.read_factory_settings(use_empty=True)
    bpy.ops.mesh.primitive_cube_add(size=2, location=(0, 0, 0))
    domain = bpy.context.object
    modifier = domain.modifiers.new('Fluid', 'FLUID')
    modifier.fluid_type = 'DOMAIN'
    settings = modifier.domain_settings
    settings.domain_type = 'GAS'
    settings.resolution_max = 12
    settings.cache_type = 'ALL'
    settings.cache_data_format = 'OPENVDB'
    settings.openvdb_cache_compress_type = compression
    settings.openvdb_data_depth = bits
    cache = os.path.join(scratch, compression.lower() + bits)
    shutil.rmtree(cache, ignore_errors=True)
    settings.cache_directory = cache
    settings.cache_frame_start = 1
    settings.cache_frame_end = 2
    bpy.ops.mesh.primitive_uv_sphere_add(radius=0.3, location=(0, 0, -0.5))
    flow = bpy.context.object.modifiers.new('Fluid', 'FLUID')
    flow.fluid_type = 'FLOW'
    flow.flow_settings.flow_type = 'BOTH'
    flow.flow_settings.flow_behavior = 'INFLOW'
    bpy.context.view_layer.objects.active = domain
    with bpy.context.temp_override(object=domain, active_object=domain):
        bpy.ops.fluid.bake_all()

    path = os.path.join(folder, 'fluid_%s_%s.vdb' % (compression.lower(), bits))
    shutil.copyfile(os.path.join(cache, 'data', 'fluid_data_0002.vdb'), path)
    with open(os.path.splitext(path)[0] + '.json', 'w') as file:
        json.dump({'walk': walk(path), 'openvdb': read_openvdb(path)}, file, indent=1)
print('DONE')
