# Writes loop_boundaries.usda and loop_boundaries.usdc, splines whose looping extrapolation starts or ends at a boundary time, which came
# with OpenUSD 26.08 and its crate version 0.15, and loop_boundaries_offset.usda, which has the first as a sublayer with a layer offset.
# The _values.json files hold each attribute's value at many times as OpenUSD 26.08 resolves it, with linear and with held interpolation.
# Blender's OpenUSD is too old for these, so they need the official usd-core 26.8 package, unpacked in a folder of its own:
#   python -I write_loop_boundary_fixtures.py <fixture folder> <usd-core folder>
import json
import os
import sys

folder = sys.argv[1]
sys.path.insert(0, sys.argv[2])

from pxr import Sdf, Usd

# The knots at the ends and at the boundary have two values, so which of them a repeated loop's offset is taken from shows. The third
# knot's value differs in every spline: OpenUSD 26.08's crate writer stores splines that differ only in their boundary as one.
KNOTS = '''        0: 7 & 1; post linear,
        2: 5 & 4; post curve (0.5, 2),
        4: THIRD; pre (0.75, -1); post linear,
        6: 3 & 11; post linear,
'''

BOUNDARIES = (('', ''), ('First', '(0)'), ('Knot', '(2)'), ('Between', '(3)'), ('Last', '(6)'), ('Before', '(-1)'), ('After', '(8)'))


def write_source():
    lines = ['#usda 1.3', '(', '    endTimeCode = 30', '    startTimeCode = 0', '    timeCodesPerSecond = 24', ')', '', 'def Xform "Loops"', '{']

    def spline(name, *settings, type_name='double', knots=KNOTS):
        lines.append('    %s %s.spline = {' % (type_name, name))
        lines.extend('        %s,' % setting for setting in settings)
        lines.append(knots.rstrip('\n').replace('THIRD', str(2 + len(lines) / 1024)))
        lines.append('    }')

    for mode in ('repeat', 'reset', 'oscillate'):
        for name, boundary in BOUNDARIES:
            spline('%sPre%s' % (mode, name), 'pre: loop %s%s' % (mode, boundary))
            spline('%sPost%s' % (mode, name), 'post: loop %s%s' % (mode, boundary))

    spline('both', 'pre: loop repeat(4)', 'post: loop oscillate(2)')
    spline('bothFloat', 'pre: loop reset(2)', 'post: loop repeat(4)', type_name='float')
    spline('bothHalf', 'hermite', 'pre: loop oscillate(2)', 'post: loop reset(2)', type_name='half', knots=KNOTS.replace('0.5, 2', '2').replace('0.75, -1', '-1'))
    spline('oneSide', 'pre: held', 'post: loop repeat(4)')
    spline('innerLoopsPre', 'pre: loop repeat', 'loop: (0, 4, 1, 2, 1.5)')
    spline('innerLoopsPost', 'post: loop repeat', 'loop: (0, 4, 1, 2, 1.5)')
    lines.append('}')
    return '\n'.join(lines) + '\n'


def write_values(name, stage):
    times = [t / 4.0 for t in range(-60, 101)]
    results = {}
    for interpolation, label in ((Usd.InterpolationTypeLinear, 'linear'), (Usd.InterpolationTypeHeld, 'held')):
        stage.SetInterpolationType(interpolation)
        for prim in stage.Traverse():
            for attr in prim.GetAttributes():
                if attr.HasAuthoredValue():
                    results.setdefault(str(attr.GetPath()), {})[label] = [attr.Get(time) for time in times]

    with open(os.path.join(folder, name + '_values.json'), 'w', newline='\n') as file:
        json.dump({'usd': '.'.join(str(n) for n in Usd.GetVersion()), 'times': times, 'attributes': results}, file, separators=(',', ':'))


layer = Sdf.Layer.CreateAnonymous('.usda')
layer.ImportFromString(write_source())
layer.Export(os.path.join(folder, 'loop_boundaries.usda'))

# From the text, whose properties are sorted, so both files have them in one order
Sdf.Layer.FindOrOpen(os.path.join(folder, 'loop_boundaries.usda')).Export(os.path.join(folder, 'loop_boundaries.usdc'))
texts = [Sdf.Layer.FindOrOpen(os.path.join(folder, 'loop_boundaries' + extension)).ExportToString() for extension in ('.usda', '.usdc')]
assert texts[0] == texts[1]
with open(os.path.join(folder, 'loop_boundaries_offset.usda'), 'w', newline='\n') as file:
    file.write('#usda 1.0\n(\n    subLayers = [\n        @./loop_boundaries.usda@ (offset = 5; scale = 2)\n    ]\n    timeCodesPerSecond = 24\n)\n')

write_values('loop_boundaries', Usd.Stage.Open(layer))
write_values('loop_boundaries_offset', Usd.Stage.Open(os.path.join(folder, 'loop_boundaries_offset.usda')))
