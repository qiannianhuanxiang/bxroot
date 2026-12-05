#!/usr/bin/env python3
"""Verify prerequisite changes invalidate the affected generated targets."""

import os
from pathlib import Path
import subprocess
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
EDGES = {
    "libbxroot-runtime.so": (
        "src/runtime/seccomp_fallback.c",
        "src/runtime/termux_compat.h",
        "src/proc/tramp-config.h",
    ),
    "libbxroot.so": ("src/ldr/early_sigsys.h",),
    "libbxroot-enter.so": ("src/ldr/early_sigsys.h",),
    "libbxroot-ulx.so": (),
    "bx-host": (),
    "libbxroot-linker.so": (),
    "libbxroot-bridge.so": (),
    "libbxroot-stub-loader.so": (),
}


def require_status(args, expected):
    result = subprocess.run(args, cwd=ROOT, stdout=subprocess.PIPE,
                            stderr=subprocess.STDOUT, text=True, timeout=15)
    if result.returncode != expected:
        raise AssertionError(f"{args}: expected {expected}, got {result.returncode}\n{result.stdout}")


def main():
    with tempfile.TemporaryDirectory(prefix="bxroot-make-deps-") as tmp:
        for name, deps in EDGES.items():
            artifact = Path(tmp) / name
            artifact.touch()
            # Make the placeholder newer than the checked-out source. -W then
            # simulates one edit while leaving all source timestamps alone.
            timestamp = time.time() + 60
            os.utime(artifact, (timestamp, timestamp))
            args = ["make", "-q", f"BUILD_DIR={tmp}", "PROC_DIR=src/proc", str(artifact)]
            require_status(args, 0)
            for dep in (*deps, "Makefile"):
                require_status([*args, "-W", dep], 1)
        host = Path(tmp) / "bx-host"
        host_dry_run = subprocess.run(
            ["make", "-n", "-W", "Makefile", f"BUILD_DIR={tmp}", str(host)],
            cwd=ROOT, capture_output=True, text=True, timeout=15, check=True,
        )
        if not any(line.endswith(" src/host/bx-host.c") for line in host_dry_run.stdout.splitlines()):
            raise AssertionError(f"Wrong implicit first prerequisite:\n{host_dry_run.stdout}")
        output = Path(tmp) / "configured-output"
        proc = Path(tmp) / "custom proc dir"
        dry_run = subprocess.run(
            ["make", "-n", "runtime", "CC=fixture-gcc", "OPT_LEVEL=-O1", f"BUILD_DIR={output}",
             f"PROC_DIR={proc}"],
            cwd=ROOT, capture_output=True, text=True, timeout=15, check=True,
        )
        for expected in ("CC='fixture-gcc'", "BXROOT_BUILD_PROFILE=default", f"BXROOT_PROC_DIR='{proc}'",
                         f"BXROOT_BUILD_OUTPUT_DIR='{output}'", "sh ./BUILD_RUNTIME.sh '-O1'"):
            if expected not in dry_run.stdout:
                raise AssertionError(f"make runtime did not forward {expected}:\n{dry_run.stdout}")
        if output.exists():
            raise AssertionError("make dry-run created the output directory")
    print(f"MAKE_INCREMENTAL_DEPS_PASS edges={sum(map(len, EDGES.values())) + len(EDGES)} runtime_forwarding=1")


if __name__ == "__main__":
    main()
