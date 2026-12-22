# Writes a USD layer's specs and fields as OpenUSD reads them, in the canonical JSON the reader's tests write too: each spec by path with
# its type and fields, values by kind. Numbers are the doubles their stored type holds (a float's 0.1 is 0.10000000149011612), tokens and
# strings alike are strings, quaternions are [real, i, j, k] and matrices their rows. Run with Blender 5.2's Python, which has OpenUSD 26.03:
# python -I dump_usd_layer.py <layer> <json> [folder]
# Asset paths into the folder are written from {FOLDER}, for the tests to put in where theirs is
import sys, json, math
from pxr import Sdf, Gf, Vt


folder = sys.argv[3].replace('\\', '/').rstrip('/') + '/' if len(sys.argv) > 3 else None


def number(value):
    value = float(value)
    if math.isnan(value):
        return 'nan'
    if math.isinf(value):
        return 'inf' if value > 0 else '-inf'
    return value


def items(values):
    return [canonical(value) for value in values]


def list_op(op):
    result = {'explicit': op.isExplicit}
    for key, attribute in (('explicitItems', 'explicitItems'), ('addedItems', 'addedItems'), ('prependedItems', 'prependedItems'),
                           ('appendedItems', 'appendedItems'), ('deletedItems', 'deletedItems'), ('orderedItems', 'orderedItems')):
        values = list(getattr(op, attribute))
        if values:
            result[key] = items(values)
    return {'listOp': result}


def offset(layer_offset):
    return {'offset': number(layer_offset.offset), 'scale': number(layer_offset.scale)}


def canonical(value):
    if value is None:
        return None
    if isinstance(value, Sdf.ValueBlock):
        return {'block': True}
    if isinstance(value, Sdf.UnregisteredValue):
        return {'unregistered': True}
    if isinstance(value, bool):
        return value
    if isinstance(value, (int, float)):
        return number(value)
    if isinstance(value, str):
        return value
    if isinstance(value, Sdf.TimeCode):
        return number(value.GetValue())
    if isinstance(value, Sdf.AssetPath):
        path = value.path.replace('\\', '/')
        return {'asset': '{FOLDER}/' + path[len(folder):] if folder and path.lower().startswith(folder.lower()) else value.path}
    if isinstance(value, Sdf.Path):
        return {'path': str(value)}
    if isinstance(value, Sdf.PathExpression):
        return value.GetText()
    if isinstance(value, (Gf.Quatd, Gf.Quatf, Gf.Quath)):
        return [number(value.GetReal())] + [number(part) for part in value.GetImaginary()]
    if isinstance(value, (Gf.Matrix2d, Gf.Matrix3d, Gf.Matrix4d)):
        return [[number(part) for part in row] for row in value]
    if type(value).__name__.endswith('Array'):
        return items(list(value))
    if type(value).__name__.startswith('Vec'):
        return [number(part) for part in value]
    if isinstance(value, dict) and any(isinstance(key, Sdf.Path) for key in value):
        return {'relocates': [[str(source), str(value[source])] for source in sorted(value, key=str)]}
    if isinstance(value, dict):
        return {'dict': {key: canonical(value[key]) for key in sorted(value)}}
    if isinstance(value, Sdf.Reference):
        result = {'reference': {'asset': value.assetPath, 'prim': str(value.primPath)}}
        result['reference'].update(offset(value.layerOffset))
        if value.customData:
            result['reference']['customData'] = canonical(dict(value.customData))
        return result
    if isinstance(value, Sdf.Payload):
        result = {'payload': {'asset': value.assetPath, 'prim': str(value.primPath)}}
        result['payload'].update(offset(value.layerOffset))
        return result
    if isinstance(value, Sdf.LayerOffset):
        return offset(value)
    if type(value).__name__.endswith('ListOp'):
        return list_op(value)
    if type(value).__name__.endswith('Unit'):
        return {'unit': Sdf.GetNameForUnit(value)}
    if isinstance(value, Sdf.Specifier) or type(value).__name__ in ('Specifier', 'Variability', 'Permission'):
        return {'enum': str(value).split('.')[-1]}
    if hasattr(value, '__iter__'):
        return items(list(value))
    raise RuntimeError('no canonical form for ' + type(value).__name__)


def spec_type(layer, path):
    if path == Sdf.Path.absoluteRootPath:
        return 'pseudoRoot'
    if path.IsPrimVariantSelectionPath():
        return 'variant' if path.GetVariantSelection()[1] else 'variantSet'
    if path.IsPropertyPath():
        return 'relationship' if layer.GetRelationshipAtPath(path) else 'attribute'
    if path.IsTargetPath():
        return 'target'
    return 'prim'


def fields(layer, path):
    spec = layer.GetObjectAtPath(path)
    result = {}
    if spec is None:
        return result
    for key in spec.ListInfoKeys():
        if key == 'subLayerOffsets':
            result[key] = [offset(layer_offset) for layer_offset in layer.subLayerOffsets]
        elif key == 'timeSamples':
            samples = [[number(time), canonical(layer.QueryTimeSample(path, time))] for time in layer.ListTimeSamplesForPath(path)]
            result[key] = {'samples': samples}
        elif key == 'layerRelocates':
            result[key] = {'relocates': [[str(source), str(target)] for source, target in layer.relocates]}
        else:
            result[key] = canonical(spec.GetInfo(key))
    kind = spec_type(layer, path)
    if kind in ('prim', 'variant', 'pseudoRoot'):
        # A variant's children and properties are its prim spec's
        spec = spec.primSpec if kind == 'variant' else spec
        children = [child.name for child in spec.nameChildren]
        if children:
            result['primChildren'] = children
        if kind != 'pseudoRoot':
            properties = [prop.name for prop in spec.properties]
            if properties:
                result['properties'] = properties
            variant_sets = list(spec.variantSets.keys())
            if variant_sets:
                result['variantSetChildren'] = variant_sets
    if kind == 'variantSet':
        result['variantChildren'] = [variant.name for variant in layer.GetObjectAtPath(path).variantList]
    return result


def document(layer):
    paths = []
    layer.Traverse(Sdf.Path.absoluteRootPath, lambda path: paths.append(path))
    return {str(path): {'type': spec_type(layer, path), 'fields': fields(layer, path)} for path in paths}


if __name__ == '__main__':
    specs = document(Sdf.Layer.FindOrOpen(sys.argv[1]))
    with open(sys.argv[2], 'w', encoding='utf-8') as out:
        json.dump(specs, out, indent=1, sort_keys=True, ensure_ascii=False)
    print(len(specs), 'specs')
