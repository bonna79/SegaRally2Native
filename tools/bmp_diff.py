#!/usr/bin/env python3
"""Compares two pictures saved by the game (out/capture.bmp, 32-bit BMP).

    python3 tools/bmp_diff.py before.bmp after.bmp [diff.bmp]

Prints how many pixels differ and by how much (0-255 per colour), and with a
third name saves a picture of the differences, magnified 32 times (black: the
same)."""
import struct
import sys


def load(path):
    with open(path, "rb") as f:
        data = f.read()
    if data[:2] != b"BM":
        sys.exit(f"{path}: not a BMP")
    offset = struct.unpack_from("<I", data, 10)[0]
    w, h = struct.unpack_from("<ii", data, 18)
    bits = struct.unpack_from("<H", data, 28)[0]
    if bits != 32:
        sys.exit(f"{path}: {bits}-bit, expected 32")
    return w, abs(h), data[:offset], data[offset:offset + w * abs(h) * 4]


def main():
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    wa, ha, header, a = load(sys.argv[1])
    wb, hb, _, b = load(sys.argv[2])
    if (wa, ha) != (wb, hb):
        sys.exit(f"different sizes: {wa}x{ha} and {wb}x{hb}")
    differing = 0
    largest = 0
    total = 0
    diff = bytearray(len(a))
    for i in range(0, len(a), 4):
        d = max(abs(a[i] - b[i]), abs(a[i + 1] - b[i + 1]), abs(a[i + 2] - b[i + 2]))
        if d:
            differing += 1
            total += d
            largest = max(largest, d)
            for c in range(3):
                diff[i + c] = min(255, abs(a[i + c] - b[i + c]) * 32)
        diff[i + 3] = 255
    pixels = wa * ha
    print(f"{wa}x{ha}: {differing} of {pixels} pixels differ ({100.0 * differing / pixels:.3f}%)")
    if differing:
        print(f"largest difference {largest} of 255, average where they differ {total / differing:.2f}")
    else:
        print("identical")
    if len(sys.argv) > 3:
        with open(sys.argv[3], "wb") as f:
            f.write(header + bytes(diff))
        print(f"differences (x32): {sys.argv[3]}")


main()
