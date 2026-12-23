# SPDX-License-Identifier: MIT
"""Gzip a web file for embedding: /* */ comments dropped (the source keeps them for maintainers),
mtime 0, so the same source gives the same bytes (stable ETag).

usage: gzip_asset.py <in> <out> [max_gzip_bytes]
"""
import gzip
import re
import sys

src, dst = sys.argv[1], sys.argv[2]
text = open(src, encoding='utf-8').read()
# A comment that fills its lines goes with them; one after code leaves the line break.
comment = re.compile(r'^[ \t]*/\*.*?\*/[ \t]*\n|/\*.*?\*/', re.S | re.M)
for m in comment.finditer(text):
    # A /* inside a string would be cut out of it: refuse rather than break the file.
    line = text[text.rfind('\n', 0, m.start()) + 1:m.start()]
    if any(line.count(q) % 2 for q in '\'"`'):
        sys.exit('esp32_iap: %s line %d: /* inside a string' % (src, text.count('\n', 0, m.start()) + 1))
data = gzip.compress(comment.sub('', text).encode('utf-8'), 9, mtime=0)
if len(sys.argv) > 3 and len(data) > int(sys.argv[3]):
    sys.exit('esp32_iap: %s is %d bytes gzipped, over its budget of %s' % (src, len(data), sys.argv[3]))
open(dst, 'wb').write(data)
