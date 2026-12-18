# Writes subdivision_blender.json: cages built here, each with Blender's Subdivision modifier applied (Blender refines with OpenSubdiv), for
# the engine's refiner to match. The cages hold edge and vertex creases, n-gons and triangles, open boundaries, a non-manifold fin and UVs
# with seams, refined under each boundary and UV smoothing option. Run with Blender 5.2:
#   blender -b --factory-startup --python write_subdivision_fixtures.py -- subdivision_blender.json
import bpy
import json
import sys

UV_SMOOTH = {
    'NONE': 'All',
    'PRESERVE_CORNERS': 'CornersOnly',
    'PRESERVE_CORNERS_AND_JUNCTIONS': 'CornersPlus1',
    'PRESERVE_CORNERS_JUNCTIONS_AND_CONCAVE': 'CornersPlus2',
    'PRESERVE_BOUNDARIES': 'Boundaries',
    'SMOOTH_ALL': 'None',
}

BOUNDARY = {'ALL': 'EdgeOnly', 'PRESERVE_CORNERS': 'EdgeAndCorner'}

# Semi-sharp creases along the regions' seams and inside one region's span at a seam vertex, decaying over the levels
REGION_CREASES = {(11, 12): 0.45, (12, 13): 0.45, (16, 17): 0.3, (7, 12): 0.35, (2, 7): 0.2}


def cube():
    verts = [(-1, -1, -1), (1, -1, -1), (1, 1, -1), (-1, 1, -1), (-1, -1, 1), (1, -1, 1), (1, 1, 1), (-1, 1, 1)]
    faces = [(0, 3, 2, 1), (4, 5, 6, 7), (0, 1, 5, 4), (1, 2, 6, 5), (2, 3, 7, 6), (3, 0, 4, 7)]
    return verts, faces


def grid(n):
    verts = [(x / n * 2 - 1, y / n * 2 - 1, 0.25 * ((x * 7 + y * 3) % 5) / 5) for y in range(n + 1) for x in range(n + 1)]
    faces = [(y * (n + 1) + x, y * (n + 1) + x + 1, (y + 1) * (n + 1) + x + 1, (y + 1) * (n + 1) + x) for y in range(n) for x in range(n)]
    return verts, faces


def tower():
    # An open-bottomed box under a four-sided pyramid: quads, triangles and a boundary
    verts = [(-1, -1, 0), (1, -1, 0), (1, 1, 0), (-1, 1, 0), (-1, -1, 1.5), (1, -1, 1.5), (1, 1, 1.5), (-1, 1, 1.5), (0, 0, 2.5)]
    faces = [(0, 1, 5, 4), (1, 2, 6, 5), (2, 3, 7, 6), (3, 0, 4, 7), (4, 5, 8), (5, 6, 8), (6, 7, 8), (7, 4, 8)]
    return verts, faces


def prism():
    # A hexagonal prism: two hexagons and six quads, one hexagon lifted at a corner
    import math
    ring = [(math.cos(i * math.pi / 3), math.sin(i * math.pi / 3)) for i in range(6)]
    verts = [(x, y, 0) for x, y in ring] + [(x, y, 1 + (0.3 if i == 0 else 0)) for i, (x, y) in enumerate(ring)]
    faces = [tuple(reversed(range(6))), tuple(range(6, 12))] + [(i, (i + 1) % 6, 6 + (i + 1) % 6, 6 + i) for i in range(6)]
    return verts, faces


def fin():
    # Three quads sharing one edge, and a fourth beside one of them
    verts = [(0, 0, 0), (0, 0, 1), (1, 0, 0), (1, 0, 1), (-0.5, 0.8, 0), (-0.5, 0.8, 1), (-0.5, -0.8, 0), (-0.5, -0.8, 1), (2, 0.2, 0), (2, 0.2, 1)]
    faces = [(0, 2, 3, 1), (1, 5, 4, 0), (0, 6, 7, 1), (2, 8, 9, 3)]
    return verts, faces


def book():
    # Three strips of two quads bound along a spine of two edges, so the spine's middle vertex is a crease where they meet
    verts = [(0, 0, 0), (0, 0, 1), (0, 0, 2)]
    faces = []
    for page, (x, y) in enumerate([(1, 0), (-0.5, 0.86), (-0.5, -0.86)]):
        base = len(verts)
        verts += [(x, y, z + 0.1 * page) for z in range(3)]
        for z in range(2):
            faces.append((z, z + 1, base + z + 1, base + z) if page % 2 else (z, base + z, base + z + 1, z + 1))
    return verts, faces


def oddities():
    # Two quads meeting at a single vertex, and two that share an edge the same way round
    verts = [(0, 0, 0), (1, 0, 0), (1, 1, 0), (0, 1, 0), (-1, 0, 0.2), (-1, -1, 0), (0, -1, 0.1), (2, 0, 0.3), (2, 1, 0), (1, 2, 0.4), (2, 2, 0.1), (0, 2, 0.2)]
    faces = [(0, 1, 2, 3), (0, 4, 5, 6), (1, 7, 8, 2), (2, 8, 10, 9), (3, 2, 9, 11)]
    faces[3] = (2, 9, 10, 8)
    return verts, faces


def face_island_uvs(faces):
    # Every face its own square of UV space, so every edge is a seam
    uvs = []
    for index, face in enumerate(faces):
        u0 = (index % 4) * 0.25
        v0 = (index // 4) * 0.25
        corners = [(0, 0), (1, 0), (1, 1), (0, 1), (0.5, 1.2), (-0.2, 0.5)]
        uvs.append([(u0 + 0.2 * corners[c % len(corners)][0] + 0.02, v0 + 0.2 * corners[c % len(corners)][1] + 0.02) for c in range(len(face))])
    return uvs


def planar_uvs(verts, faces):
    return [[(verts[v][0] * 0.4 + 0.5, verts[v][1] * 0.4 + 0.5) for v in face] for face in faces]


def region_uvs(verts, faces, n):
    # UVs that aren't linear in the positions, so smoothing them differs from interpolating them linearly, split into regions whose
    # seams meet three ways at one vertex, leave a single face's corner in a concave one, and end inside a region as a dart
    import math
    def region(x, y):
        if x < 2:
            return 0
        if y < 2:
            return 1
        return 3 if (x, y) == (n - 1, n - 1) else 2
    uvs = []
    for index, face in enumerate(faces):
        x = index % n
        y = index // n
        face_uvs = []
        for v in face:
            px, py = verts[v][0], verts[v][1]
            u = px * 0.4 + 0.5 + 0.05 * math.sin(3 * px + 1) * math.cos(2 * py)
            w = py * 0.4 + 0.5 + 0.04 * math.cos(2.5 * px) * math.sin(py + 0.5)
            r = region(x, y)
            u += [0.0, 0.15, 0.1, 0.3][r]
            w += [0.0, 0.0, 0.12, 0.3][r]
            if (x, y) == (1, 0) and abs(px - (x + 1) / n * 2 + 1) < 1e-6:
                u += 0.07
            face_uvs.append((u, w))
        uvs.append(face_uvs)
    return uvs


def cross_uvs():
    # The cube unwrapped as a cross, seams where its outer edges meet
    layout = {
        0: [(1, 0), (1, 1), (2, 1), (2, 0)],
        1: [(1, 2), (2, 2), (2, 3), (1, 3)],
        2: [(1, 1), (2, 1), (2, 2), (1, 2)],
        3: [(2, 1), (3, 1), (3, 2), (2, 2)],
        4: [(2, 3), (1, 3), (1, 4), (2, 4)],
        5: [(1, 1), (0, 1), (0, 2), (1, 2)],
    }
    return [[(u * 0.25, v * 0.25) for u, v in layout[face]] for face in range(6)]


def build(name, verts, faces, uvs, edge_creases, vert_creases):
    mesh = bpy.data.meshes.new(name)
    mesh.from_pydata(verts, [], faces)
    mesh.update()
    if edge_creases:
        attribute = mesh.attributes.new('crease_edge', 'FLOAT', 'EDGE')
        for edge in mesh.edges:
            attribute.data[edge.index].value = edge_creases.get(tuple(sorted(edge.vertices)), 0.0)
    if vert_creases:
        attribute = mesh.attributes.new('crease_vert', 'FLOAT', 'POINT')
        for vertex, crease in vert_creases.items():
            attribute.data[vertex].value = crease
    if uvs:
        layer = mesh.uv_layers.new(name='UVMap')
        loop = 0
        for face_uvs in uvs:
            for uv in face_uvs:
                layer.data[loop].uv = uv
                loop += 1
    return mesh


def cage_uv_channel(faces, uvs):
    # One value per distinct UV at each vertex, as Blender joins a vertex's corners into face-varying values
    values = []
    indices = []
    found = {}
    for face, face_uvs in zip(faces, uvs):
        for vertex, uv in zip(face, face_uvs):
            key = (vertex, round(uv[0], 6), round(uv[1], 6))
            if key not in found:
                found[key] = len(values)
                values.append(rounded(uv))
            indices.append(found[key])
    return values, indices


def rounded(values):
    # Seven significant digits, well inside the tolerance the results are compared to
    return [float('%.7g' % value) for value in values]


def refine(mesh, kind, levels, boundary, uv_smooth):
    obj = bpy.data.objects.new('Cage', mesh)
    bpy.context.scene.collection.objects.link(obj)
    modifier = obj.modifiers.new('Subdivision', 'SUBSURF')
    modifier.subdivision_type = kind
    modifier.levels = levels
    modifier.render_levels = levels
    modifier.use_limit_surface = False
    modifier.boundary_smooth = boundary
    modifier.uv_smooth = uv_smooth
    modifier.use_creases = True
    modifier.use_custom_normals = False
    depsgraph = bpy.context.evaluated_depsgraph_get()
    evaluated = obj.evaluated_get(depsgraph)
    result = evaluated.to_mesh()
    points = [rounded(v.co) for v in result.vertices]
    counts = [len(p.vertices) for p in result.polygons]
    indices = [v for p in result.polygons for v in p.vertices]
    uvs = [rounded(d.uv) for d in result.uv_layers.active.data] if result.uv_layers.active else []
    evaluated.to_mesh_clear()
    bpy.data.objects.remove(obj)
    return points, counts, indices, uvs


def add_case(cases, name, geometry, kind='CATMULL_CLARK', levels=2, boundary='PRESERVE_CORNERS', uv_smooth='PRESERVE_CORNERS_AND_JUNCTIONS', uvs=None, edge_creases=None, vert_creases=None):
    verts, faces = geometry
    mesh = build(name, verts, faces, uvs, edge_creases, vert_creases)
    points, counts, indices, result_uvs = refine(mesh, kind, levels, boundary, uv_smooth)
    case = {
        'name': name,
        'scheme': 'CatmullClark' if kind == 'CATMULL_CLARK' else 'Bilinear',
        'levels': levels,
        'boundary': BOUNDARY[boundary],
        'faceVaryingLinear': UV_SMOOTH[uv_smooth],
        'points': [rounded(v) for v in verts],
        'counts': [len(f) for f in faces],
        'indices': [v for f in faces for v in f],
        'edgeCreases': [[a, b, c] for (a, b), c in (edge_creases or {}).items()],
        'vertexCreases': [[v, c] for v, c in (vert_creases or {}).items()],
        'result': {'points': points, 'counts': counts, 'indices': indices},
    }
    if uvs:
        values, uv_indices = cage_uv_channel(faces, uvs)
        case['uvValues'] = values
        case['uvIndices'] = uv_indices
        case['result']['uvs'] = result_uvs
    cases.append(case)
    bpy.data.meshes.remove(mesh)


def main():
    output = sys.argv[sys.argv.index('--') + 1]
    cases = []
    for levels in (1, 2, 3):
        add_case(cases, 'cube_level%d' % levels, cube(), levels=levels)

    add_case(cases, 'cube_creases', cube(), levels=3, edge_creases={(0, 1): 1.0, (1, 2): 0.5, (2, 3): 0.3, (4, 5): 0.8, (5, 6): 0.8, (6, 7): 0.15}, vert_creases={6: 0.6, 3: 1.0})
    add_case(cases, 'cube_crease_loop', cube(), levels=3, edge_creases={(4, 5): 0.7, (5, 6): 0.7, (6, 7): 0.7, (4, 7): 0.7, (0, 4): 0.25})
    for boundary in ('ALL', 'PRESERVE_CORNERS'):
        add_case(cases, 'grid_%s' % BOUNDARY[boundary], grid(3), levels=2, boundary=boundary)
        add_case(cases, 'tower_%s' % BOUNDARY[boundary], tower(), levels=2, boundary=boundary, edge_creases={(4, 5): 0.6, (5, 8): 1.0})
    add_case(cases, 'prism', prism(), levels=2, edge_creases={(0, 1): 0.45}, vert_creases={6: 0.4})
    add_case(cases, 'fin', fin(), levels=2)
    add_case(cases, 'fin_uvs', fin(), levels=2, uvs=face_island_uvs(fin()[1]))
    add_case(cases, 'book', book(), levels=2, edge_creases={(0, 1): 0.4})
    add_case(cases, 'book_uvs', book(), levels=2, uvs=planar_uvs(*book()))
    add_case(cases, 'oddities', oddities(), levels=2, uvs=face_island_uvs(oddities()[1]))
    add_case(cases, 'grid_creased', grid(4), levels=3, edge_creases={(6, 7): 0.9, (7, 8): 0.9, (8, 13): 0.5, (12, 13): 1.0}, vert_creases={18: 0.7})

    for uv_smooth in UV_SMOOTH:
        option = UV_SMOOTH[uv_smooth]
        add_case(cases, 'cube_cross_uvs_%s' % option, cube(), levels=2, uv_smooth=uv_smooth, uvs=cross_uvs())
        add_case(cases, 'cube_island_uvs_%s' % option, cube(), levels=2, uv_smooth=uv_smooth, uvs=face_island_uvs(cube()[1]), edge_creases={(1, 2): 0.6})
        for boundary in ('ALL', 'PRESERVE_CORNERS'):
            verts, faces = grid(4)
            add_case(cases, 'grid_regions_%s_%s' % (option, BOUNDARY[boundary]), (verts, faces), levels=2, boundary=boundary, uv_smooth=uv_smooth, uvs=region_uvs(verts, faces, 4), edge_creases=REGION_CREASES)
        verts, faces = grid(4)
        add_case(cases, 'grid_regions_level3_%s' % option, (verts, faces), levels=3, uv_smooth=uv_smooth, uvs=region_uvs(verts, faces, 4), edge_creases=REGION_CREASES, vert_creases={12: 0.35})
        verts, faces = tower()
        add_case(cases, 'tower_uvs_%s' % option, (verts, faces), levels=2, uv_smooth=uv_smooth, uvs=face_island_uvs(faces)[:4] + planar_uvs(verts, faces)[4:])

    add_case(cases, 'cube_simple', cube(), kind='SIMPLE', levels=2, uvs=cross_uvs())
    add_case(cases, 'prism_simple', prism(), kind='SIMPLE', levels=3, uvs=face_island_uvs(prism()[1]))

    with open(output, 'w', newline='\n') as file:
        json.dump({'blender': bpy.app.version_string, 'cases': cases}, file, separators=(',', ':'))


main()
