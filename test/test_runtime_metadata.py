#!/usr/bin/env python3
"""Contract tests for the CLI used to check runtime/metadata pairing in CI."""

import hashlib
import os
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
CHECKER = ROOT / "tools/check-runtime-metadata.py"


def main():
    with tempfile.TemporaryDirectory(prefix="bxroot-metadata-test-") as tmp:
        out = Path(tmp)
        library = out / "libbxroot-runtime.so"
        metadata = out / "BUILD-METADATA"
        # Check more than one read block, including a one-byte final block.
        payload = b"L" * (1 << 20) + b"!"
        library.write_bytes(payload)
        digest = hashlib.sha256(payload).hexdigest()
        field = f"runtime_sha256={digest}\n"
        cases = (
            ("matching", "profile=default\n" + field, 0, "runtime and metadata match"),
            ("missing field", "profile=default\n", 1, "exactly one lowercase"),
            ("duplicate field", field * 2, 1, "exactly one lowercase"),
            ("malformed field", "runtime_sha256=invalid\n", 1, "exactly one lowercase"),
            ("wrong digest", "runtime_sha256=" + "0" * 64 + "\n", 1, "does not match"),
            ("oversized metadata", field + "ignored=" + "x" * 16384, 1, "exceeds the size limit"),
            ("reported fallback", field + "optimization=-O0\n", 0, "runtime and metadata match"),
            ("invalid optimization", field + "optimization=-O3\n", 1, "exactly one optimization"),
            ("duplicate optimization", field + "optimization=-O1\noptimization=-O1\n", 1,
             "exactly one optimization"),
        )
        default = "profile=default\ncopyout_verified=0\nclaim_verified=0\n" + field
        verified = "profile=verified\ncopyout_verified=1\nclaim_verified=1\n" + field
        profiles = (
            ("default declaration", default, 0, "runtime and metadata match", "default"),
            ("verified declaration", verified, 0, "runtime and metadata match", "verified"),
            ("wrong declaration", default, 1, "exactly one profile=verified", "verified"),
            ("wrong claim gate", verified.replace("claim_verified=1", "claim_verified=0"), 1,
             "exactly one claim_verified=1", "verified"),
            ("duplicate copyout gate", default + "copyout_verified=0\n", 1,
             "exactly one copyout_verified=0", "default"),
        )
        for name, text, expected, marker, *profile in (*cases, *profiles):
            metadata.write_text(text, encoding="utf-8")
            args = [sys.executable, str(CHECKER), str(out)]
            if profile:
                args += ["--profile", *profile]
            result = subprocess.run(args, capture_output=True, text=True, timeout=15)
            diagnostic = result.stdout if expected == 0 else result.stderr
            if result.returncode != expected or marker not in diagnostic:
                raise AssertionError(f"{name}: rc={result.returncode}\n{result.stdout}{result.stderr}")
        metadata.write_text(default, encoding="utf-8")
        for name in ("BUILD-METADATA", "libbxroot-runtime.so"):
            fixture = out / (name + "-fifo")
            fixture.mkdir()
            for original in (metadata, library):
                dest = fixture / original.name
                if original.name == name:
                    os.mkfifo(dest, 0o600)
                else:
                    dest.write_bytes(original.read_bytes())
            result = subprocess.run([sys.executable, str(CHECKER), str(fixture)],
                                    capture_output=True, text=True, timeout=3)
            if result.returncode != 1 or f"{name} is not a regular file" not in result.stderr:
                raise AssertionError(f"FIFO {name}: rc={result.returncode}\n{result.stderr}")
        library.write_bytes(b"")
        metadata.write_text(default.replace(digest, hashlib.sha256(b"").hexdigest()), encoding="utf-8")
        result = subprocess.run([sys.executable, str(CHECKER), "--profile", "default", str(out)],
                                capture_output=True, text=True, timeout=3)
        if result.returncode != 1 or "runtime library is empty" not in result.stderr:
            raise AssertionError(f"empty library: rc={result.returncode}\n{result.stdout}{result.stderr}")
    print(f"RUNTIME_METADATA_SELFTEST_PASS cases={len(cases) + len(profiles) + 3}")


if __name__ == "__main__":
    main()
