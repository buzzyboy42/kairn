"""Generate Kairn's importer test assets with Blender (headless).

  /Applications/Blender.app/Contents/MacOS/Blender -b --factory-startup \
      --python tools/blender/make_test_assets.py -- projects/sandbox/assets

Outputs (all original, generated procedurally):
  monkey.glb  - subdivided Suzanne, base color + normal map textures (embedded)
  crate.fbx   - beveled crate with a base color texture (embedded)
  mannequin.glb - 1.8 m rigged test figure (15 bones, hands included): origin at the feet, facing -Z (engine forward); clips idle, walk, run,
                getup_back, getup_front, brace (ragdolls), aim, cower, aim_rifle, reload (combat), dive_roll (root motion), wave, walk_/run_ back/left/right,
  turn_step
  pistol.glb, rifle.glb - test guns: grip at the origin, barrel toward -Z
  pine.glb, broadleaf.glb, bush.glb, rock.glb - low-poly nature props for terrain scatter (origin at the base)
  car.glb - 4.3 m test car: origin on the ground between the wheels, facing -Z; bones body, wheel_fl/fr/rl/rr
            (rigid skin: the engine poses the wheel bones from the vehicle simulation)
"""
import math
import os
import sys

import bpy
import numpy as np

out_dir = os.path.abspath(sys.argv[sys.argv.index("--") + 1] if "--" in sys.argv else ".")
os.makedirs(out_dir, exist_ok=True)


def reset():
    bpy.ops.wm.read_factory_settings(use_empty=True)


def make_image(name, pixels, colorspace="sRGB"):
    h, w, _ = pixels.shape
    img = bpy.data.images.new(name, width=w, height=h, alpha=True)
    img.colorspace_settings.name = colorspace
    img.pixels.foreach_set(pixels[::-1].astype(np.float32).ravel())  # Blender rows are bottom-up
    img.pack()
    return img


def material(name, base_img=None, normal_img=None, roughness=0.5, metallic=0.0):
    mat = bpy.data.materials.new(name)
    mat.use_nodes = True
    nt = mat.node_tree
    bsdf = nt.nodes["Principled BSDF"]
    bsdf.inputs["Roughness"].default_value = roughness
    bsdf.inputs["Metallic"].default_value = metallic
    if base_img:
        tex = nt.nodes.new("ShaderNodeTexImage")
        tex.image = base_img
        nt.links.new(tex.outputs["Color"], bsdf.inputs["Base Color"])
    if normal_img:
        tex = nt.nodes.new("ShaderNodeTexImage")
        tex.image = normal_img
        nmap = nt.nodes.new("ShaderNodeNormalMap")
        nt.links.new(tex.outputs["Color"], nmap.inputs["Color"])
        nt.links.new(nmap.outputs["Normal"], bsdf.inputs["Normal"])
    return mat


N = 512
yy, xx = np.mgrid[0:N, 0:N] / N

# --- monkey.glb ---
reset()
checker = ((np.floor(xx * 8) + np.floor(yy * 8)) % 2)[..., None]
base = np.concatenate([0.85 - 0.5 * checker, 0.45 + 0.1 * checker, 0.25 + 0.5 * checker, np.ones_like(checker)], -1)
height = 0.5 + 0.5 * np.sin(xx * 2 * math.pi * 16) * np.sin(yy * 2 * math.pi * 16)
dx = np.gradient(height, axis=1) * 6
dy = np.gradient(height, axis=0) * 6
n = np.stack([-dx, dy, np.ones_like(dx)], -1)
n /= np.linalg.norm(n, axis=-1, keepdims=True)
normal = np.concatenate([n * 0.5 + 0.5, np.ones_like(dx)[..., None]], -1)

bpy.ops.mesh.primitive_monkey_add(size=1)
obj = bpy.context.active_object
obj.name = "Monkey"
mod = obj.modifiers.new("subd", "SUBSURF")
mod.levels = 2
bpy.ops.object.modifier_apply(modifier="subd")
bpy.ops.object.shade_smooth()
bpy.ops.object.mode_set(mode="EDIT")
bpy.ops.uv.smart_project()
bpy.ops.object.mode_set(mode="OBJECT")
obj.data.materials.append(material("MonkeyMat", make_image("monkey_base", base),
                                   make_image("monkey_normal", normal, "Non-Color"), roughness=0.35))
bpy.ops.export_scene.gltf(filepath=os.path.join(out_dir, "monkey.glb"), export_format="GLB",
                          export_tangents=True, export_yup=True)

# --- crate.fbx ---
reset()
planks = (np.floor(yy * 6) % 2)[..., None]
grain = (0.06 * np.sin(xx * 90 + 4 * np.sin(yy * 30)))[..., None]
border = ((xx < 0.06) | (xx > 0.94) | (yy < 0.06) | (yy > 0.94))[..., None]
wood = np.concatenate([0.55 + grain - 0.08 * planks, 0.36 + grain - 0.06 * planks, 0.2 + grain * 0.5, np.ones_like(planks)], -1)
wood = np.where(border, np.array([0.3, 0.2, 0.12, 1.0]), wood)
bpy.ops.mesh.primitive_cube_add(size=1)
obj = bpy.context.active_object
obj.name = "Crate"
bev = obj.modifiers.new("bevel", "BEVEL")
bev.width = 0.03
bev.segments = 3
bpy.ops.object.modifier_apply(modifier="bevel")
obj.data.materials.append(material("CrateMat", make_image("crate_base", np.clip(wood, 0, 1)), roughness=0.7))
bpy.ops.export_scene.fbx(filepath=os.path.join(out_dir, "crate.fbx"), path_mode="COPY", embed_textures=True,
                         axis_forward="-Z", axis_up="Y", apply_unit_scale=True)

# --- mannequin.glb ---
# Blender is Z-up; the glTF exporter maps Blender +Y to -Z, so the face points along Blender +Y.
reset()
body_mat = material("MannequinBody", roughness=0.45)
body_mat.node_tree.nodes["Principled BSDF"].inputs["Base Color"].default_value = (0.55, 0.6, 0.68, 1)
joint_mat = material("MannequinJoint", roughness=0.6)
joint_mat.node_tree.nodes["Principled BSDF"].inputs["Base Color"].default_value = (0.12, 0.13, 0.15, 1)
visor_mat = material("MannequinVisor", roughness=0.08, metallic=0.6)
visor_mat.node_tree.nodes["Principled BSDF"].inputs["Base Color"].default_value = (0.9, 0.55, 0.1, 1)
parts = []


def add(obj, mat, smooth=True):
    obj.data.materials.append(mat)
    if smooth:
        bpy.ops.object.shade_smooth()
    parts.append(obj)


def cylinder(x, y, z0, z1, r, mat):
    bpy.ops.mesh.primitive_cylinder_add(vertices=20, radius=r, depth=z1 - z0, location=(x, y, (z0 + z1) / 2))
    add(bpy.context.active_object, mat)


def sphere(x, y, z, r, mat, sx=1, sy=1, sz=1):
    bpy.ops.mesh.primitive_uv_sphere_add(segments=24, ring_count=12, radius=r, location=(x, y, z))
    o = bpy.context.active_object
    o.scale = (sx, sy, sz)
    add(o, mat)


# Each piece belongs to one bone (rigid skinning; the joint spheres hide the seams).
groups = {}


def bone_part(bone):
    groups.setdefault(bone, []).append(parts[-1])


for side, sfx in ((1, "R"), (-1, "L")):  # Blender +X is the figure's right (it faces +Y, Z up)
    cylinder(0.11 * side, 0, 0.06, 0.48, 0.075, body_mat); bone_part("shin." + sfx)
    sphere(0.11 * side, 0, 0.5, 0.08, joint_mat); bone_part("shin." + sfx)
    cylinder(0.11 * side, 0, 0.52, 0.9, 0.085, body_mat); bone_part("thigh." + sfx)
    sphere(0.11 * side, 0.04, 0.04, 0.07, joint_mat, 1, 1.8, 0.6); bone_part("foot." + sfx)
    cylinder(0.235 * side, 0, 1.16, 1.37, 0.055, body_mat); bone_part("upper_arm." + sfx)
    sphere(0.235 * side, 0, 1.16, 0.058, joint_mat); bone_part("forearm." + sfx)
    cylinder(0.235 * side, 0, 0.95, 1.16, 0.05, body_mat); bone_part("forearm." + sfx)
    sphere(0.235 * side, 0, 1.42, 0.075, joint_mat); bone_part("upper_arm." + sfx)
    sphere(0.235 * side, 0, 0.92, 0.045, joint_mat); bone_part("forearm." + sfx)  # wrist
    sphere(0.235 * side, 0, 0.845, 0.05, joint_mat, 0.7, 1.0, 1.55); bone_part("hand." + sfx)
sphere(0, 0, 0.95, 0.17, joint_mat, 1.1, 0.75, 0.6); bone_part("hips")
sphere(0, 0, 1.22, 0.21, body_mat, 1.1, 0.7, 1.25); bone_part("chest")
cylinder(0, 0, 1.45, 1.55, 0.05, joint_mat); bone_part("head")
sphere(0, 0, 1.66, 0.12, body_mat, 1, 1, 1.15); bone_part("head")
bpy.ops.mesh.primitive_cube_add(size=1, location=(0, 0.095, 1.68))
visor = bpy.context.active_object
visor.scale = (0.17, 0.06, 0.06)
bev = visor.modifiers.new("bevel", "BEVEL")
bev.width = 0.02
bev.segments = 3
bpy.ops.object.modifier_apply(modifier="bevel")
add(visor, visor_mat, smooth=False)
bone_part("head")

for bone, objs in groups.items():
    for o in objs:
        o.vertex_groups.new(name=bone).add(list(range(len(o.data.vertices))), 1.0, "REPLACE")

bpy.ops.object.select_all(action="DESELECT")
for o in parts:
    o.select_set(True)
bpy.context.view_layer.objects.active = parts[0]
bpy.ops.object.join()
man = bpy.context.active_object
man.name = "Mannequin"
bpy.ops.object.transform_apply(location=False, rotation=True, scale=True)

# Skeleton: (name, head, tail, parent).
bones = [("hips", (0, 0, 0.92), (0, 0, 1.05), None),
         ("chest", (0, 0, 1.05), (0, 0, 1.45), "hips"),
         ("head", (0, 0, 1.45), (0, 0, 1.78), "chest")]
for side, sfx in ((1, "R"), (-1, "L")):
    x = 0.11 * side
    bones += [("thigh." + sfx, (x, 0, 0.92), (x, 0, 0.5), "hips"),
              ("shin." + sfx, (x, 0, 0.5), (x, 0, 0.07), "thigh." + sfx),
              ("foot." + sfx, (x, 0, 0.07), (x, 0.13, 0.03), "shin." + sfx),
              ("upper_arm." + sfx, (0.235 * side, 0, 1.42), (0.235 * side, 0, 1.16), "chest"),
              ("forearm." + sfx, (0.235 * side, 0, 1.16), (0.235 * side, 0, 0.9), "upper_arm." + sfx),
              ("hand." + sfx, (0.235 * side, 0, 0.9), (0.235 * side, 0, 0.78), "forearm." + sfx)]
arm_data = bpy.data.armatures.new("Rig")
rig = bpy.data.objects.new("Rig", arm_data)
bpy.context.scene.collection.objects.link(rig)
bpy.context.view_layer.objects.active = rig
bpy.ops.object.mode_set(mode="EDIT")
for name, head, tail, parent in bones:
    eb = arm_data.edit_bones.new(name)
    eb.head, eb.tail, eb.roll = head, tail, 0
    if parent:
        eb.parent = arm_data.edit_bones[parent]
bpy.ops.object.mode_set(mode="OBJECT")
man.parent = rig
man.modifiers.new("Rig", "ARMATURE").object = rig

# Clips, procedural and in place (no root motion). swing(bone) > 0 moves the bone's tail forward (+Y).
for pb in rig.pose.bones:
    pb.rotation_mode = "XYZ"
dg = bpy.context.evaluated_depsgraph_get
sign = {}
for pb in rig.pose.bones:
    before = (rig.matrix_world @ pb.tail).y
    pb.rotation_euler = (0.1, 0, 0)
    bpy.context.view_layer.update()
    sign[pb.name] = 1.0 if (rig.matrix_world @ pb.tail).y > before else -1.0
    pb.rotation_euler = (0, 0, 0)
    bpy.context.view_layer.update()  # before the next bone measures: its parent must be back at rest
# Sideways: +side_sign[name] about the bone's local Z moves its tail toward the figure's right (+X).
side_sign = {}
for pb in rig.pose.bones:
    before = (rig.matrix_world @ pb.tail).x
    pb.rotation_euler = (0, 0, 0.1)
    bpy.context.view_layer.update()
    side_sign[pb.name] = 1.0 if (rig.matrix_world @ pb.tail).x > before else -1.0
    pb.rotation_euler = (0, 0, 0)
    bpy.context.view_layer.update()
# Which way the hips bone's local location moves the body forward (Blender +Y, the facing): root motion keys.
hb = rig.pose.bones["hips"]
before_y = (rig.matrix_world @ hb.head).y
hb.location = (0, 0, 1)
bpy.context.view_layer.update()
hips_fwd = 1.0 if (rig.matrix_world @ hb.head).y > before_y else -1.0
hb.location = (0, 0, 0)
bpy.context.view_layer.update()
scene = bpy.context.scene
scene.render.fps = 30
rig.animation_data_create()


def clip(name, seconds, pose_fn, step=1):
    act = bpy.data.actions.new(name)
    act.use_fake_user = True
    rig.animation_data.action = act
    frames = round(seconds * 30)
    for f in list(range(0, frames, step)) + [frames]:
        t = (f % frames) / frames  # the last key repeats the first: seamless loop
        pose = pose_fn(t)
        for pb in rig.pose.bones:
            pb.rotation_euler = (sign[pb.name] * pose.get(pb.name, 0.0), 0,
                                 side_sign[pb.name] * pose.get(pb.name + "@side", 0.0))  # @side: + toward the right
            pb.location = (0, pose.get("bob", 0.0) if pb.name == "hips" else 0, 0)
            pb.keyframe_insert("rotation_euler", frame=f)
            pb.keyframe_insert("location", frame=f)
    rig.animation_data.action = None


tau = 2 * math.pi


def gait(t, thigh, knee, arm, elbow, lean, bob, knee_base):
    p = {}
    for sfx, ph in (("L", 0.0), ("R", 0.5)):
        s = math.sin(tau * (t + ph))
        swing_fwd = max(0.0, math.cos(tau * (t + ph)))  # leg moving forward: knee folds
        p["thigh." + sfx] = thigh * s
        p["shin." + sfx] = -(knee_base + knee * swing_fwd ** 1.5)
        p["foot." + sfx] = 0.25 * thigh * max(0.0, -s)
        other = "R" if sfx == "L" else "L"
        p["upper_arm." + other] = arm * s
        p["forearm." + other] = elbow + 0.3 * elbow * s
    p["hips"] = lean * 0.3
    p["chest"] = lean
    p["head"] = -lean * 0.8
    p["bob"] = bob * math.cos(2 * tau * t)
    return p


clip("idle", 3.0, lambda t: {"chest": 0.03 * math.sin(tau * t), "head": -0.02 * math.sin(tau * t),
                             "upper_arm.L": 0.03 * math.sin(tau * t), "upper_arm.R": 0.03 * math.sin(tau * t),
                             "forearm.L": 0.12, "forearm.R": 0.12, "bob": -0.008 + 0.006 * math.sin(tau * t)}, 3)
clip("walk", 1.0, lambda t: gait(t, 0.45, 0.9, 0.35, 0.25, 0.04, 0.02, 0.08), 2)
clip("run", 0.7, lambda t: gait(t, 0.8, 1.6, 0.75, 1.3, 0.2, 0.05, 0.25), 1)


# Directional locomotion (strafing and backpedalling while aiming; an animation graph's 2D blend space): the legs
# swing along the direction of travel (fx forward, sx right), sideways with a smaller stride and the feet kept apart
# so they never cross; the knee folds while a foot swings toward the direction of travel.
def gait_dir(t, fx, sx, thigh, side, knee, arm, elbow, lean, bob, knee_base):
    p = {}
    for sfx, ph, out in (("L", 0.0, -1.0), ("R", 0.5, 1.0)):
        s = math.sin(tau * (t + ph))
        swing = max(0.0, math.cos(tau * (t + ph)))
        p["thigh." + sfx] = thigh * fx * s
        p["thigh." + sfx + "@side"] = side * sx * s + out * 0.06 * abs(sx)
        p["shin." + sfx] = -(knee_base + knee * swing ** 1.5)
        p["foot." + sfx] = 0.25 * thigh * max(0.0, -s) * max(0.0, fx)
        other = "R" if sfx == "L" else "L"
        p["upper_arm." + other] = arm * fx * s
        p["forearm." + other] = elbow + 0.3 * elbow * s * abs(fx)
    p["hips"] = lean * 0.3 * fx
    p["chest"] = lean * max(fx, -0.5)
    p["head"] = -lean * 0.8 * max(fx, -0.5)
    p["bob"] = bob * math.cos(2 * tau * t)
    return p


for d, fx, sx in (("back", -1, 0), ("left", 0, -1), ("right", 0, 1)):
    clip("walk_" + d, 1.0, lambda t, fx=fx, sx=sx: gait_dir(t, fx, sx, 0.4, 0.2, 0.8, 0.2, 0.25, 0.04, 0.02, 0.08), 2)
    clip("run_" + d, 0.7, lambda t, fx=fx, sx=sx: gait_dir(t, fx, sx, 0.65, 0.3, 1.4, 0.5, 1.2, 0.15, 0.04, 0.25), 1)
# Turning in place: small alternating steps (the character controller does the turning).
clip("turn_step", 0.8, lambda t: {
    "thigh.L": 0.3 * max(0.0, math.sin(tau * t)), "shin.L": -0.6 * max(0.0, math.sin(tau * t)) - 0.08,
    "thigh.R": 0.3 * max(0.0, -math.sin(tau * t)), "shin.R": -0.6 * max(0.0, -math.sin(tau * t)) - 0.08,
    "forearm.L": 0.15, "forearm.R": 0.15, "bob": -0.01 + 0.01 * math.cos(2 * tau * t)}, 1)


# Ragdoll clips (engine/anim/ragdoll.cpp): getting up from the back / the front, and "brace", the pose a falling
# body's muscles reach for. Keys give each bone's rotation about the world X axis (degrees): for bones pointing up
# (hips, chest, head) + tilts the top backward; for bones hanging down (legs, arms) + swings them forward. A bone
# left out follows its parent; "thigh" means both thighs. "hips_y" is the pelvis height (m). The hips stay over the
# origin: lying, the body stretches out from there; standing, it is upright on it.
parent_of = {name: parent for name, _, _, parent in bones}
rest = {name: (head, tail) for name, head, tail, _ in bones}
axis_sign = {}  # +1 when the bone's local X is world +X (the sign measurement above, per pointing direction)
for name, (head, tail) in rest.items():
    down = tail[2] < head[2]
    axis_sign[name] = sign[name] if down else -sign[name]


def world_angles(key):
    w = {}
    for name, _, _, parent in bones:  # parents first
        short = name.split(".")[0]
        w[name] = key.get(name, key.get(short, w[parent] if parent else 0.0))
    return w


def key_clip(name, seconds, keys):
    act = bpy.data.actions.new(name)
    act.use_fake_user = True
    rig.animation_data.action = act
    frames = max(1, round(seconds * 30))
    for f in range(frames + 1):
        t = f / frames
        k = 0
        while k + 1 < len(keys) - 1 and keys[k + 1][0] <= t:
            k += 1
        (t0, a), (t1, b) = keys[k], keys[min(k + 1, len(keys) - 1)]
        u = 0.0 if t1 <= t0 else min(1.0, max(0.0, (t - t0) / (t1 - t0)))
        u = u * u * (3 - 2 * u)
        wa, wb = world_angles(a), world_angles(b)
        w = {n: wa[n] + (wb[n] - wa[n]) * u for n in wa}
        hy = a.get("hips_y", 0.92) + (b.get("hips_y", 0.92) - a.get("hips_y", 0.92)) * u
        hf = a.get("hips_f", 0.0) + (b.get("hips_f", 0.0) - a.get("hips_f", 0.0)) * u  # root motion: forward (m)
        for pb in rig.pose.bones:
            parent = parent_of[pb.name]
            local = w[pb.name] - (w[parent] if parent else 0.0)
            pb.rotation_euler = (axis_sign[pb.name] * math.radians(local), 0, 0)
            pb.location = (0, hy - 0.92, hips_fwd * hf) if pb.name == "hips" else (0, 0, 0)
            pb.keyframe_insert("rotation_euler", frame=f)
            pb.keyframe_insert("location", frame=f)
    rig.animation_data.action = None


stand = {"hips": 0, "forearm": 7, "hips_y": 0.92}
rise = {"hips": -20, "chest": -30, "head": -25, "thigh": 50, "shin": -15, "foot": 0, "upper_arm": 25,
        "forearm": 40, "hips_y": 0.75}
key_clip("getup_back", 2.0, [
    (0.0, {"hips": 90, "hips_y": 0.12}),                                              # flat on the back
    (0.3, {"hips": 20, "chest": 10, "head": 0, "thigh": 105, "shin": 60, "foot": 70,  # sit up, knees up
           "upper_arm": -35, "forearm": -30, "hips_y": 0.13}),
    (0.55, {"hips": -35, "chest": -50, "head": -20, "thigh": 120, "shin": -20, "foot": 0,  # tuck into a squat
            "upper_arm": 60, "forearm": 80, "hips_y": 0.27}),
    (0.8, rise),
    (1.0, stand)])
key_clip("getup_front", 2.2, [
    (0.0, {"hips": -90, "upper_arm": 10, "forearm": 30, "hips_y": 0.12}),            # flat on the front
    (0.35, {"hips": -70, "chest": -80, "head": -50, "thigh": 0, "shin": -90, "foot": -90,  # all fours
            "upper_arm": 0, "forearm": 0, "hips_y": 0.5}),
    (0.6, {"hips": -40, "chest": -60, "head": -10, "thigh": 110, "shin": -20, "foot": 0,  # sit back on the heels
           "upper_arm": 40, "forearm": 60, "hips_y": 0.33}),
    (0.8, rise),
    (1.0, stand)])
brace = {"hips": 0, "chest": -15, "head": -5, "thigh": 30, "shin": -10, "foot": 0, "upper_arm": 70, "forearm": 140,
         "hips_y": 0.92}
key_clip("brace", 0.5, [(0.0, brace), (1.0, brace)])
# Combat (engine/combat): "aim" is the upper-body pose for holding a gun out (both arms straight ahead; the engine
# pitches the spine toward the target), "cower" a crouch with the arms over the head (pedestrians under fire).
aim_pose = {"hips": 0, "chest": 0, "head": 0, "upper_arm": 86, "forearm": 90, "hips_y": 0.92}
key_clip("aim", 0.5, [(0.0, aim_pose), (1.0, aim_pose)])
# A long gun: leaning into it a little, the head down on the stock (the engine shoulders the gun with IK).
aim_rifle = {"hips": 0, "chest": -6, "head": -16, "upper_arm": 75, "forearm": 90, "hips_y": 0.92}
key_clip("aim_rifle", 0.5, [(0.0, aim_rifle), (1.0, aim_rifle)])
# Reloading (played through the reload, the engine moves the hands and the magazine): looking down at the gun.
reload_pose = {"hips": 0, "chest": -10, "head": -38, "upper_arm": 35, "forearm": 95, "hips_y": 0.92}
reload_late = {"hips": 0, "chest": -8, "head": -30, "upper_arm": 35, "forearm": 95, "hips_y": 0.92}
key_clip("reload", 1.0, [(0.0, stand), (0.12, reload_pose), (0.36, reload_late), (0.6, reload_pose),
                         (0.88, reload_pose), (1.0, stand)])
# Melee (weapons "fists" and "bat"): "guard" is fists up in front of the face (held while aiming), "punch" a right jab
# from it, "swing" an overhead blow with the right arm (the bat rides in that hand). The engine lands the blow at the
# weapon's hit_at (punch 0.17 s: arm straight; swing 0.38 s: arm coming down in front).
guard = {"hips": 0, "chest": -6, "head": -4, "upper_arm": 30, "forearm": 155, "hips_y": 0.9}
key_clip("guard", 0.5, [(0.0, guard), (1.0, guard)])
jab = dict(guard, **{"chest": -14, "upper_arm.R": 88, "forearm.R": 92, "upper_arm.L": 25, "forearm.L": 150})
key_clip("punch", 0.45, [(0.0, guard), (0.36, jab), (0.55, jab), (1.0, guard)])
wind = dict(guard, **{"chest": 10, "head": 0, "upper_arm.R": 165, "forearm.R": 215, "upper_arm.L": 40, "forearm.L": 110})
strike = dict(guard, **{"chest": -24, "head": -10, "upper_arm.R": 70, "forearm.R": 75, "upper_arm.L": 20,
                        "forearm.L": 60, "hips_y": 0.86})
follow = dict(guard, **{"chest": -18, "head": -8, "upper_arm.R": 25, "forearm.R": 30, "upper_arm.L": 15,
                        "forearm.L": 50, "hips_y": 0.87})
key_clip("swing", 0.7, [(0.0, guard), (0.3, wind), (0.54, strike), (0.72, follow), (1.0, guard)])
cower = {"hips": -25, "chest": -45, "head": -35, "thigh": 105, "shin": -25, "foot": 0, "upper_arm": 150,
         "forearm": 215, "hips_y": 0.5}
key_clip("cower", 0.6, [(0.0, stand), (0.35, cower), (1.0, cower)])


# Animation graphs (engine/anim/graph.cpp): "dive_roll" is a forward roll that travels 2.6 m with root motion (the
# hips move forward in the clip; the engine moves the character instead). Keys are body-relative here: "H" is the
# whole body's pitch (- = forward), the rest are each bone relative to its parent.
def body_key(H, rel, hips_y, f):
    k = {"hips": H, "hips_y": hips_y, "hips_f": f}
    k["chest"] = H + rel.get("chest", 0)
    k["head"] = k["chest"] + rel.get("head", 0)
    k["thigh"] = H + rel.get("thigh", 0)
    k["shin"] = k["thigh"] + rel.get("shin", 0)
    k["foot"] = k["shin"] + rel.get("foot", 0)
    k["upper_arm"] = k["chest"] + rel.get("upper_arm", 0)
    k["forearm"] = k["upper_arm"] + rel.get("forearm", 7)
    return k


tuck = {"chest": -30, "head": -40, "thigh": 125, "shin": -140, "upper_arm": 40, "forearm": 80}
key_clip("dive_roll", 1.2, [
    (0.0, body_key(0, {}, 0.92, 0.0)),
    (0.16, body_key(-35, {"chest": -15, "head": 15, "thigh": 60, "shin": -70, "upper_arm": 110, "forearm": 10}, 0.66, 0.45)),
    (0.36, body_key(-120, tuck, 0.4, 1.15)),
    (0.56, body_key(-230, tuck, 0.27, 1.7)),
    (0.72, body_key(-330, tuck, 0.29, 2.1)),   # over the shoulders, onto the feet
    # a squat leaning forward (past upright): thighs level, shins back to the ground
    (0.84, body_key(-385, {"chest": -20, "head": 15, "thigh": 115, "shin": -135, "upper_arm": 60, "forearm": 40}, 0.36, 2.45)),
    (1.0, body_key(-360, {}, 0.92, 2.6)),
])
# "wave": the right arm raised, the forearm waving (a layer masked to upper_arm.R plays it over anything).
clip("wave", 1.2, lambda t: {"upper_arm.R": 2.75, "forearm.R": 0.25 + 0.45 * math.sin(2 * tau * t)}, 1)
for pb in rig.pose.bones:
    pb.rotation_euler = (0, 0, 0)
    pb.location = (0, 0, 0)

bpy.ops.object.select_all(action="DESELECT")
rig.select_set(True)
man.select_set(True)
bpy.ops.export_scene.gltf(filepath=os.path.join(out_dir, "mannequin.glb"), export_format="GLB", export_yup=True,
                          export_animations=True, export_animation_mode="ACTIONS", export_skins=True)

# --- nature props for terrain scatter ---
# Low-poly, origin at the base center, Blender Z-up (exported Y-up). Shapes are jittered with a fixed seed.
rng = np.random.default_rng(7)


def solid(name, rgb, roughness=0.85):
    m = material(name, roughness=roughness)
    m.node_tree.nodes["Principled BSDF"].inputs["Base Color"].default_value = (*rgb, 1)
    return m


def jitter(obj, amount, flatten_bottom=None):
    me = obj.data
    for v in me.vertices:
        n = v.co.normalized() if v.co.length > 1e-6 else v.normal
        v.co += n * (rng.uniform(-amount, amount))
        if flatten_bottom is not None and v.co.z < flatten_bottom:
            v.co.z = flatten_bottom


def export(objs, name, smooth=True):
    bpy.ops.object.select_all(action="DESELECT")
    for o in objs:
        o.select_set(True)
    bpy.context.view_layer.objects.active = objs[0]
    if len(objs) > 1:
        bpy.ops.object.join()
    o = bpy.context.active_object
    o.name = name
    if smooth:
        bpy.ops.object.shade_smooth()
    bpy.ops.object.transform_apply(location=True, rotation=True, scale=True)
    bpy.ops.export_scene.gltf(filepath=os.path.join(out_dir, name + ".glb"), export_format="GLB", export_yup=True)


# pine: 11 m conifer
reset()
bark = solid("Bark", (0.16, 0.10, 0.06), 0.9)
needles = solid("Needles", (0.035, 0.075, 0.035), 0.8)
objs = []
bpy.ops.mesh.primitive_cone_add(vertices=8, radius1=0.28, radius2=0.08, depth=11, location=(0, 0, 5.5))
objs.append(bpy.context.active_object)
objs[-1].data.materials.append(bark)
for i, (z, r, h) in enumerate([(2.2, 2.6, 3.6), (4.4, 2.1, 3.2), (6.4, 1.6, 2.8), (8.2, 1.1, 2.4), (9.7, 0.6, 1.9)]):
    bpy.ops.mesh.primitive_cone_add(vertices=10, radius1=r, radius2=0.05, depth=h, location=(0, 0, z + h / 2))
    c = bpy.context.active_object
    jitter(c, 0.18)
    c.data.materials.append(needles)
    objs.append(c)
export(objs, "pine", smooth=False)

# broadleaf: 8 m deciduous tree, lumpy crown of jittered spheres
reset()
bark = solid("Bark", (0.20, 0.14, 0.09), 0.9)
leaves = solid("Leaves", (0.06, 0.12, 0.03), 0.75)
objs = []
bpy.ops.mesh.primitive_cone_add(vertices=8, radius1=0.35, radius2=0.18, depth=4.2, location=(0, 0, 2.1))
objs.append(bpy.context.active_object)
objs[-1].data.materials.append(bark)
for (x, y, z, r) in [(0, 0, 5.4, 2.4), (1.5, 0.4, 4.9, 1.7), (-1.4, 0.6, 5.0, 1.8), (0.3, -1.5, 5.1, 1.7),
                     (-0.4, 1.4, 6.2, 1.6), (0.6, 0.2, 6.9, 1.4)]:
    bpy.ops.mesh.primitive_ico_sphere_add(subdivisions=2, radius=r, location=(x, y, z))
    c = bpy.context.active_object
    jitter(c, r * 0.12)
    c.data.materials.append(leaves)
    objs.append(c)
export(objs, "broadleaf", smooth=False)

# bush: 1.2 m shrub
reset()
leaves = solid("BushLeaves", (0.07, 0.11, 0.035), 0.8)
objs = []
for (x, y, z, r) in [(0, 0, 0.45, 0.6), (0.45, 0.2, 0.35, 0.45), (-0.4, 0.25, 0.32, 0.42), (0.1, -0.45, 0.3, 0.4)]:
    bpy.ops.mesh.primitive_ico_sphere_add(subdivisions=2, radius=r, location=(x, y, z))
    c = bpy.context.active_object
    jitter(c, r * 0.15, flatten_bottom=0.0)
    c.data.materials.append(leaves)
    objs.append(c)
export(objs, "bush", smooth=False)

# rock: ~1.6 m boulder
reset()
stone = solid("Stone", (0.30, 0.28, 0.26), 0.8)
bpy.ops.mesh.primitive_ico_sphere_add(subdivisions=3, radius=0.8, location=(0, 0, 0.35))
c = bpy.context.active_object
c.scale = (1.0, 0.8, 0.6)
bpy.ops.object.transform_apply(location=False, rotation=False, scale=True)
for v in c.data.vertices:  # two octaves of lumps
    p = v.co
    v.co += p.normalized() * (0.12 * math.sin(p.x * 5.1 + p.y * 3.3) * math.cos(p.z * 4.2) + rng.uniform(-0.04, 0.04))
c.data.materials.append(stone)
export([c], "rock")

# --- car.glb ---
# Blender +Y is the car's front (exported to -Z). Wheels: radius 0.34 m, axle along X, hubs at (+-0.8, +-1.32, 0.34).
reset()
paint = solid("CarPaint", (0.8, 0.8, 0.8), 0.25)  # light: an entity's material color tints it
glass = solid("CarGlass", (0.04, 0.05, 0.06), 0.05)
glass.node_tree.nodes["Principled BSDF"].inputs["Metallic"].default_value = 0.4
trim = solid("CarTrim", (0.06, 0.06, 0.065), 0.6)
tire = solid("CarTire", (0.03, 0.03, 0.03), 0.9)
rim = solid("CarRim", (0.6, 0.6, 0.62), 0.3)
rim.node_tree.nodes["Principled BSDF"].inputs["Metallic"].default_value = 1.0


def lamp(name, rgb, strength):
    m = solid(name, rgb, 0.3)
    bsdf = m.node_tree.nodes["Principled BSDF"]
    bsdf.inputs["Emission Color"].default_value = (*rgb, 1)
    bsdf.inputs["Emission Strength"].default_value = strength
    return m


head_mat = lamp("CarHeadlight", (1.0, 0.95, 0.85), 4.0)
tail_mat = lamp("CarTaillight", (0.9, 0.05, 0.03), 3.0)
car_groups = {}


def piece(obj, mat, bone, bevel=0.0):
    if bevel > 0:
        b = obj.modifiers.new("bevel", "BEVEL")
        b.width = bevel
        b.segments = 3
        bpy.context.view_layer.objects.active = obj
        bpy.ops.object.modifier_apply(modifier="bevel")
    obj.data.materials.append(mat)
    car_groups.setdefault(bone, []).append(obj)


def box(loc, size, mat, bone="body", bevel=0.0):
    bpy.ops.mesh.primitive_cube_add(size=1, location=loc)
    o = bpy.context.active_object
    o.scale = size
    bpy.ops.object.transform_apply(location=False, rotation=False, scale=True)
    piece(o, mat, bone, bevel)
    return o


box((0, 0, 0.56), (1.78, 4.3, 0.56), paint, bevel=0.12)          # lower body
cabin = box((0, -0.25, 1.1), (1.56, 2.3, 0.56), glass, bevel=0.1)  # glasshouse
for v in cabin.data.vertices:  # taper the roof inward and shorten it front and back
    if v.co.z > 0.0:
        v.co.x *= 0.88
        v.co.y = v.co.y * 0.78 - 0.05
box((0, -0.3, 1.39), (1.3, 1.7, 0.05), paint, bevel=0.02)          # roof panel
box((0, 2.16, 0.45), (1.8, 0.14, 0.22), trim, bevel=0.04)          # bumpers
box((0, -2.16, 0.45), (1.8, 0.14, 0.22), trim, bevel=0.04)
for x in (-0.62, 0.62):
    box((x, 2.14, 0.72), (0.36, 0.06, 0.12), head_mat)
    box((x, -2.14, 0.74), (0.36, 0.06, 0.1), tail_mat)
wheels = {"wheel_fl": (-0.8, 1.32), "wheel_fr": (0.8, 1.32), "wheel_rl": (-0.8, -1.32), "wheel_rr": (0.8, -1.32)}
for name, (x, y) in wheels.items():  # Blender -X is the car's left (it faces +Y)
    bpy.ops.mesh.primitive_cylinder_add(vertices=24, radius=0.34, depth=0.22, location=(x, y, 0.34),
                                        rotation=(0, math.pi / 2, 0))
    o = bpy.context.active_object
    bpy.ops.object.shade_smooth()
    piece(o, tire, name)
    side = 1 if x > 0 else -1
    bpy.ops.mesh.primitive_cylinder_add(vertices=24, radius=0.22, depth=0.04, location=(x + side * 0.1, y, 0.34),
                                        rotation=(0, math.pi / 2, 0))
    piece(bpy.context.active_object, rim, name)
    for k in range(5):  # spokes, so the wheel visibly turns
        a = k * 2 * math.pi / 5
        box((x + side * 0.115, y + 0.12 * math.cos(a), 0.34 + 0.12 * math.sin(a)), (0.03, 0.05, 0.16), trim, name)
        o = bpy.context.active_object
        o.rotation_euler = (a + math.pi / 2, 0, 0)
        bpy.ops.object.transform_apply(location=False, rotation=True, scale=False)

objs = []
for bone, group in car_groups.items():
    for o in group:
        o.vertex_groups.new(name=bone).add(list(range(len(o.data.vertices))), 1.0, "REPLACE")
        objs.append(o)
bpy.ops.object.select_all(action="DESELECT")
for o in objs:
    o.select_set(True)
bpy.context.view_layer.objects.active = objs[0]
bpy.ops.object.join()
car = bpy.context.active_object
car.name = "Car"
bpy.ops.object.transform_apply(location=True, rotation=True, scale=True)
arm_data = bpy.data.armatures.new("CarRig")
rig = bpy.data.objects.new("CarRig", arm_data)
bpy.context.scene.collection.objects.link(rig)
bpy.context.view_layer.objects.active = rig
bpy.ops.object.mode_set(mode="EDIT")
root = arm_data.edit_bones.new("body")
root.head, root.tail, root.roll = (0, 0, 0.3), (0, 0, 0.9), 0
for name, (x, y) in wheels.items():  # bones point up: no rotation in the bind pose
    eb = arm_data.edit_bones.new(name)
    eb.head, eb.tail, eb.roll = (x, y, 0.34), (x, y, 0.64), 0
    eb.parent = root
bpy.ops.object.mode_set(mode="OBJECT")
car.parent = rig
car.modifiers.new("Rig", "ARMATURE").object = rig
bpy.ops.object.select_all(action="DESELECT")
rig.select_set(True)
car.select_set(True)
bpy.ops.export_scene.gltf(filepath=os.path.join(out_dir, "car.glb"), export_format="GLB", export_yup=True,
                          export_animations=False, export_skins=True)

# --- pistol.glb, rifle.glb (engine/combat) ---
# Origin at the top of the grip (where the hand holds it), barrel along Blender +Y (exported to -Z), grip down.
# Muzzles: pistol (0, 0.05, -0.2), rifle (0, 0.05, -0.62) in engine coordinates.
def gun_part(loc, size, mat, bevel=0.004):
    bpy.ops.mesh.primitive_cube_add(size=1, location=loc)
    o = bpy.context.active_object
    o.scale = size
    bpy.ops.object.transform_apply(location=False, rotation=False, scale=True)
    if bevel > 0:
        m = o.modifiers.new("bevel", "BEVEL")
        m.width = bevel
        m.segments = 2
        bpy.ops.object.modifier_apply(modifier="bevel")
    o.data.materials.append(mat)
    return o


reset()
steel = solid("GunSteel", (0.05, 0.05, 0.055), 0.35)
steel.node_tree.nodes["Principled BSDF"].inputs["Metallic"].default_value = 0.9
polymer = solid("GunGrip", (0.03, 0.03, 0.03), 0.7)
export([gun_part((0, 0.07, 0.045), (0.03, 0.2, 0.035), steel),         # slide
        gun_part((0, 0.07, 0.012), (0.028, 0.17, 0.03), polymer),     # frame
        gun_part((0, -0.01, -0.045), (0.028, 0.045, 0.11), polymer),  # grip
        gun_part((0, 0.03, -0.01), (0.006, 0.035, 0.02), steel, 0.0)], # trigger guard
       "pistol", smooth=False)

reset()
steel = solid("GunSteel", (0.05, 0.05, 0.055), 0.35)
steel.node_tree.nodes["Principled BSDF"].inputs["Metallic"].default_value = 0.9
polymer = solid("GunGrip", (0.035, 0.035, 0.03), 0.7)
export([gun_part((0, 0.12, 0.045), (0.045, 0.42, 0.06), steel),          # receiver
        gun_part((0, 0.46, 0.05), (0.018, 0.34, 0.018), steel, 0.0),     # barrel
        # (no magazine: the engine shows the weapon's `magazine` box so a reload can swap it)
        gun_part((0, -0.01, -0.04), (0.035, 0.045, 0.1), polymer),       # grip
        gun_part((0, -0.22, 0.03), (0.04, 0.26, 0.08), polymer),         # stock
        gun_part((0, 0.32, 0.045), (0.05, 0.2, 0.055), polymer)],        # handguard
       "rifle", smooth=False)

# --- bat.glb (engine/combat "bat") ---
# Grip at the origin (held near the knob), the barrel along Blender +Y (exported to -Z): 0.84 m, tapering 16 -> 33 mm.
reset()
wood = solid("BatWood", (0.42, 0.27, 0.14), 0.45)
grip = solid("BatGrip", (0.02, 0.02, 0.02), 0.8)
bpy.ops.mesh.primitive_cone_add(vertices=16, radius1=0.016, radius2=0.034, depth=0.68, location=(0, 0.42, 0),
                                rotation=(-math.pi / 2, 0, 0))
barrel = bpy.context.active_object
barrel.data.materials.append(wood)
bpy.ops.mesh.primitive_cylinder_add(vertices=16, radius=0.017, depth=0.2, location=(0, -0.0, 0), rotation=(-math.pi / 2, 0, 0))
handle = bpy.context.active_object
handle.data.materials.append(grip)
bpy.ops.mesh.primitive_cylinder_add(vertices=16, radius=0.024, depth=0.02, location=(0, -0.1, 0), rotation=(-math.pi / 2, 0, 0))
knob = bpy.context.active_object
knob.data.materials.append(wood)
export([barrel, handle, knob], "bat", smooth=True)

# --- crate.glb (cook / texture test: 1024 px colour, normal and metal/rough maps) ---
reset()
M = 1024
cy, cx = np.mgrid[0:M, 0:M] / M
plank = np.floor(cy * 5)
seam = np.minimum(np.abs(cy * 5 - np.round(cy * 5)), 1.0) < 0.035          # grooves between planks
edge = (cx < 0.07) | (cx > 0.93) | (cy < 0.07) | (cy > 0.93)               # the frame
rng = np.random.default_rng(7)
tone = rng.uniform(-0.05, 0.05, 5)[plank.astype(int) % 5]
grain = 0.05 * np.sin(cx * 140 + 6 * np.sin(cy * 23 + plank)) + 0.025 * np.sin(cx * 610 + plank * 3)
r = 0.52 + grain + tone
g = 0.34 + grain * 0.8 + tone * 0.8
b = 0.18 + grain * 0.4
col = np.stack([r, g, b], -1)
col = np.where(edge[..., None], col * 0.62, col)
col = np.where(seam[..., None] & ~edge[..., None], col * 0.35, col)
nails = np.zeros_like(cx, dtype=bool)
for nx in (0.035, 0.965):
    for ny in np.linspace(0.035, 0.965, 6):
        nails |= (cx - nx) ** 2 + (cy - ny) ** 2 < 0.0102 ** 2
col = np.where(nails[..., None], np.array([0.32, 0.32, 0.34]), col)
base = np.concatenate([np.clip(col, 0, 1), np.ones_like(cx)[..., None]], -1)
height = np.where(seam & ~edge, 0.0, 1.0) + np.where(edge, 0.6, 0.0) + grain * 0.6 + np.where(nails, 0.9, 0.0)
dx = np.gradient(height, axis=1) * 3
dy = np.gradient(height, axis=0) * 3
n = np.stack([-dx, dy, np.ones_like(dx)], -1)
n /= np.linalg.norm(n, axis=-1, keepdims=True)
normal = np.concatenate([n * 0.5 + 0.5, np.ones_like(cx)[..., None]], -1)
rough = np.clip(0.72 + grain * 1.5 - np.where(nails, 0.4, 0), 0, 1)
metal = np.where(nails, 1.0, 0.0)
mr = np.stack([np.ones_like(cx), rough, metal, np.ones_like(cx)], -1)   # glTF: G roughness, B metallic

bpy.ops.mesh.primitive_cube_add(size=0.9, location=(0, 0, 0.45))
obj = bpy.context.active_object
obj.name = "WoodCrate"
bev = obj.modifiers.new("bevel", "BEVEL")
bev.width = 0.012
bev.segments = 2
bpy.ops.object.modifier_apply(modifier="bevel")
bpy.ops.object.mode_set(mode="EDIT")
bpy.ops.mesh.select_all(action="SELECT")
bpy.ops.uv.reset()  # every face gets the whole texture (bevel strips too)
bpy.ops.object.mode_set(mode="OBJECT")
mat = material("WoodCrate", make_image("crate_wood_base", base), make_image("crate_wood_normal", normal, "Non-Color"))
nt = mat.node_tree
bsdf = nt.nodes["Principled BSDF"]
mr_tex = nt.nodes.new("ShaderNodeTexImage")
mr_tex.image = make_image("crate_wood_mr", mr, "Non-Color")
sep = nt.nodes.new("ShaderNodeSeparateColor")
nt.links.new(mr_tex.outputs["Color"], sep.inputs["Color"])
nt.links.new(sep.outputs["Green"], bsdf.inputs["Roughness"])
nt.links.new(sep.outputs["Blue"], bsdf.inputs["Metallic"])
obj.data.materials.append(mat)
bpy.ops.export_scene.gltf(filepath=os.path.join(out_dir, "crate.glb"), export_format="GLB", export_tangents=True,
                          export_yup=True)

print("wrote", os.listdir(out_dir))
