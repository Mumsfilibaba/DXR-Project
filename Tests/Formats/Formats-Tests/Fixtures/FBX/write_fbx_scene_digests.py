# Writes fbx_scenes.json: for each sample scene's FBX file, what Blender's FBX parser (io_scene_fbx/parse_fbx.py) reads from it, as the
# version, the number of nodes and properties, and a CRC-32 of the whole tree in a canonical byte stream. Each node in order, depth first:
# its name's length (uint32) and bytes, its property count (uint32), each property's type letter and value, and its child count (uint32).
# A value is its little-endian bytes: Z 1, Y 2, B 1 (0 or 1), C 1, I 4, F 4, D 8, L 8; S and R their length (uint32) and bytes; an array
# its element count (uint32) and its elements' bytes as inflated. Run with Blender 5.2:
#   blender -b --factory-startup --python write_fbx_scene_digests.py -- <engine folder> <fixture folder>
import json
import os
import struct
import sys
import zlib

import bpy

sys.path.append(os.path.join(os.path.dirname(bpy.__file__), '..', '..', 'addons_core'))
from io_scene_fbx import parse_fbx  # noqa: E402

engine, folder = sys.argv[sys.argv.index('--') + 1:sys.argv.index('--') + 3]
SCENES = ['Assets/Scenes/Bistro/BistroExterior.fbx', 'Assets/Scenes/Bistro/BistroInterior.fbx', 'Assets/Scenes/Bistro/BistroInterior_Wine.fbx',
          'Assets/Scenes/EmeraldSquare/EmeraldSquare_Day.fbx', 'Assets/Scenes/EmeraldSquare/EmeraldSquare_Dusk.fbx', 'Assets/Scenes/SunTemple/SunTemple.fbx']
SCALARS = {'Z': '<b', 'Y': '<h', 'C': '<c', 'I': '<i', 'F': '<f', 'D': '<d', 'L': '<q'}


class Digest:
    def __init__(self):
        self.crc = 0
        self.nodes = 0
        self.properties = 0

    def add(self, data):
        self.crc = zlib.crc32(data, self.crc)

    def walk(self, element):
        self.nodes += 1
        self.properties += len(element.props)
        self.add(struct.pack('<I', len(element.id)) + element.id + struct.pack('<I', len(element.props)))
        for value, kind in zip(element.props, element.props_type):
            code = chr(kind)
            self.add(code.encode())
            if code == 'B':
                self.add(b'\x01' if value else b'\x00')
            elif code in SCALARS:
                self.add(struct.pack(SCALARS[code], value))
            elif code in 'SR':
                self.add(struct.pack('<I', len(value)) + bytes(value))
            else:
                self.add(struct.pack('<I', len(value)) + value.tobytes())
        self.add(struct.pack('<I', len(element.elems)))
        for child in element.elems:
            self.walk(child)


result = {}
for scene in SCENES:
    path = os.path.join(engine, scene)
    if not os.path.exists(path):
        continue
    root, version = parse_fbx.parse(path)
    digest = Digest()
    for child in root.elems:
        digest.walk(child)
    result[scene] = {'version': version, 'nodes': digest.nodes, 'properties': digest.properties, 'crc32': digest.crc}
    print(scene, result[scene])

with open(os.path.join(folder, 'fbx_scenes.json'), 'w') as file:
    json.dump(result, file, indent=1)
print('DONE')
