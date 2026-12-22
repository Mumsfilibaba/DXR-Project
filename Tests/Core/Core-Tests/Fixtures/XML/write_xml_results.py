# Writes <name>.json for each .xml here: what's in it as expat reports it, the parameter entities between its declarations read and no file
# outside it. "nodes" has the document in order: ["element", {name, attributes as [name, value, whether it's the DOCTYPE's default], nodes}],
# ["text", data], ["cdata", data], ["comment", data], ["pi", target, data] and ["doctype", name]. "namespaces" has the elements' names
# and their attributes' in order, each as [namespace, local name], for the documents that use them. The XML tests compare with it. Run
# with Blender 5.2's Python: python -I write_xml_results.py <fixture folder>
import sys, os, json
from xml.parsers import expat

def make_parser(**options):
    parser = expat.ParserCreate(**options)
    parser.ordered_attributes = True
    parser.SetParamEntityParsing(expat.XML_PARAM_ENTITY_PARSING_ALWAYS)
    parser.ExternalEntityRefHandler = lambda *arguments: 1
    return parser

def count_specified(data):
    counts = []
    parser = make_parser()
    parser.specified_attributes = True
    parser.StartElementHandler = lambda name, attributes: counts.append(len(attributes) // 2)
    parser.Parse(data, True)
    return counts

def read_nodes(data):
    counts = count_specified(data)
    root = []
    stack = [root]
    state = {'cdata': False, 'doctype': False, 'elements': 0}
    parser = make_parser()

    def start(name, attributes):
        specified = counts[state['elements']]
        state['elements'] += 1
        element = {'name': name, 'attributes': [[attributes[i], attributes[i + 1], i // 2 >= specified] for i in range(0, len(attributes), 2)], 'nodes': []}
        stack[-1].append(['element', element])
        stack.append(element['nodes'])

    def text(data):
        if not state['cdata'] and not (stack[-1] and stack[-1][-1][0] == 'text'):
            stack[-1].append(['text', ''])
        stack[-1][-1][1] += data

    def start_cdata():
        stack[-1].append(['cdata', ''])
        state['cdata'] = True

    def start_doctype(name, system, public, has_subset):
        stack[-1].append(['doctype', name])
        state['doctype'] = True

    def add(*node):
        if not state['doctype']:
            stack[-1].append(list(node))

    parser.StartElementHandler = start
    parser.EndElementHandler = lambda name: stack.pop()
    parser.CharacterDataHandler = text
    parser.StartCdataSectionHandler = start_cdata
    parser.EndCdataSectionHandler = lambda: state.update(cdata=False)
    parser.CommentHandler = lambda data: add('comment', data)
    parser.ProcessingInstructionHandler = lambda target, data: add('pi', target, data)
    parser.StartDoctypeDeclHandler = start_doctype
    parser.EndDoctypeDeclHandler = lambda: state.update(doctype=False)
    parser.Parse(data, True)
    return root

def read_namespaces(data):
    split = lambda name: name.split('}') if '}' in name else ['', name]
    elements = []
    parser = make_parser(namespace_separator='}')
    parser.StartElementHandler = lambda name, attributes: elements.append([split(name), [split(attribute) for attribute in attributes[::2]]])
    parser.Parse(data, True)
    return elements

folder = sys.argv[1]
for name in sorted(os.listdir(folder)):
    if name.endswith('.xml'):
        data = open(os.path.join(folder, name), 'rb').read()
        result = {'nodes': read_nodes(data)}
        if b'xmlns' in data:
            result['namespaces'] = read_namespaces(data)
        with open(os.path.join(folder, name[:-4] + '.json'), 'w', encoding='utf-8', newline='\n') as file:
            json.dump(result, file, indent=1, ensure_ascii=False)
        print(name)
