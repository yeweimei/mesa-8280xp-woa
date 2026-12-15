import sys, struct, pathlib
out = sys.argv[1]
entries = []
for name, path in zip(['tri_vert_spv','tri_frag_spv','comp_spv'], sys.argv[2:]):
    data = pathlib.Path(path).read_bytes()
    words = struct.unpack('<%dI' % (len(data)//4), data)
    entries.append((name, words))
with open(out, 'w') as f:
    f.write('#pragma once\n#include <stdint.h>\n')
    for name, words in entries:
        f.write('static const uint32_t %s[] = {\n' % name)
        for i in range(0, len(words), 8):
            f.write('  ' + ', '.join('0x%08x' % w for w in words[i:i+8]) + ',\n')
        f.write('};\n')
        f.write('#define %s_len %d\n' % (name, len(words)))
