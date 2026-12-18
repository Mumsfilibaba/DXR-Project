# Writes package.usdz with OpenUSD 26.03's UsdUtils: a root layer with a mesh, a preview surface reading a texture inside the package, and a
# referenced layer in a folder of its own, which the reader's and importer's tests read. Run with Blender 5.2's Python:
# python -I write_usdz_fixture.py <fixture folder> <scratch folder>
import sys, os, struct, zlib
from pxr import UsdUtils
fixtures, scratch = sys.argv[1], sys.argv[2]
os.makedirs(os.path.join(scratch, 'textures'), exist_ok=True)
os.makedirs(os.path.join(scratch, 'parts'), exist_ok=True)

# A 2x2 RGBA checker, written as a PNG by hand
def chunk(kind, data):
    return struct.pack('>I', len(data)) + kind + data + struct.pack('>I', zlib.crc32(kind + data) & 0xffffffff)
rows = b''.join(b'\x00' + b''.join(bytes(p) for p in row) for row in [[(255, 0, 0, 255), (0, 255, 0, 255)], [(0, 0, 255, 255), (255, 255, 255, 255)]])
png = b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', 2, 2, 8, 6, 0, 0, 0)) + chunk(b'IDAT', zlib.compress(rows)) + chunk(b'IEND', b'')
open(os.path.join(scratch, 'textures', 'checker.png'), 'wb').write(png)

open(os.path.join(scratch, 'parts', 'part.usda'), 'w').write('''#usda 1.0
(
    defaultPrim = "Part"
)

def Xform "Part"
{
    double3 xformOp:translate = (0, 0, 2)
    uniform token[] xformOpOrder = ["xformOp:translate"]
}
''')

open(os.path.join(scratch, 'model.usda'), 'w').write('''#usda 1.0
(
    defaultPrim = "Model"
    metersPerUnit = 1
    upAxis = "Y"
)

def Xform "Model"
{
    def Mesh "Quad" (
        prepend apiSchemas = ["MaterialBindingAPI"]
    )
    {
        int[] faceVertexCounts = [4]
        int[] faceVertexIndices = [0, 1, 2, 3]
        rel material:binding = </Model/Looks/Checker>
        point3f[] points = [(0, 0, 0), (1, 0, 0), (1, 1, 0), (0, 1, 0)]
        texCoord2f[] primvars:st = [(0, 0), (1, 0), (1, 1), (0, 1)] (
            interpolation = "vertex"
        )
    }

    def "Attached" (
        references = @./parts/part.usda@
    )
    {
    }

    def Scope "Looks"
    {
        def Material "Checker"
        {
            token outputs:surface.connect = </Model/Looks/Checker/Surface.outputs:surface>

            def Shader "Surface"
            {
                uniform token info:id = "UsdPreviewSurface"
                color3f inputs:diffuseColor.connect = </Model/Looks/Checker/Image.outputs:rgb>
                token outputs:surface
            }

            def Shader "Image"
            {
                uniform token info:id = "UsdUVTexture"
                asset inputs:file = @./textures/checker.png@
                float2 inputs:st.connect = </Model/Looks/Checker/Reader.outputs:result>
                float3 outputs:rgb
            }

            def Shader "Reader"
            {
                uniform token info:id = "UsdPrimvarReader_float2"
                string inputs:varname = "st"
                float2 outputs:result
            }
        }
    }
}
''')

if not UsdUtils.CreateNewUsdzPackage(os.path.join(scratch, 'model.usda'), os.path.join(fixtures, 'package.usdz')):
    raise RuntimeError('packaging failed')
print('packaged')

# The same layer in a package whose files are compressed, which USDZ doesn't allow
import zipfile
with zipfile.ZipFile(os.path.join(fixtures, 'compressed.usdz'), 'w', zipfile.ZIP_DEFLATED) as package:
    package.write(os.path.join(scratch, 'model.usda'), 'model.usda')
print('compressed')
