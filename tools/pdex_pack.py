#!/usr/bin/env python3
"""Pack an ARM ELF linked at address 0 into a Playdate pdex.bin, as pdc
does for C games (format per Cranked's loader, github.com/TheLogicMaster/
Cranked, MIT): 16-byte magic "Playdate PDX", 16-byte MD5 of the payload,
u32 image size (code + data), u32 program size (code + data + BSS), u32 entry offset
(eventHandlerShim, else eventHandler), u32 relocation count, then the
zlib-compressed payload: the loaded image followed by the offsets of the
words to rebase (R_ARM_ABS32 targets).

Used for q2-playdate's own test games; real games come from pdc.

Usage: pdex_pack.py <game.elf> <bundle dir>
"""
import hashlib
import struct
import sys
import zlib
from pathlib import Path

R_ARM_ABS32 = 2
R_ARM_TARGET1 = 38


def main():
    elf = Path(sys.argv[1]).read_bytes()
    out = Path(sys.argv[2])
    assert elf[:4] == b"\x7fELF" and elf[4] == 1 and elf[5] == 1, "need ELF32 LE"
    (e_phoff, e_shoff) = struct.unpack_from("<II", elf, 0x1C)
    e_phentsize, e_phnum, e_shentsize, e_shnum, e_shstrndx = struct.unpack_from("<HHHHH", elf, 0x2A)
    sections = []
    for i in range(e_shnum):
        sections.append(struct.unpack_from("<IIIIIIIIII", elf, e_shoff + i * e_shentsize))
    shstr = sections[e_shstrndx]

    def name(off, table):
        start = table[4] + off
        return elf[start:elf.index(b"\0", start)].decode()

    image = bytearray()
    program = 0
    for i in range(e_phnum):
        p_type, p_offset, p_vaddr, _, p_filesz, p_memsz, _, _ = struct.unpack_from(
            "<IIIIIIII", elf, e_phoff + i * e_phentsize)
        if p_type != 1:
            continue
        end = p_vaddr + p_filesz
        if len(image) < end:
            image.extend(bytes(end - len(image)))
        image[p_vaddr:end] = elf[p_offset:p_offset + p_filesz]
        program = max(program, p_vaddr + p_memsz)

    entry = None
    relocs = []
    for sec in sections:
        sh_name, sh_type, _, sh_addr, sh_offset, sh_size, sh_link, sh_info, _, sh_entsize = sec
        if sh_type == 2:  # SYMTAB
            strtab = sections[sh_link]
            for k in range(sh_size // 16):
                st_name, st_value, _, _, _, _ = struct.unpack_from("<IIIBBH", elf, sh_offset + 16 * k)
                sym = name(st_name, strtab)
                if sym == "eventHandlerShim" or (sym == "eventHandler" and entry is None):
                    entry = st_value & ~1
        if sh_type == 9:  # REL
            target = sections[sh_info]
            if not (target[2] & 2):  # SHF_ALLOC
                continue
            for k in range(sh_size // 8):
                r_offset, r_info = struct.unpack_from("<II", elf, sh_offset + 8 * k)
                if r_info & 0xFF in (R_ARM_ABS32, R_ARM_TARGET1):
                    relocs.append(r_offset)
    assert entry is not None, "no eventHandler"
    payload = bytes(image) + b"".join(struct.pack("<I", r) for r in reversed(relocs))
    header = (b"Playdate PDX" + bytes(4) + hashlib.md5(payload).digest() +
              struct.pack("<IIII", len(image), program, entry, len(relocs)))
    out.mkdir(parents=True, exist_ok=True)
    (out / "pdex.bin").write_bytes(header + zlib.compress(payload, 9))


if __name__ == "__main__":
    main()
