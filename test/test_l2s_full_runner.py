#!/usr/bin/env python3
"""Check the shared full-suite runner using a mock compiler and probe."""

import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def main():
    cases = (
        ("full", "echo L2S_FULL_SUITE_PASS", 0, "L2S_FULL_SUITE_PASS"),
        ("subset", "echo 'RESULT: PASS'", 1, "got 0"),
        ("duplicate", "echo L2S_FULL_SUITE_PASS; echo L2S_FULL_SUITE_PASS", 1, "got 2"),
        ("probe-failure", "echo L2S_FULL_SUITE_PASS; exit 9", 9, "L2S_FULL_SUITE_PASS"),
        ("compile-timeout", "", 124, "compiler rc=124"),
        ("compile-only", "exit 99", 0, "L2S_FULL_COMPILE_PASS"),
        ("missing-probe", "exit 99", 1, "compiler did not produce a runnable file"),
        ("missing-probe-run", "exit 99", 1, "compiler did not produce a runnable file"),
        ("directory-probe", "exit 99", 1, "compiler did not produce a runnable file"),
        ("stale-output", "echo L2S_FULL_SUITE_PASS", 1, "compiler did not produce a runnable file"),
    )
    with tempfile.TemporaryDirectory(prefix="bxroot-l2s-full-test-") as tmp:
        base = Path(tmp)
        compiler = base / "fixture-cc"
        probe = base / "fixture-probe"
        calls = base / "fixture-calls"
        compiler.write_text('''#!/bin/sh
[ "${LC_ALL:-}" = C ] || exit 14
printf '%s\\n' invoked >> "$MOCK_CALLS"
case "$MOCK_MODE" in missing-probe|missing-probe-run) exit 0 ;; esac
if [ "$MOCK_MODE" = compile-timeout ]; then
    echo 'internal compiler error (synthetic)' >&2
    exit 124
fi
while [ "$#" -gt 1 ]; do
    if [ "$1" = -o ]; then
        if [ "$MOCK_MODE" = directory-probe ]; then mkdir "$2"; exit $?; fi
        if [ "$MOCK_MODE" = stale-output ]; then
            if [ "$(wc -l < "$MOCK_CALLS")" -eq 1 ]; then
                cp "$MOCK_PROBE" "$2" && chmod 700 "$2" || exit 1
                echo 'internal compiler error (synthetic)' >&2
                exit 4
            fi
            exit 0
        fi
        cp "$MOCK_PROBE" "$2" && chmod 700 "$2"
        exit $?
    fi
    shift
done
exit 1
''', encoding="utf-8")
        compiler.chmod(0o700)
        for name, body, expected, marker in cases:
            calls.write_text("")
            probe.write_text('#!/bin/sh\n[ -z "${L2S_MOCK_ONLY+x}${L2S_MP_ONLY+x}" ] || exit 11\n'
                             + body + '\n', encoding="utf-8")
            args = ["sh", str(ROOT / "test/RUN_L2S_FULL.sh")]
            if name in ("compile-only", "missing-probe", "directory-probe"):
                args.append("--compile-only")
            result = subprocess.run(args, cwd=base, env={**os.environ, "CC": str(compiler), "TMPDIR": ".",
                              "L2S_MOCK_ONLY": "1", "L2S_MP_ONLY": "1", "MOCK_MODE": name, "LC_ALL": "POSIX",
                              "MOCK_PROBE": str(probe), "MOCK_CALLS": str(calls)},
                capture_output=True, text=True, timeout=15)
            expected_calls = 2 if name == "stale-output" else 1
            if (result.returncode != expected or marker not in result.stdout + result.stderr or
                    calls.read_text().splitlines() != ["invoked"] * expected_calls or
                    list(base.glob("bxroot-l2s-full-*"))):
                raise AssertionError(f"{name}: rc={result.returncode}\n{result.stdout}{result.stderr}")
    print(f"L2S_FULL_RUNNER_SELFTEST_PASS cases={len(cases)}")


if __name__ == "__main__":
    main()
