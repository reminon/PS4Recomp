#!/usr/bin/env python3
"""Regenerates pkg/runtime/modules/libSceGnmDriver/ps4_gnm_resources_core.cpp and
ps4_gnm_mtl_shim.h from ps4_gnm_resources.mm (see the header of the generated .cpp)."""
import os, re, sys

D = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'pkg', 'runtime', 'modules', 'libSceGnmDriver')
SRC = os.path.join(D, 'ps4_gnm_resources.mm')
BEGIN_MARK = '// 1. Formats'
END_MARK = '// 5. Readback conversion + texture cache'
OBJC = re.compile(r'MTLSamplerDescriptor|MTLRenderPipeline|MTLDepthStencilDescriptor|MTLViewport\b|MTLScissorRect|id<MTL|'
                  r'@autoreleasepool|MTLTextureSwizzleChannels|NSUInteger|dispatch_')

lines = open(SRC).read().split('\n')
b = next(i for i, l in enumerate(lines) if l.strip() == BEGIN_MARK) - 1  # the === line above
e = next(i for i, l in enumerate(lines) if l.strip() == END_MARK) - 1
region = lines[b:e]

# top-level blocks: a block ends where the brace depth returns to 0 on a line ending a statement
blocks, cur, depth = [], [], 0
for l in region:
    cur.append(l)
    depth += l.count('{') - l.count('}')
    s = l.strip()
    if depth == 0 and (s.endswith('}') or s.endswith(';') or s == '' or s.startswith('//')):
        blocks.append('\n'.join(cur)); cur = []
if cur: blocks.append('\n'.join(cur))

kept, dropped = [], []
for blk in blocks:
    (dropped if OBJC.search(blk) else kept).append(blk)
text = '\n'.join(kept).replace('@available(macOS 14.0, *)', '(false)')
if '@available' in text or '@autoreleasepool' in text:
    sys.exit('Objective-C left in the portable part')

HDR = open(os.path.join(os.path.dirname(os.path.abspath(__file__)), 'split_gnm_resources.hdr')).read()
open(os.path.join(D, 'ps4_gnm_resources_core.cpp'), 'w').write(HDR + text + '\n\n} // namespace ps4gnm\n\n#endif\n')
print('kept %d blocks, dropped %d:' % (len(kept), len(dropped)))
for d in dropped:
    first = [x for x in d.split('\n') if x.strip() and not x.strip().startswith('//')]
    print('  ', first[0][:90] if first else '')
