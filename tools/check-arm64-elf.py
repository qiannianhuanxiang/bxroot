#!/usr/bin/env python3
"""Check the Android 16 KiB PT_LOAD contract without executing the artifacts."""

import argparse
import os
from pathlib import Path
import stat
import struct
import sys

ELF64_HEADER = struct.Struct("<16sHHIQQQIHHHHHH")
ELF64_PHDR = struct.Struct("<IIQQQQQQ")
PAGE_SIZE = 0x4000


def load_alignments(path):
    # Validate the actual opened file and never wait on a FIFO at this path.
    with open(path, "rb", opener=lambda name, flags: os.open(name, flags | os.O_NONBLOCK)) as elf:
        info = os.fstat(elf.fileno())
        if not stat.S_ISREG(info.st_mode):
            raise ValueError("not a regular file")
        size = info.st_size
        header = elf.read(ELF64_HEADER.size)
        if len(header) != ELF64_HEADER.size or header[:7] != b"\x7fELF\x02\x01\x01":
            raise ValueError("not a little-endian ELF64 v1 file")
        (_, kind, machine, version, _, phoff, _, _, ehsize, entsize, count,
         _, _, _) = ELF64_HEADER.unpack(header)
        if machine != 183 or kind not in (2, 3) or version != 1:
            raise ValueError("expected an AArch64 executable or shared ELF object")
        # The project's executables use the regular (non-extended) phdr table.
        if (ehsize != ELF64_HEADER.size or entsize != ELF64_PHDR.size
                or not 0 < count < 0xFFFF or phoff < ehsize or phoff % 8):
            raise ValueError("invalid program header table geometry")
        table_size = count * entsize
        if phoff + table_size > size:
            raise ValueError("truncated program header table")
        elf.seek(phoff)
        table = elf.read(table_size)
        if len(table) != table_size:
            raise ValueError("truncated program header table")

    alignments = []
    previous_vaddr = 0
    for i, (kind, _, offset, vaddr, _, filesz, memsz, align) in enumerate(
            ELF64_PHDR.iter_unpack(table)):
        if kind != 1:  # PT_LOAD
            continue
        if filesz > memsz or offset + filesz > size or vaddr + memsz >= 1 << 64:
            raise ValueError(f"PT_LOAD[{i}] invalid file or virtual-memory extent")
        if vaddr < previous_vaddr:
            raise ValueError(f"PT_LOAD[{i}] not in ascending virtual-address order")
        if align < PAGE_SIZE or align & (align - 1):
            raise ValueError(f"PT_LOAD[{i}] p_align={align:#x}, expected power of two >= {PAGE_SIZE:#x}")
        # Congruence modulo p_align also implies congruence modulo 16 KiB.
        if offset % align != vaddr % align:
            raise ValueError(f"PT_LOAD[{i}] offset={offset:#x} and vaddr={vaddr:#x} not congruent modulo {align:#x}")
        previous_vaddr = vaddr
        if memsz:
            alignments.append(align)
    if not alignments:
        raise ValueError("no nonempty PT_LOAD segments")
    return alignments


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("elf", nargs="+", type=Path)
    failed = False
    for path in parser.parse_args().elf:
        try:
            alignments = load_alignments(path)
        except (OSError, ValueError) as exc:
            print(f"FAIL: {path}: {exc}", file=sys.stderr, flush=True)
            failed = True
        else:
            values = ", ".join(f"{align:#x}" for align in alignments)
            print(f"PASS: {path}: AArch64; {len(alignments)} congruent PT_LOAD segment(s), p_align: {values}", flush=True)
    return int(failed)


if __name__ == "__main__":
    sys.exit(main())
