# Writes instance_looks.results.json: for every instance in instance_looks.usda, by its X, the material OpenUSD 26.03 binds to each gprim inside
# it for the preview purpose, or its displayColor found with inheritance where it binds none, and the gprim's purpose, which the importer's test
# compares with. A material inside the instance is named from it. Run with Blender 5.2's Python:
# python -I write_instance_looks_results.py <fixture folder>
import sys, os, json
from pxr import Usd, UsdGeom, UsdShade
folder = sys.argv[1]
stage = Usd.Stage.Open(os.path.join(folder, 'instance_looks.usda'))
results = {}
for prim in stage.Traverse():
    if not prim.IsInstance():
        continue
    looks = {}
    for inner in Usd.PrimRange(prim, Usd.TraverseInstanceProxies()):
        if not inner.IsA(UsdGeom.Gprim):
            continue
        material = UsdShade.MaterialBindingAPI(inner).ComputeBoundMaterial('preview')[0]
        color = UsdGeom.PrimvarsAPI(inner).FindPrimvarWithInheritance('displayColor')
        flat = [list(c) for c in color.ComputeFlattened()] if color and color.HasValue() else None
        looks[inner.GetName()] = {
            'Material': material.GetPrim().GetName() if material else None,
            'Color': flat[0] if flat and not material else None,
            'Purpose': UsdGeom.Imageable(inner).ComputePurpose()}
    results[str(int(UsdGeom.Xformable(prim).ComputeLocalToWorldTransform(0).ExtractTranslation()[0]))] = {'Name': prim.GetName(), 'Gprims': looks}
json.dump(results, open(os.path.join(folder, 'instance_looks.results.json'), 'w'), indent=1, sort_keys=True)
print(len(results), 'instances of', len(stage.GetPrototypes()), 'prototypes')
