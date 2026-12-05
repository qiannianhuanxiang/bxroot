#!/usr/bin/env python3
"""Check verified build path rejection without compiling or executing a runtime."""

from pathlib import Path
import os
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
HELPER = ROOT / "tools/build-native-ci-verified.sh"


def main():
    with tempfile.TemporaryDirectory(prefix="bxroot-verified-paths-") as tmp:
        root = Path(tmp)
        regular = root / "existing"
        regular.write_bytes(b"keep\n")
        broken = root / "dangling"
        broken.symlink_to(root / "not-present")
        existing_snapshot = root / "existing-snapshot"
        existing_snapshot.mkdir()
        sentinel = existing_snapshot / "keep"
        sentinel.write_bytes(b"private fixture\n")
        cases = (
            (root / "ambiguous:/alias", "relative-evidence", 2, "absolute evidence paths required"),
            (root / "new-snapshot", regular, 2, "metadata evidence path already exists"),
            (root / "new-snapshot", broken, 2, "metadata evidence path already exists"),
            (existing_snapshot, root / "unused", 1, "cannot create fresh source snapshot"),
            (root / "missing-parent" / "snapshot", root / "unused", 1, "cannot create fresh source snapshot"),
        )
        initial_entries = set(root.iterdir())
        for src, evidence, rc, marker in cases:
            result = subprocess.run(["sh", str(HELPER), str(src), str(evidence)], cwd=root,
                                    capture_output=True, text=True, timeout=10)
            if result.returncode != rc or marker not in result.stderr or result.stdout:
                raise AssertionError(f"{src} / {evidence}: rc={result.returncode}\n"
                                     f"{result.stdout}{result.stderr}")
            if (set(root.iterdir()) != initial_entries or set(existing_snapshot.iterdir()) != {sentinel} or
                    not broken.is_symlink() or broken.exists() or regular.read_bytes() != b"keep\n" or
                    sentinel.read_bytes() != b"private fixture\n"):
                raise AssertionError("path rejection modified the private fixture")
        (root / "BUILD-METADATA").write_bytes(b"new metadata\n")
        source = HELPER.read_text(encoding="utf-8")
        start = source.index("if ! ln -T --")
        publish = source[start:]
        fifo = root / "late-fifo"
        os.mkfifo(fifo, 0o600)
        directories = root / "late-directory"
        directories.mkdir()
        publish_cases = ((root / "fresh", 0), (regular, 1), (fifo, 1), (directories, 1))
        for destination, expected in publish_cases:
            result = subprocess.run(["sh", "-ec", publish], capture_output=True, text=True, timeout=5,
                                    env={**os.environ, "verified": str(root), "evidence": str(destination)})
            if destination == fifo:
                unchanged = destination.is_fifo()
            elif destination == directories:
                unchanged = destination.is_dir() and not list(destination.iterdir())
            else:
                unchanged = destination.read_bytes() == (b"new metadata\n" if expected == 0 else b"keep\n")
            if (result.returncode != expected or not unchanged or
                    ("NATIVE_RUNTIME_BUILD_PASS" in result.stdout) != (expected == 0)):
                raise AssertionError(f"metadata publish {destination}: rc={result.returncode}\n"
                                     f"{result.stdout}{result.stderr}")
    print(f"VERIFIED_BUILD_PATH_SELFTEST_PASS cases={len(cases) + len(publish_cases)}")


if __name__ == "__main__":
    main()
