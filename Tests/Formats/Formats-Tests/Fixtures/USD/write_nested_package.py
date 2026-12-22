# Writes Compose/nested/outer.usdz, a package that holds another: layers and assets are named from the root, through the inner package and
# from a layer in a folder of it, with ./ and without, one of them only on disk beside the outer package. And beside package.usdz, nested_model.usdz,
# which holds package.usdz twice, the second time with another image under the same name. Run with Blender 5.2's Python:
# python -I write_nested_package.py <Compose folder>
import io, os, struct, sys, zipfile, zlib


def package(files):
    data = io.BytesIO()
    with zipfile.ZipFile(data, 'w', zipfile.ZIP_STORED) as archive:
        for name, content in files:
            # USDZ aligns each file's data to 64 bytes, by a field in its header
            entry = zipfile.ZipInfo(name, (2026, 1, 1, 0, 0, 0))
            padding = -(archive.fp.tell() + 30 + len(name)) % 64
            if 0 < padding < 4:
                padding += 64
            if padding:
                entry.extra = b'\x86\x19' + (padding - 4).to_bytes(2, 'little') + bytes(padding - 4)
            archive.writestr(entry, content)
    return data.getvalue()


MODEL = '''#usda 1.0
(
    defaultPrim = "Model"
)

def "Model" (
    references = [@./sub/part.usda@, @sub/bare.usda@, @tex/rooted.usda@]
)
{
    int x = 7
    asset own = @./tex/a.txt@
    asset bare = @tex/a.txt@
}
'''

PART = '''#usda 1.0
(
    defaultPrim = "Part"
)

def "Part"
{
    asset up = @../tex/a.txt@
    asset rooted = @tex/a.txt@
    asset missing = @tex/nope.txt@
    asset beside = @tex/beside.txt@
    asset dotted = @./tex/a.txt@
    asset neighbour = @bare.usda@

    def "Deep" (
        references = @tex/rooted.usda@
    )
    {
    }
}
'''

BARE = '''#usda 1.0
(
    defaultPrim = "Part"
)

def "Part"
{
    int two = 2
}
'''

ROOTED = '''#usda 1.0
(
    defaultPrim = "Rooted"
)

def "Rooted"
{
    int rooted = 1
}
'''

ROOT = '''#usda 1.0
(
    defaultPrim = "Root"
)

def "Root"
{
    asset inside = @./packs/inner.usdz[tex/a.txt]@
    asset bareInside = @packs/inner.usdz[tex/a.txt]@

    def "Whole" (
        references = @./packs/inner.usdz@
    )
    {
    }

    def "Bare" (
        references = @packs/inner.usdz@
    )
    {
    }

    def "Layer" (
        references = @./packs/inner.usdz[sub/part.usda]@
    )
    {
    }

    def "Missing" (
        references = @./packs/nope.usdz@
    )
    {
    }
}
'''

folder = os.path.join(sys.argv[1], 'nested')
os.makedirs(os.path.join(folder, 'tex'), exist_ok=True)
with open(os.path.join(folder, 'tex', 'beside.txt'), 'wb') as file:
    file.write(b'beside')
inner = package([('model.usda', MODEL), ('sub/part.usda', PART), ('sub/bare.usda', BARE), ('tex/a.txt', 'a'), ('tex/rooted.usda', ROOTED)])
with open(os.path.join(folder, 'outer.usdz'), 'wb') as file:
    file.write(package([('root.usda', ROOT), ('packs/inner.usdz', inner)]))

MODELS = '''#usda 1.0
(
    defaultPrim = "Models"
    metersPerUnit = 1
    upAxis = "Y"
)

def Xform "Models"
{
    def "First" (
        references = @./models/package.usdz@
    )
    {
    }

    def "Second" (
        references = @others/package.usdz@
    )
    {
    }
}
'''


def png(width, height, color):
    def chunk(kind, data):
        return struct.pack('>I', len(data)) + kind + data + struct.pack('>I', zlib.crc32(kind + data))
    rows = (b'\0' + bytes(color) * width) * height
    return b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', width, height, 8, 2, 0, 0, 0)) + chunk(b'IDAT', zlib.compress(rows)) + chunk(b'IEND', b'')


fixtures = os.path.join(sys.argv[1], '..')
with open(os.path.join(fixtures, 'package.usdz'), 'rb') as file:
    first = file.read()
with zipfile.ZipFile(io.BytesIO(first)) as archive:
    files = [(name, archive.read(name)) for name in archive.namelist()]
second = package([(name, png(4, 4, (255, 0, 0)) if name.endswith('.png') else content) for name, content in files])
with open(os.path.join(fixtures, 'nested_model.usdz'), 'wb') as file:
    file.write(package([('root.usda', MODELS), ('models/package.usdz', first), ('others/package.usdz', second)]))
print('packaged', [name for name, _ in files], len(png(4, 4, (255, 0, 0))))
