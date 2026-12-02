# SPDX-License-Identifier: AGPL-3.0-or-later
# Writes a 128x128 RGBA PNG about as heavy to decode as a photo avatar (~50 KB), for hub_bench.cpp.
import random
import struct
import sys
import zlib

random.seed(1)
N = 128
raw = b"".join(
    b"\0" + bytes(v for x in range(N) for v in ((x * 2 + random.randrange(24)) & 255, (y * 2 + random.randrange(24)) & 255,
                                                (x + y + random.randrange(24)) & 255, 255))
    for y in range(N))


def chunk(kind, data):
    return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data))


with open(sys.argv[1], "wb") as out:
    out.write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", N, N, 8, 6, 0, 0, 0)) +
              chunk(b"IDAT", zlib.compress(raw)) + chunk(b"IEND", b""))
