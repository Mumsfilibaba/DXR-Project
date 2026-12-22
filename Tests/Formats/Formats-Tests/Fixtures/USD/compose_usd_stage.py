# Composes a stage with OpenUSD 26.03 and writes UsdStage.Flatten's layer of it, as crate so its specs keep the order Flatten made them in
# rather than the text writer's sorted one, which the composition tests dump with dump_usd_layer.py and
# compare with this reader's composition. Variant fallbacks follow as set=selection,selection. Run with Blender 5.2's Python:
# python -I compose_usd_stage.py <root layer> <flattened .usdc> [--without-payloads] [set=selection,...]
import sys
from pxr import Usd
fallbacks = {}
load = Usd.Stage.LoadAll
for argument in sys.argv[3:]:
    if argument == '--without-payloads':
        load = Usd.Stage.LoadNone
        continue
    name, selections = argument.split('=', 1)
    fallbacks[name] = selections.split(',')
if fallbacks:
    Usd.Stage.SetGlobalVariantFallbacks(fallbacks)
stage = Usd.Stage.Open(sys.argv[1], load)
if not stage.Flatten(addSourceFileComment=False).Export(sys.argv[2]):
    raise RuntimeError('export failed')
print('flattened')
