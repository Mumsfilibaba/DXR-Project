# Writes text_checks.json: small text layers and what OpenUSD makes of each, its specs and fields as dump_usd_layer.py writes them, or null
# for one it refuses. What the reader takes though OpenUSD refuses it, and the other way around, is left out: names and separators it's laxer
# about, samples of a type that isn't known, and targets that are a mapper's or the root's property. Run with Blender 5.2's Python, which has
# OpenUSD 26.03:
#   python -I write_text_checks.py <fixture folder>
import json
import os
import sys

folder = sys.argv[1]
sys.path.insert(0, folder)

from pxr import Sdf, Usd
from dump_usd_layer import document

cases = []


def prim(*bodies):
    cases.extend('def "A"\n{\n    %s\n}\n' % body for body in bodies)


def metadata(*items):
    cases.extend('def "A" (\n    %s\n)\n{\n}\n' % item for item in items)


def values(type_name, *texts):
    prim(*('%s x = %s' % (type_name, text) for text in texts))


# Numbers: their grammar, and integers out of their type's range
values('double', '1e999', '-1e999', '1e-999', '123456789012345678901234567890', '0.000000000000000000000000000001e30', '1.', '.5', '-.5', '1.2.3', '1e', '1e+', '1e5.', '.', '-', '+5', '--5', 'nan', 'inf', '-inf', '-nan', '1_0', '0x10', '1f')
values('float', '1e50', '-1e50', '1e-60', '0.1')
values('half', '1e10', '65504', '0.1')
values('int', '2147483647', '-2147483648', '2147483648', '-2147483649', '5000000000', '1.5', '-1.5', '1e3', '1e10', 'inf', 'nan', '-0', '2147483647.9', '2147483648.0', '-2147483648.9', '-2147483649.0')
values('uint', '4294967295', '4294967296', '-5', '1.5', '-0')
values('uchar', '255', '256', '-1', '1.5')
values('int64', '9223372036854775807', '-9223372036854775808', '9223372036854775808', '-9223372036854775809', '1e30', '1e3')
values('uint64', '18446744073709551615', '18446744073709551616', '-1')
values('int3', '(1, 2, 5000000000)')
values('string', *('"%s"' % escape for escape in (r'\8', r'\18', r'\101', r'\1012', r'\x4A', r'\x4aB', r'\xg', r'\v|\a|\b|\f', r'\q', r'\\', r'\"')))

# Lists and tuples: commas between the values, one allowed after the last
values('int[]', '[]', '[1, 2,]', '[1 2]', '[1; 2]', '[1,,2]', '[,1]', '[\n1,\n2\n]', '[\n1\n2\n]')
values('int2', '(1, 2,)', '(1 2)', '(1)', '(1, 2, 3)')
values('int2[]', '[(1, 2), (3, 4)]', '[(1, 2) (3, 4)]')
values('string[]', '["a", "b"]', '["a" "b"]')
prim('int x.timeSamples = {1: 2, 3: 4,}', 'int x.timeSamples = {1: 2 3: 4}', 'int x.timeSamples = {}', 'int x.timeSamples = {2: 1, 1: 5, 2: 3}', 'int x.timeSamples = {\n1: 2\n3: 4\n}')
prim('int x = 1int y', 'double x = 1.5.5', 'double[] x = [1.5.5]')

# Types: older names still read, others kept with a value that isn't, and the two that take none
for name, value in (('Vec2i', '(1, 2)'), ('Vec2h', '(1, 2)'), ('Vec2f', '(1, 2)'), ('Vec2d', '(1, 2)'), ('Vec3i', '(1, 2, 3)'), ('Vec3h', '(1, 2, 3)'), ('Vec3f', '(0.1, 2, 3)'), ('Vec3d', '(0.1, 2, 3)'),
                    ('Vec4i', '(1, 2, 3, 4)'), ('Vec4h', '(1, 2, 3, 4)'), ('Vec4f', '(1, 2, 3, 4)'), ('Vec4d', '(1, 2, 3, 4)'), ('Point', '(0.1, 2, 3)'), ('PointFloat', '(0.1, 2, 3)'), ('Normal', '(0.1, 2, 3)'),
                    ('NormalFloat', '(0.1, 2, 3)'), ('Vector', '(0.1, 2, 3)'), ('VectorFloat', '(0.1, 2, 3)'), ('Color', '(0.1, 2, 3)'), ('ColorFloat', '(0.1, 2, 3)'), ('Quath', '(1, 2, 3, 4)'), ('Quatf', '(1, 2, 3, 4)'),
                    ('Quatd', '(1, 2, 3, 4)'), ('Matrix2d', '((1, 2), (3, 4))'), ('Matrix3d', '((1, 2, 3), (4, 5, 6), (7, 8, 9))'), ('Matrix4d', '((1, 0, 0, 0), (0, 1, 0, 0), (0, 0, 1, 0), (5, 6, 7, 1))'),
                    ('Frame', '((1, 0, 0, 0), (0, 1, 0, 0), (0, 0, 1, 0), (5, 6, 7, 1))'), ('Transform', '((1, 0, 0, 0), (0, 1, 0, 0), (0, 0, 1, 0), (5, 6, 7, 1))'), ('PointIndex', '5'), ('EdgeIndex', '5'), ('FaceIndex', '5')):
    values(name, value)
    values(name + '[]', '[%s, %s]' % (value, value))
prim('foo x', 'foo x = 1', 'foo x = "s"', 'foo x = bar', 'foo x = @a@', 'foo x = </B>', 'foo x = (1, 2)', 'foo x = (1, (2, 3))', 'foo x = [1, 2]', 'foo[] x = [1, 2]', 'foo[] x', 'foo x = None', 'Foo::Bar x = 1',
     'foo x = "a" (\ndoc = "d"\n)', 'foo x.connect = </A.y>', 'foo x.spline = {}', 'uniform foo primvars:x = 1',
     'opaque x', 'opaque x = 1', 'group x', 'group x = 1', 'opaque x.connect = </A.y>', 'opaque x.timeSamples = {1: 2}')
metadata('customData = {foo a = 1}', 'customData = {Vec3f a = (1, 2, 3)}', 'customData = {int a = "x"}')

# Names
cases.extend('def "%s"\n{\n}\n' % name for name in ('_', 'a_1', '\u00e9', 'a-b', '1a', 'a}b', 'A/B', 'A.b', '', 'a b', 'a:b'))
prim('int a:b:c', 'int a::b', 'int a:', 'int 1a', 'rel a:b', 'rel a::b', 'int \u00e9')
cases.extend('def "A"\n{\n    variantSet "%s" = {\n        "%s" {\n        }\n    }\n}\n' % names for names in (('s', 'v'), ('s', '1v'), ('s', 'a-b'), ('s', '.a'), ('s', 'a}b'), ('s', 'a=b'), ('s', 'a/b'), ('s', 'a{b'), ('a}b', 'v'), ('a=b', 'v'), ('a/b', 'v')))

# Paths: where each is allowed, and what a relative one stands for on a prim, in a variant and on a prim inside one
forms = ['', '/', '/B', '/B/', '//B', '/B/C', '/B.x', '/B.x:y', '/B.x:', '/B.1x', '/B{v=x}', '/B{v=x}C', '/B-b', '/\u00e9', '/B.r[/C]', '/B.r[/C].x', '/B.r[/C][/D].y', '/B.r[/C..x].y', '/B.r[/C.r[/D].x].y', '/B.x.y', '/B.x.mapper[/C]', 'C', '../C', '../../C', '../../../C', '.', '..', '../..', './C', './/C', 'C/', 'C/D', 'C.x', '.x', '../.x', '../C/../D', '/B/../C', '/B/.']
holders = ('def "A"\n{\n    %s\n}\n', 'def "A"\n{\n    def "B"\n    {\n        %s\n    }\n}\n', 'def "A"\n{\n    variantSet "v" = {\n        "x" {\n            %s\n        }\n    }\n}\n',
           'def "A"\n{\n    variantSet "v" = {\n        "x" {\n            def "B"\n            {\n                %s\n            }\n        }\n    }\n}\n',
           'def "A"\n{\n    variantSet "v" = {\n        "x" {\n            variantSet "w" = {\n                "y" {\n                    %s\n                }\n            }\n        }\n    }\n}\n')
targets = [form for form in forms if form not in ('/B.x.mapper[/C]', '../.x')]
cases.extend(holder % ('rel r = <%s>' % form) for holder in holders for form in targets)
prim(*('int x.connect = <%s>' % form for form in targets))
prim('rel r = <../>', 'rel r = [</B>, </C>,]', 'rel r = []', 'rel r = None', 'prepend rel r = []', 'rel r.default = <C>', 'rel r.default = </C>', 'rel r.default = <>')
arcs = ('def "A" (\n    %s\n)\n{\n}\n', 'def "A"\n{\n    variantSet "v" = {\n        "x" (\n            %s\n        ) {\n        }\n    }\n}\n',
        'def "A"\n{\n    variantSet "v" = {\n        "x" {\n            def "B" (\n                %s\n            )\n            {\n            }\n        }\n    }\n}\n')
cases.extend(holder % (arc % form) for arc in ('inherits = <%s>', 'references = @a.usda@<%s>') for holder in arcs for form in forms)
metadata(*('%s = <%s>' % (arc, form) for arc in ('specializes', 'references') for form in forms))
metadata(*('payload = @a.usda@<%s>' % form for form in forms))
metadata(*('relocates = { <%s>: </A/R> }' % form for form in forms), *('relocates = { </A/R>: <%s> }' % form for form in forms), 'relocates = { <../>: </A/R> }')
cases.extend(holder % ('relocates = {<%s>: <%s>}' % ends) for holder in arcs[1:] for ends in (('C', 'D'), ('../C', '../D'), ('../../C', '../../D')))
metadata('references = @@', 'references = @@</B>', 'references = []', 'references = None', 'references = [@a@, @b@,]', 'references = </B> (offset = 1)', 'payload = 5', 'payload = None', 'inherits = <>', 'inherits = None')

# Metadata: fields the format has statements of its own for, edits of ones that aren't lists, and values of the wrong kind
metadata('timeSamples = 5', 'spline = 5', 'references = 5', 'specifier = 5', 'typeName = "Foo"', 'prepend inheritPaths = [1]', 'prepend inheritPaths = [</B>]', 'inheritPaths = [</B>]', 'prepend variantSetNames = [1]',
         'variantSetNames = ["a"]', 'primChildren = ["B"]', 'prepend primChildren = ["B"]', 'properties = ["x"]', 'default = 5', 'connectionPaths = [</A.x>]', 'targetPaths = [</A>]', 'primOrder = ["B"]', 'propertyOrder = ["x"]',
         'variantSelection = {string a = "b"}', 'variantSetChildren = ["a"]', 'variantChildren = ["a"]', 'subLayerOffsets = 5', 'prepend kind = ["a"]', 'prepend active = [1]', 'variants = {string a = "b"}', 'variants = {int a = 5}',
         'clips = 5', 'customData = 5', 'kind = "x"', 'foo = 5', 'prepend foo = ["a"]', 'active = 5', 'apiSchemas = ["a"]', 'inherits = "x"', 'specializes = "x"', 'typeName = ""')
metadata(*('prepend %s = ["x"]' % name for name in ('doc', 'documentation', 'typeName', 'relocates', 'permission', 'variants', 'customData', 'instanceable')))
metadata(*('%s = None' % name for name in ('customData', 'clips', 'displayName', 'doc', 'relocates', 'typeName', 'displayGroupOrder', 'active', 'kind')))
metadata('variants = {token a = "b"}', 'variants = {string[] a = ["b"]}', 'variants = {string a = None}', 'variants = {string a = ""}', 'variants = {string a = "a/b"}', 'variants = {string "a}b" = "c"}', 'variantSets = ["a}b"]',
         'instanceable = "x"', 'instanceable = 1', 'hidden = nan', 'permission = private')
prim('matrix2d x = ((1, 2) (3, 4))', 'matrix2d x = ((1, 2), (3, 4))', 'bool x = 2', 'bool x = 0.5', 'bool x = nan', 'bool x = "yes"', 'bool x = maybe', 'bool x = True', 'half x = -0', 'double x = -0', 'timecode x = inf', 'asset x = @a\n@', 'asset x = @@',
     'int[] x = 1', 'int x = [1]', 'int[] x = None', 'int[] x = [None]', 'opaque x = None', 'opaque[] x', 'rel x\n    int x')
prim(*('int x (\n%s\n)' % item for item in ('references = @a@', 'variantSets = "a"', 'subLayers = [@a@]', 'kind = "x"', 'relocates = {</B>: </C>}', 'inherits = </B>', 'variants = {string a = "b"}')))
cases.extend('(\n    %s\n)\n' % item for item in ('references = @a@', 'inherits = </A>', 'variants = {string a = "b"}', 'variantSets = "a"', 'kind = "a"', 'subLayers = [@a@, @b@ (offset = 1; scale = 2)]', 'subLayers = @a@', 'relocates = {<A/B>: <A/C>}'))
metadata('subLayers = [@a@]')
prim('int x (\ntimeSamples = 5\n)', 'int x (\nspline = 5\n)', 'int x (\ndefault = 5\n)', 'int x (\nconnectionPaths = [</A>]\n)', 'rel x (\ntargetPaths = [</A>]\n)', 'int x (\ntypeName = "foo"\n)', 'int x (\nvariability = 5\n)')
cases.extend('(\n    %s\n)\n' % item for item in ('layerRelocates = {</A/B>: </A/C>}', 'relocates = {</A/B>: </A/C>}', 'subLayerOffsets = 5', 'primChildren = ["a"]', 'defaultPrim = "a"', 'timeCodesPerSecond = "x"'))

results = []
for text in cases:
    layer = Sdf.Layer.CreateAnonymous('.usda')
    try:
        read = layer.ImportFromString('#usda 1.0\n' + text)
    except Exception:
        read = False
    result = document(layer) if read else None

    # Fields the schema doesn't know aren't listed, only written out again
    for name in ('foo', 'variantChildren', 'subLayerOffsets') if read else ():
        if name + ' = ' in text and name + ' = ' in layer.ExportToString() and name not in result['/A']['fields'] if '/A' in result else False:
            result['/A']['fields'][name] = {'unregistered': True}
    results.append({'text': text, 'layer': result})

with open(os.path.join(folder, 'text_checks.json'), 'w', encoding='utf-8', newline='\n') as file:
    json.dump({'usd': '.'.join(str(n) for n in Usd.GetVersion()), 'cases': results}, file, separators=(',', ':'), sort_keys=True, ensure_ascii=False)

print(len(results), 'layers,', sum(result['layer'] is None for result in results), 'refused')
