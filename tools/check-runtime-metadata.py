#!/usr/bin/env python3
"""Validate the pairing of a bxroot runtime library and its build metadata."""

import argparse
import hashlib
import os
from pathlib import Path
import re
import stat
import sys

MAX_METADATA_BYTES = 16 * 1024


def open_regular(path):
    # A misplaced FIFO must not block validation before fstat can reject it.
    fd = os.open(path, os.O_RDONLY | os.O_NONBLOCK)
    try:
        if not stat.S_ISREG(os.fstat(fd).st_mode):
            raise ValueError(f"{path.name} is not a regular file")
        return os.fdopen(fd, "rb")
    except BaseException:
        os.close(fd)
        raise


def check(directory, expected_profile=None):
    fields = {}
    with open_regular(directory / "BUILD-METADATA") as metadata:
        data = metadata.read(MAX_METADATA_BYTES + 1)
    if len(data) > MAX_METADATA_BYTES:
        raise ValueError("BUILD-METADATA exceeds the size limit")
    for line in data.decode("utf-8").split("\n"):
        key, sep, value = line.removesuffix("\r").partition("=")
        if sep:
            fields.setdefault(key, []).append(value)
    hashes = fields.get("runtime_sha256", [])
    if len(hashes) != 1 or not re.fullmatch("[0-9a-f]{64}", hashes[0]):
        raise ValueError("expected exactly one lowercase runtime_sha256 digest")
    if expected_profile is not None:
        gate = "0" if expected_profile == "default" else "1"
        for key, expected in (("profile", expected_profile),
                              ("copyout_verified", gate), ("claim_verified", gate)):
            if fields.get(key) != [expected]:
                raise ValueError(f"expected exactly one {key}={expected}")
    # Older builds did not record the optimization level. If provided, it
    # must be a single value that the build script actually supports.
    if "optimization" in fields and fields["optimization"] not in (["-O0"], ["-O1"], ["-O2"]):
        raise ValueError("expected exactly one optimization value: -O0, -O1 or -O2")
    digest = hashlib.sha256()
    with open_regular(directory / "libbxroot-runtime.so") as runtime:
        size = 0
        for block in iter(lambda: runtime.read(1 << 20), b""):
            size += len(block)
            digest.update(block)
        if size == 0:
            raise ValueError("runtime library is empty")
    if digest.hexdigest() != hashes[0]:
        raise ValueError("runtime SHA-256 does not match BUILD-METADATA")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    parser.add_argument("--profile", choices=("default", "verified"),
                        help="also require the corresponding profile and gate declarations")
    args = parser.parse_args()
    directory = args.directory
    try:
        check(directory, args.profile)
    except (OSError, ValueError) as exc:
        print(f"FAIL: {directory}: {exc}", file=sys.stderr)
        return 1
    print(f"PASS: {directory}: runtime and metadata match")
    return 0


if __name__ == "__main__":
    sys.exit(main())
