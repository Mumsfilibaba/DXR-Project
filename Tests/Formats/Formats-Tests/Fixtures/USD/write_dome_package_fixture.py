# Writes dome_package.usdz with OpenUSD 26.03's UsdUtils, a dome light showing a small Radiance panorama that lies in the package with it, and
# dome_package_missing.usdz, the same without the panorama, which the importer's test reads. Run with Blender 5.2's Python: python -I write_dome_package_fixture.py <fixture folder> <scratch folder>
import sys, os
from pxr import Sdf, UsdUtils
fixtures, scratch = sys.argv[1], sys.argv[2]
os.makedirs(os.path.join(scratch, 'skies'), exist_ok=True)

# 8x4 texels, flat RGBE, each row a brightness of its own
rows = b''.join(bytes([128, 64, 32, 127 + row]) * 8 for row in range(4))
open(os.path.join(scratch, 'skies', 'sky.hdr'), 'wb').write(b'#?RADIANCE\nFORMAT=32-bit_rle_rgbe\n\n-Y 4 +X 8\n' + rows)
open(os.path.join(scratch, 'sky.usda'), 'w').write('''#usda 1.0
(
    metersPerUnit = 1
    upAxis = "Y"
)

def DomeLight "Sky"
{
    float inputs:intensity = 2
    asset inputs:texture:file = @./skies/sky.hdr@
}
''')
if not UsdUtils.CreateNewUsdzPackage(os.path.join(scratch, 'sky.usda'), os.path.join(fixtures, 'dome_package.usdz')):
    raise RuntimeError('packaging failed')

writer = Sdf.ZipFileWriter.CreateNew(os.path.join(fixtures, 'dome_package_missing.usdz'))
writer.AddFile(os.path.join(scratch, 'sky.usda'), 'sky.usda')
writer.Save()
print('packaged', os.path.getsize(os.path.join(scratch, 'skies', 'sky.hdr')), 'bytes of panorama')
