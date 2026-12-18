# Writes <name>.json for each .xml here: its elements as xml.dom.minidom (expat) reads them, each with its name as written, its attributes
# in order, the character data directly inside it joined, and its children. The XML tests compare with it. Run with Blender 5.2's Python:
# python -I write_xml_results.py <fixture folder>
import sys, os, json
from xml.dom import minidom

def convert(element):
    text = ''.join(node.data for node in element.childNodes if node.nodeType in (node.TEXT_NODE, node.CDATA_SECTION_NODE))
    return {'name': element.tagName, 'attributes': [[name, value] for name, value in element.attributes.items()], 'text': text,
            'children': [convert(node) for node in element.childNodes if node.nodeType == node.ELEMENT_NODE]}

folder = sys.argv[1]
for name in sorted(os.listdir(folder)):
    if name.endswith('.xml'):
        document = minidom.parse(os.path.join(folder, name))
        json.dump(convert(document.documentElement), open(os.path.join(folder, name[:-4] + '.json'), 'w', encoding='utf-8'), indent=1, ensure_ascii=False)
        print(name)
