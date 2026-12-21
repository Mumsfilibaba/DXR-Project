# References for GLTFImporter_Test's opt-in Khronos section, made by Blender's glTF importer from glTF-Sample-Assets models, so they're
# written beside the samples rather than committed: TransmissionTest's materials (transmission or its texture, the index of refraction,
# a mask's cutoff, emission, a base colour texture), which coordinates MultiUVTest's textures read, and SimpleInstancing's instance
# placements, in glTF's own Y-up space. MeshoptCubeTest needs none, as the test compares it with the uncompressed fallback gltfpack wrote.
# Run with Blender: blender -b --factory-startup --python write_khronos_references.py -- <samples root>
# where the root holds Models/<Name>/glTF/<Name>.gltf as the Khronos repository does, or <Name>/glTF/<Name>.gltf; it writes
# khronos_references.json into the root, then point DXR_GLTF_SAMPLES at it.
import json
import os
import re
import sys

import bpy
from mathutils import Matrix


def find_model(root, name):
    for path in (os.path.join(root, 'Models', name, 'glTF', name + '.gltf'), os.path.join(root, name, 'glTF', name + '.gltf')):
        if os.path.isfile(path):
            return path
    raise FileNotFoundError(name + ' is under neither ' + os.path.join(root, 'Models') + ' nor ' + root)


def import_model(path):
    bpy.ops.wm.read_factory_settings(use_empty=True)
    bpy.ops.import_scene.gltf(filepath=path)


def linked_node(socket):
    return socket.links[0].from_node if socket.is_linked else None


def base_name(name):
    # Blender numbers materials that share a name, BlueTransWithMask.001
    return re.sub(r'\.\d{3}$', '', name)


def material_reading(material):
    nodes = material.node_tree.nodes
    bsdf = next(node for node in nodes if node.type == 'BSDF_PRINCIPLED')
    reading = {'name': base_name(material.name), 'ior': round(bsdf.inputs['IOR'].default_value, 5)}

    transmission = bsdf.inputs['Transmission Weight']
    reading['transmission'] = 'texture' if transmission.is_linked else round(transmission.default_value, 5)

    # A mask is 1 - (alpha < cutoff), its alpha the base colour texture's
    reading['mask_cutoff'] = None
    for node in nodes:
        if node.type == 'MATH' and node.operation == 'LESS_THAN':
            reading['mask_cutoff'] = round(node.inputs[1].default_value, 5)

    emission = bsdf.inputs['Emission Color']
    strength = bsdf.inputs['Emission Strength'].default_value
    reading['emission'] = 'texture' if emission.is_linked else [round(value * strength, 5) for value in emission.default_value[:3]]

    base = linked_node(bsdf.inputs['Base Color'])
    while base is not None and base.type != 'TEX_IMAGE':
        base = next((linked_node(socket) for socket in base.inputs if socket.is_linked), None)
    reading['base_colour_texture'] = base is not None
    return reading


def texture_coordinates(material, mesh):
    # Which set of coordinates, by index, each image's socket on the BSDF reads: an image without a UV Map node reads the first
    bsdf = next(node for node in material.node_tree.nodes if node.type == 'BSDF_PRINCIPLED')
    names = [layer.name for layer in mesh.uv_layers]
    result = {}
    for node in material.node_tree.nodes:
        if node.type != 'TEX_IMAGE':
            continue
        source = linked_node(node.inputs['Vector'])
        while source is not None and source.type != 'UVMAP':
            source = next((linked_node(socket) for socket in source.inputs if socket.is_linked), None)
        sockets = [link.to_socket.name for output in node.outputs for link in output.links if link.to_node == bsdf]
        for socket in sockets:
            result[socket] = names.index(source.uv_map) if source is not None else 0
    return result


def main():
    root = sys.argv[sys.argv.index('--') + 1]
    references = {}

    import_model(find_model(root, 'TransmissionTest'))
    references['TransmissionTest'] = sorted((material_reading(material) for material in bpy.data.materials if material.node_tree),
                                            key=lambda reading: json.dumps(reading, sort_keys=True))

    import_model(find_model(root, 'MultiUVTest'))
    mesh = next(obj.data for obj in bpy.data.objects if obj.type == 'MESH')
    references['MultiUVTest'] = {material.name: texture_coordinates(material, mesh) for material in bpy.data.materials if material.node_tree}

    # Blender turns glTF's (x, y, z) into (x, -z, y), so a placement in glTF's space is C^-1 M C
    import_model(find_model(root, 'SimpleInstancing'))
    to_blender = Matrix(((1, 0, 0, 0), (0, 0, -1, 0), (0, 1, 0, 0), (0, 0, 0, 1)))
    placements = []
    for obj in sorted((obj for obj in bpy.data.objects if obj.type == 'MESH'), key=lambda obj: obj.name):
        placement = to_blender.inverted() @ obj.matrix_world @ to_blender
        placements.append([round(placement[row][column], 6) for row in range(4) for column in range(4)])
    references['SimpleInstancing'] = placements

    with open(os.path.join(root, 'khronos_references.json'), 'w') as file:
        json.dump(references, file, indent=1)
    print('Wrote', os.path.join(root, 'khronos_references.json'))


main()
