# Exports Blender's default scene, a cube with its material, a camera and a light, as blender_scene.usda and blender_scene.usdc, which the
# reader's tests read as the same layer. Run with: blender -b --factory-startup --python write_blender_usd_fixtures.py -- <fixture folder>
import bpy, sys, os
folder = sys.argv[sys.argv.index('--') + 1]
for extension in ('usda', 'usdc'):
    bpy.ops.wm.usd_export(filepath=os.path.join(folder, 'blender_scene.' + extension), export_materials=True)
print('DONE')
