"""Builds the Christmas Decorations props (Remastered Look) from code.

    blender -b --factory-startup --python-exit-code 1 -P build.py -- OUTDIR [PREVIEW.png]

Writes OUTDIR/<name>.glb for every prop, normally into assets/christmas. Everything is original
geometry with vertex colours only. Sizes are game units: a wizard stands about 2 high. Props stand on Z = 0 with
a short root below it, so they stay seated on sloping ground. `bulbs` (tree lights) are not modelled: the game
hangs its own glowing bulbs on the trees (engine/festive.cpp).
"""
import math
import random
import sys
from pathlib import Path

import bmesh
import bpy
from mathutils import Matrix, Vector

args = sys.argv[sys.argv.index('--') + 1:]
OUT = Path(args[0])
OUT.mkdir(parents=True, exist_ok=True)

GREEN, PINE, FIR = (.14, .42, .18), (.17, .40, .20), (.22, .47, .30)
RED, WHITE, GOLD, BLUE = (.80, .11, .10), (.93, .93, .91), (.96, .74, .24), (.18, .34, .76)
BARK, COAL, CARROT, IRON = (.38, .26, .17), (.10, .10, .12), (.95, .50, .14), (.20, .21, .25)


def scaled(c, k):
    return tuple(max(0.0, min(1.0, x * k)) for x in c)


class Prop:
    """Accumulates coloured geometry in one bmesh; `smooth` parts share normals."""

    def __init__(self, name):
        self.name, self.bm = name, bmesh.new()
        self.colour = self.bm.loops.layers.float_color.new('Color')

    def add(self, verts, faces, colour, smooth=True):
        """colour: one RGB, or a function of the vertex position."""
        made = [self.bm.verts.new(v) for v in verts]
        for face in faces:
            f = self.bm.faces.new([made[i] for i in face])
            f.smooth = smooth
            for loop in f.loops:
                c = colour(loop.vert.co) if callable(colour) else colour
                loop[self.colour] = (*c, 1)

    def lathe(self, profile, sides, colour, matrix=Matrix(), smooth=True, wobble=None):
        """Revolves (radius, z) pairs, bottom to top; a zero radius closes the end."""
        verts, rings = [], []
        for k, (r, z) in enumerate(profile):
            if r <= 1e-6:
                rings.append([len(verts)])
                verts.append(matrix @ Vector((0, 0, z)))
                continue
            ring = []
            for i in range(sides):
                a = 2 * math.pi * i / sides
                w, dz = wobble(k, i) if wobble else (1, 0)
                ring.append(len(verts))
                verts.append(matrix @ Vector((math.cos(a) * r * w, math.sin(a) * r * w, z + dz)))
            rings.append(ring)
        faces = []
        for low, high in zip(rings, rings[1:]):
            for i in range(sides):
                j = (i + 1) % sides
                if len(low) == 1 and len(high) == 1:
                    continue
                if len(low) == 1:
                    faces.append((low[0], high[j], high[i]))
                elif len(high) == 1:
                    faces.append((low[i], low[j], high[0]))
                else:
                    faces.append((low[i], low[j], high[j], high[i]))
        self.add(verts, faces, colour, smooth)

    def ball(self, at, radius, colour, sides=12, rings=8, squash=1.0):
        profile = [(radius * math.sin(math.pi * k / rings), -radius * squash * math.cos(math.pi * k / rings))
                   for k in range(rings + 1)]
        profile[0], profile[-1] = (0, profile[0][1]), (0, profile[-1][1])
        self.lathe(profile, sides, colour, Matrix.Translation(at))

    def tube(self, path, radius, colour, sides=8, twist=0.0):
        """A capped tube along `path`; `colour` may be a function of (step, side), `twist` turns each step."""
        path = [Vector(p) for p in path]
        verts, faces, colours = [], [], []
        up = Vector((0, 1, 0))
        for k, p in enumerate(path):
            t = (path[min(k + 1, len(path) - 1)] - path[max(k - 1, 0)]).normalized()
            x = up.cross(t)
            x = x.normalized() if x.length > 1e-4 else t.orthogonal().normalized()
            y = t.cross(x)
            r = radius[k] if isinstance(radius, (list, tuple)) else radius
            for i in range(sides):
                a = 2 * math.pi * i / sides + k * twist
                verts.append(p + (x * math.cos(a) + y * math.sin(a)) * r)
        for k in range(len(path) - 1):
            for i in range(sides):
                j = (i + 1) % sides
                faces.append((k * sides + i, k * sides + j, (k + 1) * sides + j, (k + 1) * sides + i))
                colours.append(colour(k, i) if callable(colour) else colour)
        n = (len(path) - 1) * sides
        faces.append(tuple(reversed(range(sides))))
        colours.append(colours[0])
        faces.append(tuple(n + i for i in range(sides)))
        colours.append(colours[-1])
        made = [self.bm.verts.new(v) for v in verts]
        for face, c in zip(faces, colours):
            f = self.bm.faces.new([made[i] for i in face])
            f.smooth = len(face) == 4
            for loop in f.loops:
                loop[self.colour] = (*c, 1)

    def box(self, low, high, colour, matrix=Matrix(), bevel=0.0):
        """A box with chamfered edges, flat shaded."""
        temp = bmesh.new()
        bmesh.ops.create_cube(temp, size=1)
        size = Vector(high) - Vector(low)
        middle = (Vector(high) + Vector(low)) / 2
        for v in temp.verts:
            v.co = Vector((v.co.x * size.x, v.co.y * size.y, v.co.z * size.z)) + middle
        if bevel:
            bmesh.ops.bevel(temp, geom=temp.edges[:], offset=bevel, segments=1, affect='EDGES')
        temp.verts.index_update()
        self.add([matrix @ v.co for v in temp.verts], [[v.index for v in f.verts] for f in temp.faces], colour, False)
        temp.free()

    def star(self, at, radius, depth, colour):
        """A five-pointed, faceted star standing in the XZ plane."""
        verts = [Vector((0, -depth, 0)), Vector((0, depth, 0))]
        for i in range(10):
            a = math.pi / 2 + i * math.pi / 5
            r = radius if i % 2 == 0 else radius * .42
            verts.append(Vector((math.cos(a) * r, 0, math.sin(a) * r)))
        faces = []
        for i in range(10):
            a, b = 2 + i, 2 + (i + 1) % 10
            faces += [(0, a, b), (1, b, a)]
        self.add([v + Vector(at) for v in verts], faces, colour, False)

    def finish(self):
        bmesh.ops.recalc_face_normals(self.bm, faces=self.bm.faces[:])
        bmesh.ops.triangulate(self.bm, faces=self.bm.faces[:])
        mesh = bpy.data.meshes.new(self.name)
        self.bm.to_mesh(mesh)
        self.bm.free()
        mesh.color_attributes.active_color = mesh.color_attributes['Color']
        material = bpy.data.materials.get('Paint')
        if not material:
            material = bpy.data.materials.new('Paint')
            material.use_nodes = True
            nodes, links = material.node_tree.nodes, material.node_tree.links
            attribute = nodes.new('ShaderNodeVertexColor')
            attribute.layer_name = 'Color'
            shader = next(n for n in nodes if n.type == 'BSDF_PRINCIPLED')
            shader.inputs['Roughness'].default_value = .7
            # A direct link: the exporter then writes these colours, unchanged, as COLOR_0.
            links.new(attribute.outputs['Color'], shader.inputs['Base Color'])
            material.use_backface_culling = True
        mesh.materials.append(material)
        result = bpy.data.objects.new(self.name, mesh)
        bpy.context.scene.collection.objects.link(result)
        return result


def tree(name, height, spread, tiers, leaf, seed, baubles):
    """A layered fir: each tier is a drooping, ragged skirt of boughs, lighter towards the tips."""
    r, p = random.Random(seed), Prop(name)
    p.lathe([(height * .045, -.6), (height * .036, height * .12), (height * .02, height * .5)], 8,
            lambda v: scaled(BARK, .8 + .3 * math.sin(v.x * 40 + v.z * 3)))
    sides, base = 26, height * .1
    top = height * .97
    skirts = []
    for k in range(tiers):
        t = k / tiers
        z = base + (top - base) * t ** .92
        reach = spread * (1 - t) ** .85 + height * .025
        rise = (top - base) / tiers * 1.75
        phase = [r.uniform(-1, 1) for _ in range(sides)]

        def wobble(ring, i, phase=phase):
            if ring == 0 or ring > 3:
                return 1, 0
            bough = 1 if i % 2 else -1  # Alternate tips and gaps make the boughs.
            weight = (0, 1, .5, .15)[ring]
            return 1 + weight * (.13 * bough + .07 * phase[i]), -weight * height * .012 * (bough + phase[i])

        profile = [(reach * .3, z + rise * .10), (reach, z - rise * .10), (reach * .66, z + rise * .26),
                   (reach * .30, z + rise * .68), (0, min(z + rise * 1.1, height))]

        def colour(v, z=z, reach=reach, rise=rise):
            out = min(1, math.hypot(v.x, v.y) / reach)
            under = .5 if v.z < z + rise * .15 and out < .5 else 1
            return scaled(leaf, under * (.62 + .62 * out ** 1.6) * (.94 + .12 * math.sin(v.x * 9 + v.y * 7)))

        p.lathe(profile, sides, colour, Matrix.Rotation(r.uniform(0, 1), 4, 'Z'), True, wobble)
        skirts.append((z, reach, rise))

    def surface(h):
        """The radius just outside the skirts at height h."""
        best = 0
        for z, reach, rise in skirts:
            low, high = z - rise * .10, z + rise * .68
            if low <= h <= high:
                best = max(best, reach * (1 - .7 * (h - low) / (high - low)))
        return best

    # A gold garland winding up the tree.
    turns, steps, path = tiers * .55, tiers * 17, []
    for k in range(steps + 1):
        t = k / steps
        h = height * (.15 + .72 * t)
        a = t * turns * 2 * math.pi
        rad = surface(h) * .97 + height * .006
        path.append((math.cos(a) * rad, math.sin(a) * rad, h - height * .008 * math.sin(k * 1.1)))
    p.tube(path, height * .0065, lambda k, i: scaled(GOLD, .85 + .25 * (k % 2)), 5)
    # Baubles hang just under the tips of the tiers.
    tones = [RED, GOLD, BLUE, WHITE]
    for k in range(baubles):
        row = k % (tiers - 1)
        z, reach, rise = skirts[row]
        per_row = baubles / (tiers - 1)
        a = 2 * math.pi * (k // (tiers - 1) + .37 * row) / per_row + r.uniform(-.15, .15)
        size = height * r.uniform(.013, .019)
        at = (math.cos(a) * reach * .93, math.sin(a) * reach * .93, z - rise * .06)
        p.ball(at, size, scaled(tones[(k // (tiers - 1) + row) % 4], 1.05), 8, 6)
    p.star((0, 0, height * 1.03), height * .062, height * .018, (1.0, .80, .22))
    return p.finish()


def present(name, size, paper, ribbon, seed):
    """A wrapped box with a ribbon and a bow."""
    r, p = random.Random(seed), Prop(name)
    x, y, z = size
    turn = Matrix.Rotation(r.uniform(-.3, .3), 4, 'Z')
    p.box((-x, -y, -.25), (x, y, z), paper, turn, min(size) * .05)
    p.box((-x * 1.05, -y * 1.05, z * .80), (x * 1.05, y * 1.05, z * 1.03), scaled(paper, 1.15), turn, min(size) * .04)
    w = min(x, y) * .16
    p.box((-w, -y * 1.075, -.2), (w, y * 1.075, z * 1.05), ribbon, turn)
    p.box((-x * 1.075, -w, -.2), (x * 1.075, w, z * 1.05), ribbon, turn)
    loop = min(x, y) * .42
    for k in range(4):
        a = math.pi / 4 + k * math.pi / 2
        out = Vector((math.cos(a), math.sin(a), 0))
        path = []
        for i in range(9):
            t = i / 8 * 2 * math.pi
            path.append(out * loop * (1 - math.cos(t)) * .62 + Vector((0, 0, z * 1.05 + loop * (.12 + .55 * math.sin(t / 2) ** 2 * (1 + .6 * math.sin(t))))))
        p.tube([turn @ q for q in path], loop * .17, scaled(ribbon, .9 + .1 * (k % 2)), 6)
    p.ball(turn @ Vector((0, 0, z * 1.05 + loop * .22)), loop * .26, scaled(ribbon, 1.1), 8, 6)
    return p.finish()


def candy_cane(name):
    """A red and white striped cane."""
    p = Prop(name)
    straight, bend, radius = 2.5, .52, .17
    path = [(0, 0, -.4 + (straight + .4) * k / 26) for k in range(27)]
    path += [(bend - bend * math.cos(a), 0, straight + bend * math.sin(a))
             for a in (math.pi * 1.12 * k / 14 for k in range(1, 15))]
    p.tube(path, radius, lambda k, i: RED if i % 6 < 3 else WHITE, 12, .42)
    return p.finish()


def snowman(name):
    """Three balls of snow with a hat, scarf, coal and a carrot."""
    p = Prop(name)

    def snow(v):
        k = .90 + .10 * min(1, max(0, v.z / 2.6)) + .02 * math.sin(v.x * 13 + v.z * 9) * math.cos(v.y * 11)
        return scaled((.90, .94, 1.0), k)

    p.ball((0, 0, .55), .86, snow, 20, 14, .92)
    p.ball((0, 0, 1.58), .60, snow, 18, 12, .95)
    p.ball((0, 0, 2.38), .42, snow, 16, 12)
    p.lathe([(1.25, -.3), (1.1, .02), (.8, .10), (0, .14)], 18, snow)  # A drift it stands in.
    # The face looks along -Y.
    for x in (-.14, .14):
        p.ball((x, -.375, 2.48), .05, COAL, 8, 6)
    for k in range(5):
        a = -.62 + k * .31
        p.ball((math.sin(a) * .27, -.36 + abs(a) * .03, 2.26 - .07 * math.cos(a * 1.6)), .028, COAL, 6, 4)
    p.lathe([(.075, 0), (.04, .25), (0, .46)], 8, CARROT, Matrix.Translation((0, -.38, 2.39)) @ Matrix.Rotation(math.pi / 2, 4, 'X'))
    for z in (1.40, 1.62, 1.84):
        p.ball((0, -.585 + abs(z - 1.6) * .16, z), .055, COAL, 8, 6)
    # Hat, slightly tipped.
    hat = Matrix.Translation((0, .03, 2.68)) @ Matrix.Rotation(.12, 4, 'Y') @ Matrix.Rotation(-.10, 4, 'X')
    p.lathe([(0, 0), (.52, 0), (.52, .05), (.32, .07), (.34, .62), (.31, .66), (0, .66)], 18, IRON, hat, False)
    p.lathe([(.33, .08), (.345, .09), (.35, .20), (.335, .21)], 18, RED, hat)
    # Scarf: a ring and one hanging end.
    ring = [(math.cos(a) * .42, math.sin(a) * .42, 2.03 + .02 * math.sin(3 * a)) for a in (2 * math.pi * k / 24 for k in range(25))]
    p.tube(ring, .10, lambda k, i: RED if k // 2 % 2 else scaled(GREEN, 1.5), 8)
    p.box((.12, -.66, 1.42), (.34, -.56, 2.05), RED, Matrix(), .02)
    p.box((.11, -.67, 1.50), (.35, -.55, 1.60), WHITE)
    # Stick arms.
    for s in (-1, 1):
        p.tube([(s * .5, 0, 1.68), (s * .95, -.08, 1.92), (s * 1.35, -.12, 2.22)], [.045, .038, .026], BARK, 6)
        p.tube([(s * 1.08, -.09, 2.0), (s * 1.34, -.24, 2.02)], [.03, .02], BARK, 5)
    return p.finish()


def lamp(name):
    """An old street lamp with a wreath; the lantern panes glow by the light the game places there."""
    p = Prop(name)
    p.lathe([(.42, -.5), (.42, .12), (.30, .20), (.26, .52), (.13, .66), (.10, 2.2), (.13, 2.28), (.09, 2.36),
             (.075, 4.25), (.15, 4.32), (.30, 4.42), (0, 4.44)], 10, IRON)
    p.lathe([(0, 4.44), (.25, 4.44), (.36, 5.12), (0, 5.12)], 6, (1.0, .82, .42), smooth=False)
    for i in range(6):
        a = 2 * math.pi * i / 6
        p.tube([(math.cos(a) * .26, math.sin(a) * .26, 4.42), (math.cos(a) * .375, math.sin(a) * .375, 5.14)], .028, IRON, 5)
    p.lathe([(0, 5.10), (.48, 5.10), (.46, 5.17), (.20, 5.42), (.07, 5.48), (.09, 5.56), (0, 5.66)], 6, IRON, smooth=False)
    # A wreath below the lantern, facing -Y, with berries and a bow.
    centre, r = Vector((0, -.16, 3.55)), random.Random(9)
    path = [centre + Vector((math.cos(a) * .42, 0, math.sin(a) * .42)) for a in (2 * math.pi * k / 28 for k in range(29))]
    p.tube(path, [.135 + .035 * (k % 2) for k in range(28)] + [.135], lambda k, i: scaled(FIR, .7 + .5 * ((k * 5 + i * 3) % 7) / 7), 8)
    for k in range(9):
        a = 2 * math.pi * (k + .5) / 9
        p.ball(centre + Vector((math.cos(a) * .42, -.14, math.sin(a) * .42)), .045, scaled(RED, r.uniform(1, 1.3)), 6, 5)
    for s in (-1, 1):
        p.lathe([(.03, 0), (.15, .30), (0, .34)], 6, RED, Matrix.Translation(centre + Vector((0, -.17, -.42))) @ Matrix.Rotation(s * 1.35, 4, 'Y'))
        p.lathe([(.03, 0), (.08, .42), (0, .42)], 5, scaled(RED, .85), Matrix.Translation(centre + Vector((0, -.15, -.44))) @ Matrix.Rotation(math.pi - s * .3, 4, 'Y'))
    p.ball(centre + Vector((0, -.19, -.42)), .075, scaled(RED, 1.15), 8, 6)
    return p.finish()


bpy.ops.wm.read_factory_settings(use_empty=True)
props = [
    tree('tree_tall', 11.0, 3.5, 8, PINE, 1, 42),
    tree('tree_wide', 7.5, 3.0, 6, FIR, 2, 32),
    present('present_red', (.62, .62, .85), RED, GOLD, 3),
    present('present_green', (.80, .55, .55), scaled(GREEN, 1.5), WHITE, 4),
    present('present_blue', (.48, .48, 1.10), BLUE, scaled(WHITE, .95), 5),
    candy_cane('candy_cane'),
    snowman('snowman'),
    lamp('lamp'),
]
for item in props:
    bpy.ops.object.select_all(action='DESELECT')
    item.select_set(True)
    bpy.context.view_layer.objects.active = item
    bpy.ops.export_scene.gltf(filepath=str(OUT / f'{item.name}.glb'), export_format='GLB', use_selection=True,
                              export_yup=True, export_animations=False, export_vertex_color='MATERIAL', export_all_vertex_colors=False)
    print('PROP', item.name, len(item.data.polygons), 'triangles')

if len(args) > 1:
    # A preview sheet: all props side by side, once from the front and once from behind and above.
    scene = bpy.context.scene
    # The game reads vertex colours as display values; Blender's renderer wants them linear.
    tree_nodes = bpy.data.materials['Paint'].node_tree
    gamma = tree_nodes.nodes.new('ShaderNodeGamma')
    gamma.inputs['Gamma'].default_value = 2.2
    link = next(l for l in tree_nodes.links if l.to_socket.name == 'Base Color')
    source, target = link.from_socket, link.to_socket
    tree_nodes.links.new(source, gamma.inputs['Color'])
    tree_nodes.links.new(gamma.outputs['Color'], target)
    x = 0
    for item in props:
        half = max(abs(v.co.x) for v in item.data.vertices)
        item.location.x = x + half
        x += 2 * half + .7
    ground = bpy.data.meshes.new('ground')
    ground.from_pydata([(-20, -30, 0), (60, -30, 0), (60, 40, 0), (-20, 40, 0)], [], [(0, 1, 2, 3)])
    scene.collection.objects.link(bpy.data.objects.new('ground', ground))
    sun = bpy.data.objects.new('sun', bpy.data.lights.new('sun', 'SUN'))
    sun.data.energy, sun.data.angle = 3, .1
    sun.rotation_euler = (.8, .2, .5)
    scene.collection.objects.link(sun)
    scene.world = bpy.data.worlds.new('world')
    scene.world.use_nodes = True
    scene.world.node_tree.nodes['Background'].inputs[0].default_value = (.5, .6, .75, 1)
    camera = bpy.data.objects.new('camera', bpy.data.cameras.new('camera'))
    scene.collection.objects.link(camera)
    scene.camera = camera
    scene.render.engine = 'CYCLES'
    scene.cycles.samples = 24
    scene.render.resolution_x, scene.render.resolution_y = 1800, 900
    scene.view_settings.view_transform = 'Standard'
    camera.data.type = 'ORTHO'
    camera.data.ortho_scale = x + 1
    for suffix, tilt, side in (('', 1.40, -1), ('_back', 1.05, 1)):
        camera.rotation_euler = (tilt, 0, 0 if side < 0 else math.pi)
        direction = camera.rotation_euler.to_matrix() @ Vector((0, 0, 1))
        camera.location = Vector((x / 2, 0, 5)) + direction * 40
        preview = Path(args[1])
        scene.render.filepath = str(preview.with_name(preview.stem + suffix + '.png'))
        bpy.ops.render.render(write_still=True)
