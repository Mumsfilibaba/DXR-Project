# Writes 37 x 21 pictures with a formula per channel, RGBA and grey, half and float, in every codec Blender's OpenEXR writes, for the reader to
# match against the formula. Run in Blender 5.2: blender --background --factory-startup --python write_exr_fixtures.py -- <fixture folder>
import bpy, sys, os
out = sys.argv[sys.argv.index('--') + 1]
W, H = 37, 21

def value(x, y, c):
    if c == 0: return x / (W - 1)
    if c == 1: return y / (H - 1)
    if c == 2: return ((x * 7 + y * 13) % 17) / 16.0 * 4.0 - 1.0
    return 0.25 + 0.5 * ((x + y) % 2)

scene = bpy.context.scene
scene.view_settings.view_transform = 'Standard'
scene.view_settings.look = 'None'
scene.display_settings.display_device = 'sRGB'
scene.sequencer_colorspace_settings.name = 'Non-Color'

img = bpy.data.images.new("fixture", W, H, alpha=True, float_buffer=True)
img.colorspace_settings.name = 'Non-Color'
img.pixels = [value(x, y, c) for y in range(H) for x in range(W) for c in range(4)]

settings = scene.render.image_settings
settings.file_format = 'OPEN_EXR'
codecs = [c.identifier for c in settings.bl_rna.properties['exr_codec'].enum_items]
print('CODECS', codecs)
for mode in ['RGBA', 'BW']:
    settings.color_mode = mode
    for depth in ['16', '32']:
        settings.color_depth = depth
        for codec in [c for c in codecs if not (depth == '32' and c.startswith('B44'))]:
            settings.exr_codec = codec
            name = f"{mode.lower()}_{'half' if depth == '16' else 'float'}_{codec.lower()}.exr"
            img.save_render(os.path.join(out, name), scene=scene)
print('DONE')
