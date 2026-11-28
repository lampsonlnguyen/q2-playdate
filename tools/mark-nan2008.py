#!/usr/bin/env python3
"""Set the NaN2008 flag in a MIPS ELF header.

Go builds the itch.io helper as a soft-float MIPS binary (it never touches
the FPU) but marks it legacy NaN, and the Q2's kernel only runs NaN2008
programs. The helper has no hardware floating-point ABI to mismatch, so
the flag is set after the build.

usage: mark-nan2008.py BINARY
"""
import struct
import sys

EF_MIPS_NAN2008 = 0x400

with open(sys.argv[1], "r+b") as stream:
    header = stream.read(52)
    if header[:6] != b"\x7fELF\x01\x01" or struct.unpack_from("<H", header, 18)[0] != 8:
        sys.exit("not a 32-bit little-endian MIPS ELF")
    flags = struct.unpack_from("<I", header, 36)[0]
    stream.seek(36)
    stream.write(struct.pack("<I", flags | EF_MIPS_NAN2008))
