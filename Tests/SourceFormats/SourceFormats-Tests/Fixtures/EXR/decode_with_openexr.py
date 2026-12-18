# Loads EXR files through Blender's OpenEXR and saves each as an uncompressed 32-bit float EXR, OpenEXR's own decode of it, named
# <name>_openexr.exr. Run with: blender -b --factory-startup --python decode_with_openexr.py -- <output folder> <exr>...
import bpy, sys, os
args = sys.argv[sys.argv.index('--') + 1:]
out = args[0]
scene = bpy.context.scene
scene.view_settings.view_transform = 'Standard'
scene.view_settings.look = 'None'
settings = scene.render.image_settings
settings.file_format = 'OPEN_EXR'
settings.color_depth = '32'
settings.exr_codec = 'NONE'
for path in args[1:]:
    img = bpy.data.images.load(path)
    img.colorspace_settings.name = 'Non-Color'
    img.alpha_mode = 'PREMUL'
    settings.color_mode = 'RGBA'
    name = os.path.splitext(os.path.basename(path))[0] + '_openexr.exr'
    img.save_render(os.path.join(out, name), scene=scene)
print('DONE')
