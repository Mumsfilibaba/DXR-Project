# Writes how MaterialX reads each fixture to materialx_results.json: the upgraded element tree with each element's class and attributes
# in order, and per element the node definition a node matches, the node and output a port connects to, an input's interface input, and
# a filename's colour space, file prefix and resolved value. Run with the Python Blender ships, whose MaterialX is 1.39.4:
#   "C:/Program Files/Blender Foundation/Blender 5.2/5.2/python/bin/python.exe" -I write_materialx_results.py
import json
import os

import MaterialX as mx

FIXTURES = [
    ('upgrade_1_22.mtlx', None), ('upgrade_1_35.mtlx', None), ('upgrade_1_36.mtlx', None), ('upgrade_1_37.mtlx', None),
    ('upgrade_1_38.mtlx', None), ('includes.mtlx', None), ('queries.mtlx', 'queries_library.mtlx'), ('lenient.mtlx', None),
    ('include_cycle.mtlx', None), ('include_missing.mtlx', None), ('not_materialx.mtlx', None), ('upgrade_conflict.mtlx', None),
]

HERE = os.path.dirname(os.path.abspath(__file__))


def source_path(uri):
    if not uri:
        return None
    if os.path.isabs(uri):
        return os.path.relpath(os.path.normcase(uri), os.path.normcase(HERE)).replace('\\', '/')
    return uri.replace('\\', '/')


def path_of(elem):
    return elem.getNamePath() if elem else None


def dump(elem):
    out = {'category': elem.getCategory(), 'name': elem.getName(), 'class': type(elem).__name__,
           'attributes': [[name, elem.getAttribute(name)] for name in elem.getAttributeNames()]}
    uri = source_path(elem.getSourceUri())
    if uri:
        out['source'] = uri
    if isinstance(elem, mx.Node):
        out['nodedef'] = path_of(elem.getNodeDef())
    if isinstance(elem, mx.NodeGraph):
        out['nodedef'] = path_of(elem.getNodeDef())
    if isinstance(elem, mx.PortElement):
        out['connectednode'] = path_of(elem.getConnectedNode())
        out['connectedoutput'] = path_of(elem.getConnectedOutput())
    if isinstance(elem, mx.Input):
        out['interfaceinput'] = path_of(elem.getInterfaceInput())
    if isinstance(elem, mx.ValueElement) and elem.getType() == 'filename':
        out['colorspace'] = elem.getActiveColorSpace()
        out['fileprefix'] = elem.getActiveFilePrefix()
        out['resolved'] = elem.getResolvedValueString()
    out['children'] = [dump(child) for child in elem.getChildren()]
    return out


def main():
    results = []
    for name, library_name in FIXTURES:
        entry = {'file': name, 'library': library_name}
        try:
            document = mx.createDocument()
            mx.readFromXmlFile(document, os.path.join(HERE, name))
            if library_name:
                library = mx.createDocument()
                mx.readFromXmlFile(library, os.path.join(HERE, library_name))
                document.setDataLibrary(library)
            entry['document'] = dump(document)
        except Exception as error:
            entry['error'] = str(error)
        results.append(entry)
    with open(os.path.join(HERE, 'materialx_results.json'), 'w', encoding='utf-8', newline='\n') as stream:
        json.dump(results, stream, indent=1)
        stream.write('\n')


main()
