# Writes crate files of the text fixtures with OpenUSD 26.03, for the crate reader's tests. Run with Blender 5.2's Python:
# python -I write_usdc_fixtures.py <fixture folder> [<crate version>]
# Without a version, extras and edits are written at the version their contents need (grammar.usda can't be: OpenUSD packs neither a
# prim's relocates nor a displayUnit into a crate file). With one, basic.usda is written at that version
# as basic_<version>.usdc; OpenUSD reads the version for new files once, from USD_WRITE_NEW_USDC_FILES_AS_VERSION, so each version is a run.
import os, sys
folder = sys.argv[1]
version = sys.argv[2] if len(sys.argv) > 2 else None
if version:
    os.environ['USD_WRITE_NEW_USDC_FILES_AS_VERSION'] = version
from pxr import Sdf

names = ['basic'] if version else ['extras', 'edits']
for name in names:
    source = Sdf.Layer.FindOrOpen(os.path.join(folder, name + '.usda'))
    target = os.path.join(folder, name + ('_' + version.replace('.', '_') if version else '') + '.usdc')
    if not source.Export(target):
        raise RuntimeError('export failed: ' + target)
    with open(target, 'rb') as f:
        header = f.read(11)
    print(os.path.basename(target), 'crate %d.%d.%d' % (header[8], header[9], header[10]))
