#!/usr/bin/env python3
"""Flip a PE executable's Subsystem field to WINDOWS_GUI.

zig cc links Windows binaries with the console subsystem and filters the
`/SUBSYSTEM` linker argument, so Word.exe would otherwise flash a console
window alongside the app window. This tiny post-link fixup sets the
Subsystem field in the PE optional header to IMAGE_SUBSYSTEM_WINDOWS_GUI.

Usage: python3 set-subsystem.py <path-to-exe>
"""

import struct
import sys

IMAGE_SUBSYSTEM_WINDOWS_GUI = 2


def main() -> int:
    if len(sys.argv) != 2:
        print("usage: set-subsystem.py <exe>", file=sys.stderr)
        return 1
    path = sys.argv[1]
    with open(path, "rb") as f:
        data = bytearray(f.read())
    if data[:2] != b"MZ":
        print("not a PE file", file=sys.stderr)
        return 1
    pe = struct.unpack_from("<I", data, 0x3C)[0]
    if data[pe : pe + 4] != b"PE\x00\x00":
        print("bad PE signature", file=sys.stderr)
        return 1
    subsystem_off = pe + 0x5C  # OptionalHeader.Subsystem (PE32+)
    old = struct.unpack_from("<H", data, subsystem_off)[0]
    struct.pack_into("<H", data, subsystem_off, IMAGE_SUBSYSTEM_WINDOWS_GUI)
    with open(path, "wb") as f:
        f.write(data)
    print(f"subsystem: {old} -> {IMAGE_SUBSYSTEM_WINDOWS_GUI}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
