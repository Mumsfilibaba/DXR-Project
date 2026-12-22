# Writes native_instances.results.json: every instance in native_instances.usda with the prototype OpenUSD 26.03 gives it, numbered by
# the order prototypes are first met in a traversal, which the composition and importer tests compare with. Run with Blender 5.2's Python:
# python -I write_native_instance_results.py <fixture folder>
import sys, os, json
from pxr import Usd
folder = sys.argv[1]
stage = Usd.Stage.Open(os.path.join(folder, 'native_instances.usda'))
numbers, results = {}, {}
for prim in stage.Traverse():
    if prim.IsInstance():
        prototype = prim.GetPrototype().GetPath()
        numbers.setdefault(prototype, len(numbers))
        results[str(prim.GetPath())] = numbers[prototype]
json.dump(results, open(os.path.join(folder, 'native_instances.results.json'), 'w'), indent=1, sort_keys=True)
print(results)
