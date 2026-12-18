# Writes skel.usda, skeletons, skinned meshes and blend shapes covering UsdSkel's bindings, and skel_baked.json, what OpenUSD 26.03 makes
# of them: each skeleton's joint transforms and skinning transforms at times, which prims UsdSkelCache binds to which skeleton, and each
# skinned prim's points and normals as UsdSkelBakeSkinning bakes them, in the prim's own space, with the transform from the skeleton's
# space into the prim's. Run with Blender 5.2's Python, which ships OpenUSD:
#   python -I write_skel_fixtures.py <fixture folder>
import json
import math
import os
import sys

from pxr import Gf, Sdf, Usd, UsdGeom, UsdSkel, Vt

folder = sys.argv[1]
stage = Usd.Stage.CreateInMemory()
stage.SetStartTimeCode(1)
stage.SetEndTimeCode(5)
stage.SetTimeCodesPerSecond(24)
stage.SetFramesPerSecond(48)
UsdGeom.SetStageUpAxis(stage, UsdGeom.Tokens.y)


def transform(translate=(0, 0, 0), axis=(0, 0, 1), angle=0.0, scale=(1, 1, 1)):
    return (Gf.Matrix4d().SetScale(Gf.Vec3d(*scale)) * Gf.Matrix4d().SetRotate(Gf.Rotation(Gf.Vec3d(*axis), angle)) *
            Gf.Matrix4d().SetTranslate(Gf.Vec3d(*translate)))


def quat(axis, angle):
    q = Gf.Rotation(Gf.Vec3d(*axis), angle).GetQuat()
    return Gf.Quatf(q.GetReal(), Gf.Vec3f(q.GetImaginary()))


def column(rings=5, radius=0.4, height=1.0):
    points, counts, indices = [], [], []
    for ring in range(rings):
        for side in range(4):
            angle = side * math.pi / 2 + 0.3
            points.append(Gf.Vec3f(radius * math.cos(angle), ring * height, radius * math.sin(angle)))
    for ring in range(rings - 1):
        for side in range(4):
            a, b = ring * 4 + side, ring * 4 + (side + 1) % 4
            counts.append(4)
            indices.extend([a, b, b + 4, a + 4])
    return points, counts, indices


def vertex_normals(points):
    return [Gf.Vec3f(p[0], 0, p[2]).GetNormalized() for p in points]


def make_mesh(path, xform=None):
    mesh = UsdGeom.Mesh.Define(stage, path)
    points, counts, indices = column()
    mesh.CreatePointsAttr(Vt.Vec3fArray(points))
    mesh.CreateFaceVertexCountsAttr(Vt.IntArray(counts))
    mesh.CreateFaceVertexIndicesAttr(Vt.IntArray(indices))
    mesh.CreateSubdivisionSchemeAttr(UsdGeom.Tokens.none)
    if xform is not None:
        mesh.AddTransformOp().Set(xform)
    return mesh, points, counts, indices


def bind(prim, skeleton=None, indices=None, weights=None, element_size=1, constant=False, geom_bind=None, method=None, joints=None):
    binding = UsdSkel.BindingAPI.Apply(prim)
    if skeleton:
        binding.CreateSkeletonRel().SetTargets([Sdf.Path(skeleton)])
    if indices is not None:
        binding.CreateJointIndicesPrimvar(constant, element_size).Set(Vt.IntArray(indices))
        binding.CreateJointWeightsPrimvar(constant, element_size).Set(Vt.FloatArray(weights))
    if geom_bind is not None:
        binding.CreateGeomBindTransformAttr(geom_bind)
    if method:
        binding.CreateSkinningMethodAttr(method)
    if joints is not None:
        binding.CreateJointsAttr(Vt.TokenArray(joints))
    return binding


# The first rig: a skeleton whose fourth joint's parent is found past a missing ancestor, posed by an animation that lists its joints in
# another order, and a skeleton moving over time
root = UsdSkel.Root.Define(stage, '/Rig')
root.AddTranslateOp().Set(Gf.Vec3d(0.5, 0, -1))
skel = UsdSkel.Skeleton.Define(stage, '/Rig/Skel')
skel.AddTranslateOp().Set(Gf.Vec3d(0, 0.25, 0), 1)
skel.GetPrim().GetAttribute('xformOp:translate').Set(Gf.Vec3d(0.3, 0.25, 0), 5)
joints = ['Root', 'Root/A', 'Root/A/B', 'Root/C/D']
skel.CreateJointsAttr(Vt.TokenArray(joints))
bind_world = [transform(), transform((0, 1, 0), angle=10), transform((0, 2.5, 0), angle=10), transform((1, 0, 0))]
skel.CreateBindTransformsAttr(Vt.Matrix4dArray(bind_world))
skel.CreateRestTransformsAttr(Vt.Matrix4dArray([transform(), transform((0, 1, 0)), transform((0, 1.5, 0)), transform((1, 0, 0))]))

anim = UsdSkel.Animation.Define(stage, '/Rig/Skel/Anim')
anim_joints = ['Root/A/B', 'Root', 'Root/A', 'Root/C/D']
anim.CreateJointsAttr(Vt.TokenArray(anim_joints))
anim.CreateTranslationsAttr(Vt.Vec3fArray([Gf.Vec3f(0, 1.5, 0), Gf.Vec3f(0, 0, 0), Gf.Vec3f(0, 1, 0), Gf.Vec3f(1, 0, 0)]))
rotations = anim.CreateRotationsAttr()
rotations.Set(Vt.QuatfArray([quat((1, 0, 0), 0), quat((0, 1, 0), 0), quat((0, 0, 1), 0), quat((0, 0, 1), 0)]), 1)
rotations.Set(Vt.QuatfArray([quat((1, 0, 0), 40), quat((0, 1, 0), 30), quat((0, 0, 1), -35), quat((1, 1, 0), 60)]), 3)
rotations.Set(Vt.QuatfArray([quat((1, 0, 0), 170), quat((0, 1, 0), -20), quat((0, 0, 1), 80), quat((1, 1, 0), -60)]), 5)
scales = anim.CreateScalesAttr()
scales.Set(Vt.Vec3hArray([Gf.Vec3h(1, 1, 1)] * 4), 1)
scales.Set(Vt.Vec3hArray([Gf.Vec3h(1, 1, 1), Gf.Vec3h(1, 1, 1), Gf.Vec3h(1.5, 1, 0.75), Gf.Vec3h(2, 2, 2)]), 5)
anim.CreateBlendShapesAttr(Vt.TokenArray(['Wide', 'Smile']))
shape_weights = anim.CreateBlendShapeWeightsAttr()
for time, weights in ((1, (0.0, -0.4)), (2, (0.3, 0.25)), (3, (0.75, 0.5)), (4, (1.0, 0.8)), (5, (1.6, 1.3))):
    shape_weights.Set(Vt.FloatArray(weights), time)
UsdSkel.BindingAPI.Apply(skel.GetPrim()).CreateAnimationSourceRel().SetTargets([anim.GetPath()])

# Linear skinning of two influences a point, one point weighted short of 1, with vertex normals, a bind transform and the mesh's own
# transform, and blend shapes: Smile with in-betweens below 0 and between 0 and 1, Wide on some points with normal offsets
body, body_points, _, _ = make_mesh('/Rig/Body', transform((0.2, 0, 0), (0, 1, 0), 25))
body.CreateNormalsAttr(Vt.Vec3fArray(vertex_normals(body_points)))
body.SetNormalsInterpolation(UsdGeom.Tokens.vertex)
ring_influences = [((0, 1.0), (1, 0.0)), ((0, 0.5), (1, 0.5)), ((1, 1.0), (0, 0.0)), ((1, 0.6), (2, 0.4)), ((2, 0.7), (3, 0.1))]
body_indices, body_weights = [], []
for ring in range(5):
    for side in range(4):
        for joint, weight in ring_influences[ring]:
            body_indices.append(joint)
            body_weights.append(weight)
body_binding = bind(body.GetPrim(), '/Rig/Skel', body_indices, body_weights, 2, geom_bind=transform((0, 0.1, 0), (0, 1, 0), 25))
body_binding.CreateBlendShapesAttr(Vt.TokenArray(['Smile', 'Wide']))
body_binding.CreateBlendShapeTargetsRel().SetTargets([Sdf.Path('/Rig/Body/Smile'), Sdf.Path('/Rig/Body/Wide')])
smile = UsdSkel.BlendShape.Define(stage, '/Rig/Body/Smile')
smile.CreateOffsetsAttr(Vt.Vec3fArray([Gf.Vec3f(0.1 * (i % 4), 0.05 * (i // 4), 0) for i in range(20)]))
for name, weight, scale in (('Half', 0.5, 0.3), ('Negative', -0.5, -0.6)):
    inbetween = smile.CreateInbetween(name)
    inbetween.SetWeight(weight)
    inbetween.SetOffsets(Vt.Vec3fArray([Gf.Vec3f(0.1 * (i % 4) * scale, 0, 0.02 * i * scale) for i in range(20)]))
wide = UsdSkel.BlendShape.Define(stage, '/Rig/Body/Wide')
wide.CreatePointIndicesAttr(Vt.IntArray([4, 5, 6, 7, 12]))
wide.CreateOffsetsAttr(Vt.Vec3fArray([Gf.Vec3f(0.2, 0, 0), Gf.Vec3f(0, 0, 0.2), Gf.Vec3f(-0.2, 0, 0), Gf.Vec3f(0, 0, -0.2), Gf.Vec3f(0.1, 0.1, 0.1)]))
wide.CreateNormalOffsetsAttr(Vt.Vec3fArray([Gf.Vec3f(0, 0.5, 0)] * 5))

# Dual-quaternion skinning with face-varying normals and the mesh's own joint order, which names a joint the skeleton doesn't have
arm, arm_points, arm_counts, arm_indices = make_mesh('/Rig/Arm', transform((-0.5, 0, 0.2)))
arm.CreateNormalsAttr(Vt.Vec3fArray([vertex_normals(arm_points)[i] for i in arm_indices]))
arm.SetNormalsInterpolation(UsdGeom.Tokens.faceVarying)
arm_influences = [((1, 1.0), (2, 0.0)), ((1, 0.7), (0, 0.3)), ((0, 0.5), (1, 0.5)), ((0, 0.8), (2, 0.2)), ((0, 0.5), (2, 0.5))]
arm_joint_indices, arm_joint_weights = [], []
for ring in range(5):
    for side in range(4):
        for joint, weight in arm_influences[ring]:
            arm_joint_indices.append(joint)
            arm_joint_weights.append(weight)
bind(arm.GetPrim(), '/Rig/Skel', arm_joint_indices, arm_joint_weights, 2, method='dualQuaternion', joints=['Root/A/B', 'Root/A', 'Missing'],
     geom_bind=transform((-0.5, 0, 0.2)))

# A group binding its children: the skeleton and constant influences inherited by a rigid mesh, and a mesh of its own indexed weights
group = UsdGeom.Xform.Define(stage, '/Rig/Group')
bind(group.GetPrim(), indices=[1], weights=[1.0], constant=True)
make_mesh('/Rig/Group/Rigid', transform((0, 0, 1)))
indexed, _, _, _ = make_mesh('/Rig/Group/Indexed')
indexed_binding = bind(indexed.GetPrim(), indices=[i % 4 if i % 4 != 3 else 0 for i in range(20)], weights=[1.0] * 20, element_size=1)
weights_primvar = indexed_binding.GetJointWeightsPrimvar()
weights_primvar.Set(Vt.FloatArray([1.0, 0.5]))
weights_primvar.SetIndices(Vt.IntArray([0 if i < 10 else 1 for i in range(20)]))
UsdSkel.BindingAPI(group.GetPrim()).CreateSkeletonRel().SetTargets([Sdf.Path('/Rig/Skel')])

# Blend shapes without joint influences, which deform the points but leave them in the mesh's space
shapes_only, _, _, _ = make_mesh('/Rig/ShapesOnly')
shapes_binding = bind(shapes_only.GetPrim(), '/Rig/Skel')
shapes_binding.CreateBlendShapesAttr(Vt.TokenArray(['Wide']))
shapes_binding.CreateBlendShapeTargetsRel().SetTargets([Sdf.Path('/Rig/ShapesOnly/Wide')])
only_wide = UsdSkel.BlendShape.Define(stage, '/Rig/ShapesOnly/Wide')
only_wide.CreateOffsetsAttr(Vt.Vec3fArray([Gf.Vec3f(0, 0.1 * i, 0) for i in range(20)]))

# Prims UsdSkelCache doesn't reach: one under a prim of no type, which isn't imageable, and one outside any SkelRoot
stage.DefinePrim('/Rig/Untyped')
hidden, _, _, _ = make_mesh('/Rig/Untyped/Hidden')
bind(hidden.GetPrim(), '/Rig/Skel', [0] * 20, [1.0] * 20)
loose, _, _, _ = make_mesh('/Loose')
bind(loose.GetPrim(), '/Rig/Skel', [0] * 20, [1.0] * 20)

# The second rig: the animation named by the SkelRoot rather than the skeleton, posing only the middle joint, a moving root, and
# dual-quaternion skinning of three influences a point with uneven scales
root2 = UsdSkel.Root.Define(stage, '/Rig2')
root2_translate = root2.AddTranslateOp()
for time in (1, 2, 3, 4, 5):
    root2_translate.Set(Gf.Vec3d(time * 0.1, 0, 2), time)
skel2 = UsdSkel.Skeleton.Define(stage, '/Rig2/Skel')
skel2.CreateJointsAttr(Vt.TokenArray(['J0', 'J0/J1', 'J0/J1/J2']))
skel2.CreateBindTransformsAttr(Vt.Matrix4dArray([transform(), transform((0, 1.5, 0)), transform((0, 3, 0))]))
skel2.CreateRestTransformsAttr(Vt.Matrix4dArray([transform(), transform((0, 1.5, 0)), transform((0, 1.5, 0), (1, 0, 0), 15)]))
anim2 = UsdSkel.Animation.Define(stage, '/Rig2/Anim')
anim2.CreateJointsAttr(Vt.TokenArray(['J0/J1']))
anim2.CreateTranslationsAttr(Vt.Vec3fArray([Gf.Vec3f(0, 1.5, 0)]))
rotations2 = anim2.CreateRotationsAttr()
rotations2.Set(Vt.QuatfArray([quat((0, 0, 1), 0)]), 1)
rotations2.Set(Vt.QuatfArray([quat((0, 0, 1), 120)]), 5)
scales2 = anim2.CreateScalesAttr()
scales2.Set(Vt.Vec3hArray([Gf.Vec3h(1, 1, 1)]), 1)
scales2.Set(Vt.Vec3hArray([Gf.Vec3h(0.5, 1.25, 1)]), 5)
UsdSkel.BindingAPI.Apply(root2.GetPrim()).CreateAnimationSourceRel().SetTargets([anim2.GetPath()])
tube, _, _, _ = make_mesh('/Rig2/Tube')
tube_indices, tube_weights = [], []
for ring in range(5):
    for side in range(4):
        tube_indices.extend([0, 1, 2])
        share = ring / 4.0
        tube_weights.extend([1.0 - share, share * (0.5 + 0.1 * side), share * (0.5 - 0.1 * side)])
bind(tube.GetPrim(), '/Rig2/Skel', tube_indices, tube_weights, 3, method='dualQuaternion', geom_bind=transform((0, 0, 0), (0, 1, 0), 90))

stage.GetRootLayer().Export(os.path.join(folder, 'skel.usda'))

# What OpenUSD makes of it before baking: bindings, skeleton transforms
cache = UsdSkel.Cache()
result = {'skeletons': {}, 'prims': {}}
bound = {}
for root_prim in (root, root2):
    cache.Populate(root_prim, Usd.PrimDefaultPredicate)
    for binding in cache.ComputeSkelBindings(root_prim, Usd.PrimDefaultPredicate):
        for query in binding.GetSkinningTargets():
            bound[str(query.GetPrim().GetPath())] = str(binding.GetSkeleton().GetPrim().GetPath())

times = [1 + 0.5 * i for i in range(9)] + [2.25, 3.7]


def flat(matrix):
    return [matrix[r][c] for r in range(4) for c in range(4)]


for skel_prim in (skel, skel2):
    query = cache.GetSkelQuery(skel_prim)
    entry = {'joints': [str(j) for j in query.GetJointOrder()], 'parents': list(query.GetTopology().GetParentIndices()),
             'animation': str(query.GetAnimQuery().GetPrim().GetPath()) if query.GetAnimQuery() else '', 'times': []}
    for time in times:
        entry['times'].append({'time': time, 'skel': [flat(m) for m in query.ComputeJointSkelTransforms(time)],
                               'skinning': [flat(m) for m in query.ComputeSkinningTransforms(time)]})
    result['skeletons'][str(skel_prim.GetPath())] = entry

meshes = ['/Rig/Body', '/Rig/Arm', '/Rig/Group/Rigid', '/Rig/Group/Indexed', '/Rig/ShapesOnly', '/Rig/Untyped/Hidden', '/Loose', '/Rig2/Tube']
rest = {path: UsdGeom.Mesh(stage.GetPrimAtPath(path)).GetPointsAttr().Get() for path in meshes}
original_local = {path: UsdGeom.Xformable(stage.GetPrimAtPath(path)).GetLocalTransformation() for path in meshes}

UsdSkel.BakeSkinning(UsdSkel.Root(root.GetPrim()), Gf.Interval(1, 5))
UsdSkel.BakeSkinning(UsdSkel.Root(root2.GetPrim()), Gf.Interval(1, 5))

# Each baked sample in the mesh's own space as it was before baking. A rigid mesh bakes as a transform, so its points are placed by it
for path in meshes:
    prim = stage.GetPrimAtPath(path)
    entry = {'skeleton': bound.get(path, ''), 'samples': []}
    mesh = UsdGeom.Mesh(prim)
    point_times = mesh.GetPointsAttr().GetTimeSamples()
    xform_times = UsdGeom.Xformable(prim).GetTimeSamples()
    for time in (point_times or xform_times):
        cache_at = UsdGeom.XformCache(time)
        skel_path = bound.get(path)
        skel_to_gprim = Gf.Matrix4d(1)
        if skel_path:
            skel_world = cache_at.GetLocalToWorldTransform(stage.GetPrimAtPath(skel_path))
            parent_world = cache_at.GetParentToWorldTransform(prim)
            skel_to_gprim = skel_world * (original_local[path] * parent_world).GetInverse()
        if point_times:
            points = mesh.GetPointsAttr().Get(time)
        else:
            placed = UsdGeom.Xformable(prim).GetLocalTransformation(time) * original_local[path].GetInverse()
            points = [placed.Transform(Gf.Vec3d(p)) for p in rest[path]]
        sample = {'time': time, 'points': [c for p in points for c in p], 'skelToGprim': flat(skel_to_gprim)}
        normals = mesh.GetNormalsAttr()
        if normals.GetTimeSamples():
            sample['normals'] = [c for n in normals.Get(time) for c in n]
        entry['samples'].append(sample)
    result['prims'][path] = entry

with open(os.path.join(folder, 'skel_baked.json'), 'w') as file:
    json.dump(result, file, indent=1)
print('DONE')
