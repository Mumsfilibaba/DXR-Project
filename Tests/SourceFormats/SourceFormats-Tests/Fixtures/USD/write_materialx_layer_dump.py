# Writes materialx_layer.mtlx.json: the layer usdMtlx's file format reads the .mtlx into, dumped as dump_usd_layer.py dumps layers, with
# this folder's absolute path, which a local custom node's source asset holds, written as {FIXTURE}. Run with Blender 5.2's Python, which
# has OpenUSD 26.03 with usdMtlx and MaterialX 1.39.4:
#   "C:/Program Files/Blender Foundation/Blender 5.2/5.2/python/bin/python.exe" -I write_materialx_layer_dump.py
import os, subprocess, sys

here = os.path.dirname(os.path.abspath(__file__))
source = os.path.join(here, 'materialx_layer.mtlx')
output = os.path.join(here, 'materialx_layer.mtlx.json')
subprocess.check_call([sys.executable, '-I', os.path.join(here, 'dump_usd_layer.py'), source, output])
text = open(output, encoding='utf-8').read()
text = text.replace(source.replace('\\', '\\\\'), '{FIXTURE}')
open(output, 'w', encoding='utf-8', newline='\n').write(text)
