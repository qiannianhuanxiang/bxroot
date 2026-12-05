#!/usr/bin/env python3
"""Exercise real runner bookkeeping functions using only synthetic commands."""

import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def verify(filename, helper, native):
    source = (ROOT / "test" / filename).read_text(encoding="utf-8")
    start = source.index("\n" + helper + "() {\n")
    end = source.index("\n}\n", start) + 3
    # Native step returns failure; Termux run increments its failure total.
    invoke = "step" if native else "run"
    script = "set -eu\nFAIL=0\n" + source[start:end] + f"\ninvoke() {{ {invoke} \"$@\" || return $?; }}\n" + r'''
invoke first OK sh -ec 'echo private > "$TMPDIR/canary"; echo OK'
invoke second OK sh -ec 'test ! -e "$TMPDIR/canary"; echo OK'
invoke missing OK sh -c 'echo no-marker' || :
invoke duplicate OK sh -c 'printf "OK\nOK\n"' || :
invoke expired OK sh -c 'echo OK; exit 124' || :
invoke killed OK sh -c 'exit 137' || :
'''
    if native:
        start = source.index("\nblocked_dependency() {\n")
        end = source.index("\n}\n", start) + 3
        script += source[start:end] + '\ninvoke compile "" sh -c "exit 0"\nblocked_dependency consumer producer\n'
    else:
        script += '\ntest "$FAIL" -eq 4\n'
    expected = [
        ("first", 0, 1, "PASS"), ("second", 0, 1, "PASS"),
        ("missing", 0, 0, "FAIL"), ("duplicate", 0, 2, "FAIL"),
        ("expired", 124, 1, "TIMEOUT"), ("killed", 137, 0, "KILLED"),
    ]
    with tempfile.TemporaryDirectory(prefix="bxroot-ledger-test-") as tmp:
        root = Path(tmp)
        scratch = root / "scratch"
        scratch.mkdir()
        result = subprocess.run(["sh", "-c", script], capture_output=True, text=True, timeout=15,
                                env={**os.environ, "W": tmp, "TMPDIR": str(scratch)})
        if result.returncode != 0:
            raise AssertionError(f"{filename}: rc={result.returncode}\n{result.stdout}{result.stderr}")
        rows = (root / "results.txt").read_text().splitlines()
        wanted = [f"{name}|rc={rc}|marker_hits={hits}|status={status}|log={root / (name + '.log')}"
                  for name, rc, hits, status in expected]
        scratch_names = {row[0] for row in expected}
        if native:
            wanted.extend([f"compile|rc=0|marker_hits=-|status=PASS|log={root / 'compile.log'}",
                           "consumer|status=BLOCKED|dependency=producer"])
            scratch_names.add("compile")
        if rows != wanted or (scratch / "first/canary").read_text() != "private\n":
            raise AssertionError(f"{filename}: unexpected ledger or scratch state: {rows!r}")
        if {p.name for p in scratch.iterdir()} != scratch_names or any(
                p.stat().st_mode & 0o777 != 0o700 for p in scratch.iterdir()):
            raise AssertionError(f"{filename}: expected private per-step directories")


def verify_native_refusals():
    runner = ROOT / "test/RUN_NATIVE_CI.sh"
    cases = (
        ([""], "true", 1, "usage: RUN_NATIVE_CI.sh"),
        (["run", "--compile-only"], "true", 1, "usage: RUN_NATIVE_CI.sh"),
        (["--compile-only"], "false", 2, "REFUSED: CI=true required"),
    )
    with tempfile.TemporaryDirectory(prefix="bxroot-native-refusal-") as tmp:
        output = Path(tmp) / "must-not-be-created"
        for args, ci, rc, diagnostic in cases:
            result = subprocess.run(["sh", str(runner), *args], cwd=tmp,
                                    env={**os.environ, "CI": ci, "BXROOT_NATIVE_CI_OUTPUT": str(output)},
                                    capture_output=True, text=True, timeout=10)
            messages = result.stdout.splitlines() + result.stderr.splitlines()
            if (result.returncode != rc or len(messages) != 1 or
                    not messages[0].startswith(diagnostic) or output.exists()):
                raise AssertionError(f"native refusal {args}: rc={result.returncode}\n"
                                     f"{result.stdout}{result.stderr}")


if __name__ == "__main__":
    verify_native_refusals()
    verify("RUN_NATIVE_CI.sh", "step", native=True)
    verify("RUN_TERMUX_NATIVE.sh", "run", native=False)
    print("RUNNER_LEDGER_SELFTEST_PASS cases=17")
