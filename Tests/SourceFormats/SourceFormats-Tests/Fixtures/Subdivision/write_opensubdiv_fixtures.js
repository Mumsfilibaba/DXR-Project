// Writes subdivision_opensubdiv.json: cages refined by OpenSubdiv 3.6.1 itself through opensubdiv_refine.cc, for what Blender's modifier
// can't author: the Loop scheme, Chaikin creases, the smooth triangle rule, holes and no boundary interpolation, each with face-varying UVs
// under every linear interpolation option. Build opensubdiv_refine.cc, then run:
//   node write_opensubdiv_fixtures.js <opensubdiv_refine.exe> <work folder> subdivision_opensubdiv.json
const fs = require('fs');
const path = require('path');
const { execFileSync } = require('child_process');

const [refineExe, workFolder, output] = process.argv.slice(2);
const Schemes = { Bilinear: 0, CatmullClark: 1, Loop: 2 };
const Boundaries = { None: 0, EdgeOnly: 1, EdgeAndCorner: 2 };
const Linear = { None: 0, CornersOnly: 1, CornersPlus1: 2, CornersPlus2: 3, Boundaries: 4, All: 5 };
const rounded = (value) => Number(value.toPrecision(7));

function grid(n, triangles) {
    const points = [];
    for (let y = 0; y <= n; ++y) {
        for (let x = 0; x <= n; ++x) {
            points.push([x / n * 2 - 1, y / n * 2 - 1, 0.25 * ((x * 7 + y * 3) % 5) / 5]);
        }
    }

    const faces = [];
    for (let y = 0; y < n; ++y) {
        for (let x = 0; x < n; ++x) {
            const a = y * (n + 1) + x, b = a + 1, c = a + n + 2, d = a + n + 1;
            if (!triangles) {
                faces.push([a, b, c, d]);
            } else if ((x + y) % 2) {
                faces.push([a, b, c], [a, c, d]);
            } else {
                faces.push([a, b, d], [b, c, d]);
            }
        }
    }

    return { points, faces };
}

function cube() {
    return { points: [[-1, -1, -1], [1, -1, -1], [1, 1, -1], [-1, 1, -1], [-1, -1, 1], [1, -1, 1], [1, 1, 1], [-1, 1, 1]], faces: [[0, 3, 2, 1], [4, 5, 6, 7], [0, 1, 5, 4], [1, 2, 6, 5], [2, 3, 7, 6], [3, 0, 4, 7]] };
}

function octahedron() {
    return { points: [[1, 0, 0], [-1, 0, 0], [0, 1, 0], [0, -1, 0], [0, 0, 1.3], [0, 0, -1]], faces: [[0, 2, 4], [2, 1, 4], [1, 3, 4], [3, 0, 4], [2, 0, 5], [1, 2, 5], [3, 1, 5], [0, 3, 5]] };
}

// Triangles around a centre of valence 7, with a partial outer ring, so the rim's vertices have valences from 2 to 5
function fan() {
    const points = [[0, 0, 0.3]];
    for (let i = 0; i < 7; ++i) {
        points.push([Math.cos(i * 2 * Math.PI / 7), Math.sin(i * 2 * Math.PI / 7), 0.1 * (i % 3)]);
    }

    for (let i = 0; i < 7; ++i) {
        points.push([1.8 * Math.cos((i + 0.5) * 2 * Math.PI / 7), 1.8 * Math.sin((i + 0.5) * 2 * Math.PI / 7), -0.2]);
    }

    const faces = [];
    for (let i = 0; i < 7; ++i) {
        faces.push([0, 1 + i, 1 + (i + 1) % 7]);
        if (i % 3 != 2) {
            faces.push([1 + i, 8 + i, 1 + (i + 1) % 7]);
        }
    }

    return { points, faces };
}

// Five quads around a vertex of valence 5, open at their rim
function star() {
    const points = [[0, 0, 0.4]];
    for (let i = 0; i < 10; ++i) {
        const radius = i % 2 ? 1.6 : 1.0;
        points.push([radius * Math.cos(i * Math.PI / 5), radius * Math.sin(i * Math.PI / 5), i % 2 ? 0 : 0.2]);
    }

    const faces = [];
    for (let i = 0; i < 5; ++i) {
        faces.push([0, 1 + 2 * i, 2 + 2 * i, 1 + (2 * i + 2) % 10]);
    }

    return { points, faces };
}

// Three strips of two quads bound along a spine of two edges, so the spine's middle vertex is a non-manifold crease
function book(triangles) {
    const points = [[0, 0, 0], [0, 0, 1], [0, 0, 2]];
    const faces = [];
    [[1, 0], [-0.5, 0.86], [-0.5, -0.86]].forEach(([x, y], page) => {
        const base = points.length;
        for (let z = 0; z < 3; ++z) {
            points.push([x, y, z + 0.1 * page]);
        }

        for (let z = 0; z < 2; ++z) {
            const quad = page % 2 ? [z, z + 1, base + z + 1, base + z] : [z, base + z, base + z + 1, z + 1];
            faces.push(...(triangles ? [[quad[0], quad[1], quad[2]], [quad[0], quad[2], quad[3]]] : [quad]));
        }
    });

    return { points, faces };
}

// UVs that aren't linear in the positions, in regions whose seams meet three ways at one vertex and leave a single face's corner in a
// concave one; on quads, a vertex whose faces alternate between two values all the way round
function regionUVs(mesh, columns, triangles) {
    return mesh.faces.map((face, index) => {
        const cell = triangles ? Math.floor(index / 2) : index;
        const x = cell % columns, y = Math.floor(cell / columns);
        const region = x < 2 ? 0 : y < 2 ? 1 : (x == columns - 1 && y == columns - 1) ? 3 : 2;
        const alternate = !triangles && x < 2 && y >= 2 && (x + y) % 2 ? 0.05 : 0;
        return face.map((v) => {
            const [px, py] = mesh.points[v];
            const u = px * 0.4 + 0.5 + 0.05 * Math.sin(3 * px + 1) * Math.cos(2 * py) + [0, 0.15, 0.1, 0.3][region] + alternate;
            const w = py * 0.4 + 0.5 + 0.04 * Math.cos(2.5 * px) * Math.sin(py + 0.5) + [0, 0, 0.12, 0.3][region];
            return [rounded(u), rounded(w)];
        });
    });
}

// Every face its own square of UV space, so every edge is a seam
function islandUVs(mesh) {
    return mesh.faces.map((face, index) => face.map((_, c) => [rounded((index % 4) * 0.25 + 0.02 + 0.2 * [0, 1, 1, 0, 0.5][c % 5]), rounded(Math.floor(index / 4) * 0.25 + 0.02 + 0.2 * [0, 0, 1, 1, 1.2][c % 5])]));
}

// UVs from the positions, bent so that smoothing them differs from interpolating them
function smoothUVs(mesh) {
    return mesh.faces.map((face) => face.map((v) => {
        const [px, py, pz] = mesh.points[v];
        return [rounded(0.5 + 0.3 * px + 0.05 * Math.sin(2 * py + pz)), rounded(0.5 + 0.3 * py + 0.04 * Math.cos(3 * px))];
    }));
}

const cases = [];
function addCase(name, mesh, options) {
    const o = Object.assign({ scheme: 'CatmullClark', boundary: 'EdgeAndCorner', faceVaryingLinear: 'CornersPlus1', triangleRule: 'CatmullClark', creaseMethod: 'Uniform', levels: 2, edges: [], corners: [], holes: [], uvs: null }, options);
    const values = [], valueIndices = [];
    if (o.uvs) {
        const found = new Map();
        mesh.faces.forEach((face, f) => face.forEach((v, c) => {
            const key = v + ':' + o.uvs[f][c].join(',');
            if (!found.has(key)) {
                found.set(key, values.length);
                values.push(o.uvs[f][c]);
            }

            valueIndices.push(found.get(key));
        }));
    }

    const points = mesh.points.map((p) => p.map(rounded));
    const lines = [[Schemes[o.scheme], Boundaries[o.boundary], Linear[o.faceVaryingLinear], o.triangleRule == 'Smooth' ? 1 : 0, o.creaseMethod == 'Chaikin' ? 1 : 0, o.levels].join(' ')];
    lines.push(points.length, ...points.map((p) => p.join(' ')));
    lines.push(mesh.faces.length, ...mesh.faces.map((f) => [f.length, ...f].join(' ')));
    lines.push(o.edges.length, ...o.edges.map((e) => e.join(' ')));
    lines.push(o.corners.length, ...o.corners.map((c) => c.join(' ')));
    lines.push(o.holes.length, o.holes.join(' '));
    lines.push(values.length, ...values.map((v) => v.join(' ')), valueIndices.join(' '));

    const input = path.join(workFolder, `${name}.txt`), result = path.join(workFolder, `${name}.json`);
    fs.writeFileSync(input, lines.join('\n') + '\n');
    execFileSync(refineExe, [input, result]);
    const refined = JSON.parse(fs.readFileSync(result, 'utf8'));
    if (refined.error) {
        throw new Error(`${name}: ${refined.error}`);
    }

    refined.points = refined.points.map((p) => p.map(rounded));
    if (refined.uvs) {
        refined.uvs = refined.uvs.map((p) => p.map(rounded));
    }

    const entry = { name, scheme: o.scheme, levels: o.levels, boundary: o.boundary, faceVaryingLinear: o.faceVaryingLinear, triangleRule: o.triangleRule, creaseMethod: o.creaseMethod, points, counts: mesh.faces.map((f) => f.length), indices: mesh.faces.flat(), edgeSharpness: o.edges, vertexSharpness: o.corners, holes: o.holes, result: refined };
    if (o.uvs) {
        entry.uvValues = values;
        entry.uvIndices = valueIndices;
    }

    cases.push(entry);
}

for (let levels = 1; levels <= 3; ++levels) {
    addCase(`octahedron_loop_level${levels}`, octahedron(), { scheme: 'Loop', levels });
}

addCase('octahedron_loop_creases', octahedron(), { scheme: 'Loop', levels: 3, edges: [[0, 2, 1.5], [2, 4, 0.6], [4, 0, 10], [1, 5, 2.4], [3, 5, 0.3]], corners: [[3, 0.7], [5, 10]] });
addCase('fan_loop', fan(), { scheme: 'Loop', edges: [[0, 1, 0.8], [0, 3, 0.8], [1, 8, 1.3]], uvs: smoothUVs(fan()) });
addCase('book_loop', book(true), { scheme: 'Loop', uvs: islandUVs(book(true)) });
for (const boundary of ['None', 'EdgeOnly', 'EdgeAndCorner']) {
    addCase(`grid_loop_${boundary}`, grid(4, true), { scheme: 'Loop', boundary, holes: [5], uvs: smoothUVs(grid(4, true)) });
    addCase(`grid_holes_${boundary}`, grid(4, false), { boundary, holes: [5, 10], edges: [[6, 7, 0.5], [7, 8, 1.7]], uvs: smoothUVs(grid(4, false)) });
    addCase(`fan_${boundary}`, fan(), { boundary, uvs: smoothUVs(fan()) });
    addCase(`star_${boundary}`, star(), { boundary, edges: [[0, 1, 0.75]], uvs: smoothUVs(star()) });
}

for (const option of Object.keys(Linear)) {
    const quads = grid(4, false), triangles = grid(4, true);
    addCase(`grid_loop_regions_${option}`, triangles, { scheme: 'Loop', faceVaryingLinear: option, uvs: regionUVs(triangles, 4, true), edges: [[11, 12, 1.2], [12, 13, 1.2], [16, 17, 0.6], [7, 12, 0.9]] });
    addCase(`grid_regions_chaikin_${option}`, quads, { creaseMethod: 'Chaikin', faceVaryingLinear: option, levels: 3, uvs: regionUVs(quads, 4, false), edges: [[11, 12, 2.1], [12, 13, 0.7], [16, 17, 0.6], [7, 12, 1.3], [2, 7, 0.4]], corners: [[12, 1.4]] });
    addCase(`grid_regions_none_${option}`, quads, { boundary: 'None', faceVaryingLinear: option, uvs: regionUVs(quads, 4, false), holes: [0] });
    addCase(`octahedron_loop_islands_${option}`, octahedron(), { scheme: 'Loop', faceVaryingLinear: option, uvs: islandUVs(octahedron()), edges: [[0, 2, 1.5], [2, 4, 0.5]] });
    addCase(`fan_smooth_triangles_${option}`, fan(), { triangleRule: 'Smooth', faceVaryingLinear: option, uvs: smoothUVs(fan()), edges: [[0, 2, 0.6]] });
}

addCase('cube_chaikin', cube(), { creaseMethod: 'Chaikin', levels: 3, edges: [[0, 1, 2.5], [1, 2, 0.8], [1, 5, 1.6], [4, 5, 3.2], [5, 6, 1.1], [6, 7, 0.3], [2, 3, 1.9]], corners: [[2, 2.2]] });
addCase('cube_holes', cube(), { holes: [1] });
addCase('tower_smooth_triangles', { points: [[-1, -1, 0], [1, -1, 0], [1, 1, 0], [-1, 1, 0], [-1, -1, 1.5], [1, -1, 1.5], [1, 1, 1.5], [-1, 1, 1.5], [0, 0, 2.5]], faces: [[0, 1, 5, 4], [1, 2, 6, 5], [2, 3, 7, 6], [3, 0, 4, 7], [4, 5, 8], [5, 6, 8], [6, 7, 8], [7, 4, 8]] }, { triangleRule: 'Smooth', levels: 3, edges: [[4, 5, 0.6]] });
addCase('book', book(false), { uvs: islandUVs(book(false)) });
addCase('cube_bilinear_islands', cube(), { scheme: 'Bilinear', uvs: islandUVs(cube()), holes: [2] });

fs.writeFileSync(output, JSON.stringify({ opensubdiv: '3.6.1', cases }));
console.log(`${cases.length} cases`);
