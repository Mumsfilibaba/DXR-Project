# Writes purposes.results.json: for every mesh in purposes.usda, whether it's shown as an import keeps it by default, from OpenUSD 26.03's
# UsdGeomImageable: visible overall, and of the default purpose, or of the render purpose with its render visibility not invisible. The
# importer's tests compare with it. Run with Blender 5.2's Python: python -I write_purpose_results.py <fixture folder>
import sys, os, json
from pxr import Usd, UsdGeom
folder = sys.argv[1]
stage = Usd.Stage.Open(os.path.join(folder, 'purposes.usda'))
results = {}
for prim in stage.Traverse():
    if prim.GetTypeName() != 'Mesh':
        continue
    imageable = UsdGeom.Imageable(prim)
    purpose = imageable.ComputePurpose()
    visible = imageable.ComputeVisibility() != UsdGeom.Tokens.invisible
    shown = visible and (purpose == UsdGeom.Tokens.default_ or (purpose == UsdGeom.Tokens.render and imageable.ComputeEffectiveVisibility(UsdGeom.Tokens.render) != UsdGeom.Tokens.invisible))
    results[prim.GetName()] = {'purpose': str(purpose), 'shown': bool(shown)}
json.dump(results, open(os.path.join(folder, 'purposes.results.json'), 'w'), indent=1, sort_keys=True)
print(results)
