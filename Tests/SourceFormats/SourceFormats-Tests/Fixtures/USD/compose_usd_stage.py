# Composes a stage with OpenUSD 26.03 and writes UsdStage.Flatten's layer of it, which the composition tests dump with dump_usd_layer.py and
# compare with this reader's composition. Run with Blender 5.2's Python: python -I compose_usd_stage.py <root layer> <flattened .usda>
import sys
from pxr import Usd
stage = Usd.Stage.Open(sys.argv[1])
if not stage.Flatten(addSourceFileComment=False).Export(sys.argv[2]):
    raise RuntimeError('export failed')
print('flattened')
