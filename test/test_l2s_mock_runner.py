#!/usr/bin/env python3
"""Check l2s mock runner retry and evidence policy without executing a C probe."""

import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
COMPILER = r'''#!/bin/sh
[ "${LC_ALL:-}" = C ] || exit 14
printf 'call\n' >> "$FIXTURE_CALLS"
calls=$(wc -l < "$FIXTURE_CALLS")
case "$FIXTURE_MODE" in
    timeout) echo 'internal compiler error (synthetic)' >&2; exit 124 ;;
    error) echo 'error: synthetic source failure' >&2; exit 9 ;;
    exhausted) echo 'internal compiler error (synthetic)' >&2; exit 4 ;;
    missing) exit 0 ;;
    retry) if [ "$calls" -eq 1 ]; then echo 'internal compiler error (synthetic)' >&2; exit 4; fi ;;
    stale) [ "$calls" -eq 1 ] || exit 0 ;;
esac
while [ "$#" -gt 1 ]; do
    if [ "$1" = -o ]; then
        cp "$FIXTURE_PROBE" "$2" && chmod 700 "$2" || exit 1
        if [ "$FIXTURE_MODE" = stale ]; then echo 'internal compiler error (synthetic)' >&2; exit 4; fi
        exit 0
    fi
    shift
done
exit 1
'''


def main():
    marker = "RESULT: L2S mock closure PASS"
    cases = (
        ("retry", 0, 2, marker),
        ("timeout", 124, 1, "internal compiler error"),
        ("error", 9, 1, "synthetic source failure"),
        ("exhausted", 4, 3, "internal compiler error"),
        ("missing", 1, 1, "did not produce an executable file"),
        ("stale", 1, 2, "did not produce an executable file"),
        ("wrong-suite", 1, 1, "got 0 and 1"),
        ("compile-only", 0, 1, "L2S_MOCK_COMPILE_PASS"),
    )
    with tempfile.TemporaryDirectory(prefix="bxroot-l2s-mock-runner-") as tmp:
        base = Path(tmp)
        compiler, probe, calls = (base / name for name in ("compiler", "probe", "calls"))
        compiler.write_text(COMPILER, encoding="utf-8")
        compiler.chmod(0o700)
        for name, expected, attempts, diagnostic in cases:
            calls.write_text("", encoding="utf-8")
            suite = "L2S_FULL_SUITE_PASS" if name == "wrong-suite" else "L2S_MOCK_SUITE_PASS"
            probe.write_text('#!/bin/sh\n[ "$FIXTURE_MODE" != compile-only ] || exit 99\n'
                             '[ "${L2S_MOCK_ONLY:-}" = 1 ] && '
                             '[ -z "${L2S_MP_ONLY+x}" ] || exit 11\n'
                             f'echo "cases: 16"\necho {suite}\n', encoding="utf-8")
            env = {**os.environ, "CC": str(compiler), "TMPDIR": ".", "LC_ALL": "POSIX",
                   "L2S_MP_ONLY": "1", "FIXTURE_MODE": name,
                   "FIXTURE_PROBE": str(probe), "FIXTURE_CALLS": str(calls)}
            args = ["sh", str(ROOT / "test/RUN_L2S_MOCK.sh")]
            if name == "compile-only":
                args.append("--compile-only")
            result = subprocess.run(args, cwd=base,
                                    env=env, capture_output=True, text=True, timeout=15)
            if (result.returncode != expected or diagnostic not in result.stdout + result.stderr or
                    calls.read_text().splitlines() != ["call"] * attempts or
                    result.stdout.splitlines().count(marker) != int(name == "retry") or
                    set(base.iterdir()) != {compiler, probe, calls}):
                raise AssertionError(f"{name}: rc={result.returncode}\n{result.stdout}{result.stderr}")
    print(f"L2S_MOCK_RUNNER_SELFTEST_PASS cases={len(cases)}")


if __name__ == "__main__":
    main()
