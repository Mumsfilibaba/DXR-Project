# Writes animation.usda and animation.usdc, attributes with time samples of every value type and splines of every kind, and
# animation_values.json, each attribute's value at many times as OpenUSD 26.03 resolves it, with linear and with held interpolation.
# Run with Blender 5.2's Python, which ships OpenUSD:
#   python -I write_animation_fixtures.py <fixture folder>
import json
import math
import os
import sys

from pxr import Gf, Sdf, Ts, Usd, Vt

folder = sys.argv[1]

# Splines OpenUSD's authoring would make non-regressive, written as text so the tangents arrive regressive and are fixed as a layer loads
RAW_SPLINES = '''#usda 1.1
(
    endTimeCode = 30
    startTimeCode = 0
    timeCodesPerSecond = 24
)

def Xform "Raw"
{
    double regressive.spline = {
        bezier,
        1: 0; post curve (5, 2),
        3: 4; pre (6, 1); post curve (0.1, 0),
        9: 1; pre (0, 0); post held,
    }
    double autoEase.spline = {
        bezier,
        0: 0; post curve (1, 0, autoEase),
        2: 3; pre (1, 0, autoEase); post curve (1, 0, autoEase),
        5: 4; pre (1, 0, autoEase); post curve (1, 0, autoEase),
        6: 1 & 2; pre (1, 0, autoEase); post curve (1, 0, autoEase),
        9: 0; pre (1, 0, autoEase); post linear,
    }
    float autoEaseFloat.spline = {
        hermite,
        0: 0.3; post curve (0, autoEase),
        3: 2.7; pre (0, autoEase); post curve (0, autoEase),
        4: 2.1; pre (0, autoEase); post curve (0, autoEase),
        8: -1; pre (0, autoEase),
    }
}
'''


def knot(time, value, interp=Ts.InterpCurve, pre=None, post=None, pre_value=None, value_type='double'):
    result = Ts.Knot(value_type)
    result.SetTime(time)
    result.SetValue(value)
    if pre_value is not None:
        result.SetPreValue(pre_value)
    result.SetNextInterpolation(interp)
    if pre:
        result.SetPreTanWidth(pre[0])
        result.SetPreTanSlope(pre[1])
    if post:
        result.SetPostTanWidth(post[0])
        result.SetPostTanSlope(post[1])
    return result


def sloped(slope):
    extrapolation = Ts.Extrapolation(Ts.ExtrapSloped)
    extrapolation.slope = slope
    return extrapolation


def make_spline(value_type, knots, curve=Ts.CurveTypeBezier, pre=None, post=None, loops=None):
    spline = Ts.Spline(value_type)
    spline.SetCurveType(curve)
    for item in knots:
        spline.SetKnot(item)
    if pre:
        spline.SetPreExtrapolation(pre)
    if post:
        spline.SetPostExtrapolation(post)
    if loops:
        params = Ts.LoopParams()
        params.protoStart, params.protoEnd, params.numPreLoops, params.numPostLoops, params.valueOffset = loops
        spline.SetInnerLoopParams(params)
    return spline


def to_json(value):
    if value is None:
        return None
    if isinstance(value, (bool, int, str)):
        return value
    if isinstance(value, float):
        return value
    if isinstance(value, Sdf.TimeCode):
        return float(value)
    if isinstance(value, (Gf.Quatd, Gf.Quatf, Gf.Quath)):
        return [float(c) for c in value.GetImaginary()] + [float(value.GetReal())]
    if isinstance(value, (Gf.Matrix2d, Gf.Matrix3d, Gf.Matrix4d)):
        return [float(c) for row in value for c in row]
    if hasattr(value, '__len__') and not isinstance(value, str):
        items = [to_json(item) for item in value]
        return items
    try:
        return float(value)
    except Exception:
        return str(value)


def main():
    layer = Sdf.Layer.CreateAnonymous('.usda')
    layer.ImportFromString(RAW_SPLINES)
    stage = Usd.Stage.Open(layer)
    prim = stage.DefinePrim('/Samples', 'Xform')

    def samples(name, type_name, values):
        attr = prim.CreateAttribute(name, type_name)
        for time, value in values:
            attr.Set(Sdf.ValueBlock() if value is None else value, time)

    samples('doubleValue', Sdf.ValueTypeNames.Double, [(0, 1.0), (4, 3.0), (6, None), (8, -2.0), (12, 5.5)])
    samples('floatValue', Sdf.ValueTypeNames.Float, [(-2, 0.1), (3, 7.25), (10, 1.0 / 3.0)])
    samples('halfValue', Sdf.ValueTypeNames.Half, [(0, 0.5), (5, 8.0)])
    samples('timeCode', Sdf.ValueTypeNames.TimeCode, [(1, Sdf.TimeCode(10)), (7, Sdf.TimeCode(40))])
    samples('vec2d', Sdf.ValueTypeNames.Double2, [(0, Gf.Vec2d(1, 2)), (5, Gf.Vec2d(-3, 4))])
    samples('vec3f', Sdf.ValueTypeNames.Float3, [(0, Gf.Vec3f(1, 2, 3)), (2, Gf.Vec3f(0.1, -5, 9)), (9, Gf.Vec3f(4, 4, 4))])
    samples('vec4h', Sdf.ValueTypeNames.Half4, [(0, Gf.Vec4h(1, 2, 3, 4)), (6, Gf.Vec4h(-1, 0.5, 7, 2))])
    samples('point3f', Sdf.ValueTypeNames.Point3f, [(0, Gf.Vec3f(0, 0, 0)), (10, Gf.Vec3f(10, 20, -30))])
    samples('color3h', Sdf.ValueTypeNames.Color3h, [(1, Gf.Vec3h(0.25, 0.5, 1)), (3, Gf.Vec3h(1, 0, 0.75))])
    samples('matrix4d', Sdf.ValueTypeNames.Matrix4d, [(0, Gf.Matrix4d(1)), (4, Gf.Matrix4d().SetRotate(Gf.Rotation(Gf.Vec3d(0, 1, 0), 90)) * Gf.Matrix4d().SetTranslate(Gf.Vec3d(1, 2, 3)))])
    samples('matrix2d', Sdf.ValueTypeNames.Matrix2d, [(0, Gf.Matrix2d(1, 2, 3, 4)), (2, Gf.Matrix2d(-1, 0, 5, 2))])
    samples('quatd', Sdf.ValueTypeNames.Quatd, [(0, Gf.Quatd(1, 0, 0, 0)), (4, Gf.Quatd(0.5, 0.5, 0.5, 0.5)), (8, Gf.Quatd(-0.7071068, 0, 0.7071068, 0))])
    samples('quatf', Sdf.ValueTypeNames.Quatf, [(0, Gf.Quatf(0.9238795, 0.3826834, 0, 0)), (6, Gf.Quatf(0.9238795, 0.3826834, 0.0001, 0))])
    samples('quath', Sdf.ValueTypeNames.Quath, [(0, Gf.Quath(1, 0, 0, 0)), (3, Gf.Quath(0, 0, 1, 0))])
    samples('floatArray', Sdf.ValueTypeNames.FloatArray, [(0, Vt.FloatArray([1, 2, 3])), (4, Vt.FloatArray([3, 2, 1])), (6, Vt.FloatArray([0, 0])), (9, Vt.FloatArray([5, 5]))])
    samples('points', Sdf.ValueTypeNames.Point3fArray, [(0, Vt.Vec3fArray([(0, 0, 0), (1, 1, 1)])), (5, Vt.Vec3fArray([(2, 0, 0), (1, 3, 1)]))])
    samples('intValue', Sdf.ValueTypeNames.Int, [(0, 1), (5, 10)])
    samples('int3', Sdf.ValueTypeNames.Int3, [(0, Gf.Vec3i(1, 2, 3)), (5, Gf.Vec3i(4, 5, 6))])
    samples('boolValue', Sdf.ValueTypeNames.Bool, [(0, False), (5, True)])
    samples('token', Sdf.ValueTypeNames.Token, [(0, 'a'), (5, 'b')])
    samples('blockedFirst', Sdf.ValueTypeNames.Double, [(0, None), (4, 2.0), (6, 4.0)])
    samples('single', Sdf.ValueTypeNames.Float, [(3, 2.5)])
    samples('close', Sdf.ValueTypeNames.Double, [(1, 0.0), (1.0000005, 10.0), (3, 20.0)])

    splines = stage.DefinePrim('/Splines', 'Xform')

    def spline_attr(name, type_name, spline, default=None):
        attr = splines.CreateAttribute(name, type_name)
        attr.SetSpline(spline)
        if default is not None:
            attr.Set(default)

    base = [knot(1, 0, post=(1, 2)), knot(4, 3, pre=(1, 0.5), post=(1.5, -1)), knot(7, 1, Ts.InterpLinear, pre=(0.5, 1)), knot(9, 2, Ts.InterpHeld), knot(11, -1)]
    double = Sdf.ValueTypeNames.Double
    spline_attr('bezier', double, make_spline('double', base))
    spline_attr('hermite', double, make_spline('double', base, curve=Ts.CurveTypeHermite))
    spline_attr('floatBezier', Sdf.ValueTypeNames.Float, make_spline('float', [knot(0, 0.1, post=(2, 1.3), value_type='float'), knot(5, 2.2, pre=(1, -0.4), value_type='float')]))
    spline_attr('halfHermite', Sdf.ValueTypeNames.Half, make_spline('half', [knot(0, 0.5, post=(1, 2), value_type='half'), knot(4, 1.5, pre=(1, 0), value_type='half')], curve=Ts.CurveTypeHermite))
    spline_attr('blocked', double, make_spline('double', [knot(0, 1, Ts.InterpLinear), knot(2, 3, Ts.InterpValueBlock), knot(5, 4, Ts.InterpLinear), knot(6, 6)], pre=Ts.Extrapolation(Ts.ExtrapValueBlock), post=Ts.Extrapolation(Ts.ExtrapValueBlock)))
    spline_attr('dual', double, make_spline('double', [knot(0, 1, Ts.InterpLinear), knot(3, 5, Ts.InterpCurve, pre_value=2, post=(1, 0)), knot(6, 0, Ts.InterpHeld, pre=(1, 1))], pre=Ts.Extrapolation(Ts.ExtrapLinear), post=Ts.Extrapolation(Ts.ExtrapLinear)))
    spline_attr('single', double, make_spline('double', [knot(2, 4)], pre=Ts.Extrapolation(Ts.ExtrapLinear), post=sloped(0.5)))
    for mode, name in ((Ts.ExtrapHeld, 'Held'), (Ts.ExtrapLinear, 'Linear'), (Ts.ExtrapLoopRepeat, 'LoopRepeat'), (Ts.ExtrapLoopReset, 'LoopReset'), (Ts.ExtrapLoopOscillate, 'LoopOscillate')):
        spline_attr('extrapolation' + name, double, make_spline('double', [knot(0, 0, post=(1, 2)), knot(3, 2, Ts.InterpLinear, pre=(1, 1)), knot(5, 1)], pre=Ts.Extrapolation(mode), post=Ts.Extrapolation(mode)))
    spline_attr('sloped', double, make_spline('double', [knot(0, 0, Ts.InterpLinear), knot(3, 2)], pre=sloped(-1.5), post=sloped(0.25)))
    inner = [knot(0, 0, Ts.InterpLinear), knot(2, 1, post=(0.5, 1)), knot(4, 3, Ts.InterpLinear, pre=(0.5, 0)), knot(5, 2, Ts.InterpLinear), knot(9, 6), knot(14, 2)]
    spline_attr('innerLoops', double, make_spline('double', inner, loops=(2, 5, 1, 2, 1.5)))
    spline_attr('innerLoopsExtrapolated', double, make_spline('double', inner, pre=Ts.Extrapolation(Ts.ExtrapLoopRepeat), post=Ts.Extrapolation(Ts.ExtrapLoopOscillate), loops=(2, 5, 1, 1, -0.5)))
    spline_attr('innerLoopsHermite', double, make_spline('double', inner, curve=Ts.CurveTypeHermite, pre=Ts.Extrapolation(Ts.ExtrapLinear), post=Ts.Extrapolation(Ts.ExtrapLoopReset), loops=(4, 9, 2, 1, 0.75)))
    time_valued = make_spline('double', [knot(0, 10, Ts.InterpLinear), knot(10, 30)])
    time_valued.SetTimeValued(True)
    spline_attr('timeCodeSpline', Sdf.ValueTypeNames.TimeCode, time_valued)
    spline_attr('withDefault', double, make_spline('double', [knot(0, 1, Ts.InterpLinear), knot(4, 5)]), default=7.0)

    layer.Export(os.path.join(folder, 'animation.usda'))
    layer.Export(os.path.join(folder, 'animation.usdc'))

    # Export writes the tangents OpenUSD computed for the automatic ease knots; the text fixture keeps them as authored, so a reader has
    # to compute them as OpenUSD does when it loads the layer
    path = os.path.join(folder, 'animation.usda')
    with open(path, newline='\n') as file:
        text = file.read()
    for name in ('double autoEase.spline', 'float autoEaseFloat.spline'):
        authored = RAW_SPLINES[RAW_SPLINES.index(name):]
        authored = authored[:authored.index('    }') + len('    }')]
        start = text.index(name)
        end = text.index('    }', start) + len('    }')
        text = text[:start] + authored + text[end:]
    with open(path, 'w', newline='\n') as file:
        file.write(text)

    # Times across every key, between them, and well beyond, where extrapolation and loops apply
    times = sorted(set([t / 4.0 for t in range(-60, 181)] + [1.0000005, 1.0000002, 2.9999999, 5.0000001]))
    results = {}
    for interpolation, label in ((Usd.InterpolationTypeLinear, 'linear'), (Usd.InterpolationTypeHeld, 'held')):
        stage.SetInterpolationType(interpolation)
        for prim in stage.Traverse():
            for attr in prim.GetAttributes():
                if not attr.HasAuthoredValue():
                    continue
                values = results.setdefault(str(attr.GetPath()), {})
                values[label] = [to_json(attr.Get(time)) for time in times]

    with open(os.path.join(folder, 'animation_values.json'), 'w', newline='\n') as file:
        json.dump({'usd': '.'.join(str(n) for n in Usd.GetVersion()), 'times': times, 'attributes': results}, file, separators=(',', ':'))


main()
