# Writes path_expressions.json: OpenUSD 26.03's text for path expressions as Sdf.PathExpression parses and prints them, null for those it
# refuses, each made absolute against /World/Anchor too, and strong expressions composed over weak ones. The path expression tests compare
# with it. Run with Blender 5.2's Python: python -I write_path_expressions.py <fixture folder>
import sys, os, json
from pxr import Sdf, Tf

texts = [
    "", "/", "//", ".", "..", ".//", "..//", "../..//", "/A", "/A/B", "A", "A/B", "../A", "../../A//B",
    "/A//", "/A//B", "//B", "//B//", "/A/B*/C?", "/A/b[a-c]d", "/A/b[!x]*", "/A.prop", "/A.ns:prop*", "/A//.x",
    "/A{model}", "/A{model}//B", "//{kind:component}", "/{abstract}", "{defined}", "A/{x}/B", "/A//{a}//B{b}//",
    "/A/B{not not a}", "/A{a and (b or c)}", "/A{(a and b) or c}", "/A{a b and c}", "/A{not (a b)}", "/A{a or b c}",
    "/A{kind:component,group}", "/A{f:}", "/A{f()}", "/A{f( )}", "/A{ f ( 1 ,2 ) }", "/A{f(1, k=2)}", "/A{f(k = 2, j=3)}",
    "/A{f(1e-6, 1e-7, 1e15, 1e14, 123.456, 0.1, -0.0, 1E3, inf, -inf)}", "/A{f(00012, -0, 1.50, 12345678901234567890)}",
    "/A{f('a\\tb', \"c'd\", 'e\\\\f', 'q\"r')}", "/A{f(-infinity, yes, -, x.y/z)}", "/A{f:a b}", "/A{isa('Gprim', strict=1)}",
    "/A{f(1.)}", "/A{f(1e)}", "/A{f(a=1,2)}", "/A{not}", "/A{a and}", "/A{(a}", "/A{a", "/A/", "/A.", "A///B", "~", "a +",
    "a b", "a  +  b", "a-b", "a & b + c", "a + b & c", "a - b - c", "a - (b - c)", "(a - b) - (c + d)", "~a", "~(~a)", "~(a b)",
    "~a b", "a ~b", "(a)", "((a) (b))", "a + //", "// - a", "a - //", "%_", "%:name", "%/A/B:c", "%../A:c", "%..:c",
    "%_ + /B", "~%_", "%/A:c - %:d", "%foo", "%_x", "%/A", "a\n", "a\r\nb", " a ", "\ta\t", "/A/B..", "...",
]
cases = []
for text in texts:
    case = {'input': text}
    try:
        expression = Sdf.PathExpression(text)
        case['text'] = expression.GetText()
        case['absolute'] = expression.MakeAbsolute(Sdf.Path('/World/Anchor')).GetText()
    except Tf.ErrorException:
        case['text'] = None
    cases.append(case)

compositions = [
    ["%_ + /B", "/A"], ["~%_ + /AAA", "%_ - /AA"], ["/B3 %_", "%_ & %_ + /B1"], ["%_ //", ""], ["~%_", ""], ["/X", "/Y"],
    ["%_ & %_", "/A + /B"], ["(%_ - /C) /D", "~/E"],
]
composed = []
for strong, weak in compositions:
    composed.append({'strong': strong, 'weak': weak, 'text': Sdf.PathExpression(strong).ComposeOver(Sdf.PathExpression(weak)).GetText()})

json.dump({'cases': cases, 'compositions': composed}, open(os.path.join(sys.argv[1], 'path_expressions.json'), 'w'), indent=1)
print(len(cases), 'cases', sum(1 for case in cases if case['text'] is None), 'refused')
