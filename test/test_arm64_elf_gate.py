#!/usr/bin/env python3
"""Exercise the ELF alignment checker using header-only files, never executed."""

import os
from pathlib import Path
import runpy
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parent.parent
CHECKER = runpy.run_path(str(ROOT / "tools/check-arm64-elf.py"))
HEADER = CHECKER["ELF64_HEADER"]
PHDR = CHECKER["ELF64_PHDR"]


def elf(segments, *, machine=183):
    header = HEADER.pack(b"\x7fELF\x02\x01\x01", 3, machine, 1, 0, HEADER.size,
                         0, 0, HEADER.size, PHDR.size, len(segments), 0, 0, 0)
    return header + b"".join(PHDR.pack(1, 4, offset, addr, 0, filesz, memsz, align)
                             for offset, addr, filesz, memsz, align in segments)


def main():
    valid = (0, 0, 120, 0x1000, 0x4000)
    cases = [
        ("aligned", elf([valid]), [0x4000]),
        ("empty load", elf([(0, 0, 0, 0, 0x4000)]), "no nonempty PT_LOAD"),
        ("small alignment", elf([(0, 0, 120, 0x1000, 0x1000)]), "expected power of two"),
        ("non-power alignment", elf([(0, 0, 120, 0x1000, 0x6000)]), "expected power of two"),
        ("incongruent", elf([(0, 0x1000, 120, 0x1000, 0x4000)]), "not congruent"),
        ("truncated load", elf([(0, 0, 121, 0x1000, 0x4000)]), "invalid file or virtual-memory extent"),
        ("truncated table", elf([valid])[:-1], "truncated program header table"),
        ("wrong architecture", elf([valid], machine=62), "expected an AArch64"),
    ]
    with tempfile.TemporaryDirectory(prefix="bxroot-elf-gate-") as tmp:
        path = Path(tmp) / "synthetic.elf"
        for name, data, expected in cases:
            path.write_bytes(data)
            try:
                actual = CHECKER["load_alignments"](path)
            except ValueError as err:
                if not isinstance(expected, str) or expected not in str(err):
                    raise AssertionError(f"{name}: unexpected rejection: {err}") from err
            else:
                if actual != expected:
                    raise AssertionError(f"{name}: expected {expected!r}, got {actual!r}")
        fifo = Path(tmp) / "unexpected-fifo.elf"
        os.mkfifo(fifo, 0o600)
        result = subprocess.run([sys.executable, str(ROOT / "tools/check-arm64-elf.py"), str(fifo)],
                                capture_output=True, text=True, timeout=3)
        if result.returncode != 1 or "not a regular file" not in result.stderr:
            raise AssertionError(f"FIFO rejected incorrectly: rc={result.returncode}\n{result.stderr}")
    print(f"ARM64_ELF_GATE_SELFTEST_PASS cases={len(cases) + 1}")


if __name__ == "__main__":
    main()
