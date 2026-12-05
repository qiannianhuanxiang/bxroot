#!/usr/bin/env python3
"""Test the runtime export gate against small shared objects, without loading them."""

from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
REQUIRED = (
    "link", "unlink", "remove", "stat", "renameat", "l2s_rt_enabled",
    "bxroot_l2s_transaction_lock", "bxroot_l2s_transaction_unlock",
    "bxroot_l2s_transaction_preserve_fd",
)


def main():
    missing = REQUIRED[-1]
    cases = (
        ("complete", REQUIRED, "", 0),
        ("similar-name", (*REQUIRED[:-1], missing + "_extra"), "", 1),
        ("object", REQUIRED[:-1], f"int {missing} = 1;\n", 1),
        ("versioned", REQUIRED, "", 0),
        ("nondefault-version", REQUIRED[:-1],
         f'void fixture_old(void) {{}}\n__asm__(".symver fixture_old,{missing}@FIXTURE_1");\n', 1),
        ("hidden", REQUIRED[:-1], f'__attribute__((visibility("hidden"))) void {missing}(void) {{}}\n', 1),
        ("undefined", REQUIRED[:-1], f"extern void {missing}(void);\n"
         f"void fixture_reference(void) {{ {missing}(); }}\n", 1),
    )
    with tempfile.TemporaryDirectory(prefix="bxroot-l2s-exports-") as tmp:
        root = Path(tmp)
        for name, symbols, extra, expected in cases:
            src = root / f"{name}.c"
            lib = root / f"{name}.so"
            src.write_text("".join(f"void {symbol}(void) {{}}\n" for symbol in symbols) + extra,
                           encoding="utf-8")
            args = ["gcc", "-std=c11", "-fno-builtin", "-shared", "-fPIC",
                    "-Wall", "-Wextra", "-Werror", "-o", str(lib), str(src)]
            if name in ("versioned", "nondefault-version"):
                script = root / "versions.map"
                script.write_text(f"FIXTURE_1 {{ global: {missing}; }};\n", encoding="utf-8")
                args.append(f"-Wl,--version-script={script}")
            subprocess.run(args,
                           check=True, timeout=30)
            result = subprocess.run(["sh", str(ROOT / "tools/check-l2s-runtime-exports.sh"), str(lib)],
                                    capture_output=True, text=True, timeout=10)
            stdout = "L2S_PRELOAD_RUNTIME_EXPORTS_PASS\n" if expected == 0 else ""
            stderr = "" if expected == 0 else f"FAIL: runtime export missing probe symbol {missing}\n"
            if (result.returncode, result.stdout, result.stderr) != (expected, stdout, stderr):
                raise AssertionError(f"{name}: rc={result.returncode}\n{result.stdout}{result.stderr}")
    print(f"L2S_RUNTIME_EXPORTS_SELFTEST_PASS cases={len(cases)}")


if __name__ == "__main__":
    main()
