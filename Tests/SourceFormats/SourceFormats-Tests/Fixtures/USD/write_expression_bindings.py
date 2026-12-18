# Writes expression_bindings.usda, cases of collections whose members a path expression chooses, each case binding its own material to
# its collection, and expression_bindings.results.json: for every mesh, the material OpenUSD 26.03's UsdShade binds to it for the preview
# purpose. The importer's tests compare with it. Run with Blender 5.2's Python: python -I write_expression_bindings.py <fixture folder>
import sys, os, json
from pxr import Sdf, Usd, UsdShade

# Each case: its membership expression, and extra collection properties
cases = [
    ('Asm//', ''),
    ('//*Wheel*', ''),
    ('//{kind:component}//', ''),
    ('//{model}//', ''),
    ('//{group}/*', ''),
    ('//{kind:model}//', ''),
    ('//{kind(model, strict=1)}//', ''),
    ("//{kind('model', strict='yes')}//", ''),
    ('//{isa:Gprim}', ''),
    ('//{isa(Xform, strict=true)}/*', ''),
    ('//{hasAPI:SkelBindingAPI}', ''),
    ('//{hasAPI(CollectionAPI, instanceName=foo)}', ''),
    ('//{hasAPI:LightAPI}/*', ''),
    ('//{hasAPI:MaterialBindingAPI}', ''),
    ('//{variant(look=red)}//', ''),
    ("//{variant(look='b*')}//", ''),
    ("//{variant(look='[rb]e*')}//", ''),
    ('~(//*Wheel*) & //{model}//', ''),
    ('//{model}// - //Comp/*', ''),
    ('%:other + //*Top', ''),
    ('%:c', ''),
    ('%_ + Loose//', ''),
    ('//{bogus} + //{model(1, 2)} + Loose//', ''),
    ('//', 'uniform token collection:c:mode = "relationship"'),
    ('Asm/Comp/*', 'uniform token collection:c:mode = "expression"\n        rel collection:c:includes = <Loose>'),
    ('Asm//', 'rel collection:c:includes = <Loose>'),
    ('//{specifier:def}/*Top + //{specifier:over}//', ''),
    ('//{abstract:false}//*Body + //{defined}/*Bulb', ''),
    ('Asm//{kind:component}/*Body + //{kind:component}/*Wheel*', ''),
    ('//*.points + //*Frame.*', ''),
    ('/Case31//*Frame', ''),
    ('.//*Part', ''),
    ('//{not model}/*', ''),
    ('Loose//', 'rel collection:c:includes = <.collection:other>'),
]

def mesh(name, schemas='', indent='        '):
    meta = f' (\n{indent}    prepend apiSchemas = [{schemas}]\n{indent})' if schemas else ''
    return (f'{indent}def Mesh "{name}"{meta}\n{indent}{{\n'
            f'{indent}    int[] faceVertexCounts = [3]\n{indent}    int[] faceVertexIndices = [0, 1, 2]\n'
            f'{indent}    point3f[] points = [(0, 0, 0), (1, 0, 0), (0, 1, 0)]\n{indent}}}\n')

def indented(text, levels):
    return ''.join(('    ' * levels + line if line.strip() else line) for line in text.splitlines(True))

lines = ['#usda 1.0\n(\n    defaultPrim = "Looks"\n    metersPerUnit = 1\n    upAxis = "Y"\n)\n\ndef Scope "Looks"\n{\n']
for index in range(1, len(cases) + 1):
    lines.append(f'    def Material "Mat{index}"\n    {{\n    }}\n\n')
lines[-1] = lines[-1].rstrip('\n') + '\n'
lines.append('}\n')
for index, (expression, extra) in enumerate(cases, 1):
    c = f'C{index}_'
    look = 'red' if index % 2 else 'blue'
    escaped = expression.replace('\\', '\\\\').replace('"', '\\"')
    body = f'''
def Xform "Case{index}" (
    kind = "group"
    prepend apiSchemas = ["CollectionAPI:c", "CollectionAPI:other", "MaterialBindingAPI"]
)
{{
    uniform pathExpression collection:c:membershipExpression = "{escaped}"
    uniform pathExpression collection:other:membershipExpression = "Asm/Comp/*Wheel*"
    rel material:binding:collection:c = [
        </Case{index}.collection:c>,
        </Looks/Mat{index}>,
    ]
'''
    if extra:
        body += '    ' + extra.replace('<Loose>', f'</Case{index}/Loose>').replace('<.collection:other>', f'</Case{index}.collection:other>') + '\n'
    body += f'''
    def Xform "Asm" (
        kind = "assembly"
    )
    {{
        def Xform "Comp" (
            kind = "component"
            prepend variantSets = "look"
            variants = {{
                string look = "{look}"
            }}
        )
        {{
{indented(mesh(c + 'Body', '"MaterialBindingAPI"'), 2)}
{indented(mesh(c + 'WheelFront'), 2)}
{indented(mesh(c + 'WheelBack', '"SkelBindingAPI"'), 2)}
            variantSet "look" = {{
                "blue" {{
                }}
                "red" {{
                }}
            }}
        }}

{indented(mesh(c + 'Frame', '"CollectionAPI:foo"'), 1)}    }}

    def Xform "Loose"
    {{
        def Xform "Inner" (
            kind = "component"
        )
        {{
{indented(mesh(c + 'Part'), 2)}        }}
    }}

    def SphereLight "Lamp"
    {{
{indented(mesh(c + 'Bulb'), 1)}    }}

{mesh(c + 'Top', '', '    ')}}}
'''
    lines.append(body)

folder = sys.argv[1]
path = os.path.join(folder, 'expression_bindings.usda')
open(path, 'w', newline='\n').write(''.join(lines))

# A predicate that can't bind makes OpenUSD post an error, which Python raises, so the case with one is resolved with the expression it
# amounts to, its unbound predicates matching nothing, authored over it in the session layer. A collection's mode is newer than 26.03,
# which ignores it, so its cases are made to resolve as 26.08's ComputeMembershipQuery resolves them: relationship mode as no expression,
# expression mode as no includes
equivalents = {23: 'Loose//', 24: ''}
stage = Usd.Stage.Open(path)
with Usd.EditContext(stage, stage.GetSessionLayer()):
    for index, expression in equivalents.items():
        stage.GetPrimAtPath(f'/Case{index}').GetAttribute('collection:c:membershipExpression').Set(Sdf.PathExpression(expression))
    stage.GetPrimAtPath('/Case25').GetRelationship('collection:c:includes').SetTargets([])
results = {}
for prim in stage.Traverse():
    if prim.GetTypeName() != 'Mesh':
        continue
    material, relationship = UsdShade.MaterialBindingAPI(prim).ComputeBoundMaterial(UsdShade.Tokens.preview)
    results[prim.GetName()] = material.GetPrim().GetName() if material else ''
json.dump(results, open(os.path.join(folder, 'expression_bindings.results.json'), 'w'), indent=1, sort_keys=True)
for index in range(1, len(cases) + 1):
    bound = sorted(name.split('_', 1)[1] for name, material in results.items() if name.startswith(f'C{index}_') and material)
    print(index, cases[index - 1][0], bound)
