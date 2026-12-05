#!/usr/bin/env python3
"""Check static SHM runner result classification without running C probes."""

import os
from pathlib import Path
import platform
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def main():
    if platform.machine() != "aarch64":
        print("SKIP: static SHM runners require AArch64")
        return 2
    cases = {
        "FD": (
            ("one", "echo STATIC_SHM_FD_PASS", 0, "STATIC_SHM_FD_PASS"),
            ("missing", "echo no-marker", 1, "got 0"),
            ("no-output", "exit 99", 1, "compiler did not produce an executable file"),
            ("duplicate", "echo STATIC_SHM_FD_PASS; echo STATIC_SHM_FD_PASS", 1, "got 2"),
            ("nonzero", "echo STATIC_SHM_FD_PASS; exit 9", 1, "rc=9"),
            ("timeout", "echo STATIC_SHM_FD_PASS; exit 124", 124, "timed out or was killed"),
            ("compile-only", "exit 99", 0, "STATIC_SHM_FD_COMPILE_PASS"),
            ("compile-only-missing", "exit 99", 1, "compiler did not produce an executable file"),
        ),
        "SYSCALL": (
            ("one", "echo STATIC_SHM_SYSCALL_PASS", 0, "RESULT: static SHM syscall PASS"),
            ("no-output", "exit 99", 1, "compiler did not produce an executable file"),
            ("duplicate", "echo STATIC_SHM_SYSCALL_PASS; echo STATIC_SHM_SYSCALL_PASS", 1, "pass_hits=2"),
            ("unreached", "echo TRAP_UNREACHED fixture; exit 2", 2, "SKIP: 4 configurations"),
            ("timeout", "echo TRAP_UNREACHED fixture; exit 124", 124, "timed out or was killed"),
            ("mixed", "echo TRAP_UNREACHED fixture; echo STATIC_SHM_SYSCALL_PASS; exit 2", 1,
             "trap_unreached=1 pass_hits=1"),
        ),
    }
    with tempfile.TemporaryDirectory(prefix="bxroot-shm-runner-test-") as tmp:
        base = Path(tmp)
        compiler = base / "fixture-cc"
        probe = base / "fixture-probe"
        compiler.write_text('''#!/bin/sh
case "$MOCK_MODE" in no-output|compile-only-missing) exit 0 ;; esac
while [ "$#" -gt 1 ]; do
    if [ "$1" = -o ]; then
        cp "$MOCK_PROBE" "$2" && chmod 700 "$2"
        exit $?
    fi
    shift
done
exit 1
''', encoding="utf-8")
        compiler.chmod(0o700)
        for runner, checks in cases.items():
            for name, body, expected, marker in checks:
                probe.write_text(f"#!/bin/sh\n{body}\n", encoding="utf-8")
                args = ["sh", f"test/RUN_STATIC_SHM_{runner}.sh"]
                if name.startswith("compile-only"):
                    args.append("--compile-only")
                result = subprocess.run(
                    args, cwd=ROOT,
                    env={**os.environ, "CC": str(compiler), "MOCK_PROBE": str(probe),
                         "MOCK_MODE": name, "TMPDIR": tmp},
                    capture_output=True, text=True, timeout=20,
                )
                if (result.returncode != expected or marker not in result.stdout + result.stderr or
                        result.stdout.splitlines().count("STATIC_SHM_FD_COMPILE_PASS") != int(name == "compile-only") or
                        set(base.iterdir()) != {compiler, probe}):
                    raise AssertionError(f"{runner}/{name}: rc={result.returncode}\n"
                                         f"{result.stdout}{result.stderr}")
    print(f"STATIC_SHM_RUNNERS_SELFTEST_PASS cases={sum(map(len, cases.values()))}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
