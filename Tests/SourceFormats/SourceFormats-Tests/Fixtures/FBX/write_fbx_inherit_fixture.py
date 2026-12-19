# Writes inherit_types.fbx, a hand-made ASCII FBX of models whose parents scale unevenly, one child for each inherit type, with every
# transform component (offsets, pivots, pre- and post-rotations, rotation orders, a model whose RotationActive is off) and a geometric
# transform; and inherit_types.json, each model's local, geometric and world transforms for row vectors. Blender's importer ignores the
# inherit type, so the world transforms come from the FBX SDK's documented composition (its CalculateGlobalTransform sample, with the
# post-rotation inverted as its later documentation corrects), worked here in plain Python:
#   GlobalTranslation = ParentWorld * LocalTranslation, where the local translation carries the pivots and offsets
#   RrSs: GlobalRS = ParentRotation * LocalRotation * ParentScale * LocalScale
#   RSrs: World = ParentWorld * Local
#   Rrs:  GlobalRS = ParentRotation * LocalRotation * ParentScale * ParentLocalScale^-1 * LocalScale
# with the parent's rotation its world transform's axes normalized and made orthogonal in order, and its scale what's left of it. Run:
#   python write_fbx_inherit_fixture.py <fixture folder>
import json
import math
import os
import sys

folder = sys.argv[1]


def identity():
    return [[1.0 if r == c else 0.0 for c in range(4)] for r in range(4)]


def mul(a, b):
    return [[sum(a[r][k] * b[k][c] for k in range(4)) for c in range(4)] for r in range(4)]


def translation(t):
    m = identity()
    for i in range(3):
        m[i][3] = t[i]
    return m


def scaling(s):
    m = identity()
    for i in range(3):
        m[i][i] = s[i]
    return m


def axis_rotation(axis, degrees):
    c, s = math.cos(math.radians(degrees)), math.sin(math.radians(degrees))
    a, b = (axis + 1) % 3, (axis + 2) % 3
    m = identity()
    m[a][a], m[a][b], m[b][a], m[b][b] = c, -s, s, c
    return m


ORDERS = {0: (0, 1, 2), 1: (0, 2, 1), 2: (1, 2, 0), 3: (1, 0, 2), 4: (2, 0, 1), 5: (2, 1, 0), 6: (0, 1, 2)}


def rotation(degrees, order=0):
    m = identity()
    for axis in ORDERS[order]:
        m = mul(axis_rotation(axis, degrees[axis]), m)
    return m


def inverse_rigid(m):
    # Inverse of a rotation, or of a translation
    r = identity()
    for i in range(3):
        for j in range(3):
            r[i][j] = m[j][i]
    for i in range(3):
        r[i][3] = -sum(r[i][k] * m[k][3] for k in range(3))
    return r


def neg(v):
    return [-x for x in v]


MODELS = [
    # name, parent, translation, rotation, scaling, extras
    ('Parent', None, (1, 2, 3), (10, 20, 30), (2, 1, 0.5), {'InheritType': 1}),
    ('ChildRrSs', 'Parent', (0.5, -1, 2), (45, 0, 0), (1, 3, 1), {'InheritType': 0}),
    ('ChildRSrs', 'Parent', (0.5, -1, 2), (45, 0, 0), (1, 3, 1), {'InheritType': 1}),
    ('ChildRrs', 'Parent', (0.5, -1, 2), (45, 0, 0), (1, 3, 1), {'InheritType': 2}),
    ('Grandchild', 'ChildRrSs', (1, 1, 1), (0, 0, 15), (1, 1, 1), {'InheritType': 1}),
    ('Pivots', 'Parent', (3, 0, 0), (30, 60, 90), (1.5, 0.5, 2), {
        'InheritType': 1, 'RotationActive': 1, 'RotationOrder': 5, 'PreRotation': (5, 10, 15), 'PostRotation': (-20, 0, 40),
        'RotationOffset': (0.1, 0.2, 0.3), 'RotationPivot': (1, -1, 0.5), 'ScalingOffset': (-0.5, 0, 0.5), 'ScalingPivot': (0.25, 0.5, -0.75),
        'GeometricTranslation': (0, 2, 0), 'GeometricRotation': (90, 0, 0), 'GeometricScaling': (2, 2, 2)}),
    ('Inactive', 'Parent', (0, 0, 1), (10, 0, 0), (1, 1, 1), {'InheritType': 1, 'RotationActive': 0, 'RotationOrder': 3, 'PreRotation': (90, 0, 0)}),
]

worlds = {}
results = {}
for name, parent, t, r, s, extras in MODELS:
    active = extras.get('RotationActive', 0) != 0
    pre = extras.get('PreRotation', (0, 0, 0)) if active else (0, 0, 0)
    post = extras.get('PostRotation', (0, 0, 0)) if active else (0, 0, 0)
    order = extras.get('RotationOrder', 0) if active else 0
    roff, rp = extras.get('RotationOffset', (0, 0, 0)), extras.get('RotationPivot', (0, 0, 0))
    soff, sp = extras.get('ScalingOffset', (0, 0, 0)), extras.get('ScalingPivot', (0, 0, 0))
    local_rotation = mul(mul(rotation(pre), rotation(r, order)), inverse_rigid(rotation(post)))
    local = identity()
    for factor in (translation(t), translation(roff), translation(rp), local_rotation, translation(neg(rp)), translation(soff), translation(sp),
                   scaling(s), translation(neg(sp))):
        local = mul(local, factor)
    geometric = mul(mul(translation(extras.get('GeometricTranslation', (0, 0, 0))), rotation(extras.get('GeometricRotation', (0, 0, 0)))),
                    scaling(extras.get('GeometricScaling', (1, 1, 1))))

    inherit = extras['InheritType']
    if parent is None:
        world = local
    elif inherit == 1:
        world = mul(worlds[parent], local)
    else:
        p = worlds[parent]
        axes = [[p[row][axis] for row in range(3)] for axis in range(3)]
        x = axes[0]
        length = math.sqrt(sum(v * v for v in x))
        x = [v / length for v in x]
        y = axes[1]
        dot = sum(a * b for a, b in zip(x, y))
        y = [b - dot * a for a, b in zip(x, y)]
        length = math.sqrt(sum(v * v for v in y))
        y = [v / length for v in y]
        z = [x[1] * y[2] - x[2] * y[1], x[2] * y[0] - x[0] * y[2], x[0] * y[1] - x[1] * y[0]]
        parent_rotation = identity()
        for row in range(3):
            parent_rotation[row][0], parent_rotation[row][1], parent_rotation[row][2] = x[row], y[row], z[row]
        upper = [[p[i][j] if i < 3 and j < 3 else (1.0 if i == j else 0.0) for j in range(4)] for i in range(4)]
        parent_scale = mul(inverse_rigid(parent_rotation), upper)
        if inherit == 2:
            parent_local_scale = next(m[4] for m in MODELS if m[0] == parent)
            parent_scale = mul(parent_scale, scaling([1.0 / v for v in parent_local_scale]))
        world = mul(mul(mul(parent_rotation, local_rotation), parent_scale), scaling(s))
        for row in range(3):
            world[row][3] = sum(p[row][k] * local[k][3] for k in range(3)) + p[row][3]
    worlds[name] = world

    def row_vector(m):
        return [m[c][r] for r in range(4) for c in range(4)]

    results[name] = {'local': row_vector(local), 'geometric': row_vector(geometric), 'world': row_vector(world)}

lines = ['; FBX 7.4.0 project file', '; Hand-made: one child of an unevenly scaled parent for each inherit type, and every transform component', '',
         'FBXHeaderExtension:  {', '\tFBXHeaderVersion: 1003', '\tFBXVersion: 7400', '}', '', 'Objects:  {']
for index, (name, parent, t, r, s, extras) in enumerate(MODELS):
    lines.append('\tModel: %d, "Model::%s", "Null" {' % (100 + index, name))
    lines.append('\t\tProperties70:  {')
    for key, value in (('Lcl Translation', t), ('Lcl Rotation', r), ('Lcl Scaling', s)):
        lines.append('\t\t\tP: "%s", "%s", "", "A",%s' % (key, key, ','.join(repr(float(v)) for v in value)))
    for key, value in extras.items():
        if isinstance(value, tuple):
            lines.append('\t\t\tP: "%s", "Vector3D", "Vector", "",%s' % (key, ','.join(repr(float(v)) for v in value)))
        else:
            lines.append('\t\t\tP: "%s", "%s", "", "",%d' % (key, 'enum' if key != 'RotationActive' else 'bool', value))
    lines.append('\t\t}')
    lines.append('\t}')
lines.append('}')
lines.append('')
lines.append('Connections:  {')
for index, (name, parent, *_) in enumerate(MODELS):
    parent_id = 0 if parent is None else 100 + [m[0] for m in MODELS].index(parent)
    lines.append('\tC: "OO",%d,%d' % (100 + index, parent_id))
lines.append('}')

with open(os.path.join(folder, 'inherit_types.fbx'), 'w', newline='\n') as file:
    file.write('\n'.join(lines) + '\n')
with open(os.path.join(folder, 'inherit_types.json'), 'w') as file:
    json.dump(results, file, indent=1)
print('DONE')
