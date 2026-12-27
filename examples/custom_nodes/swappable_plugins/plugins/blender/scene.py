"""Runs inside the network-disabled container. Only data enters the scene API."""
import json
from pathlib import Path
import bpy
from mathutils import Vector

op = Path("op").read_text()
spec = json.loads(Path("scene.json").read_text())
colors = {"red": (0.83, .025, .045), "blue": (.025, .12, .8), "green": (.02, .53, .14),
          "orange": (.97, .28, .018), "purple": (.38, .06, .8)}
if op == "blender.build":
    bpy.ops.wm.read_factory_settings(use_empty=True)
    scene = bpy.context.scene
    scene.render.engine = "CYCLES"
    scene.cycles.samples = 32
    scene.cycles.max_bounces = 0
    scene.cycles.use_denoising = False
    scene.world = bpy.data.worlds.new("Studio")
    scene.world.use_nodes = True
    scene.world.cycles.sampling_method = "NONE"
    scene.world.node_tree.nodes["Background"].inputs[0].default_value = (0, 0, 0, 1)
    scene.view_settings.view_transform = "Standard"
    bpy.ops.object.camera_add(location=(0, -9, 4))
    scene.camera = camera = bpy.context.object
    camera.rotation_euler = (-camera.location).to_track_quat("-Z", "Y").to_euler()
    camera.data.type = "ORTHO"
    camera.data.ortho_scale = 5.6
    # A single key and a constant fill work on CPU builds without a denoiser.
    bpy.ops.object.light_add(type="SUN", location=(-3, -4, 7))
    light = bpy.context.object
    light.rotation_euler = (-light.location).to_track_quat("-Z", "Y").to_euler()
    light.data.energy, light.data.angle = 3.6, .045

    def studio_material(name, tint, fill, roughness):
        mat = bpy.data.materials.new(name)
        mat.use_nodes = True
        mat.cycles.emission_sampling = "NONE"
        surface = mat.node_tree.nodes["Principled BSDF"]
        surface.inputs["Base Color"].default_value = (*tint, 1)
        surface.inputs["Emission Color"].default_value = (*tint, 1)
        surface.inputs["Emission Strength"].default_value = fill
        surface.inputs["Roughness"].default_value = roughness
        return mat

    bpy.ops.mesh.primitive_plane_add(size=40, location=(0, 0, -.91))
    floor = studio_material("Studio floor", (.32, .32, .32), 2.42, 1.)
    bpy.context.object.data.materials.append(floor)
    for side, x in (("left", -1.25), ("right", 1.25)):
        shape, color = spec[side]["shape"], spec[side]["color"]
        if shape == "cube":
            bpy.ops.mesh.primitive_cube_add(size=1.65, rotation=(0, 0, .22))
        elif shape == "sphere":
            bpy.ops.mesh.primitive_uv_sphere_add(segments=48, ring_count=24, radius=.91)
            bpy.ops.object.shade_smooth()
        else:
            bpy.ops.mesh.primitive_cylinder_add(vertices=48, radius=.8, depth=1.75)
        obj = bpy.context.object
        obj.location = Vector((x, 0, obj.dimensions.z / 2 - .91))
        obj.name = side
        mat = studio_material(color, colors[color], .27, .42)
        obj.data.materials.append(mat)
    bpy.ops.wm.save_as_mainfile(filepath=str(Path("scene.blend").resolve()))
else:
    bpy.ops.wm.open_mainfile(filepath=str(Path("scene.blend").resolve()), use_scripts=False)
    scene = bpy.context.scene
    preview = op == "blender.preview"
    size = 384 if preview else 768
    if preview:
        scene.cycles.samples = 8
    scene.render.resolution_x = scene.render.resolution_y = size
    scene.render.resolution_percentage = 100
    scene.render.image_settings.file_format = "PNG"
    scene.render.filepath = str(Path("preview.png" if preview else "output.png").resolve())
    bpy.ops.render.render(write_still=True)
observed = {}
for side in ("left", "right"):
    obj = scene.objects[side]
    shape = {8: "cube", 96: "cylinder", 1106: "sphere"}[len(obj.data.vertices)]
    assert (obj.location.x < 0) == (side == "left")
    observed[side] = {"shape": shape, "color": obj.active_material.name.split(".")[0]}
Path("report.json").write_text(json.dumps({"scene": observed, "verified": observed == spec}))
