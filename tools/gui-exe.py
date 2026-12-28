#!/usr/bin/env python3
"""Marks a Windows program as a window program, so no console opens behind it."""
import struct, sys
with open(sys.argv[1], "r+b") as f:
    f.seek(0x3C); pe = struct.unpack("<I", f.read(4))[0]
    f.seek(pe)
    assert f.read(4) == b"PE\0\0"
    f.seek(pe + 24 + 68)
    assert struct.unpack("<H", f.read(2))[0] in (2, 3)
    f.seek(pe + 24 + 68); f.write(struct.pack("<H", 2))
