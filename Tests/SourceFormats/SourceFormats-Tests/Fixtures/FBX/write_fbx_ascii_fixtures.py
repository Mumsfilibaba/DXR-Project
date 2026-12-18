# Writes hand-made ASCII FBX fixtures and the node trees they hold, written out by hand here in the canonical JSON the binary fixtures use:
#   ascii_7300.fbx   version 7's text: comments, quoted strings with FBX's escapes, "*N { a: ... }" arrays across lines and empty, integers
#                    past 32 bits, exponents and the old C library's infinities, and bare letters
#   ascii_6100.fbx   version 6's text: values running on over lines that start or end with a comma, Properties60, and takes whose keys
#                    hold bare letters
# ASCII FBX has no types of its own, so integers read as L, other numbers as D, quoted text as S, a bare letter as C, and an array as l or
# d by whether it holds only integers. Infinities are written as the strings "inf" and "-inf". Run with any Python 3:
#   python write_fbx_ascii_fixtures.py <fixture folder>
import json
import os
import sys

folder = sys.argv[1]


def node(name, props=(), children=()):
    return {'name': name, 'props': list(props), 'children': list(children)}


def S(text):
    return ['S', text.encode('utf-8').hex()]


def L(value):
    return ['L', value]


def D(value):
    return ['D', value]


def C(letter):
    return ['C', ord(letter)]


ASCII_7300 = '''; FBX 7.3.0 project file
; A hand-made file: every construct of version 7's text
; ----------------------------------------------------

FBXHeaderExtension:  {
\tFBXHeaderVersion: 1003
\tFBXVersion: 7300
\tCreator: "Hand-made; with a semicolon"
\tSceneInfo: "GlobalInfo::SceneInfo", "UserData" {
\t\tType: "UserData"
\t}
}

; Object definitions
Objects:  {
\tGeometry: 140371, "Geometry::Cube", "Mesh" {
\t\tVertices: *12 {
\t\t\ta: -1,-1,1.5,1e-005,
-2.25e+002,3,0.0,-0,1.#INF,-1.#INF,7,8
\t\t}
\t\tPolygonVertexIndex: *4 {
\t\t\ta: 0,1,2,-4
\t\t}
\t\tEmpty: *0 {
\t\t\ta:
\t\t}
\t\tGeometryVersion: 124
\t\tLayerElementNormal: 0 {
\t\t\tName: "Quote &quot;inside&quot; and &lf;line"
\t\t}
\t}
\tModel: 2349858, "Model::Cube", "Mesh" {
\t\tProperties70:  {
\t\t\tP: "Lcl Translation", "Lcl Translation", "", "A",1.5,-2,3e2
\t\t\tP: "Visibility", "Visibility", "", "A",1
\t\t\tP: "Big", "int", "Integer", "",9223372036854775807
\t\t}
\t\tShading: T
\t\tCulling: "CullingOff"
\t}
}

Connections:  {
\t;Model::Cube, Model::RootNode
\tC: "OO",2349858,0
\tC: "OP",140371,2349858, "Geometry"
}
'''

TREE_7300 = [
    node('FBXHeaderExtension', children=[
        node('FBXHeaderVersion', [L(1003)]),
        node('FBXVersion', [L(7300)]),
        node('Creator', [S('Hand-made; with a semicolon')]),
        node('SceneInfo', [S('GlobalInfo::SceneInfo'), S('UserData')], [node('Type', [S('UserData')])]),
    ]),
    node('Objects', children=[
        node('Geometry', [L(140371), S('Geometry::Cube'), S('Mesh')], [
            node('Vertices', [['d', [-1, -1, 1.5, 1e-5, -225.0, 3, 0.0, 0, 'inf', '-inf', 7, 8]]]),
            node('PolygonVertexIndex', [['l', [0, 1, 2, -4]]]),
            node('Empty', [['l', []]]),
            node('GeometryVersion', [L(124)]),
            node('LayerElementNormal', [L(0)], [node('Name', [S('Quote "inside" and \nline')])]),
        ]),
        node('Model', [L(2349858), S('Model::Cube'), S('Mesh')], [
            node('Properties70', children=[
                node('P', [S('Lcl Translation'), S('Lcl Translation'), S(''), S('A'), D(1.5), L(-2), D(300.0)]),
                node('P', [S('Visibility'), S('Visibility'), S(''), S('A'), L(1)]),
                node('P', [S('Big'), S('int'), S('Integer'), S(''), L(9223372036854775807)]),
            ]),
            node('Shading', [C('T')]),
            node('Culling', [S('CullingOff')]),
        ]),
    ]),
    node('Connections', children=[
        node('C', [S('OO'), L(2349858), L(0)]),
        node('C', [S('OP'), L(140371), L(2349858), S('Geometry')]),
    ]),
]

ASCII_6100 = '''; FBX 6.1.0 project file
; A hand-made file: version 6's text
; ----------------------------------------------------

FBXHeaderExtension:  {
\tFBXHeaderVersion: 1003
\tFBXVersion: 6100
}

Objects:  {
\tModel: "Model::Cube", "Mesh" {
\t\tVersion: 232
\t\tProperties60:  {
\t\t\tProperty: "QuaternionInterpolate", "bool", "",0
\t\t\tProperty: "Lcl Translation", "Lcl Translation", "A+",0,0,-1.5
\t\t}
\t\tMultiLayer: 0
\t\tShading: Y
\t\tCulling: "CullingOff"
\t\tVertices: 1.000000,1.000000,-1.000000,1.000000,-1.000000,-1.000000,-1.000000,-1.000000,-1.000000
,-1.000000,1.000000,-1.000000
\t\tPolygonVertexIndex: 0,1,2,-4,
4,7,6,-6
\t\tLayerElementUV: 0 {
\t\t\tUV: 0.5,0.25
\t\t}
\t}
}

Takes:  {
\tCurrent: "Take 001"
\tTake: "Take 001" {
\t\tFileName: "Take_001.tak"
\t\tLocalTime: 0,46186158000
\t\tModel: "Model::Cube" {
\t\t\tChannel: "Transform" {
\t\t\t\tChannel: "T" {
\t\t\t\t\tChannel: "X" {
\t\t\t\t\t\tDefault: 0
\t\t\t\t\t\tKeyVer: 4005
\t\t\t\t\t\tKeyCount: 2
\t\t\t\t\t\tKey: 0,0,L,46186158000,1.5,L
\t\t\t\t\t\tColor: 1,0,0
\t\t\t\t\t}
\t\t\t\t}
\t\t\t}
\t\t}
\t}
}
'''

TREE_6100 = [
    node('FBXHeaderExtension', children=[node('FBXHeaderVersion', [L(1003)]), node('FBXVersion', [L(6100)])]),
    node('Objects', children=[
        node('Model', [S('Model::Cube'), S('Mesh')], [
            node('Version', [L(232)]),
            node('Properties60', children=[
                node('Property', [S('QuaternionInterpolate'), S('bool'), S(''), L(0)]),
                node('Property', [S('Lcl Translation'), S('Lcl Translation'), S('A+'), L(0), L(0), D(-1.5)]),
            ]),
            node('MultiLayer', [L(0)]),
            node('Shading', [C('Y')]),
            node('Culling', [S('CullingOff')]),
            node('Vertices', [D(v) for v in (1, 1, -1, 1, -1, -1, -1, -1, -1, -1, 1, -1)]),
            node('PolygonVertexIndex', [L(v) for v in (0, 1, 2, -4, 4, 7, 6, -6)]),
            node('LayerElementUV', [L(0)], [node('UV', [D(0.5), D(0.25)])]),
        ]),
    ]),
    node('Takes', children=[
        node('Current', [S('Take 001')]),
        node('Take', [S('Take 001')], [
            node('FileName', [S('Take_001.tak')]),
            node('LocalTime', [L(0), L(46186158000)]),
            node('Model', [S('Model::Cube')], [
                node('Channel', [S('Transform')], [
                    node('Channel', [S('T')], [
                        node('Channel', [S('X')], [
                            node('Default', [L(0)]),
                            node('KeyVer', [L(4005)]),
                            node('KeyCount', [L(2)]),
                            node('Key', [L(0), L(0), C('L'), L(46186158000), D(1.5), C('L')]),
                            node('Color', [L(1), L(0), L(0)]),
                        ]),
                    ]),
                ]),
            ]),
        ]),
    ]),
]

for name, text, tree, version in (('ascii_7300', ASCII_7300, TREE_7300, 7300), ('ascii_6100', ASCII_6100, TREE_6100, 6100)):
    with open(os.path.join(folder, name + '.fbx'), 'w', newline='\n') as file:
        file.write(text)
    with open(os.path.join(folder, name + '.json'), 'w') as file:
        json.dump({'versions': [version], 'nodes': tree}, file, indent=1)
print('DONE')
