# Writes Blender's Alembic exports of a small scene, each <name>.abc with <name>.json beside it:
#   blender_scene      a cube moving over frames 1-10 at 24 fps with custom properties, a sphere parented to it and a camera
#   blender_subframes  the same scene over frames 1-4 at 30 fps with 3 transform and 2 geometry samples a frame, which Blender writes
#                      as cyclic time samplings
#   blender_still      the same scene at frame 5 only, at 25 fps
#   blender_return     the same scene over frames 1-9 at 24 fps with the cube moving out and back linearly, and a 3x3 grid whose shape
#                      key rises and falls linearly, so transforms and points repeat and the writer shares their data blocks
#   blender_schemas    one of each schema Blender writes, at frame 1 at 24 fps: a cube; a collection of a cone instanced twice, which
#                      Blender writes as one cone and an instance of it; a plane of two materials, as face sets, with a colour attribute;
#                      a subdivided cube with creased edges, as a SubD; a Bezier curve; a NURBS surface; eight particles emitted from a
#                      cube's corners, as points; and a camera of a 35 mm lens clipping at 0.5 and 200. Its "scene" holds Blender's own
#                      evaluation of the subdivided cube at level 2 and of the NURBS surface, in Alembic's Y-up space, to refine and
#                      tessellate against
#   blender_changing   frames 1-4 at 24 fps of a cube under an Array modifier whose count is the frame's number, so its topology changes
#                      every frame, with each frame's evaluated points and faces in "scene" to read it back against
#   blender_changing_sets  the same stack with its cube's faces in two materials, alternating, written as face sets; Blender writes them
#                      once, so the faces later frames add are in none. "scene" holds each frame's material per face as it was built and
#                      as Blender's importer reads the archive back, the added faces in the first material
#   blender_painted    frames 1-3 at 24 fps of a grid with a colour per corner, whose shape key lifts its points and lowers them again,
#                      so its colours are written with points that move
#   blender_smooth     frames 1-3 at 24 fps of a smooth UV sphere whose equator is sharp, so Blender keeps and writes a normal per face
#                      corner, two at each point of the equator, and whose shape key squashes it to half its height and back
#   blender_scene_usd.usda the blender_scene scene at frame 1 exported as USD instead, for the Alembic importer to match the USD importer on
# Each JSON holds three readings of its archive:
#   "root" and the keys beside it: the Ogawa tree, by the format's own rules: a 16-byte header of "Ogawa", a byte that is 0xFF once the
#       writer has finished, a 16-bit big-endian version and the root group's offset; groups of a 64-bit child count and 64-bit entries,
#       data blocks flagged by the top bit; data blocks of a 64-bit size and their bytes. Each data block is written as its size and
#       CRC-32, each group as its children, with its offset so the reader's view can be matched
#   "alembic": the archive read here by Alembic's layout: the format and library versions, archive metadata, time samplings with their
#       sample counts, indexed metadata, and every object and property header, with every stored sample of every scalar and array
#       property: its key, data block offset and size, the CRC-32 of its values, its dimensions and, for strings, the strings
#   "scene": what Blender was asked to write, which the test checks the archive against on its own
# Run with Blender 5.2 to export the named fixtures, or all of them:
#   blender -b --factory-startup --python write_alembic_fixtures.py -- <fixture folder> [name ...]
# or with any Python 3 to read the archives already in the folder again, keeping each JSON's "scene":
#   python write_alembic_fixtures.py --walk <fixture folder>
import json
import os
import struct
import sys
import zlib

POD_NAMES = ['bool', 'uint8', 'int8', 'uint16', 'int16', 'uint32', 'int32', 'uint64', 'int64', 'float16', 'float32', 'float64',
             'string', 'wstring']
ACYCLIC_TIME_PER_CYCLE = sys.float_info.max / 32.0


def build_scene(fps, start, end, motion):
    import bpy
    bpy.ops.wm.read_factory_settings(use_empty=True)
    scene = bpy.context.scene
    scene.render.fps, scene.render.fps_base = fps, 1.0
    scene.frame_start, scene.frame_end = start, end
    bpy.ops.mesh.primitive_cube_add(location=(0, 0, 0))
    cube = bpy.context.object
    cube['weight'] = 2.5
    cube['count'] = 7
    cube['label'] = 'box'
    cube['vector'] = [1.0, 2.0, 3.0]
    if motion == 'return':
        middle = (start + end) // 2
        for frame, x in ((start, 0.0), (middle, float(middle - start)), (end, 0.0)):
            cube.location.x = x
            cube.keyframe_insert('location', frame=frame)
        set_linear(cube)
        bpy.ops.mesh.primitive_grid_add(x_subdivisions=3, y_subdivisions=3, size=2, location=(0, -3, 0))
        grid = bpy.context.object
        grid.shape_key_add(name='Basis')
        raised = grid.shape_key_add(name='Raised')
        for index, vertex in enumerate(raised.data):
            vertex.co.z = 0.25 * (index + 1)
        for frame, value in ((start, 0.0), (middle, 1.0), (end, 0.0)):
            raised.value = value
            raised.keyframe_insert('value', frame=frame)
        set_linear(grid.data.shape_keys)
    else:
        cube.keyframe_insert('location', frame=start)
        cube.location.x = 3
        cube.keyframe_insert('location', frame=end)
    bpy.ops.mesh.primitive_uv_sphere_add(segments=8, ring_count=6, location=(0, 3, 0))
    sphere = bpy.context.object
    sphere.parent = cube
    bpy.ops.object.camera_add(location=(0, -8, 2))
    return {'objects': {o.name: (o.parent.name if o.parent else None) for o in bpy.data.objects},
            'meshes': {o.name: o.data.name for o in bpy.data.objects if o.type == 'MESH'}}


def set_linear(obj):
    # Blender 5's layered actions keep their curves in channel bags; older ones on the action
    action = obj.animation_data.action
    curves = []
    if hasattr(action, 'layers'):
        for layer in action.layers:
            for strip in layer.strips:
                for bag in strip.channelbags:
                    curves.extend(bag.fcurves)
    if hasattr(action, 'fcurves'):
        curves.extend(action.fcurves)
    for curve in curves:
        for key in curve.keyframe_points:
            key.interpolation = 'LINEAR'


def build_schemas(fps, start, end):
    import bpy
    bpy.ops.wm.read_factory_settings(use_empty=True)
    scene = bpy.context.scene
    scene.render.fps, scene.render.fps_base = fps, 1.0
    scene.frame_start, scene.frame_end = start, end
    bpy.ops.mesh.primitive_cube_add(location=(0, 0, 0))
    cube = bpy.context.object
    shared = bpy.data.collections.new('Shared')
    bpy.ops.mesh.primitive_cone_add(vertices=6, location=(0, 0, 0))
    cone = bpy.context.object
    for collection in cone.users_collection:
        collection.objects.unlink(cone)
    shared.objects.link(cone)
    for name, x in (('First', -4.0), ('Second', -8.0)):
        holder = bpy.data.objects.new(name, None)
        holder.location = (x, 0, 0)
        holder.instance_type = 'COLLECTION'
        holder.instance_collection = shared
        scene.collection.objects.link(holder)
    bpy.ops.mesh.primitive_plane_add(size=2, location=(0, 4, 0))
    plane = bpy.context.object
    bpy.ops.object.mode_set(mode='EDIT')
    bpy.ops.mesh.subdivide(number_cuts=1)
    bpy.ops.object.mode_set(mode='OBJECT')
    for name in ('Red', 'Blue'):
        plane.data.materials.append(bpy.data.materials.new(name))
    for polygon in plane.data.polygons:
        polygon.material_index = 1 if polygon.center.x > 0 else 0
    colours = plane.data.color_attributes.new('Col', 'BYTE_COLOR', 'CORNER')
    for index, value in enumerate(colours.data):
        value.color = (index / 16.0, 0.5, 1.0 - index / 16.0, 1.0)
    plane.data.color_attributes.active_color = colours
    plane.data.color_attributes.render_color_index = plane.data.color_attributes.active_color_index
    bpy.ops.mesh.primitive_cube_add(location=(0, -4, 0))
    smooth = bpy.context.object
    smooth.name = 'Smooth'
    crease = smooth.data.attributes.new('crease_edge', 'FLOAT', 'EDGE')
    for index in range(len(smooth.data.edges)):
        crease.data[index].value = 1.0 if index < 4 else 0.0
    subdivision = smooth.modifiers.new('Subdivision', 'SUBSURF')
    subdivision.levels = subdivision.render_levels = 2
    subdivision.use_limit_surface = False
    bpy.ops.curve.primitive_bezier_curve_add(location=(0, 0, 4))
    bpy.context.object.name = 'Curve'
    bpy.ops.surface.primitive_nurbs_surface_surface_add(location=(4, 4, 0))
    bpy.context.object.name = 'Surface'
    bpy.ops.mesh.primitive_cube_add(size=1, location=(-4, -4, 0))
    emitter = bpy.context.object
    emitter.name = 'Emitter'
    emitter.modifiers.new('Particles', 'PARTICLE_SYSTEM')
    particles = emitter.particle_systems[0].settings
    particles.count = 8
    particles.frame_start, particles.frame_end = start, start
    particles.lifetime = 100
    particles.emit_from = 'VERT'
    particles.use_emit_random = False
    particles.physics_type = 'NO'
    bpy.ops.object.camera_add(location=(0, -8, 2))
    camera = bpy.context.object
    camera.data.lens = 35.0
    camera.data.sensor_width = 36.0
    camera.data.clip_start, camera.data.clip_end = 0.5, 200.0
    # Blender's evaluation of the subdivided cube and the surface in their own space, Z-up turned to Alembic's Y-up: (x, y, z) to (x, z, -y)
    depsgraph = bpy.context.evaluated_depsgraph_get()
    evaluated = {}
    for name in ('Smooth', 'Surface'):
        obj = bpy.data.objects[name].evaluated_get(depsgraph)
        mesh = obj.to_mesh()
        evaluated[name] = {'positions': [c for v in mesh.vertices for c in (v.co.x, v.co.z, -v.co.y)], 'faces': len(mesh.polygons)}
        obj.to_mesh_clear()
    return {'objects': {o.name: (o.parent.name if o.parent else None) for o in bpy.data.objects},
            'meshes': {o.name: o.data.name for o in bpy.data.objects if o.type == 'MESH'},
            'camera': {'lens': 35.0, 'sensor_width': 36.0, 'clip_start': 0.5, 'clip_end': 200.0},
            'smooth_level_2': evaluated['Smooth'], 'surface_mesh': evaluated['Surface']}


def build_changing(fps, start, end, face_sets=False):
    import bpy
    bpy.ops.wm.read_factory_settings(use_empty=True)
    scene = bpy.context.scene
    scene.render.fps, scene.render.fps_base = fps, 1.0
    scene.frame_start, scene.frame_end = start, end
    bpy.ops.mesh.primitive_cube_add(size=1, location=(0, 0, 0))
    cube = bpy.context.object
    cube.name = 'Stack'
    if face_sets:
        for name in ('Even', 'Odd'):
            cube.data.materials.append(bpy.data.materials.new(name))
        for polygon in cube.data.polygons:
            polygon.material_index = polygon.index % 2
    array = cube.modifiers.new('Array', 'ARRAY')
    array.relative_offset_displace = (1.5, 0.0, 0.0)
    for frame in range(start, end + 1):
        array.count = frame
        array.keyframe_insert('count', frame=frame)

    # Each frame's evaluated mesh in Alembic's Y-up space, its faces as counts and indices
    frames = []
    for frame in range(start, end + 1):
        scene.frame_set(frame)
        depsgraph = bpy.context.evaluated_depsgraph_get()
        evaluated = cube.evaluated_get(depsgraph)
        mesh = evaluated.to_mesh()
        frames.append({'positions': [c for v in mesh.vertices for c in (v.co.x, v.co.z, -v.co.y)],
                       'counts': [len(p.vertices) for p in mesh.polygons],
                       'indices': [i for p in mesh.polygons for i in p.vertices]})
        if face_sets:
            frames[-1]['materials'] = [cube.material_slots[p.material_index].name for p in mesh.polygons]
        evaluated.to_mesh_clear()
    scene.frame_set(start)
    return {'objects': {o.name: (o.parent.name if o.parent else None) for o in bpy.data.objects},
            'meshes': {o.name: o.data.name for o in bpy.data.objects if o.type == 'MESH'}, 'frames': frames}


def read_back_materials(path, start, end):
    # Each frame's material per face as Blender's own importer reads the archive
    import bpy
    bpy.ops.wm.read_factory_settings(use_empty=True)
    bpy.ops.wm.alembic_import(filepath=path)
    mesh_object = next(o for o in bpy.data.objects if o.type == 'MESH')
    frames = []
    for frame in range(start, end + 1):
        bpy.context.scene.frame_set(frame)
        evaluated = mesh_object.evaluated_get(bpy.context.evaluated_depsgraph_get())
        mesh = evaluated.to_mesh()
        frames.append([mesh_object.material_slots[p.material_index].name for p in mesh.polygons])
        evaluated.to_mesh_clear()
    return frames


def build_painted(fps, start, end):
    import bpy
    bpy.ops.wm.read_factory_settings(use_empty=True)
    scene = bpy.context.scene
    scene.render.fps, scene.render.fps_base = fps, 1.0
    scene.frame_start, scene.frame_end = start, end
    bpy.ops.mesh.primitive_grid_add(x_subdivisions=3, y_subdivisions=3, size=2, location=(0, 0, 0))
    grid = bpy.context.object
    grid.name = 'Painted'
    colours = grid.data.color_attributes.new('Col', 'BYTE_COLOR', 'CORNER')
    for index, value in enumerate(colours.data):
        value.color = (index / len(colours.data), 1.0 - index / len(colours.data), 0.5, 1.0)
    grid.data.color_attributes.active_color = colours
    grid.data.color_attributes.render_color_index = grid.data.color_attributes.active_color_index
    grid.shape_key_add(name='Basis')
    lifted = grid.shape_key_add(name='Lifted')
    for index, vertex in enumerate(lifted.data):
        vertex.co.z = 0.25 * (index + 1)
    for frame, value in ((start, 0.0), ((start + end) // 2, 1.0), (end, 0.0)):
        lifted.value = value
        lifted.keyframe_insert('value', frame=frame)
    return {'objects': {o.name: (o.parent.name if o.parent else None) for o in bpy.data.objects},
            'meshes': {o.name: o.data.name for o in bpy.data.objects if o.type == 'MESH'}, 'points': len(grid.data.vertices)}


def build_smooth(fps, start, end):
    import bpy
    bpy.ops.wm.read_factory_settings(use_empty=True)
    scene = bpy.context.scene
    scene.render.fps, scene.render.fps_base = fps, 1.0
    scene.frame_start, scene.frame_end = start, end
    bpy.ops.mesh.primitive_uv_sphere_add(segments=8, ring_count=6, location=(0, 0, 0))
    ball = bpy.context.object
    ball.name = 'Ball'
    bpy.ops.object.shade_smooth()
    # A sharp equator splits each of its points' corner normals into the upper half's and the lower half's
    mesh = ball.data
    sharp = [e for e in mesh.edges if all(abs(mesh.vertices[v].co.z) < 1e-4 for v in e.vertices)]
    for edge in sharp:
        edge.use_edge_sharp = True
    ball.shape_key_add(name='Basis')
    squashed = ball.shape_key_add(name='Squashed')
    for vertex in squashed.data:
        vertex.co.z *= 0.5
    for frame, value in ((start, 0.0), ((start + end) // 2, 1.0), (end, 0.0)):
        squashed.value = value
        squashed.keyframe_insert('value', frame=frame)
    return {'objects': {o.name: (o.parent.name if o.parent else None) for o in bpy.data.objects},
            'meshes': {o.name: o.data.name for o in bpy.data.objects if o.type == 'MESH'},
            'normals_domain': mesh.normals_domain, 'points': len(mesh.vertices), 'corners': len(mesh.loops), 'sharp_edges': len(sharp)}


def export_usd(folder, name, fps, start, end):
    import bpy
    build_scene(fps, start, end, 'ease')
    bpy.context.scene.frame_set(start)
    bpy.ops.wm.usd_export(filepath=os.path.join(folder, name + '.usda'), export_animation=False)


def export(folder, name, fps, start, end, xsamples=1, gsamples=1, sh_open=0.0, sh_close=1.0, motion='ease', schemas=False, changing=False,
           smooth=False, face_sets=False, painted=False):
    import bpy
    if changing:
        objects = build_changing(fps, start, end, face_sets)
    elif painted:
        objects = build_painted(fps, start, end)
    elif smooth:
        objects = build_smooth(fps, start, end)
    else:
        objects = build_schemas(fps, start, end) if schemas else build_scene(fps, start, end, motion)
    path = os.path.join(folder, name + '.abc')
    bpy.ops.wm.alembic_export(filepath=path, start=start, end=end, xsamples=xsamples, gsamples=gsamples, sh_open=sh_open,
                              sh_close=sh_close, init_scene_frame_range=False, face_sets=schemas or face_sets, vcolors=schemas or painted,
                              subdiv_schema=schemas, use_instancing=True)
    scene = {'fps': fps, 'start': start, 'end': end, 'xsamples': xsamples, 'gsamples': gsamples, 'sh_open': sh_open,
             'sh_close': sh_close, 'application': 'Blender', 'motion': motion}
    scene.update(objects)
    if changing and face_sets:
        scene['read_back_materials'] = read_back_materials(path, start, end)
    return path, scene


def ogawa_tree(data):
    def walk(offset, is_data):
        if is_data:
            if offset == 0:
                return {'data': 0, 'crc': 0}
            size = struct.unpack_from('<Q', data, offset)[0]
            return {'data': size, 'crc': zlib.crc32(data[offset + 8:offset + 8 + size])}
        if offset == 0:
            return {'offset': 0, 'children': []}
        count = struct.unpack_from('<Q', data, offset)[0]
        children = []
        for index in range(count):
            entry = struct.unpack_from('<Q', data, offset + 8 + index * 8)[0]
            children.append(walk(entry & 0x7FFFFFFFFFFFFFFF, bool(entry >> 63)))
        return {'offset': offset, 'children': children}

    assert data[:5] == b'Ogawa'
    return {'frozen': data[5] == 0xFF, 'version': struct.unpack_from('>H', data, 6)[0], 'size': len(data),
            'root': walk(struct.unpack_from('<Q', data, 8)[0], False)}


def read_alembic(data):
    def children(offset):
        if offset == 0:
            return []
        count = struct.unpack_from('<Q', data, offset)[0]
        result = []
        for index in range(count):
            entry = struct.unpack_from('<Q', data, offset + 8 + index * 8)[0]
            result.append((entry & 0x7FFFFFFFFFFFFFFF, bool(entry >> 63)))
        return result

    def block(child):
        offset, is_data = child
        assert is_data
        if offset == 0:
            return b''
        size = struct.unpack_from('<Q', data, offset)[0]
        return data[offset + 8:offset + 8 + size]

    def metadata(text):
        # Pairs split at ';' and then at the first '='; the first of a repeated key is kept, and a pair without '=' ends the string
        result = {}
        position = 0
        while True:
            pair = text.find(';', position)
            assign = text.find('=', position)
            if assign == -1 and pair != -1:
                break
            if pair != -1 and assign > pair:
                break
            if assign != -1:
                key = text[position:assign]
                value = text[assign + 1:pair if pair != -1 else len(text)]
                result.setdefault(key, value)
            if pair == -1:
                break
            position = pair + 1
        return result

    root = children(struct.unpack_from('<Q', data, 8)[0])
    assert [is_data for _, is_data in root[:6]] == [True, True, False, True, True, True]
    file_version = struct.unpack('<i', block(root[0]))[0]
    library_version = struct.unpack('<i', block(root[1]))[0]
    archive_metadata = metadata(block(root[3]).decode('utf-8'))

    samplings = []
    buffer = block(root[4])
    position = 0
    while position < len(buffer):
        max_samples, per_cycle, count = struct.unpack_from('<IdI', buffer, position)
        position += 16
        times = list(struct.unpack_from('<%dd' % count, buffer, position))
        position += 8 * count
        kind = 'acyclic' if per_cycle == ACYCLIC_TIME_PER_CYCLE else ('uniform' if count == 1 else 'cyclic')
        samplings.append({'max_samples': max_samples, 'time_per_cycle': per_cycle if kind != 'acyclic' else None, 'times': times,
                          'type': kind})

    indexed = [{}]
    buffer = block(root[5])
    position = 0
    while position < len(buffer):
        size = buffer[position]
        indexed.append(metadata(buffer[position + 1:position + 1 + size].decode('utf-8')))
        position += 1 + size

    def stored_samples(header, group, kind):
        # Sample 0, then one for each sample from the first change to the last; arrays keep a dimensions block after each
        count, first, last = header['samples'], header['first_changed'], header['last_changed']
        stored = 0 if count == 0 else (1 if (first == 0 and last == 0) or last < first else last - first + 2)
        blocks = children(group)
        result = []
        for index in range(stored):
            offset = blocks[index * (2 if kind != 1 else 1)][0]
            size = struct.unpack_from('<Q', data, offset)[0] if offset else 0
            values = data[offset + 24:offset + 8 + size] if size >= 16 else b''
            sample = {'key': data[offset + 8:offset + 24].hex() if size >= 16 else '', 'offset': offset, 'size': size,
                      'crc': zlib.crc32(values)}
            if kind != 1:
                dims = block(blocks[index * 2 + 1])
                sample['dims'] = list(struct.unpack('<%dQ' % (len(dims) // 8), dims))
            if header['pod'] == 'string':
                sample['strings'] = [text.decode('utf-8') for text in values.split(b'\0')[:-1]]
            elif header['pod'] == 'wstring':
                codes = struct.unpack('<%dI' % (len(values) // 4), values)
                sample['strings'] = ''.join(chr(code) if code else '\0' for code in codes).split('\0')[:-1]
            result.append(sample)
        return result

    def hinted(buffer, position, hint):
        size = (1, 2, 4)[hint]
        return int.from_bytes(buffer[position:position + size], 'little'), position + size

    def properties(group):
        entries = children(group)
        if not entries or not entries[-1][1]:
            return []
        buffer = block(entries[-1])
        result = []
        position = 0
        while position < len(buffer):
            info = struct.unpack_from('<I', buffer, position)[0]
            position += 4
            kind = info & 3
            hint = (info >> 2) & 3
            header = {'type': ('compound', 'scalar', 'array', 'array')[kind]}
            if kind != 0:
                header['pod'] = POD_NAMES[(info >> 4) & 15]
                header['extent'] = (info >> 12) & 0xFF
                header['scalar_like'] = bool(kind & 1)
                header['homogeneous'] = bool(info & 0x400)
                header['samples'], position = hinted(buffer, position, hint)
                if info & 0x200:
                    header['first_changed'], position = hinted(buffer, position, hint)
                    header['last_changed'], position = hinted(buffer, position, hint)
                elif info & 0x800:
                    header['first_changed'], header['last_changed'] = 0, 0
                else:
                    header['first_changed'], header['last_changed'] = 1, header['samples'] - 1
                header['time_sampling'] = 0
                if info & 0x100:
                    header['time_sampling'], position = hinted(buffer, position, hint)
            size, position = hinted(buffer, position, hint)
            header['name'] = buffer[position:position + size].decode('utf-8')
            position += size
            index = (info >> 20) & 0xFF
            if index == 0xFF:
                size, position = hinted(buffer, position, hint)
                header['metadata'] = metadata(buffer[position:position + size].decode('utf-8'))
                position += size
            else:
                header['metadata'] = indexed[index]
            if kind == 0:
                header['properties'] = properties(entries[len(result)][0])
            else:
                header['stored'] = stored_samples(header, entries[len(result)][0], kind)
            result.append(header)
        return result

    def obj(group, name, full_name, meta):
        entries = children(group)
        result = {'name': name, 'full_name': full_name, 'metadata': meta, 'children': [], 'properties': []}
        if entries and not entries[0][1]:
            result['properties'] = properties(entries[0][0])
        if entries and entries[-1][1]:
            buffer = block(entries[-1])
            if len(buffer) >= 32:
                result['properties_hash'] = buffer[-32:-16].hex()
                result['children_hash'] = buffer[-16:].hex()
            buffer = buffer[:-32] if len(buffer) > 32 else b''
            position = 0
            while position < len(buffer):
                size = struct.unpack_from('<I', buffer, position)[0]
                child_name = buffer[position + 4:position + 4 + size].decode('utf-8')
                position += 4 + size
                index = buffer[position]
                position += 1
                if index == 0xFF:
                    size = struct.unpack_from('<I', buffer, position)[0]
                    child_meta = metadata(buffer[position + 4:position + 4 + size].decode('utf-8'))
                    position += 4 + size
                else:
                    child_meta = indexed[index]
                child_full = ('' if full_name == '/' else full_name) + '/' + child_name
                result['children'].append(obj(entries[len(result['children']) + 1][0], child_name, child_full, child_meta))
        return result

    return {'file_version': file_version, 'library_version': library_version, 'metadata': archive_metadata,
            'time_samplings': samplings, 'indexed_metadata': indexed, 'top': obj(root[2][0], 'ABC', '/', archive_metadata)}


def write(folder, path, scene):
    with open(path, 'rb') as file:
        data = file.read()
    result = ogawa_tree(data)
    result['alembic'] = read_alembic(data)
    result['scene'] = scene
    with open(os.path.splitext(path)[0] + '.json', 'w') as file:
        json.dump(result, file, separators=(',', ':'))


FIXTURES = {
    'blender_scene': dict(fps=24, start=1, end=10),
    'blender_subframes': dict(fps=30, start=1, end=4, xsamples=3, gsamples=2, sh_open=-0.25, sh_close=0.25),
    'blender_still': dict(fps=25, start=5, end=5),
    'blender_return': dict(fps=24, start=1, end=9, motion='return'),
    'blender_schemas': dict(fps=24, start=1, end=1, schemas=True),
    'blender_changing': dict(fps=24, start=1, end=4, changing=True),
    'blender_changing_sets': dict(fps=24, start=1, end=4, changing=True, face_sets=True),
    'blender_smooth': dict(fps=24, start=1, end=3, smooth=True),
    'blender_painted': dict(fps=24, start=1, end=3, painted=True),
    'blender_scene_usd': dict(fps=24, start=1, end=10, usd=True),
}

if __name__ == '__main__':
    if sys.argv[1] == '--walk':
        folder = sys.argv[2]
        for name in sorted(FIXTURES):
            if FIXTURES[name].get('usd'):
                continue

            path = os.path.join(folder, name + '.abc')
            with open(os.path.splitext(path)[0] + '.json') as file:
                scene = json.load(file)['scene']
            write(folder, path, scene)
    else:
        arguments = sys.argv[sys.argv.index('--') + 1:]
        folder, names = arguments[0], arguments[1:] or sorted(FIXTURES)
        for name in names:
            settings = dict(FIXTURES[name])
            if settings.pop('usd', False):
                export_usd(folder, name, **settings)
            else:
                write(folder, *export(folder, name, **settings))
    print('DONE')
