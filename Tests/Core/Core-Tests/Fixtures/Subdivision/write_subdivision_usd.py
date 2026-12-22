# Writes subdivision_blender.usda, two subdivision surfaces as Blender's USD export writes them (the cage with its creases, corners,
# boundary and UV interpolation), and subdivision_blender_usd.json, each refined by Blender's Subdivision modifier at level 2: its points,
# and each face corner's point and UV. Run with Blender 5.2:
#   blender -b --factory-startup --python write_subdivision_usd.py -- subdivision_blender.usda subdivision_blender_usd.json
import bpy
import json
import sys


def rounded(values):
    return [float('%.7g' % value) for value in values]


def add_object(name, verts, faces, uvs, edge_creases, vert_creases, location, boundary, uv_smooth):
    mesh = bpy.data.meshes.new(name + 'Mesh')
    mesh.from_pydata(verts, [], faces)
    mesh.update()
    crease = mesh.attributes.new('crease_edge', 'FLOAT', 'EDGE')
    for edge in mesh.edges:
        crease.data[edge.index].value = edge_creases.get(tuple(sorted(edge.vertices)), 0.0)
    corner = mesh.attributes.new('crease_vert', 'FLOAT', 'POINT')
    for vertex, value in vert_creases.items():
        corner.data[vertex].value = value
    layer = mesh.uv_layers.new(name='UVMap')
    loop = 0
    for face_uvs in uvs:
        for uv in face_uvs:
            layer.data[loop].uv = uv
            loop += 1
    obj = bpy.data.objects.new(name, mesh)
    obj.location = location
    bpy.context.scene.collection.objects.link(obj)
    modifier = obj.modifiers.new('Subdivision', 'SUBSURF')
    modifier.levels = 2
    modifier.render_levels = 2
    modifier.use_limit_surface = False
    modifier.boundary_smooth = boundary
    modifier.uv_smooth = uv_smooth
    return obj


def evaluate(obj):
    depsgraph = bpy.context.evaluated_depsgraph_get()
    evaluated = obj.evaluated_get(depsgraph)
    result = evaluated.to_mesh()
    uvs = result.uv_layers.active.data
    entry = {
        'mesh': obj.data.name,
        'points': [rounded(v.co) for v in result.vertices],
        'faces': len(result.polygons),
        'corners': [[loop.vertex_index] + rounded(uvs[loop.index].uv) for loop in result.loops],
    }
    evaluated.to_mesh_clear()
    return entry


def main():
    usd_path, json_path = sys.argv[sys.argv.index('--') + 1:][:2]
    bpy.ops.wm.read_factory_settings(use_empty=True)

    cube_verts = [(-1, -1, -1), (1, -1, -1), (1, 1, -1), (-1, 1, -1), (-1, -1, 1), (1, -1, 1), (1, 1, 1), (-1, 1, 1)]
    cube_faces = [(0, 3, 2, 1), (4, 5, 6, 7), (0, 1, 5, 4), (1, 2, 6, 5), (2, 3, 7, 6), (3, 0, 4, 7)]
    layout = [[(1, 0), (1, 1), (2, 1), (2, 0)], [(1, 2), (2, 2), (2, 3), (1, 3)], [(1, 1), (2, 1), (2, 2), (1, 2)], [(2, 1), (3, 1), (3, 2), (2, 2)], [(2, 3), (1, 3), (1, 4), (2, 4)], [(1, 1), (0, 1), (0, 2), (1, 2)]]
    cube_uvs = [[(u * 0.25, v * 0.25) for u, v in face] for face in layout]
    cube = add_object('CreasedCube', cube_verts, cube_faces, cube_uvs, {(4, 5): 0.5, (5, 6): 0.5, (0, 1): 1.0, (2, 3): 0.3}, {6: 0.7}, (0, 0, 0), 'ALL', 'PRESERVE_BOUNDARIES')

    tower_verts = [(-1, -1, 0), (1, -1, 0), (1, 1, 0), (-1, 1, 0), (-1, -1, 1.5), (1, -1, 1.5), (1, 1, 1.5), (-1, 1, 1.5), (0, 0, 2.5)]
    tower_faces = [(0, 1, 5, 4), (1, 2, 6, 5), (2, 3, 7, 6), (3, 0, 4, 7), (4, 5, 8), (5, 6, 8), (6, 7, 8), (7, 4, 8)]
    tower_uvs = [[(0.02 + 0.25 * (index % 4) + 0.2 * [0, 1, 1, 0][c], 0.02 + 0.25 * (index // 4) + 0.2 * [0, 0, 1, 1][c]) for c in range(len(face))] for index, face in enumerate(tower_faces)]
    tower = add_object('Tower', tower_verts, tower_faces, tower_uvs, {(4, 5): 0.6}, {}, (4, 0, 0), 'PRESERVE_CORNERS', 'PRESERVE_CORNERS_AND_JUNCTIONS')

    with open(json_path, 'w', newline='\n') as file:
        json.dump({'blender': bpy.app.version_string, 'meshes': [evaluate(cube), evaluate(tower)]}, file, separators=(',', ':'))

    bpy.ops.wm.usd_export(filepath=usd_path, export_subdivision='BEST_MATCH', export_materials=False)


main()
