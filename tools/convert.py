#!/usr/bin/env python3
"""Converts Celeste 64 assets to the Dreamcast port's format (derived from the 3DS one).

Usage: python3 -P tools/convert.py <Content folder> <cd_root folder> [map]

Textures are written as .dt (KallistiOS pvrtex): twiddled, VQ-compressed for the large ones and
mipmapped for the square level textures.

Replicates what Celeste64/Source/Data/Map.cs does (with Sledge.Formats.Map 1.2.x):
  - parses the TrenchBroom .map (standard Quake format),
  - builds each brush's polygons by clipping planes,
  - computes UVs the same way as Map.CalculateRotatedUV/CalculateUV,
  - scales by 0.2 (baseTransform),
and also groups everything into chunks to cull what isn't visible on the 3DS.
"""
import hashlib
import io
import json
import math
import os
import random
import re
import struct
import subprocess
import sys
from collections import defaultdict

from PIL import Image

SCALE = 0.2               # Map.baseTransform
CHUNK = 100.0             # chunk size in world units (already scaled)
PVRTEX = os.environ.get('PVRTEX', '/opt/toolchains/dc/kos/utils/pvrtex/pvrtex')
TEX_EXT = '.dt'
VQ_MIN = 64               # minimum side length for VQ compression (small ones gain nothing)
SKY_FACE = 256            # side length of each skybox face on the 3DS
LEVEL_MAGIC = b'C64L'
LEVEL_VERSION = 10        # 10: parts are lists of triangle strips

# classes whose brushes are drawn (Map.cs: static brushes, decorations and IsSolidGeometry actors)
GEOMETRY_CLASSES = {
    'worldspawn', 'func_group', 'Decoration', 'FloatingDecoration',
}

# solids that move or disappear (Map.cs: IsSolidGeometry): each one is an actor with its own local mesh and collision
DYNAMIC_CLASSES = {
    'FallingBlock': 1, 'FloatyBlock': 2, 'MovingBlock': 3, 'TrafficBlock': 4, 'GateBlock': 5,
    'BreakBlock': 6, 'CassetteBlock': 7, 'DoubleDashPuzzleBlock': 8,
}


def skip_texture(name):
    return name.startswith('__') or name in ('TB_empty', 'invisible')


# ---------------------------------------------------------------- vectors
def sub(a, b): return (a[0] - b[0], a[1] - b[1], a[2] - b[2])
def add(a, b): return (a[0] + b[0], a[1] + b[1], a[2] + b[2])
def mul(a, s): return (a[0] * s, a[1] * s, a[2] * s)
def dot(a, b): return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]
def cross(a, b): return (a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0])


def norm(a):
    l = math.sqrt(dot(a, a))
    return (a[0] / l, a[1] / l, a[2] / l)


def rotate(v, axis, ang):
    """Same as Vector3.Transform(v, Matrix.CreateFromAxisAngle(axis, ang))."""
    c, s = math.cos(ang), math.sin(ang)
    return add(add(mul(v, c), mul(cross(axis, v), s)), mul(axis, dot(axis, v) * (1 - c)))


# ---------------------------------------------------------------- .map parsing
FACE_RE = re.compile(r'^\(\s*([^)]+)\)\s*\(\s*([^)]+)\)\s*\(\s*([^)]+)\)\s+(\S+)\s+(.+)$')
KV_RE = re.compile(r'^"([^"]*)"\s+"([^"]*)"$')


def parse_map(path):
    entities, stack = [], []
    for raw in open(path, encoding='utf-8-sig'):
        line = raw.strip()
        if not line or line.startswith('//'):
            continue
        if line == '{':
            if not stack:
                ent = {'props': {}, 'brushes': []}
                entities.append(ent)
                stack.append(ent)
            else:
                brush = []
                stack[-1]['brushes'].append(brush)
                stack.append(brush)
        elif line == '}':
            stack.pop()
        elif isinstance(stack[-1], dict):
            m = KV_RE.match(line)
            if m:
                stack[-1]['props'][m.group(1)] = m.group(2)
        else:
            m = FACE_RE.match(line)
            if not m:
                raise ValueError(f'Invalid face: {line}')
            pts = [tuple(float(x) for x in m.group(i).split()) for i in (1, 2, 3)]
            nums = [float(x) for x in m.group(5).split()]
            a, b, c = pts
            # Sledge: Plane.CreateFromVertices(c, b, a) -> outward-facing normal
            n = norm(cross(sub(b, c), sub(a, c)))
            stack[-1].append({
                'n': n, 'd': dot(n, c), 'tex': m.group(4),
                'xshift': nums[0], 'yshift': nums[1], 'rot': nums[2],
                'xscale': nums[3], 'yscale': nums[4],
            })
    return entities


# ---------------------------------------------------------------- brush geometry
def face_polygon(face, brush):
    """Convex polygon of a face: a huge square on its plane, clipped by all the others."""
    n, d = face['n'], face['d']
    ref = (0.0, 0.0, 1.0) if abs(n[2]) < 0.9 else (1.0, 0.0, 0.0)
    u = norm(cross(ref, n))
    v = cross(n, u)                     # u x v = n -> the square is CCW seen from outside
    c = mul(n, d)
    R = 1e6
    poly = [add(c, add(mul(u, sx * R), mul(v, sy * R))) for sx, sy in ((-1, -1), (1, -1), (1, 1), (-1, 1))]
    for other in brush:
        if other is face:
            continue
        on, od = other['n'], other['d']
        if dot(on, n) > 0.99999 and abs(od - d) < 1e-3:
            continue  # duplicate plane
        out = []
        for i in range(len(poly)):
            p, q = poly[i], poly[(i + 1) % len(poly)]
            dp, dq = dot(on, p) - od, dot(on, q) - od
            if dp <= 1e-4:
                out.append(p)
            if (dp <= 1e-4) != (dq <= 1e-4):
                t = dp / (dp - dq)
                out.append(add(p, mul(sub(q, p), t)))
        poly = out
        if len(poly) < 3:
            return None
    # remove repeated vertices
    clean = []
    for p in poly:
        if not clean or dot(sub(p, clean[-1]), sub(p, clean[-1])) > 1e-6:
            clean.append(p)
    if len(clean) > 1 and dot(sub(clean[0], clean[-1]), sub(clean[0], clean[-1])) <= 1e-6:
        clean.pop()
    return clean if len(clean) >= 3 else None


def uv_axes(face):
    """Sledge (idTech2) + Map.CalculateRotatedUV."""
    n = face['n']
    an = tuple(abs(x) for x in n)
    if an[2] >= an[0] and an[2] >= an[1]:
        closest = 'z'
    elif an[0] >= an[1]:
        closest = 'x'
    else:
        closest = 'y'
    uaxis = (0.0, 1.0, 0.0) if closest == 'x' else (1.0, 0.0, 0.0)
    vaxis = (0.0, -1.0, 0.0) if closest == 'z' else (0.0, 0.0, -1.0)
    uaxis = mul(uaxis, 1.0 / face['xscale'])
    vaxis = mul(vaxis, 1.0 / face['yscale'])
    if an[0] > an[1] and an[0] > an[2]:
        rot_axis = (1.0, 0.0, 0.0)
    elif an[1] > an[2]:
        rot_axis = (0.0, 1.0, 0.0)
    else:
        rot_axis = (0.0, 0.0, 1.0)
    ang = math.radians(face['rot'])
    return rotate(uaxis, rot_axis, ang), rotate(vaxis, rot_axis, ang)


# ---------------------------------------------------------------- textures
def find_textures(content):
    found = {}
    root = os.path.join(content, 'Textures')
    for d, _, files in os.walk(root):
        for f in files:
            if f.lower().endswith('.png'):
                key = os.path.relpath(os.path.join(d, f[:-4]), root).replace(os.sep, '/').lower()
                found[key] = os.path.join(d, f)
    return found


def pot(x):
    p = 8
    while p < x and p < 1024:
        p *= 2
    return p


def alpha_format(img):
    lo, hi = img.getchannel('A').getextrema()
    if lo == 255:
        return 'rgb565'
    hist = img.getchannel('A').histogram()
    partial = sum(hist[1:255])
    return 'rgba4' if partial else 'rgba5551'


PVR_FORMATS = {'rgb565': 'RGB565', 'rgba5551': 'ARGB1555', 'rgba4': 'ARGB4444'}


def premultiply(img):
    """RGB * A: the game blends like Foster (ONE, 1 - SRC_ALPHA), so transparent areas must be black."""
    from PIL import ImageChops
    r, g, b, a = img.convert('RGBA').split()
    return Image.merge('RGBA', (ImageChops.multiply(r, a), ImageChops.multiply(g, a), ImageChops.multiply(b, a), a))


def write_t3x(img, out_path, work_dir, mipmaps=True, premul=True):
    """Writes the texture for the PVR (.dt). The function name comes from the 3DS port."""
    if out_path.endswith('.t3x'):
        out_path = out_path[:-4] + TEX_EXT
    os.makedirs(os.path.dirname(out_path), exist_ok=True)
    os.makedirs(work_dir, exist_ok=True)
    w, h = img.size
    pw, ph = pot(w), pot(h)
    if (pw, ph) != (w, h):
        img = img.resize((pw, ph), Image.BOX)
    fmt = alpha_format(img)
    if premul and fmt != 'rgb565':
        img = premultiply(img)
    # C64_KEEP_TEX=1: reuse .dt files that already exist (faster when only the geometry changed)
    if os.environ.get('C64_KEEP_TEX') and os.path.exists(out_path):
        return fmt
    tmp = os.path.join(work_dir, os.path.basename(out_path) + '.png')
    img.save(tmp)
    cmd = [PVRTEX, '-i', tmp, '-o', out_path, '-f', PVR_FORMATS[fmt]]
    square = pw == ph
    # mipmaps: the PVR only supports them on square textures
    if mipmaps and square and pw >= 16:
        cmd += ['-m']
    # VQ: 1/8 the size (plus the 2 KB codebook)
    if square and pw >= VQ_MIN:
        cmd += ['-c']
    if fmt == 'rgba4':
        cmd += ['-d']   # dither for the 4-bit alpha
    subprocess.run(cmd, check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    return fmt


def convert_texture(src, out_path, work_dir):
    img = Image.open(src).convert('RGBA')
    w, h = img.size
    pw, ph = pot(w), pot(h)
    if (pw, ph) != (w, h):
        img = img.resize((pw, ph), Image.NEAREST)
    fmt = write_t3x(img, out_path, work_dir)
    return (w, h), (pw, ph), fmt


def convert_skybox(src, out_dir, name, work_dir):
    """Cuts the skybox into 6 faces (Skybox.cs: blocks of width/4)."""
    img = Image.open(src).convert('RGBA')
    block = img.width // 4
    faces = {'u': (0, 0), 'd': (0, 2), 'n': (0, 1), 'e': (1, 1), 's': (2, 1), 'w': (3, 1)}
    for key, (bx, by) in faces.items():
        face = img.crop((bx * block, by * block, (bx + 1) * block, (by + 1) * block))
        face = face.resize((SKY_FACE, SKY_FACE), Image.BOX)
        write_t3x(face, os.path.join(out_dir, f'{name}_{key}' + TEX_EXT), work_dir, mipmaps=False, premul=False)


# ---------------------------------------------------------------- matrices (column vector: M @ v)
def mat_mul(a, b):
    return [[sum(a[i][k] * b[k][j] for k in range(4)) for j in range(4)] for i in range(4)]


def mat_identity():
    return [[1.0 if i == j else 0.0 for j in range(4)] for i in range(4)]


def mat_translate(x, y, z):
    m = mat_identity()
    m[0][3], m[1][3], m[2][3] = x, y, z
    return m


def mat_scale(x, y=None, z=None):
    y = x if y is None else y
    z = x if z is None else z
    m = mat_identity()
    m[0][0], m[1][1], m[2][2] = x, y, z
    return m


def mat_rot(axis, ang):
    """Standard rotation (same direction as System.Numerics Matrix.CreateRotationX/Y/Z)."""
    c, s = math.cos(ang), math.sin(ang)
    m = mat_identity()
    i, j = {'x': (1, 2), 'y': (2, 0), 'z': (0, 1)}[axis]
    m[i][i], m[i][j], m[j][i], m[j][j] = c, -s, s, c
    return m


def mat_quat(q):
    x, y, z, w = q
    return [
        [1 - 2 * (y * y + z * z), 2 * (x * y - z * w), 2 * (x * z + y * w), 0],
        [2 * (x * y + z * w), 1 - 2 * (x * x + z * z), 2 * (y * z - x * w), 0],
        [2 * (x * z - y * w), 2 * (y * z + x * w), 1 - 2 * (x * x + y * y), 0],
        [0, 0, 0, 1],
    ]


def xform_point(m, p):
    return tuple(m[i][0] * p[0] + m[i][1] * p[1] + m[i][2] * p[2] + m[i][3] for i in range(3))


def normal_matrix(m):
    """Inverse transpose of the 3x3 part (for normals)."""
    a = [row[:3] for row in m[:3]]
    cof = [[(a[(i + 1) % 3][(j + 1) % 3] * a[(i + 2) % 3][(j + 2) % 3] -
             a[(i + 1) % 3][(j + 2) % 3] * a[(i + 2) % 3][(j + 1) % 3]) for j in range(3)] for i in range(3)]
    return cof   # proportional to the inverse transpose; normalized later


def xform_normal(nm, n):
    r = tuple(nm[i][0] * n[0] + nm[i][1] * n[1] + nm[i][2] * n[2] for i in range(3))
    l = math.sqrt(dot(r, r)) or 1.0
    return (r[0] / l, r[1] / l, r[2] / l)


# ---------------------------------------------------------------- glTF (.glb)
COMPONENTS = {5120: 'b', 5121: 'B', 5122: 'h', 5123: 'H', 5125: 'I', 5126: 'f'}
TYPE_SIZES = {'SCALAR': 1, 'VEC2': 2, 'VEC3': 3, 'VEC4': 4, 'MAT4': 16}


def read_accessor(j, binary, idx):
    acc = j['accessors'][idx]
    view = j['bufferViews'][acc['bufferView']]
    fmt = COMPONENTS[acc['componentType']]
    n = TYPE_SIZES[acc['type']]
    size = struct.calcsize(fmt)
    stride = view.get('byteStride', size * n)
    base = view.get('byteOffset', 0) + acc.get('byteOffset', 0)
    out = []
    for i in range(acc['count']):
        vals = struct.unpack_from(f'<{n}{fmt}', binary, base + i * stride)
        out.append(vals if n > 1 else vals[0])
    return out


def load_glb(path):
    """Primitives in model space (nodes already applied): [(pos, nrm, uv, idx, image)]."""
    b = open(path, 'rb').read()
    jlen = struct.unpack_from('<I', b, 12)[0]
    j = json.loads(b[20:20 + jlen])
    boff = 20 + jlen
    binary = b[boff + 8: boff + 8 + struct.unpack_from('<I', b, boff)[0]]

    images = []
    for img in j.get('images', []):
        view = j['bufferViews'][img['bufferView']]
        o = view.get('byteOffset', 0)
        images.append(binary[o:o + view['byteLength']])

    def material_image(mi):
        if mi is None:
            return None
        mat = j['materials'][mi]
        tex = mat.get('pbrMetallicRoughness', {}).get('baseColorTexture')
        if tex is None:
            return None
        return images[j['textures'][tex['index']]['source']]

    def local(node):
        if 'matrix' in node:
            m = node['matrix']
            return [[m[c * 4 + r] for c in range(4)] for r in range(4)]
        t = node.get('translation', [0, 0, 0])
        q = node.get('rotation', [0, 0, 0, 1])
        s = node.get('scale', [1, 1, 1])
        return mat_mul(mat_mul(mat_translate(*t), mat_quat(q)), mat_scale(*s))

    prims = []

    def walk(ni, parent):
        node = j['nodes'][ni]
        world = mat_mul(parent, local(node))
        if 'mesh' in node:
            if 'skin' in node:
                raise ValueError(f'{path}: skinned meshes are not supported yet')
            nm = normal_matrix(world)
            for p in j['meshes'][node['mesh']]['primitives']:
                a = p['attributes']
                pos = [xform_point(world, v) for v in read_accessor(j, binary, a['POSITION'])]
                nrm = [xform_normal(nm, v) for v in read_accessor(j, binary, a['NORMAL'])]
                uv = read_accessor(j, binary, a['TEXCOORD_0'])
                idx = read_accessor(j, binary, p['indices'])
                prims.append((pos, nrm, uv, idx, material_image(p.get('material'))))
        for c in node.get('children', []):
            walk(c, world)

    scene = j['scenes'][j.get('scene', 0)]
    for ni in scene['nodes']:
        walk(ni, mat_identity())
    return prims


def load_glb_with_materials(j, binary):
    """Primitives with nodes applied, plus the material index: [(pos, nrm, uv, idx, material)]."""
    def local(node):
        if 'matrix' in node:
            m = node['matrix']
            return [[m[c * 4 + r] for c in range(4)] for r in range(4)]
        t = node.get('translation', [0, 0, 0])
        q = node.get('rotation', [0, 0, 0, 1])
        s_ = node.get('scale', [1, 1, 1])
        return mat_mul(mat_mul(mat_translate(*t), mat_quat(q)), mat_scale(*s_))

    prims = []

    def walk(ni, parent):
        node = j['nodes'][ni]
        world = mat_mul(parent, local(node))
        if 'mesh' in node:
            nm = normal_matrix(world)
            for p in j['meshes'][node['mesh']]['primitives']:
                a = p['attributes']
                pos = [xform_point(world, v) for v in read_accessor(j, binary, a['POSITION'])]
                nrm = [xform_normal(nm, v) for v in read_accessor(j, binary, a['NORMAL'])]
                uv = read_accessor(j, binary, a['TEXCOORD_0'])
                idx = read_accessor(j, binary, p['indices'])
                prims.append((pos, nrm, uv, idx, p.get('material', 0)))
        for ch in node.get('children', []):
            walk(ch, world)

    for ni in j['scenes'][j.get('scene', 0)]['nodes']:
        walk(ni, mat_identity())
    return prims


# ---------------------------------------------------------------- rays against brushes
def ray_hits_brush(o, d, maxdist, brush):
    tmin, tmax = 0.0, maxdist
    for f in brush:
        denom = dot(f['n'], d)
        dist = dot(f['n'], o) - f['d']
        if abs(denom) < 1e-9:
            if dist > 0:
                return False
            continue
        t = -dist / denom
        if denom < 0:
            tmin = max(tmin, t)
        else:
            tmax = min(tmax, t)
        if tmin > tmax:
            return False
    return True


def solid_raycast(solids, origin, direction, dist):
    """Approximate World.SolidRayCast: ray (in world units) against the solid brushes."""
    o = mul(origin, 1.0 / SCALE)
    return any(ray_hits_brush(o, direction, dist / SCALE, b) for b in solids)


def brush_bounds(brush):
    pts = []
    for face in brush:
        poly = face_polygon(face, brush)
        if poly:
            pts.extend(poly)
    lo = tuple(min(p[i] for p in pts) * SCALE for i in range(3))
    hi = tuple(max(p[i] for p in pts) * SCALE for i in range(3))
    return lo, hi


# ---------------------------------------------------------------- level
class TextureBank:
    """Assigns texture indices and converts textures to .dt the first time they are used."""

    def __init__(self, content_textures, romfs, work_dir):
        self.files = content_textures
        self.romfs, self.work = romfs, work_dir
        self.index, self.sizes = {}, {}

    def by_name(self, name):
        name = name.lower()
        if name not in self.files:
            return None
        return self._add(name, self.files[name])

    def by_bytes(self, data):
        key = 'm_' + hashlib.sha1(data).hexdigest()[:12]
        return self._add(key, io.BytesIO(data))

    def _add(self, key, src):
        if key not in self.index:
            orig, _, _ = convert_texture(src, os.path.join(self.romfs, 'tex', key + TEX_EXT), self.work)
            self.index[key] = len(self.index)
            self.sizes[key] = orig
        return key


DETAIL_GROUP = 0x8000   # spikes and props: separate chunks the 3DS stops drawing beyond a certain distance


def stripify(idx):
    """Turns a triangle list into triangle strips with the same winding.

    Returns a list of u16 words: for each strip its vertex count n followed by its n indices.
    In a strip v0 v1 v2 v3 ..., triangle i is (v_i, v_i+1, v_i+2) for even i and (v_i+1, v_i, v_i+2)
    for odd i (the PVR flips odd triangles itself when culling)."""
    tris = [tuple(idx[i:i + 3]) for i in range(0, len(idx) - 2, 3)]
    tris = [t for t in tris if t[0] != t[1] and t[1] != t[2] and t[0] != t[2]]
    # directed edge (a, b) -> triangles that contain it, with their third vertex
    edges = defaultdict(list)
    for ti, (a, b, c) in enumerate(tris):
        edges[(a, b)].append((ti, c))
        edges[(b, c)].append((ti, a))
        edges[(c, a)].append((ti, b))
    used = [False] * len(tris)

    def next_tri(p, q, odd):
        # even position: needs a triangle with edge p->q; odd: q->p (third vertex continues the strip)
        for ti, r in edges[(q, p) if odd else (p, q)]:
            if not used[ti]:
                return ti, r
        return None

    def grow(start, rot):
        a, b, c = tris[start]
        v = [(a, b, c), (b, c, a), (c, a, b)][rot]
        strip, taken = list(v), [start]
        used[start] = True
        while True:
            # the next triangle has index len(strip) - 2 in the strip
            n = next_tri(strip[-2], strip[-1], (len(strip) - 2) % 2 == 1)
            if n is None:
                break
            used[n[0]] = True
            taken.append(n[0])
            strip.append(n[1])
        return strip, taken

    # neighbours not yet used: start from the triangles with the fewest (fewer orphans)
    def free_neighbours(ti):
        a, b, c = tris[ti]
        n = 0
        for e in ((b, a), (c, b), (a, c)):
            n += sum(1 for tj, _ in edges[e] if not used[tj])
        return n

    out = []
    order = sorted(range(len(tris)), key=free_neighbours)
    for ti in order:
        if used[ti]:
            continue
        best_rot, best_len = 0, -1
        for rot in range(3):
            strip, taken = grow(ti, rot)
            for tj in taken:
                used[tj] = False
            if len(strip) > best_len:
                best_rot, best_len = rot, len(strip)
        strip, _ = grow(ti, best_rot)   # take the longest one for good
        out.append(strip)
    words = []
    for st in out:
        words.append(len(st))
        words += st
    return words


def zigzag(n):
    """Triangulates a convex polygon 0..n-1 in zigzag order (0, 1, n-1, 2, n-2, ...) instead of a fan:
    same triangles' winding, but they chain into a single triangle strip."""
    order, lo, hi = [0, 1], 2, n - 1
    take_hi = True
    while len(order) < n:
        if take_hi:
            order.append(hi)
            hi -= 1
        else:
            order.append(lo)
            lo += 1
        take_hi = not take_hi
    tris = []
    for i in range(n - 2):
        a, b, c = order[i], order[i + 1], order[i + 2]
        tris += (a, b, c) if i % 2 == 0 else (b, a, c)
    return tris


def iter_strips(words):
    i = 0
    while i < len(words):
        n = words[i]
        yield words[i + 1:i + 1 + n]
        i += 1 + n


def chunk_key(center, group=0):
    # group 0 = static level geometry; 1..N = FloatingDecoration groups that bob up and down
    return (group,) + tuple(int(math.floor(c / CHUNK)) for c in center)


def convert_level(content, romfs, map_name, work_dir, bank):
    path = os.path.join(content, 'Maps', map_name + '.map')
    entities = parse_map(path)
    world = entities[0]['props']
    textures = bank.files

    spawn, spawn_angle = (0.0, 0.0, 0.0), 0.0
    checkpoints = []   # (pos, angle), with "Start" first
    brushes, solids, props, spikes = [], [], [], []
    collision_groups = []          # each group = one Solid in the original (static brush or solid actor)
    volumes = []                   # (type, min, max, extra): 0 death, 1 spikes (extra = direction), 2 fixed camera (extra = point), 3 prop pushout (extra = radius, height)
    # Map.FindTargetEntity ignores empty names (some strawberries have targetname "")
    targets = {e['props']['targetname']: e for e in entities if e['props'].get('targetname')}
    floating, strawberries, dynamic, objects, cars = [], [], [], [], []
    raw_collision = []   # (local triangles, actor): collision that comes from models (IntroCar)
    group_names = {e['props'].get('_tb_id'): e['props'].get('_tb_name', '') for e in entities
                   if e['props'].get('classname') == 'func_group'}
    for ent in entities:
        pr = ent['props']
        cls = pr.get('classname', '')
        if cls == 'PlayerSpawn':
            pos = tuple(float(x) * SCALE for x in pr['origin'].split())
            ang = float(pr.get('angle', 0))
            if pr.get('name', 'Start') == 'Start':
                spawn, spawn_angle = pos, ang
                checkpoints.insert(0, (pos, ang))
            else:
                checkpoints.append((pos, ang))
        elif cls == 'StaticProp':
            props.append(pr)
        elif cls == 'SpikeBlock' and ent['brushes']:
            spikes.append(ent['brushes'][0])
        elif cls == 'DeathBlock' and ent['brushes']:
            volumes.append((0, *brush_bounds(ent['brushes'][0]), (0.0, 0.0, 0.0), -1))
        elif cls == 'FixedCamera' and ent['brushes']:
            tgt = targets.get(pr.get('target', ''))
            point = tuple(float(x) * SCALE for x in tgt['props'].get('origin', '0 0 0').split()) if tgt else (0.0, 0.0, 0.0)
            volumes.append((2, *brush_bounds(ent['brushes'][0]), point, -1))
        elif cls == 'FloatingDecoration':
            floating.append(ent)
        elif cls == 'Strawberry':
            strawberries.append(pr)
        elif cls == 'IntroCar':
            cars.append(pr)
        elif cls == 'EndingArea' and ent['brushes']:
            volumes.append((4, *brush_bounds(ent['brushes'][0]), (0.0, 0.0, 0.0), -1))
        elif cls in ('Spring', 'Refill', 'Feather', 'Granny', 'Theo', 'Badeline', 'SignPost', 'Cassette', 'Coin'):
            objects.append(pr)
        elif cls in DYNAMIC_CLASSES and ent['brushes']:
            dynamic.append(ent)
            solids.extend(ent['brushes'])
        if cls in GEOMETRY_CLASSES:
            brushes.extend(ent['brushes'])
            if cls not in ('Decoration', 'FloatingDecoration'):
                solids.extend(ent['brushes'])
                collision_groups.extend(([b], -1, (0.0, 0.0, 0.0)) for b in ent['brushes'])

    # Map.cs: FloatingDecorations are shuffled and split into groups of count/4
    brush_group = {}
    random.Random(64).shuffle(floating)
    per_group = max(1, len(floating) // 4)
    num_float_groups = 0
    for start in range(0, len(floating), per_group):
        num_float_groups += 1
        for ent in floating[start:start + per_group]:
            for b in ent['brushes']:
                brush_group[id(b)] = num_float_groups

    # chunks[key][texture] = [(vertices, indices)], vertex = (pos, (u, t), normal)
    chunks = defaultdict(lambda: defaultdict(list))
    missing = set()
    stats = defaultdict(int)

    # ---- brushes
    for brush in brushes:
        polys = []
        for face in brush:
            if skip_texture(face['tex']):
                continue
            poly = face_polygon(face, brush)
            if poly:
                polys.append((face, poly))
        if not polys:
            continue
        pts = [p for _, poly in polys for p in poly]
        center = mul(add(tuple(map(min, zip(*pts))), tuple(map(max, zip(*pts)))), 0.5 * SCALE)
        key = chunk_key(center, brush_group.get(id(brush), 0))
        for face, poly in polys:
            tex = bank.by_name(face['tex'])
            if tex is None:
                missing.add(face['tex'])
                continue
            w, h = bank.sizes[tex]
            ru, rv = uv_axes(face)
            out = []
            for p in poly:
                u = (dot(p, ru) + face['xshift']) / w
                v = (dot(p, rv) + face['yshift']) / h
                out.append((mul(p, SCALE), (u, 1.0 - v), face['n']))
            chunks[key][tex].append((out, zigzag(len(out))))
            stats['brush faces'] += 1

    # ---- dynamic solids: mesh relative to the center (Map.GenerateSolid: Position = center of the bounds)
    dynamic_info = []
    for k, ent in enumerate(dynamic):
        pr = ent['props']
        pts = []
        for brush in ent['brushes']:
            for face in brush:
                poly = face_polygon(face, brush)
                if poly:
                    pts.extend(mul(p, SCALE) for p in poly)
        lo = tuple(min(p[i] for p in pts) for i in range(3))
        hi = tuple(max(p[i] for p in pts) for i in range(3))
        center = mul(add(lo, hi), 0.5)
        key = (0x10000 + k, 0, 0, 0)
        for brush in ent['brushes']:
            for face in brush:
                if skip_texture(face['tex']):
                    continue
                poly = face_polygon(face, brush)
                if not poly:
                    continue
                tex = bank.by_name(face['tex'])
                if tex is None:
                    missing.add(face['tex'])
                    continue
                w, h = bank.sizes[tex]
                ru, rv = uv_axes(face)
                out = []
                for p in poly:
                    u = (dot(p, ru) + face['xshift']) / w
                    v = (dot(p, rv) + face['yshift']) / h
                    out.append((sub(mul(p, SCALE), center), (u, 1.0 - v), face['n']))
                chunks[key][tex].append((out, zigzag(len(out))))
        collision_groups.append((ent['brushes'], k, center))
        tgt = targets.get(pr.get('target', ''))
        end = tuple(float(x) * SCALE for x in tgt['props'].get('origin', '0 0 0').split()) if tgt else center
        flags = 0
        if int(float(pr.get('slow', 0))) > 0: flags |= 1
        if int(float(pr.get('secret', 0))) != 0: flags |= 2
        if int(float(pr.get('bounces', 0))) != 0: flags |= 4
        if int(float(pr.get('transparent', 0))) != 0: flags |= 8
        if int(float(pr.get('startOn', 1))) != 0: flags |= 16
        group = group_names.get(pr.get('_tb_group'), '')
        dynamic_info.append((DYNAMIC_CLASSES[pr['classname']], center, end, flags, group))
        stats['dynamic solids'] += 1

    # ---- models placed in the world
    model_cache = {}

    def model(name):
        if name not in model_cache:
            model_cache[name] = load_glb(os.path.join(content, 'Models', name + '.glb'))
        return model_cache[name]

    def place(prims, matrix, key, drop_bottom=False):
        nm = normal_matrix(matrix)
        for pos, nrm, uv, idx, image in prims:
            if image is None:
                continue
            tex = bank.by_bytes(image)
            idx = list(idx)
            if drop_bottom:
                # the spike's bottom face sits against the wall: it is never visible
                keep = []
                for i in range(0, len(idx), 3):
                    a, b, c_ = (pos[k] for k in idx[i:i + 3])
                    if norm(cross(sub(b, a), sub(c_, a)))[2] > -0.9:
                        keep += idx[i:i + 3]
                idx = keep
            used = sorted(set(idx))
            remap = {k: i for i, k in enumerate(used)}
            wp = [xform_point(matrix, pos[k]) for k in used]
            wn = [xform_normal(nm, nrm[k]) for k in used]
            vs = [(wp[i], (uv[k][0], 1.0 - uv[k][1]), wn[i]) for i, k in enumerate(used)]
            chunks[key][tex].append((vs, [remap[k] for k in idx]))

    # StaticProp: v * Node * RotX(90°) * Scale(0.2) * RotZ(angle) * Translation
    for pr in props:
        name = os.path.splitext(os.path.basename(pr.get('model', '')))[0]
        if not os.path.exists(os.path.join(content, 'Models', name + '.glb')):
            missing.add(name + '.glb')
            continue
        pos = tuple(float(x) * SCALE for x in pr.get('origin', '0 0 0').split())
        ang = math.radians(float(pr.get('angle', 0)))
        # StaticProp: IHavePushout with the entity's radius and height (default 6 and 10)
        volumes.append((3, pos, pos, (float(pr.get('radius', 6)), float(pr.get('height', 10)), 0.0), -1))
        m = mat_mul(mat_translate(*pos), mat_mul(mat_rot('z', ang), mat_mul(mat_scale(SCALE), mat_rot('x', math.pi / 2))))
        place(model(name), m, chunk_key(pos, DETAIL_GROUP))
        stats['props'] += 1

    # SpikeBlock (SpikeBlock.Added): grid of "spike" models over the block face
    step = 6.4
    for brush in spikes:
        lo, hi = brush_bounds(brush)
        center = mul(add(lo, hi), 0.5)
        size = sub(hi, lo)
        if size[2] < size[0] and size[2] < size[1]:
            fwd, horiz, vert, rot = (0, 0, 1), (1, 0, 0), (0, 1, 0), mat_identity()
        elif size[0] < size[1]:
            fwd, horiz, vert, rot = (-1, 0, 0), (0, 0, 1), (0, 1, 0), mat_rot('y', -math.pi / 2)
        else:
            fwd, horiz, vert, rot = (0, -1, 0), (1, 0, 0), (0, 0, 1), mat_rot('x', math.pi / 2)
        if solid_raycast(solids, center, fwd, 10):
            fwd = mul(fwd, -1)
            rot = mat_rot('y', math.pi / 2) if fwd[0] != 0 else mat_rot('x', -math.pi / 2)
        width = math.sqrt(dot(tuple(a * b for a, b in zip(horiz, size)), tuple(a * b for a, b in zip(horiz, size))))
        height = math.sqrt(dot(tuple(a * b for a, b in zip(vert, size)), tuple(a * b for a, b in zip(vert, size))))
        cols = max(1, round(width / step))
        rows = max(1, round(height / step))
        # Attacher.Added: ray from the block edge toward the wall; if it hits a dynamic solid, it moves with it
        attach = -1
        normal = mul(fwd, -1)
        origin = sub(center, mul(tuple(a * b for a, b in zip(size, fwd)), 0.5))
        for k, ent in enumerate(dynamic):
            if solid_raycast(ent['brushes'], sub(origin, normal), normal, 5):
                attach = k
                break
        volumes.append((1, lo, hi, fwd, attach))
        # one chunk per direction (0x8001..0x8006 = +x,-x,+y,-y,+z,-z): the 3DS culls spikes
        # pointing away from the camera (they are behind their own wall)
        dircode = [(1, 0, 0), (-1, 0, 0), (0, 1, 0), (0, -1, 0), (0, 0, 1), (0, 0, -1)].index(tuple(int(v) for v in fwd))
        key = chunk_key(center, DETAIL_GROUP + 1 + dircode) if attach < 0 else (0x10000 + attach, 0, 0, 0)
        shift = (0.0, 0.0, 0.0) if attach < 0 else dynamic_info[attach][1]
        for x in range(cols):
            for y in range(rows):
                off = add(add(mul(horiz, (x + 0.5) * step - width / 2), mul(vert, (y + 0.5) * step - height / 2)),
                          mul(fwd, -step / 2))
                t = sub(add(center, off), shift)
                m = mat_mul(mat_translate(*t), mat_mul(rot, mat_scale(2.5)))
                place(model('spike'), m, key, drop_bottom=True)
                stats['spikes'] += 1

    # ---- IntroCar: car body that sinks (dynamic solid), fixed wheels and car_collider collision
    for pr in cars:
        k = len(dynamic_info)
        pos = tuple(float(x) * SCALE for x in pr.get('origin', '0 0 0').split())
        pos = (pos[0], pos[1], pos[2] - 1.3)   # IntroCar.Added: Position += -UnitZ * 1.3
        sc = float(pr.get('scale', 6))
        ang = math.radians(float(pr.get('angle', 0)))
        local = mat_mul(mat_rot('z', ang), mat_mul(mat_scale(sc), mat_rot('x', math.pi / 2)))
        place(model('car_top'), local, (0x10000 + k, 0, 0, 0))
        place(model('car_wheels'), mat_mul(mat_translate(*pos), local), chunk_key(pos))
        tris = []
        for cpos, _, _, cidx, _ in model('car_collider'):
            w = [xform_point(local, v) for v in cpos]
            for i in range(0, len(cidx), 3):
                tris.append((w[cidx[i]], w[cidx[i + 1]], w[cidx[i + 2]]))
        raw_collision.append((tris, k))
        dynamic_info.append((9, pos, pos, 8, ''))   # flag 8 = Transparent (ignored by the camera)
        stats['cars'] += 1

    # ---- vertices and indices per chunk
    verts, indices, chunk_recs, part_recs = bytearray(), [], [], []
    nverts = tris_total = strips_total = 0
    for key in sorted(chunks):
        vstart, pstart = nverts, len(part_recs)
        lo, hi = [1e30] * 3, [-1e30] * 3
        local = 0
        for tex, entries in sorted(chunks[key].items(), key=lambda kv: bank.index[kv[0]]):
            istart = len(indices)
            part_tris = []
            for vs, idx in entries:
                base = local
                for p, (u, t), n in vs:
                    for i in range(3):
                        lo[i] = min(lo[i], p[i])
                        hi[i] = max(hi[i], p[i])
                    nb = [max(-127, min(127, round(c * 127))) for c in n]
                    verts += struct.pack('<5f4b', p[0], p[1], p[2], u, t, nb[0], nb[1], nb[2], 0)
                    local += 1
                part_tris += [base + k for k in idx]
                tris_total += len(idx) // 3
            words = stripify(part_tris)
            strips_total += sum(1 for _ in iter_strips(words))
            indices += words
            part_recs.append((bank.index[tex], istart, len(indices) - istart))
        if local > 65535:
            raise ValueError(f'Chunk {key} has {local} vertices: lower CHUNK')
        nverts += local
        chunk_recs.append((lo, hi, vstart, local, pstart, len(part_recs) - pstart, key[0]))

    if len(indices) % 2:
        indices.append(0)   # align to 4 bytes

    out = bytearray()
    names = sorted(bank.index, key=bank.index.get)
    out += struct.pack('<4sIIIIIIffffI', LEVEL_MAGIC, LEVEL_VERSION, len(names), len(chunk_recs),
                       len(part_recs), nverts, len(indices), spawn[0], spawn[1], spawn[2], spawn_angle,
                       len(checkpoints))
    out += (world.get('skybox', 'city').lower().encode().ljust(32, b'\0'))
    for pos, ang in checkpoints:
        out += struct.pack('<4f', pos[0], pos[1], pos[2], ang)
    out += struct.pack('<I', num_float_groups)
    # Snow: worldspawn snowAmount / snowDirection
    snow_amount = float(world.get('snowAmount', 1))
    snow_dir = tuple(float(x) for x in world.get('snowDirection', '0 0 -1').split())
    out += struct.pack('<4f', snow_amount, *snow_dir)
    # map music and ambience (worldspawn)
    out += world.get('music', '').encode()[:31].ljust(32, b'\0')
    out += world.get('ambience', '').encode()[:31].ljust(32, b'\0')
    for n in names:
        out += n.encode().ljust(32, b'\0')
    for lo, hi, vstart, vcount, pstart, pcount, group in chunk_recs:
        out += struct.pack('<6f5I', *lo, *hi, vstart, vcount, pstart, pcount, group)
    for tex, istart, icount in part_recs:
        out += struct.pack('<3I', tex, istart, icount)
    out += verts
    out += struct.pack(f'<{len(indices)}H', *indices)

    # ---- collision (Map.GenerateSolid): faces without "__*" or TB_empty textures
    col_solids, col_verts, col_faces = [], [], []
    for group, actor, gcenter in collision_groups:
        vstart, fstart = len(col_verts), len(col_faces)
        for brush in group:
            for face in brush:
                if face['tex'].startswith('__') or face['tex'] == 'TB_empty':
                    continue
                poly = face_polygon(face, brush)
                if not poly:
                    continue
                fv = len(col_verts)
                last = None
                for p in poly:
                    w = sub(mul(p, SCALE), gcenter)
                    # skip consecutive vertices that are too close together (like the original)
                    if last is None or dot(sub(last, w), sub(last, w)) > 1:
                        col_verts.append(w)
                        last = w
                if len(col_verts) > fv:
                    n = face['n']
                    d = -(face['d'] * SCALE - dot(n, gcenter))   # System.Numerics: dot(n, p) + D = 0 (in local space)
                    col_faces.append((n, d, fv, len(col_verts) - fv))
        if len(col_verts) == vstart:
            continue
        pts = col_verts[vstart:]
        lo = tuple(min(p[i] for p in pts) for i in range(3))
        hi = tuple(max(p[i] for p in pts) for i in range(3))
        col_solids.append((lo, hi, fstart, len(col_faces) - fstart, actor))

    for tris, actor in raw_collision:
        fstart = len(col_faces)
        vs = len(col_verts)
        for a, b, c_ in tris:
            n = norm(cross(sub(b, a), sub(c_, a)))   # Plane.CreateFromVertices
            fv = len(col_verts)
            col_verts.extend((a, b, c_))
            col_faces.append((n, -dot(n, a), fv, 3))
        pts = col_verts[vs:]
        lo = tuple(min(p[i] for p in pts) for i in range(3))
        hi = tuple(max(p[i] for p in pts) for i in range(3))
        col_solids.append((lo, hi, fstart, len(col_faces) - fstart, actor))

    out += struct.pack('<III', len(col_solids), len(col_verts), len(col_faces))
    for lo, hi, fstart, fcount, actor in col_solids:
        out += struct.pack('<6f2Ii', *lo, *hi, fstart, fcount, actor)
    for v in col_verts:
        out += struct.pack('<3f', *v)
    for n, d, vstart, vcount in col_faces:
        out += struct.pack('<4f2I', *n, d, vstart, vcount)
    out += struct.pack('<I', len(volumes))
    for kind, lo, hi, extra, attach in volumes:
        out += struct.pack('<I9fi', kind, *lo, *hi, *extra, attach)

    # ---- actors: (type, position, angle, flags, dynamic solid they are attached to, text)
    #   1 strawberry (flags: 1 locked, 2 silent; text = group that unlocks it)
    #   2 spring, 3 crystal (flag 1 = double), 4 feather, 6 granny, 7 Theo, 8 Badeline, 9 signpost (text = dialog)
    #   10 cassette (text = map), 11 coin; extra = destination of the strawberry's bubble (flag 4)
    kinds = {'Spring': 2, 'Refill': 3, 'Feather': 4, 'Granny': 6, 'Theo': 7, 'Badeline': 8, 'SignPost': 9,
             'Cassette': 10, 'Coin': 11}
    records = []
    for pr in strawberries:
        flags = 1 if int(float(pr.get('locked', 0))) > 0 else 0
        if int(float(pr.get('noUnlockSound', 0))) != 0: flags |= 2
        extra = (0.0, 0.0, 0.0)
        tgt = targets.get(pr.get('bubbleto', ''))
        if tgt:
            flags |= 4
            extra = tuple(float(x) * SCALE for x in tgt['props'].get('origin', '0 0 0').split())
        records.append((1, pr, flags, -1, pr.get('targetname', ''), extra))
    for pr in objects:
        cls = pr['classname']
        pos = tuple(float(x) * SCALE for x in pr.get('origin', '0 0 0').split())
        attach = -1
        if cls == 'Spring':
            # Attacher.Added: 5-unit ray downward from slightly above
            o = mul(add(pos, (0.0, 0.0, 1.0)), 1.0 / SCALE)
            for k, ent in enumerate(dynamic):
                if any(ray_hits_brush(o, (0.0, 0.0, -1.0), 5 / SCALE, b) for b in ent['brushes']):
                    attach = k
                    break
        flags = 1 if cls == 'Refill' and int(float(pr.get('double', 0))) > 0 else 0
        text = pr.get('map', '') if cls == 'Cassette' else pr.get('dialog', '')
        records.append((kinds[cls], pr, flags, attach, text, (0.0, 0.0, 0.0)))
    out += struct.pack('<I', len(records))
    for kind, pr, flags, attach, text, extra in records:
        pos = tuple(float(x) * SCALE for x in pr.get('origin', '0 0 0').split())
        out += struct.pack('<I4fIi3f', kind, *pos, float(pr.get('angle', 0)), flags, attach, *extra)
        out += text.encode()[:31].ljust(32, b'\0')
    stats['objects'] = len(objects)
    stats['strawberries'] = len(strawberries)

    # ---- dynamic solids: (type, center, target, flags, group)
    out += struct.pack('<I', len(dynamic_info))
    for kind, center, end, flags, group in dynamic_info:
        out += struct.pack('<I3f3fI', kind, *center, *end, flags) + group.encode()[:31].ljust(32, b'\0')
    stats['floating groups'] = num_float_groups
    stats['collision solids'] = len(col_solids)
    stats['collision faces'] = len(col_faces)
    stats['volumes'] = len(volumes)
    os.makedirs(os.path.join(romfs, 'levels'), exist_ok=True)
    with open(os.path.join(romfs, 'levels', map_name + '.lvl'), 'wb') as f:
        f.write(out)

    sky = world.get('skybox', 'city').lower()
    sky_layers = [k for k in textures if re.fullmatch(rf'skyboxes/{re.escape(sky)}(_\d+)?', k)]
    for k in sky_layers:
        convert_skybox(textures[k], os.path.join(romfs, 'tex'), 'sky_' + k.split('/')[-1], work_dir)

    print(f'{map_name}: {len(brushes)} brushes, ' + ', '.join(f'{v} {k}' for k, v in stats.items()) +
          f'; {tris_total} triangles in {strips_total} strips ({len(indices)} index words), {nverts} vertices, '
          f'{len(chunk_recs)} chunks, {len(part_recs)} parts, '
          f'{len(names)} textures, {len(out) / 1024:.0f} KB')
    print(f'  spawn at {tuple(round(c, 1) for c in spawn)}, angle {spawn_angle}, {len(checkpoints)} checkpoints, '
          f'skybox {sky} ({len(sky_layers)} layers)')
    if missing:
        print('  not found (skipped):', ', '.join(sorted(missing)))


def convert_dialog(content, romfs, work_dir):
    """Language.Dialog (English) to romfs:/dialog.txt, and the Content/Faces portraits to face_* textures."""
    data = json.load(open(os.path.join(content, 'Text', 'English.json'), encoding='utf-8-sig'))
    with open(os.path.join(romfs, 'dialog.txt'), 'w', encoding='utf-8') as f:
        for key, lines in data['Dialog'].items():
            f.write('@' + key + '\n')
            for line in lines:
                f.write(line.get('Face', '') + '|' + line.get('Voice', '') + '|' + line['Text'].replace('\n', '\\n') + '\n')
    faces_root = os.path.join(content, 'Faces')
    count = 0
    for d, _, files in os.walk(faces_root):
        for fn in files:
            if not fn.endswith('.png'):
                continue
            rel = os.path.relpath(os.path.join(d, fn[:-4]), faces_root).replace(os.sep, '/')
            img = Image.open(os.path.join(d, fn)).convert('RGBA').resize((128, 128), Image.BOX)
            write_t3x(img, os.path.join(romfs, 'tex', 'face_' + rel.replace('/', '_') + TEX_EXT), work_dir, mipmaps=False)
            count += 1
    print(f'dialog: {len(data["Dialog"])} conversations, {count} portraits')


def convert_font(content, romfs, work_dir, size=12, chars='0123456789x', name='font_digits'):
    """Renogare glyphs (UI.Text) in rows: texture <name> + metrics in romfs:/<name>.bin."""
    from PIL import ImageDraw, ImageFont
    font = ImageFont.truetype(os.path.join(content, 'Fonts', 'Renogare.otf'), size)
    ascent, descent = font.getmetrics()
    height = ascent + descent
    row_h = height + 4          # room for the outline (2 px below)
    width = 256 if len(chars) > 16 else 128
    glyphs, x, y = [], 1, 0
    for ch in chars:
        l, t, r, b = font.getbbox(ch) if ch.strip() else (0, 0, 0, 0)
        w = max(r - l + 1, 1)
        if x + w + 2 > width:
            x, y = 1, y + row_h
        glyphs.append((ch, x, y, w, l, font.getlength(ch)))
        x += w + 4
    img = Image.new('RGBA', (width, pot(y + row_h)), (255, 255, 255, 0))
    d = ImageDraw.Draw(img)
    for ch, gx, gy, w, l, adv in glyphs:
        if ch.strip():
            d.text((gx - l, gy + 1), ch, font=font, fill=(255, 255, 255, 255))
    write_t3x(img, os.path.join(romfs, 'tex', name + TEX_EXT), work_dir, mipmaps=False)
    # UI.Text outline baked in (offsets x -1..1, y -1..2): a single pass on the 3DS
    from PIL import ImageChops
    alpha = img.getchannel('A')
    outline = Image.new('L', img.size, 0)
    for dx in (-1, 0, 1):
        for dy in (-1, 0, 1, 2):
            outline = ImageChops.lighter(outline, ImageChops.offset(alpha, dx, dy))
    shadow = Image.new('RGBA', img.size, (0, 0, 0, 0))
    shadow.putalpha(outline)
    write_t3x(shadow, os.path.join(romfs, 'tex', name + '_outline' + TEX_EXT), work_dir, mipmaps=False)
    # header: count, width, height, line height; glyph: code, x, y, width, advance
    out = struct.pack('<4I', len(glyphs), img.width, img.height, row_h)
    for ch, gx, gy, w, l, adv in glyphs:
        out += struct.pack('<I4f', ord(ch), gx, gy, w, adv)
    with open(os.path.join(romfs, name + '.bin'), 'wb') as f:
        f.write(out)


def main():
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    content, romfs = sys.argv[1], sys.argv[2]
    map_name = sys.argv[3] if len(sys.argv) > 3 else '1'
    work = os.path.join(os.path.dirname(os.path.abspath(romfs)), 'build', 'convert')
    os.makedirs(work, exist_ok=True)
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    import skinned
    bank = TextureBank(find_textures(content), romfs, work)
    # level 1 and its 10 extra levels (cassettes)
    maps = [map_name] if len(sys.argv) > 3 else ['1'] + ['1-%d' % i for i in range(1, 11)]
    for m in maps:
        convert_level(content, romfs, m, work, bank)
    # model textures go after the level's (the level stores their indices)
    skinned.convert_skinned(content, 'player', bank, romfs)
    for name in ('strawberry', 'spring_board', 'refill_gem', 'refill_gem_double', 'feather', 'flag_on', 'flag_off',
                 'granny', 'theo', 'badeline', 'sign', 'logo', 'tape_1', 'tape_2', 'coin'):
        skinned.convert_skinned(content, name, bank, romfs)
    for name in ('circle', 'gradient', 'splash', 'icon_strawberry', 'icon_stopwatch', 'icon_skull', 'ring',
                 'particle-star', 'interact', 'bubble', 'dust_0', 'dust_1', 'dust_2', 'dust_3', 'dust_4',
                 'shard_0', 'shard_1', 'shard_2', 'wood_shard_0', 'wood_shard_1', 'wood_shard_2'):
        bank._add('spr_' + name, os.path.join(content, 'Sprites', name + '.png'))
    # title screen and map (Titlescreen.cs / Overworld.cs)
    ui = {
        'ui_overlay': ('Textures', 'Overworld/overlay'), 'ui_vignette': ('Textures', 'Overworld/vignette'),
        'ui_complete': ('Textures', 'Overworld/strawberry'), 'ui_postcard': ('Textures', 'Postcards/ForsakenCity'),
        'ui_postcard_back': ('Textures', 'Postcards/back'),
        'ui_confirm': ('Sprites', 'Controls/Nintendo Switch/confirm'), 'ui_cancel': ('Sprites', 'Controls/Nintendo Switch/cancel'),
    }
    for key, (folder, rel) in ui.items():
        src = os.path.join(content, folder, rel + '.png')
        img = Image.open(src).convert('RGBA')
        # to a power of 2 (stretched; the original aspect ratio is used when drawing)
        w = 512 if img.width > 256 else pot(img.width)
        h = 512 if img.height > 256 else pot(img.height)
        if key in ('ui_overlay', 'ui_vignette'):
            w, h = 512, 256
        write_t3x(img.resize((w, h), Image.BOX), os.path.join(romfs, 'tex', key + TEX_EXT), work, mipmaps=False)
        with open(os.path.join(romfs, 'tex', key + '.size'), 'w') as f:
            f.write(f'{img.width} {img.height}\n')
    convert_font(content, romfs, work)
    convert_font(content, romfs, work, size=11, chars=''.join(chr(c) for c in range(32, 127)), name='font_ui')
    convert_dialog(content, romfs, work)


if __name__ == '__main__':
    main()
