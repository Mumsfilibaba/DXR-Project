# Writes noise_<depth>_<codec>.exr: 256 x 32 pixels, one PIZ chunk, of noisy red, green and blue and an alpha gradient, so lossless codecs meet many
# distinct values (long Huffman codes and PIZ's 16-bit wavelet) next to long runs. Run with:
# blender -b --factory-startup --python write_exr_noise_fixtures.py -- <output folder>
import bpy, sys, os, random
out = sys.argv[sys.argv.index('--') + 1]
W, H = 256, 32
random.seed(20261218)

scene = bpy.context.scene
scene.view_settings.view_transform = 'Standard'
scene.view_settings.look = 'None'

img = bpy.data.images.new("noise", W, H, alpha=True, float_buffer=True)
img.colorspace_settings.name = 'Non-Color'
pixels = []
for y in range(H):
    for x in range(W):
        pixels += [random.uniform(-4.0, 4.0), random.uniform(0.0, 1.0), random.uniform(0.0, 16.0), x / (W - 1)]
img.pixels = pixels

settings = scene.render.image_settings
settings.file_format = 'OPEN_EXR'
settings.color_mode = 'RGBA'
codecs = [c.identifier for c in settings.bl_rna.properties['exr_codec'].enum_items]
for depth in ['16', '32']:
    settings.color_depth = depth
    for codec in [c for c in codecs if not (depth == '32' and c.startswith('B44'))]:
        settings.exr_codec = codec
        img.save_render(os.path.join(out, f"noise_{'half' if depth == '16' else 'float'}_{codec.lower()}.exr"), scene=scene)
print('DONE')
