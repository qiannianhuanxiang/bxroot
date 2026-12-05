#!/usr/bin/env python3
"""Check that a rejected runtime candidate never replaces published files."""

from concurrent.futures import ThreadPoolExecutor
import hashlib
import os
import stat
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parent.parent


def concurrent_publication():
    source = (ROOT / "BUILD_RUNTIME.sh").read_text(encoding="utf-8")
    start = source.index("with_output_lock()")
    lock = source[start:source.index("\n\n", start)]
    start = source.index("publish_runtime()")
    publish = source[start:source.index("\nwith_output_lock publish_runtime", start)]
    script = lock + "\n" + publish + r'''
# A separate open description must not acquire the directory lock while
# either rename executes. These renames only touch private fixture files.
mv() {
    if flock -n -x "$OUT_DIR" true; then echo 'publication not locked' >&2; return 19; fi
    command mv "$@"
}
with_output_lock publish_runtime
'''
    with tempfile.TemporaryDirectory(prefix="bxroot-concurrent-publication-") as tmp:
        root = Path(tmp)
        out = root / "out"
        out.mkdir()
        library = out / "libbxroot-runtime.so"
        metadata = out / "BUILD-METADATA"

        def writer(name):
            payload = name.encode()
            lib, meta = root / f"{name}.lib", root / f"{name}.meta"
            lib.write_bytes(payload)
            meta.write_text("runtime_sha256=" + hashlib.sha256(payload).hexdigest() + "\n")
            result = subprocess.run(["sh", "-ec", script], capture_output=True, text=True, timeout=40,
                                    env={**os.environ, "OUT_DIR": str(out), "OUT": str(library),
                                         "META": str(metadata), "TMP": str(lib), "META_TMP": str(meta)})
            if result.returncode != 0:
                raise AssertionError(f"{name} publication failed:\n{result.stdout}{result.stderr}")

        with ThreadPoolExecutor(max_workers=2) as pool:
            list(pool.map(writer, ("first", "second")))
        data = library.read_bytes()
        if data not in (b"first", b"second") or metadata.read_text() != (
                "runtime_sha256=" + hashlib.sha256(data).hexdigest() + "\n"):
            raise AssertionError("successful writers left mismatched runtime and metadata")
    print("CONCURRENT_RUNTIME_PUBLICATION_PASS")


def main():
    with tempfile.TemporaryDirectory(prefix="bxroot-build-publication-") as tmp:
        out = Path(tmp)
        library = out / "libbxroot-runtime.so"
        metadata = out / "BUILD-METADATA"
        library.write_bytes(b"previous library\n")
        metadata.write_bytes(b"previous metadata\n")
        cc = out / "fixture-cc"
        cc.write_text(
            '#!/bin/sh\n'
            'if [ "$1" = -dumpversion ]; then\n'
            '    if [ "$FIXTURE_MODE" = version-failure ]; then exit 9; fi\n'
            '    echo fixture; exit 0\n'
            'fi\n'
            'printf "%s\\n" invocation >> "$FIXTURE_CALLS"\n'
            'if [ "$FIXTURE_MODE" = timeout ]; then\n'
            '    echo "internal compiler error (synthetic)" >&2; exit 124\n'
            'fi\n'
            'if [ "$FIXTURE_MODE" = missing-output ]; then exit 0; fi\n'
            'if [ "$FIXTURE_MODE" = persistent-ice ]; then\n'
            '    echo "internal compiler error (synthetic)" >&2; exit 4\n'
            'fi\n'
            'while [ "$#" -gt 1 ]; do\n'
            '    if [ "$1" = -o ]; then\n'
            '        if [ "$FIXTURE_MODE" = fifo-output ]; then\n'
            '            rm -f -- "$2" && mkfifo -- "$2"; exit $?\n'
            '        fi\n'
            '        if [ "$FIXTURE_MODE" = stale-output ]; then\n'
            '            if [ "$(wc -l < "$FIXTURE_CALLS")" -eq 1 ]; then\n'
            '                printf "partial output\\n" > "$2"\n'
            '                echo "internal compiler error (synthetic)" >&2; exit 4\n'
            '            fi\n'
            '            exit 0\n'
            '        fi\n'
            '        printf "not an ELF\\n" > "$2"; exit $?\n'
            '    fi\n'
            '    shift\n'
            'done\n'
            'exit 1\n',
            encoding="utf-8",
        )
        cc.chmod(0o700)
        calls = out / "calls.log"
        env = {**os.environ, "CC": str(cc), "BXROOT_BUILD_PROFILE": "default",
               "BXROOT_BUILD_OUTPUT_DIR": str(out), "BXROOT_BUILD_LOG": str(out / "compiler.log"),
               "FIXTURE_CALLS": str(calls), "FIXTURE_MODE": "garbage"}
        result = subprocess.run(
            ["sh", "BUILD_RUNTIME.sh"], cwd=ROOT, env=env,
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=15,
        )
        if (result.returncode == 0 or
                "无法读取本次链接产物的动态符号表" not in result.stdout or
                library.read_bytes() != b"previous library\n" or
                metadata.read_bytes() != b"previous metadata\n"):
            raise SystemExit(f"Runtime publication guard failed (rc={result.returncode}):\n{result.stdout}")
        calls.write_text("")
        result = subprocess.run(
            ["sh", "BUILD_RUNTIME.sh"], cwd=ROOT, env={**env, "FIXTURE_MODE": "missing-output"},
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=15,
        )
        if (result.returncode != 1 or "链接产物为空" not in result.stdout or
                calls.read_text().splitlines() != ["invocation"] or
                library.read_bytes() != b"previous library\n" or
                metadata.read_bytes() != b"previous metadata\n"):
            raise SystemExit(f"Missing compiler output guard failed (rc={result.returncode}):\n{result.stdout}")
        calls.write_text("")
        result = subprocess.run(
            ["sh", "BUILD_RUNTIME.sh", "-O1"], cwd=ROOT, env={**env, "FIXTURE_MODE": "stale-output"},
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=15,
        )
        if (result.returncode != 1 or "链接产物为空" not in result.stdout or
                calls.read_text().splitlines() != ["invocation"] * 2 or
                library.read_bytes() != b"previous library\n" or
                metadata.read_bytes() != b"previous metadata\n"):
            raise SystemExit(f"Stale compiler output guard failed (rc={result.returncode}):\n{result.stdout}")
        calls.write_text("")
        result = subprocess.run(
            ["sh", "BUILD_RUNTIME.sh", "-O0"], cwd=ROOT, env={**env, "FIXTURE_MODE": "fifo-output"},
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=5,
        )
        if (result.returncode != 1 or "链接产物不是普通文件" not in result.stdout or
                calls.read_text().splitlines() != ["invocation"] or
                library.read_bytes() != b"previous library\n" or
                metadata.read_bytes() != b"previous metadata\n"):
            raise SystemExit(f"Non-regular compiler output guard failed (rc={result.returncode}):\n{result.stdout}")
        if list(out.glob(".libbxroot-runtime.*")) or list(out.glob(".BUILD-METADATA.*")):
            raise SystemExit("Rejected build left staged files behind")

        calls.write_text("")
        result = subprocess.run(
            ["sh", "BUILD_RUNTIME.sh", "-O1"], cwd=ROOT, env={**env, "FIXTURE_MODE": "timeout"},
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=15,
        )
        if (result.returncode != 1 or "编译超时或被终止" not in result.stdout or
                calls.read_text().splitlines() != ["invocation"] or
                library.read_bytes() != b"previous library\n" or
                metadata.read_bytes() != b"previous metadata\n" or
                list(out.glob(".libbxroot-runtime.*"))):
            raise SystemExit(f"Compiler timeout guard failed (rc={result.returncode}):\n{result.stdout}")

        calls.write_text("")
        result = subprocess.run(
            ["sh", "BUILD_RUNTIME.sh", "-O0"], cwd=ROOT, env={**env, "FIXTURE_MODE": "persistent-ice"},
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=15,
        )
        if (result.returncode != 1 or "所选优化等级均因 ICE 失败（-O0，各 10 次）" not in result.stdout or
                calls.read_text().splitlines() != ["invocation"] * 10 or
                library.read_bytes() != b"previous library\n" or
                metadata.read_bytes() != b"previous metadata\n" or
                list(out.glob(".libbxroot-runtime.*"))):
            raise SystemExit(f"Compiler ICE exhaustion failed (rc={result.returncode}):\n{result.stdout}")

        calls.write_text("")
        result = subprocess.run(
            ["sh", "BUILD_RUNTIME.sh", "-O1"], cwd=ROOT, env={**env, "FIXTURE_MODE": "version-failure"},
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=15,
        )
        if (result.returncode != 1 or "无法查询编译器版本（rc=9" not in result.stdout or
                calls.read_text() or library.read_bytes() != b"previous library\n" or
                metadata.read_bytes() != b"previous metadata\n"):
            raise SystemExit(f"Compiler version guard failed (rc={result.returncode}):\n{result.stdout}")

        for args in (("-O3",), ("",), ("clean", "extra")):
            unopened = out / "not-created"
            result = subprocess.run(
                ["sh", "BUILD_RUNTIME.sh", *args], cwd=ROOT,
                env={**env, "BXROOT_BUILD_OUTPUT_DIR": str(unopened)},
                stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=15,
            )
            if (result.returncode != 1 or "usage: BUILD_RUNTIME.sh" not in result.stdout or
                    calls.read_text() or unopened.exists()):
                raise SystemExit(f"Invalid arguments {args} (rc={result.returncode}):\n{result.stdout}")

        log_alias = out / "metadata-hardlink.log"
        log_alias.hardlink_to(metadata)
        for log_target in (out / "." / library.name, log_alias):
            result = subprocess.run(
                ["sh", "BUILD_RUNTIME.sh", "-O1"], cwd=ROOT,
                env={**env, "BXROOT_BUILD_LOG": str(log_target)},
                stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=15,
            )
            if (result.returncode != 1 or "编译日志不能指向" not in result.stdout or
                    calls.read_text() or library.read_bytes() != b"previous library\n" or
                    metadata.read_bytes() != b"previous metadata\n"):
                raise SystemExit(f"Compiler log alias guard failed (rc={result.returncode}):\n{result.stdout}")

        fifo = out / "compiler.log.fifo"
        os.mkfifo(fifo, 0o600)
        result = subprocess.run(
            ["sh", "BUILD_RUNTIME.sh", "-O1"], cwd=ROOT,
            env={**env, "BXROOT_BUILD_LOG": str(fifo)},
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=5,
        )
        if (result.returncode != 1 or "编译日志路径必须是普通文件" not in result.stdout or
                calls.read_text() or not stat.S_ISFIFO(fifo.stat().st_mode) or
                library.read_bytes() != b"previous library\n" or
                metadata.read_bytes() != b"previous metadata\n"):
            raise SystemExit(f"Compiler log type guard failed (rc={result.returncode}):\n{result.stdout}")

        # Even if the guard regresses, these cases must never write to the
        # actual workspace's verified build directory.
        shadow = out / "shadow-repo"
        verified = shadow / "build/verified"
        verified.mkdir(parents=True)
        (shadow / "BUILD_RUNTIME.sh").write_bytes((ROOT / "BUILD_RUNTIME.sh").read_bytes())
        alias = shadow / "verified-alias"
        alias.symlink_to(verified, target_is_directory=True)
        cases = [("default", verified), ("default", alias)]
        # Also cover the inverse alias: the standard verified destination
        # resolves to the standard default destination.
        for profile, target in (*cases, ("verified", verified)):
            if profile == "verified":
                verified.rmdir()
                verified.symlink_to(verified.parent, target_is_directory=True)
            result = subprocess.run(
                ["sh", "BUILD_RUNTIME.sh", "-O1"], cwd=shadow,
                env={**env, "BXROOT_BUILD_PROFILE": profile,
                     "BXROOT_BUILD_SHM_COPYOUT_VERIFIED": "1", "BXROOT_BUILD_SHM_CLAIM_VERIFIED": "1",
                     "BXROOT_BUILD_OUTPUT_DIR": str(target)},
                stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=15,
            )
            if (result.returncode != 1 or "不能共用同一产物目录" not in result.stdout or calls.read_text()):
                raise SystemExit(f"Profile isolation guard failed (rc={result.returncode}):\n{result.stdout}")

        published = shadow / "build" / library.name
        published.write_bytes(b"standard runtime fixture\n")
        standard_alias = out / "standard-runtime-hardlink.log"
        standard_alias.hardlink_to(published)
        for log_target in (published, standard_alias):
            result = subprocess.run(
                ["sh", "BUILD_RUNTIME.sh", "-O1"], cwd=shadow,
                env={**env, "BXROOT_BUILD_LOG": str(log_target)},
                stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=10,
            )
            if (result.returncode != 1 or "编译日志不能指向" not in result.stdout or
                    calls.read_text() or published.read_bytes() != b"standard runtime fixture\n"):
                raise SystemExit(f"Standard build log guard failed (rc={result.returncode}):\n{result.stdout}")

        clean_out = out / "with spaces"
        clean_out.mkdir()
        (clean_out / library.name).write_bytes(b"runtime fixture\n")
        unrelated = clean_out / metadata.name
        unrelated.write_bytes(b"keep\n")
        result = subprocess.run(
            ["sh", "BUILD_RUNTIME.sh", "clean"], cwd=ROOT,
            env={**os.environ, "BXROOT_BUILD_PROFILE": "default",
                 "BXROOT_BUILD_OUTPUT_DIR": str(clean_out) + "/./"},
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=15,
        )
        if (result.returncode != 0 or (clean_out / library.name).exists() or
                unrelated.read_bytes() != b"keep\n" or library.read_bytes() != b"previous library\n"):
            raise SystemExit(f"Scoped runtime clean failed (rc={result.returncode}):\n{result.stdout}")
    print("BUILD_PUBLICATION_NEGATIVE_PASS")


if __name__ == "__main__":
    main()
    concurrent_publication()
