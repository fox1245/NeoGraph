# Blender in Docker

Start with blender.inspect_scene. Call blender.build with a complete scene.
The arguments object has two keys, left and right. Each takes an object with
shape (cube, sphere or cylinder) and color (red, green, blue, orange or purple).
Use {} for every other operation. The camera looks along +Y. Negative X is left.
Request blender.preview and check the actual geometry report and preview against
the goal. Rebuild if necessary. Use blender.render_final only after the desired
composition is visible. Return unsupported for other modeling tasks.
