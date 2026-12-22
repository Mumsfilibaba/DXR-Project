# Writes variable_expressions.json: what OpenUSD 26.03's Sdf.VariableExpression gives for each expression with the variables of a layer, as
# composition takes it: the text of a string, an empty one for None, and null for an expression it can't read or evaluate or that gives
# anything else. A token variable is left out: Python hands it over as a string, which composition doesn't. The variable expression tests
# compare with it. Run with Blender 5.2's Python: python -I write_variable_expressions.py <fixture folder>
import sys, os, json
from pxr import Sdf, Tf

layer_text = '''#usda 1.0
(
    expressionVariables = {
        string A = "alpha"
        string NESTED = "`'${A}!'`"
        string EMPTY = ""
        string NOTHING = "`None`"
        string LOOP = "`'${LOOP2}'`"
        string LOOP2 = "`${LOOP}`"
        string BAD = "`'${`"
        string BADCALL = "`nope(1)`"
        string NUMBER = "`3`"
        string TICKS = "``"
        string QUOTED = "a`b"
        int N = 3
        int64 BIG = 9000000000
        bool T = true
        bool F = false
        double D = 1.5
        token TOKEN = "t"
        asset FILE = @./a.usda@
        dictionary SUB = { string A = "inner" }
        string[] LIST = ["x", "y", "z"]
        string[] NONE = []
        int[] INTS = [4, 5, 6]
        int64[] LONGS = [7, 8]
        bool[] BOOLS = [true, false]
        double[] REALS = [1, 2]
        string MIXED = "`['a', ${A}, ${NESTED}]`"
    }
)
'''

strings = [
    '""', "''", '"a"', "'a'", '"it\'s"', "'say \"hi\"'", '"${A}"', '"<${A}>"', '"${A}${A}"', '"${NESTED}"', '"${X}"', '"a${X}b"', '"${EMPTY}"', '"[${NOTHING}]"',
    '"${LOOP}"', '"${BAD}"', '"${BADCALL}"', '"${NUMBER}"', '"${N}"', '"${BIG}"', '"${T}"', '"${D}"', '"${FILE}"', '"${SUB}"', '"${LIST}"', '"${NONE}"', '"${MIXED}"',
    '"${TICKS}"', '"${QUOTED}"', '"$A"', '"${A"', '"${}"', '"${ A}"', '"${A }"', '"${a-b}"', '"${1A}"', '"${_1}"', '"$${A}"', '"{A}"', '"a', '"a\'', '"a\\"', '"a\\\\"',
    '"\\"q\\""', "'\\'q\\''", '"\\${A}"', '"\\$"', '"\\`"', '"`"', '"a`b"', '"\\x41\\x4a\\x4A"', '"\\x4"', '"\\x4g"', '"\\101\\7"', '"\\1012"', '"\\n\\t\\r\\a\\b\\f\\v"', '"\\q\\8"', '"a\nb"',
    '"\u00e5${A}"', '"a" ', ' "a"', '"a""b"', '"a"b',
]
variables = [
    '${A}', '${NESTED}', '${X}', '${EMPTY}', '${NOTHING}', '${LOOP}', '${LOOP2}', '${BAD}', '${BADCALL}', '${NUMBER}', '${N}', '${D}', '${LIST}', '${TICKS}', '${A}}', '${A', '$A',
    '${}', '${A} ',
]
constants = [
    '1', '-1', '- 1', '+1', '1.5', '9223372036854775807', '9223372036854775808', '-9223372036854775808', '-9223372036854775809', '1a', 'True', 'true', 'TRUE', 'False', 'false', 'None', 'none',
    'NONE', 'Truex', 'True1', 'a', '_', '', ' ', '[]', '[1]', '["a"]', '-',
]

# What isn't a string is seen through if(<condition>, "yes", "no")
conditions = [
    'True', 'False', '1', '"a"', 'None', '[]', '${T}', '${F}', '${N}', '${X}', '${BOOLS}',
    'eq(1, 1)', 'eq(1, 2)', 'eq("a", "a")', 'eq("a", "b")', 'eq(True, True)', 'eq(True, False)', 'eq(None, None)', 'neq(None, None)', 'eq(None, 1)', 'eq(1, "1")', 'eq(1, True)', 'eq([1], [1])',
    'eq(${N}, 3)', 'eq(${BIG}, 9000000000)', 'neq(1, 2)', 'neq("a", "a")', 'neq(True, False)', 'lt(1, 2)', 'lt(2, 1)', 'lt(1, 1)', 'lt("a", "b")', 'lt("B", "a")', 'lt("a", "ab")',
    'lt("\u00e5", "z")', 'lt(False, True)', 'lt(None, None)', 'leq(1, 1)', 'leq(2, 1)', 'leq(None, None)', 'gt(2, 1)', 'gt(1, 2)', 'gt("b", "a")', 'gt(None, None)', 'geq(1, 1)', 'geq(1, 2)',
    'geq(None, None)', 'eq(1)', 'eq(1, 1, 1)', 'eq()', 'eq(${X}, 1)', 'eq(-1, -1)', 'lt(-2, -1)',
    'and(True, True)', 'and(True, False)', 'and(True, True, False)', 'and(True)', 'and()', 'and(True, 1)', 'and(False, ${X})', 'or(False, True)', 'or(False, False)', 'or(False, False, True)',
    'or(True, ${X})', 'or(True, 1)', 'or(True)', 'not(True)', 'not(False)', 'not(1)', 'not()', 'not(True, False)', 'not(not(True))', 'not(${X})',
    'contains("abc", "b")', 'contains("abc", "d")', 'contains("abc", "")', 'contains("abc", 1)', 'contains(["a", "b"], "b")', 'contains(["a"], "b")', 'contains([1, 2], 2)', 'contains([1, 2], "2")',
    'contains([True], False)', 'contains([], 1)', 'contains([], "a")', 'contains([], None)', 'contains(${LIST}, "y")', 'contains(${LIST}, 1)', 'contains(${INTS}, 5)', 'contains(${LONGS}, 7)',
    'contains(${LONGS}, 5)', 'contains(${BOOLS}, True)', 'contains(${NONE}, "a")', 'contains(${NONE}, 1)', 'contains(${REALS}, 1)', 'contains(1, 1)', 'contains(None, 1)', 'contains([1])',
    'contains(${MIXED}, "alpha!")',
    'eq(at([1, 2, 3], 0), 1)', 'eq(at([1, 2, 3], 2), 3)', 'eq(at([1, 2, 3], -1), 3)', 'eq(at([1, 2, 3], -3), 1)', 'eq(at([1, 2, 3], 3), 1)', 'eq(at([1, 2, 3], -4), 1)', 'eq(at(${INTS}, 1), 5)',
    'at([True, False], 0)', 'at(${BOOLS}, 1)', 'eq(at([], 0), 1)', 'eq(at(1, 0), 1)', 'eq(at([1], "0"), 1)',
    'eq(len("abc"), 3)', 'eq(len(""), 0)', 'eq(len("\u00e5"), 2)', 'eq(len([1, 2]), 2)', 'eq(len([]), 0)', 'eq(len(${LIST}), 3)', 'eq(len(${NONE}), 0)', 'eq(len(1), 1)', 'eq(len(None), 0)',
    'eq(len("a", "b"), 1)', 'defined("A")', 'defined("X")', 'defined("A", "N")', 'defined("A", "X")', 'defined("X", "A")', 'eq(len([1, "a"]), 2)', 'eq(9223372036854775808, 0)', 'defined("LOOP")', 'defined("SUB")', 'defined()', 'defined(1)', 'defined("A", 1)', 'defined(A)',
    'defined("${EMPTY}A")',
]
calls = [
    'if(True, "a")', 'if(False, "a")', 'if(True, "a", "b")', 'if(False, "a", "b")', 'if(True)', 'if()', 'if(True, "a", "b", "c")', 'if(True, "a", 1)', 'if(False, 1, "a")', 'if(True, "a", None)',
    'if(False, "a", None)', 'if(True, None, "b")', 'if(True, "a", ${X})', 'if(False, "a", ${X})', 'if(True, ${X}, "a")', 'if(False, ${X}, "a")', 'if(${X}, "a", "b")', 'if(True, 1, 2)',
    'if(True, [], [1])', 'if(True, [1], ["a"])', 'if(True, "a", nope())', 'if(True, "a", [[1]])', 'if(True, "a", 9223372036854775808)', 'if(True, "a", "b)', 'if (True, "a")', 'if( True , "a" , "b" )', 'if(True,"a","b")', 'if(True, "a", )', 'if(, "a")',
    'if(True "a")', 'if(True, "a"', 'if(True, "a"))', 'If(True, "a")', 'nope("a")', 'if(\tTrue, "a")', 'if(True, "a") ', 'if(True, if(False, "a", "b"), "c")',
    'at("abc", 0)', 'at("abc", 1)', 'at("abc", -1)', 'at("abc", 3)', 'at("abc", -4)', 'at("", 0)', 'at(["a", "b"], 1)', 'at(${LIST}, -1)', 'at(${LIST}, 3)', 'at(${NONE}, 0)', 'at(${MIXED}, 2)',
    'at("abc")', 'at([[1], [2]], 0)', 'at(["a", 1], 0)', 'at(["a", None], 0)', 'at(["a", ${X}], 0)', 'at([ "a"], 0)', 'at(["a" ], 0)', 'at(["a" , "b"], 1)', 'at(["a",  "b"], 1)', 'at(["a",], 0)',
    'at(["a" "b"], 0)', 'at(["a", "b", 0)', 'at([at(["a", "b"], 1), "c"], 0)', 'at(${MIXED}, 0)', 'at([${LIST}], 0)',
]

expressions = ['`' + body + '`' for body in strings + variables + constants + calls + ['if(' + condition + ', "yes", "no")' for condition in conditions]]
expressions += ['`"a"', '"a"', '``', '`', '', 'a`"b"`', '`"a"` ', '```']

layer = Sdf.Layer.CreateAnonymous('.usda')
layer.ImportFromString(layer_text)
values = layer.expressionVariables
cases = []
for expression in expressions:
    case = {'expression': expression}
    if not Sdf.VariableExpression.IsExpression(expression):
        case['isExpression'] = False
        cases.append(case)
        continue

    result = Sdf.VariableExpression(expression).Evaluate(values)
    case['text'] = None if result.errors or not (result.value is None or isinstance(result.value, str)) else (result.value or '')
    cases.append(case)

with open(os.path.join(sys.argv[1], 'variable_expressions.json'), 'w', newline='\n') as file:
    json.dump({'layer': layer_text, 'cases': cases}, file, indent=1)
print(len(cases), 'cases', sum(1 for case in cases if case.get('text', '') is None), 'refused')
