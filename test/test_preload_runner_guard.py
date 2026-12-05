#!/usr/bin/env python3
"""Check preload runner refusal and compile-only evidence without loading a library."""

import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
MARKERS = ("DSH_HOME", "DSH_PERMISSION_MODE", "DSHA_WORKSPACE_DOCUMENTS",
           "PROROOT_ROOTFS", "BXROOT_ROOTFS")


def main():
    skipped = 0
    for key in MARKERS:
        for value in ("", "fixture"):
            environment = {k: v for k, v in os.environ.items() if k not in MARKERS}
            environment.update({key: value, "BXROOT_COMPILE_ONLY": "0"})
            # No library supplied: a marker must stop the runner before argument
            # validation, filesystem detection or any attempt to build a probe.
            result = subprocess.run(["sh", "test/RUN_L2S_PRELOAD_LOCK.sh"], cwd=ROOT,
                                    env=environment, capture_output=True, text=True, timeout=10)
            expected = f"SKIP: device/guest marker {key}; native l2s hook evidence unavailable"
            diagnostics = result.stderr.splitlines()
            # Some container bridges re-inject their own PRoot marker even
            # into a subprocess with a filtered environment. That refusal is
            # valid, but cannot count as proof of the later marker's branch.
            if (result.returncode == 2 and not result.stdout and key == "BXROOT_ROOTFS" and
                    diagnostics == ["SKIP: device/guest marker PROROOT_ROOTFS; native l2s hook evidence unavailable"]):
                print(f"PRELOAD_RUNNER_GUARD_SKIP {key}={value!r}: outer marker takes precedence")
                skipped += 1
                continue
            if (result.returncode != 2 or result.stdout or diagnostics != [expected]):
                raise AssertionError(f"{key}={value!r}: rc={result.returncode}\n"
                                     f"{result.stdout}{result.stderr}")
    with tempfile.TemporaryDirectory(prefix="bxroot-preload-compile-guard-") as tmp:
        compiler = Path(tmp) / "no-output-compiler"
        compiler.write_text("#!/bin/sh\nexit 0\n", encoding="utf-8")
        compiler.chmod(0o700)
        result = subprocess.run(["sh", "test/RUN_L2S_PRELOAD_LOCK.sh"], cwd=ROOT,
                                env={**os.environ, "BXROOT_COMPILE_ONLY": "1", "CC": str(compiler),
                                     "TMPDIR": tmp}, capture_output=True, text=True, timeout=10)
        if (result.returncode != 1 or result.stdout or
                "compiler did not produce an executable file" not in result.stderr or
                list(Path(tmp).iterdir()) != [compiler]):
            raise AssertionError(f"missing compiler output: rc={result.returncode}\n"
                                 f"{result.stdout}{result.stderr}")
        print("PRELOAD_COMPILE_OUTPUT_GUARD_PASS")
    if skipped and os.environ.get("CI") == "true":
        raise SystemExit("PRELOAD_RUNNER_GUARD_INCOMPLETE: CI requires all marker branches")
    print(f"PRELOAD_RUNNER_GUARD_PASS cases={len(MARKERS) * 2 - skipped} skipped={skipped}")


if __name__ == "__main__":
    main()
