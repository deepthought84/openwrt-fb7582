#!/usr/bin/env python3
"""Pack a payload (e.g. zImage + appended DTB) as an EVA raw image (magic 0xfeed9112) for RAM boot.

Format (EVA 1.3031 FUN_00f63424): magic; chunks {len, load addr, data[len], checksum};
checksum = -(len + addr + sum of data bytes) mod 2^32; end chunk {0, entry}.
usage: mkeva-raw.py <out> <load addr> <entry> <file> [file ...]   (files are concatenated)
"""
import struct, sys
out, load, entry = sys.argv[1], int(sys.argv[2], 0), int(sys.argv[3], 0)
data = b''.join(open(f, 'rb').read() for f in sys.argv[4:])
# tests 34-36 (2026-12-05): every image with more than 4 MiB payload failed (EVA STOR timeout / 425 retries,
# then no boot); all smaller ones booted
if len(data) > 0x400000:
    raise SystemExit('payload %d bytes > 4 MiB: EVA RAM boot fails above that (tests 34-36)' % len(data))
cs = (-(len(data) + load + sum(data))) & 0xffffffff
img = struct.pack('<III', 0xfeed9112, len(data), load) + data + struct.pack('<III', cs, 0, entry)
open(out, 'wb').write(img)
print('%s: %d bytes payload at %#x, entry %#x, checksum %#x' % (out, len(data), load, entry, cs))
