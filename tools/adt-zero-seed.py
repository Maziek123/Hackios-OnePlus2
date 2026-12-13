#!/usr/bin/env python3
"""adt-zero-seed.py: git clean filter for out/op2-hardware.adt (2026-12-13).

tools/mkadt.py puts 64 fresh bytes from os.urandom in /chosen "random-seed" on every build (the kernel's first
entropy), so the built file differs each time and the seed should not be published. As a clean filter this stores
the ADT in git with that value zeroed; the file on disk keeps its real seed, and a new seed no longer shows as a
change. The build never reads the stored copy: tools/build-ios15-i2.sh runs mkadt.py again each time.

Reads the ADT on stdin, writes it to stdout. A property is a 32-byte NUL-padded name, a little-endian u32 length
(bit 31 a flag), then the value: only a value whose whole name field is "random-seed" and that fits inside the file
is zeroed. Anything else (or a file without that property) passes through unchanged.

Set up once per clone (git config is not part of the repo):
    git config filter.adtseed.clean "python3 tools/adt-zero-seed.py"
    git config filter.adtseed.smudge cat
"""
import struct
import sys

NAME = b'random-seed'.ljust(32, b'\0')


def zero_seed(data: bytes) -> bytes:
    buf = bytearray(data)
    at = buf.find(NAME)
    while at != -1:
        if at + 36 <= len(buf):
            length = struct.unpack_from('<I', buf, at + 32)[0] & 0x7fffffff
            start = at + 36
            if 0 < length <= 4096 and start + length <= len(buf):
                buf[start:start + length] = bytes(length)
        at = buf.find(NAME, at + 1)
    return bytes(buf)


if __name__ == '__main__':
    sys.stdout.buffer.write(zero_seed(sys.stdin.buffer.read()))
