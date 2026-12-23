# Writes FBX geometry fixtures and what Blender makes of them:
#   layers.fbx       a binary FBX, through Blender's FBX writer, of a mesh with a layer element in each mapping and reference: normals by
#                    control point with weights, UVs by polygon vertex both indexed and direct and by control point indexed, colours by
#                    polygon, materials by polygon, smoothing, creases and visibility by edge, holes by polygon, binormals through the old
#                    "Index" reference, tangents for everything alike, two Layer nodes, a shape, a line, a NURBS curve and a NURBS surface
#   layers.json      every element of it resolved here by the rules FBX documents, to each polygon vertex, control point, polygon or edge
#   corners.fbx      the same mesh with colours by polygon vertex and smoothing by polygon, and a Lambert material without a template and one
#                    of another shading model, which write_fbx_material_fixtures.py describes
#   fbx_meshes.json  meshes as Blender's own geometry reader (import_fbx.blen_read_geom) makes them: control points, polygons, normals,
#                    UVs and colours per polygon vertex, materials and sharp faces per polygon, and sharp and creased edges by the points
#                    they join, for layers.fbx, corners.fbx, blender_scene.fbx and three small meshes of each of four sample scenes
# Run with Blender 5.2:
#   blender -b --factory-startup --python write_fbx_geometry_fixtures.py -- <engine folder> <fixture folder>
import array
import json
import math
import os
import sys

import bpy
from mathutils import Matrix

sys.path.append(os.path.join(os.path.dirname(bpy.__file__), '..', '..', 'addons_core'))
from io_scene_fbx import encode_bin, import_fbx, parse_fbx  # noqa: E402
from io_scene_fbx.data_types import ARRAY_FLOAT64, ARRAY_INT32  # noqa: E402
from io_scene_fbx.fbx_utils import FBXImportSettings  # noqa: E402

engine, folder = sys.argv[sys.argv.index('--') + 1:sys.argv.index('--') + 3]

# Two quads and a triangle over six control points; the triangle's last vertex closes the polygon list
POINTS = [0, 0, 0, 1, 0, 0, 1, 1, 0, 0, 1, 0, 2, 0, 0, 2, 1, 0]
POLYGONS = [[0, 1, 2, 3], [1, 4, 5, 2], [2, 5, 3]]
EDGES = [0, 1, 2, 3, 5, 6, 10]


def element(parent, name, *props):
    child = encode_bin.FBXElem(name.encode())
    for prop in props:
        if isinstance(prop, str):
            child.add_string(prop.encode())
        elif isinstance(prop, int):
            child.add_int32(prop)
        elif isinstance(prop, float):
            child.add_float64(prop)
        elif isinstance(prop, tuple) and prop[0] == 'i':
            child.add_int32_array(array.array(ARRAY_INT32, prop[1]))
        elif isinstance(prop, tuple) and prop[0] == 'd':
            child.add_float64_array(array.array(ARRAY_FLOAT64, [float(v) for v in prop[1]]))
    parent.elems.append(child)
    return child


def layer_element(geometry, kind, index, name, mapping, reference, arrays):
    node = element(geometry, kind, index)
    element(node, 'Version', 101)
    element(node, 'Name', name)
    element(node, 'MappingInformationType', mapping)
    element(node, 'ReferenceInformationType', reference)
    for array_name, values, is_int in arrays:
        element(node, array_name, ('i' if is_int else 'd', values))


polygon_vertices = [p for polygon in POLYGONS for p in polygon]
flat_polygons = []
for polygon in POLYGONS:
    flat_polygons.extend(polygon[:-1] + [~polygon[-1]])

ELEMENTS = [
    ('LayerElementNormal', 0, 'Normals', 'ByVertice', 'Direct', [('Normals', [0, 0, 1, 0, 0.6, 0.8, 0, 0.8, 0.6, 1, 0, 0, 0, 1, 0, 0, 0, -1], False),
                                                                 ('NormalsW', [1, 0.5, 0.25, 1, 1, 1], False)]),
    ('LayerElementUV', 0, 'UVMap', 'ByPolygonVertex', 'IndexToDirect', [('UV', [0, 0, 1, 0, 1, 1, 0, 1, 0.5, 0.5], False),
                                                                       ('UVIndex', [0, 1, 2, 3, 1, 4, 2, 4, 3, 0, 1], True)]),
    ('LayerElementUV', 1, 'Second', 'ByPolygonVertex', 'Direct', [('UV', [v * 0.1 for v in range(22)], False)]),
    ('LayerElementUV', 2, 'Third', 'ByVertice', 'IndexToDirect', [('UV', [0.25, 0.75, 0.5, 0.5], False), ('UVIndex', [0, 1, 0, 1, 1, 0], True)]),
    ('LayerElementColor', 0, 'Col', 'ByPolygon', 'IndexToDirect', [('Colors', [1, 0, 0, 1, 0, 0, 1, 0.5], False), ('ColorIndex', [1, 0, 1], True)]),
    ('LayerElementMaterial', 0, '', 'ByPolygon', 'IndexToDirect', [('Materials', [0, 1, 1], True)]),
    ('LayerElementSmoothing', 0, '', 'ByEdge', 'Direct', [('Smoothing', [1, 0, 1, 1, 0, 1, 1], True)]),
    ('LayerElementEdgeCrease', 0, '', 'ByEdge', 'Direct', [('EdgeCrease', [0, 0.25, 0, 1, 0, 0.5, 0], False)]),
    ('LayerElementVisibility', 0, '', 'ByEdge', 'Direct', [('Visibility', [1, 1, 0, 1, 1, 1, 1], True)]),
    ('LayerElementHole', 0, '', 'ByPolygon', 'Direct', [('Hole', [0, 0, 1], True)]),
    ('LayerElementBinormal', 0, 'Binormals', 'ByPolygonVertex', 'Index', [('Binormals', [1, 0, 0, 0, 1, 0], False),
                                                                        ('BinormalsIndex', [0, 1, 0, 1, 0, 1, 0, 1, 0, 1, 0], True)]),
    ('LayerElementTangent', 0, 'Tangents', 'AllSame', 'Direct', [('Tangents', [0, 0, 1], False)]),
]


def resolve(kind, mapping, reference, arrays):
    # The rules as FBX documents them, worked out here independently of the reader
    components = {'LayerElementNormal': 3, 'LayerElementBinormal': 3, 'LayerElementTangent': 3, 'LayerElementUV': 2, 'LayerElementColor': 4}.get(kind, 1)
    values = arrays[0][1]
    indices = next((a[1] for a in arrays if a[0].endswith('Index')), None)

    def value(source):
        at = indices[source] if reference != 'Direct' and indices is not None else source
        return list(values[at * components:(at + 1) * components])

    if mapping == 'ByEdge':
        return 'edge', [v for e in range(len(EDGES)) for v in value(e)]
    if mapping == 'ByPolygon':
        return 'polygon vertex', [v for p, polygon in enumerate(POLYGONS) for _ in polygon for v in value(p)]
    if mapping == 'ByVertice':
        return 'polygon vertex', [v for p in polygon_vertices for v in value(p)]
    if mapping == 'AllSame':
        return 'polygon vertex', [v for _ in polygon_vertices for v in value(0)]
    return 'polygon vertex', [v for k in range(len(polygon_vertices)) for v in value(k)]


root = encode_bin.FBXElem(b'')
header = element(root, 'FBXHeaderExtension')
element(header, 'FBXHeaderVersion', 1003)
element(header, 'FBXVersion', 7400)
objects = element(root, 'Objects')
geometry = encode_bin.FBXElem(b'Geometry')
geometry.add_int64(10)
geometry.add_string(b'Layers\x00\x01Geometry')
geometry.add_string(b'Mesh')
objects.elems.append(geometry)
element(geometry, 'Vertices', ('d', POINTS))
element(geometry, 'PolygonVertexIndex', ('i', flat_polygons))
element(geometry, 'Edges', ('i', EDGES))
expected = {'elements': []}
for kind, index, name, mapping, reference, arrays in ELEMENTS:
    layer_element(geometry, kind, index, name, mapping, reference, arrays)
    target, values = resolve(kind, mapping, reference, arrays)
    expected['elements'].append({'type': kind, 'typedIndex': index, 'name': name, 'target': target, 'values': values})
for layer_index, kinds in ((0, [('LayerElementNormal', 0), ('LayerElementUV', 0), ('LayerElementMaterial', 0)]), (1, [('LayerElementUV', 1)])):
    layer = element(geometry, 'Layer', layer_index)
    for kind, typed in kinds:
        entry = element(layer, 'LayerElement')
        element(entry, 'Type', kind)
        element(entry, 'TypedIndex', typed)
expected['edgePoints'] = []
for edge in EDGES:
    polygon = next(p for p in range(len(POLYGONS)) if sum(len(q) for q in POLYGONS[:p]) <= edge < sum(len(q) for q in POLYGONS[:p + 1]))
    start = sum(len(q) for q in POLYGONS[:polygon])
    following = edge + 1 if edge + 1 < start + len(POLYGONS[polygon]) else start
    expected['edgePoints'] += [polygon_vertices[edge], polygon_vertices[following]]

shape = encode_bin.FBXElem(b'Geometry')
shape.add_int64(11)
shape.add_string(b'Smile\x00\x01Geometry')
shape.add_string(b'Shape')
objects.elems.append(shape)
element(shape, 'Indexes', ('i', [1, 4]))
element(shape, 'Vertices', ('d', [0, 0.5, 0, 0.25, 0, 0]))
element(shape, 'Normals', ('d', [0, 0, 0, 0, 0.1, 0]))

line = encode_bin.FBXElem(b'Geometry')
line.add_int64(12)
line.add_string(b'Wire\x00\x01Geometry')
line.add_string(b'Line')
objects.elems.append(line)
element(line, 'Points', ('d', [0, 0, 0, 1, 0, 0, 1, 1, 0, 0, 1, 0]))
element(line, 'PointsIndex', ('i', [0, 1, ~2, 2, ~3]))

curve = encode_bin.FBXElem(b'Geometry')
curve.add_int64(13)
curve.add_string(b'Arc\x00\x01Geometry')
curve.add_string(b'NurbsCurve')
objects.elems.append(curve)
element(curve, 'Order', 3)
element(curve, 'Dimension', 3)
element(curve, 'Form', 'Open')
element(curve, 'Rational', 1)
element(curve, 'Points', ('d', [0, 0, 0, 1, 1, 1, 0, 0.7, 2, 0, 0, 1]))
element(curve, 'KnotVector', ('d', [0, 0, 0, 1, 1, 1]))

surface = encode_bin.FBXElem(b'Geometry')
surface.add_int64(14)
surface.add_string(b'Patch\x00\x01Geometry')
surface.add_string(b'NurbsSurface')
objects.elems.append(surface)
element(surface, 'NurbsSurfaceOrder', 2, 2)
element(surface, 'Dimensions', 2, 3)
element(surface, 'Step', 4, 5)
element(surface, 'Form', 'Open', 'Periodic')
element(surface, 'FlipNormals', 1)
element(surface, 'Points', ('d', [c for v in range(3) for u in range(2) for c in (u, v, 0, 1)]))
element(surface, 'KnotVectorU', ('d', [0, 0, 1, 1]))
element(surface, 'KnotVectorV', ('d', [0, 0, 0.5, 1, 1]))
element(root, 'Connections')

layers_path = os.path.join(folder, 'layers.fbx')
encode_bin.write(layers_path, root, 7400)

root = encode_bin.FBXElem(b'')
header = element(root, 'FBXHeaderExtension')
element(header, 'FBXHeaderVersion', 1003)
element(header, 'FBXVersion', 7400)
objects = element(root, 'Objects')
geometry = encode_bin.FBXElem(b'Geometry')
geometry.add_int64(20)
geometry.add_string(b'Corners\x00\x01Geometry')
geometry.add_string(b'Mesh')
objects.elems.append(geometry)
element(geometry, 'Vertices', ('d', POINTS))
element(geometry, 'PolygonVertexIndex', ('i', flat_polygons))
element(geometry, 'Edges', ('i', EDGES))
layer_element(geometry, 'LayerElementColor', 0, 'Painted', 'ByPolygonVertex', 'IndexToDirect', [
    ('Colors', [1, 0, 0, 1, 0, 0.5, 0, 0.75, 0.25, 0, 1, 0.5, 1, 1, 0.125, 0], False), ('ColorIndex', [0, 1, 2, 3, 1, 1, 0, 2, 3, 3, 0], True)])
layer_element(geometry, 'LayerElementColor', 1, 'Plain', 'ByPolygonVertex', 'Direct', [('Colors', [(v % 9) / 8 for v in range(44)], False)])
layer_element(geometry, 'LayerElementMaterial', 0, '', 'AllSame', 'IndexToDirect', [('Materials', [1], True)])
layer_element(geometry, 'LayerElementSmoothing', 0, '', 'ByPolygon', 'Direct', [('Smoothing', [1, 0, 2], True)])
for uuid, name, shading, values in ((21, 'Chalk', 'lambert', (('DiffuseColor', (0.2, 0.4, 0.6)), ('TransparencyFactor', (0.25,)), ('EmissiveColor', (0.0, 0.5, 1.0)))),
                                    (22, 'Odd', 'unknown', (('ReflectionFactor', (0.125,)), ('DiffuseColor', (1.0, 0.0, 0.5))))):
    material = encode_bin.FBXElem(b'Material')
    material.add_int64(uuid)
    material.add_string(name.encode() + b'\x00\x01Material')
    material.add_string(b'')
    objects.elems.append(material)
    element(material, 'ShadingModel', shading)
    properties = element(material, 'Properties70')
    for key, components in values:
        kind = 'Color' if len(components) == 3 else 'Number'
        element(properties, 'P', key, kind, '', 'A', *components)
element(root, 'Connections')
corners_path = os.path.join(folder, 'corners.fbx')
encode_bin.write(corners_path, root, 7400)
with open(os.path.join(folder, 'layers.json'), 'w') as file:
    json.dump(expected, file, indent=1)

# Blender's own geometry reader on layers.fbx, Blender's export and a few meshes of each sample scene
settings = FBXImportSettings(
    report=lambda *args: None, to_axes=None, global_matrix=Matrix(), global_scale=1.0, bake_space_transform=False, global_matrix_inv=Matrix(),
    global_matrix_inv_transposed=Matrix(), use_custom_normals=False, use_image_search=False, use_alpha_decals=False, decal_offset=0.0,
    use_anim=False, anim_offset=1.0, use_subsurf=False, use_custom_props=False, use_custom_props_enum_as_string=False,
    nodal_material_wrap_map={}, image_cache={}, ignore_leaf_bones=False, force_connect_children=False, automatic_bone_orientation=False,
    bone_correction_matrix=None, use_prepost_rot=True, colors_type='LINEAR', mtl_name_collision_mode='MAKE_UNIQUE')


def short(values):
    # Blender's meshes hold floats, so nine significant digits keep every value
    return [float('%.9g' % v) for v in values]


def describe_mesh(fbx_element):
    mesh = import_fbx.blen_read_geom(None, fbx_element, settings)
    polygons = import_fbx.elem_prop_first(import_fbx.elem_find_first(fbx_element, b'PolygonVertexIndex'))
    if len(mesh.loops) != (len(polygons) if polygons else 0):
        return None
    result = {'id': import_fbx.elem_uuid(fbx_element), 'points': short(c for v in mesh.vertices for c in v.co),
              'polygonStarts': [p.loop_start for p in mesh.polygons] + [len(mesh.loops)], 'polygonVertices': [l.vertex_index for l in mesh.loops]}
    # The file's normals as Blender maps them to polygon vertices, read before it stores them as custom normals, which it keeps only
    # approximately and which mark edges sharp of themselves
    if import_fbx.elem_find_first(fbx_element, b'LayerElementNormal'):
        mesh.attributes.new("temp_custom_normals", 'FLOAT_VECTOR', 'CORNER')
        if import_fbx.blen_read_geom_layer_normal(fbx_element, mesh):
            result['normals'] = short(c for d in mesh.attributes["temp_custom_normals"].data for c in d.vector)
    result['uvs'] = [short(c for d in layer.uv for c in d.vector) for layer in mesh.uv_layers]
    result['colors'] = [short(c for d in layer.data for c in d.color) for layer in mesh.color_attributes]
    attributes = mesh.attributes
    if 'material_index' in attributes:
        result['materials'] = [d.value for d in attributes['material_index'].data]
    if 'sharp_face' in attributes:
        result['sharpFaces'] = [bool(d.value) for d in attributes['sharp_face'].data]
    edges = [tuple(sorted(e.vertices)) for e in mesh.edges]
    if 'sharp_edge' in attributes:
        result['sharpEdges'] = [[a, b] for (a, b), d in zip(edges, attributes['sharp_edge'].data) if d.value]
    if 'crease_edge' in attributes:
        result['creases'] = [[a, b, d.value] for (a, b), d in zip(edges, attributes['crease_edge'].data) if d.value > 0.0]
    bpy.data.meshes.remove(mesh)
    return result


FILES = [layers_path, corners_path, os.path.join(folder, 'blender_scene.fbx')] + [os.path.join(engine, 'Assets', 'Scenes', p) for p in (
    'Bistro/BistroExterior.fbx', 'Bistro/BistroInterior.fbx', 'EmeraldSquare/EmeraldSquare_Day.fbx', 'SunTemple/SunTemple.fbx')]
result = {}
for path in FILES:
    if not os.path.exists(path):
        continue
    root_element, _ = parse_fbx.parse(path)
    meshes = [e for e in import_fbx.elem_find_first(root_element, b'Objects').elems if e.id == b'Geometry' and len(e.props) > 2 and e.props[2] == b'Mesh']
    small = [m for m in meshes if len(import_fbx.elem_prop_first(import_fbx.elem_find_first(m, b'PolygonVertexIndex')) or ()) <= (4000 if 'Scenes' not in path else 300)]
    chosen = small if 'Scenes' not in path else small[::max(1, len(small) // 3)][:3]
    described = [d for d in (describe_mesh(m) for m in chosen) if d is not None]
    key = os.path.relpath(path, engine).replace('\\', '/')
    result[key] = described
    print(key, len(described))

with open(os.path.join(folder, 'fbx_meshes.json'), 'w') as file:
    json.dump(result, file, separators=(',', ':'))
print('DONE')
