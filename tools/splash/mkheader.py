import sys, zlib, numpy as np
from PIL import Image
png, out, transpose, label = sys.argv[1], sys.argv[2], int(sys.argv[3]), sys.argv[4]
im = np.array(Image.open(png)); h, w = im.shape[:2]
data = zlib.compress(im.tobytes(), 9)
with open(out, 'w') as f:
    f.write('#pragma once\n\n// The opening title for the %s version: "RETRO 16-BIT VR" over the\n' % label)
    f.write('// console\'s name, premultiplied RGBA, zlib-compressed.  Made by\n// tools/splash/logo.py; regenerate rather than edit.\n\n#include <cstdint>\n\nnamespace splash {\n\n')
    f.write('constexpr int kLogoWidth = %d;\nconstexpr int kLogoHeight = %d;\n' % (w, h))
    f.write('// Rows above this are the title, from here down the console\'s name.\nconstexpr int kLogoSplitRow = 323;\n')
    f.write('// Semitones the opening sound is shifted by, so each version has its own.\nconstexpr float kSoundTranspose = %d.0f;\n\n' % transpose)
    f.write('const uint8_t kLogoData[] = {\n')
    for i in range(0, len(data), 24):
        f.write('\t' + ','.join(str(b) for b in data[i:i+24]) + ',\n')
    f.write('};\n\n} // namespace splash\n')
print(out, len(data))
