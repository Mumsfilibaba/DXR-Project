# Reads EXR files through Blender's OpenImageIO, which turns luminance/chroma images into RGB with OpenEXR's own RGBA reader (Blender's image
# loader can't open them), and saves each as an uncompressed half EXR of what it read, named <name>_openexr.exr, OpenEXR's decode of it.
# Run with: blender -b --factory-startup --python decode_with_openimageio.py -- <output folder> <exr>...
import sys, os
import OpenImageIO as oiio
args = sys.argv[sys.argv.index('--') + 1:]
out = args[0]
for path in args[1:]:
    source = oiio.ImageInput.open(path)
    spec = source.spec()
    pixels = source.read_image('float')
    source.close()

    target = os.path.join(out, os.path.splitext(os.path.basename(path))[0] + '_openexr.exr')
    written = oiio.ImageSpec(spec.width, spec.height, spec.nchannels, 'half')
    written.x, written.y = spec.x, spec.y
    written.full_x, written.full_y, written.full_width, written.full_height = spec.full_x, spec.full_y, spec.full_width, spec.full_height
    written.channelnames = spec.channelnames
    written.attribute('compression', 'none')
    output = oiio.ImageOutput.create(target)
    if not output.open(target, written) or not output.write_image(pixels):
        raise RuntimeError(output.geterror())
    output.close()
    print(target, list(spec.channelnames))
print('DONE')
