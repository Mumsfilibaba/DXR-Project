# Writes gprims.geomutil.json: for each gprim in gprims.usda, the points OpenUSD 26.03's GeomUtil generates for it, turned onto its axis as
# HdsiImplicitSurfaceSceneIndex turns them, and how many triangles its faces make, which the importer's tests compare with. Run with
# Blender 5.2's Python: python -I write_gprim_points.py <fixture folder>
import sys, os, json
from pxr import GeomUtil as G
folder = sys.argv[1]

def basis(axis, point):
    x, y, z = point
    if axis == 'X':
        return (z, x, y)
    if axis == 'Y':
        return (y, z, x)
    return (x, y, z)

def entry(points, topology, axis='Z'):
    counts = topology.GetFaceVertexCounts()
    return {'points': [list(basis(axis, p)) for p in points], 'triangles': sum(c - 2 for c in counts)}

result = {
    'Box': entry(G.CuboidMeshGenerator.GeneratePoints(4.0, 4.0, 4.0), G.CuboidMeshGenerator.GenerateTopology()),
    'Ball': entry(G.SphereMeshGenerator.GeneratePoints(10, 10, 3.0), G.SphereMeshGenerator.GenerateTopology(10, 10, True)),
    'Can': entry(G.CylinderMeshGenerator.GeneratePoints(10, 2.0, 4.0), G.CylinderMeshGenerator.GenerateTopology(10, True), 'X'),
    'Spike': entry(G.ConeMeshGenerator.GeneratePoints(10, 1.5, 3.0), G.ConeMeshGenerator.GenerateTopology(10, True), 'Y'),
    'Pill': entry(G.CapsuleMeshGenerator.GeneratePoints(10, 4, 0.5, 2.0), G.CapsuleMeshGenerator.GenerateTopology(10, 4, True)),
    'Floor': entry(G.PlaneMeshGenerator.GeneratePoints(2.0, 6.0), G.PlaneMeshGenerator.GenerateTopology(), 'Y'),
}
json.dump(result, open(os.path.join(folder, 'gprims.geomutil.json'), 'w'), indent=1)
print('written', {k: (len(v['points']), v['triangles']) for k, v in result.items()})
