# Writes bindings.results.json: for every mesh in bindings.usda, the material OpenUSD 26.03's UsdShade binds to it for the preview purpose,
# which the importer's tests compare with. Run with Blender 5.2's Python: python -I write_binding_results.py <fixture folder>
import sys, os, json
from pxr import Usd, UsdShade
folder = sys.argv[1]
stage = Usd.Stage.Open(os.path.join(folder, 'bindings.usda'))
results = {}
for prim in stage.Traverse():
    if prim.GetTypeName() != 'Mesh':
        continue
    material, relationship = UsdShade.MaterialBindingAPI(prim).ComputeBoundMaterial(UsdShade.Tokens.preview)
    results[prim.GetName()] = material.GetPrim().GetName() if material else ''
json.dump(results, open(os.path.join(folder, 'bindings.results.json'), 'w'), indent=1, sort_keys=True)
print(results)
