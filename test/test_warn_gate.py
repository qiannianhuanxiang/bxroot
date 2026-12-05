#!/usr/bin/env python3
"""Exercise warning-gate status handling with a fake compiler, never compile C."""
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
FAKE = r'''import os
from pathlib import Path
import sys
mode = os.environ['MOCK_MODE']
if '-dumpversion' in sys.argv:
    if mode == 'version_failure':
        raise SystemExit(9)
    print('mock-1')
    raise SystemExit(0)
source = sys.argv[-1]
state = Path(os.environ['MOCK_STATE']) / source.replace('/', '_')
count = int(state.read_text()) + 1 if state.exists() else 1
state.write_text(str(count))
if mode == 'compile_timeout':
    print('gcc: internal compiler error: synthetic diagnostic', file=sys.stderr)
    raise SystemExit(124)
if mode == 'ice' or (mode.startswith('ice_then_') and count == 1):
    print('gcc: internal compiler error: synthetic compiler failure', file=sys.stderr)
    raise SystemExit(4)
if mode in ('error_warning', 'ice_then_error'):
    print('gcc: warning: synthetic driver warning', file=sys.stderr)
    print(source + ':1:2: error: synthetic source error', file=sys.stderr)
    raise SystemExit(9)
if mode == 'source_warning':
    print(source + ':1:2: warning: synthetic source warning', file=sys.stderr)
elif mode == 'tool_warning':
    print('gcc: warning: synthetic driver warning', file=sys.stderr)
'''


def main():
    work = Path(tempfile.mkdtemp(prefix='.tmp-warn-gate-', dir=ROOT))
    try:
        compiler = work / 'compiler'
        compiler.write_text('#!' + sys.executable + '\n' + FAKE)
        compiler.chmod(0o700)
        scenarios = [('clean', 0), ('tool_warning', 0), ('source_warning', 1),
                     ('error_warning', 1), ('ice_then_error', 1),
                     ('ice_then_ok', 0), ('ice', 2)]
        for mode, expected in scenarios:
            state = work / mode
            state.mkdir()
            env = dict(os.environ, CC=str(compiler), MOCK_STATE=str(state),
                       MOCK_MODE=mode, TMPDIR=str(work), LC_ALL='C')
            p = subprocess.run(['sh', str(ROOT / 'test/RUN_WARN_GATE.sh')],
                               cwd=ROOT, env=env, capture_output=True, text=True, timeout=60)
            if p.returncode != expected:
                raise AssertionError((mode, expected, p.returncode, p.stdout, p.stderr))
            attempts = [int(path.read_text()) for path in state.iterdir()]
            assert attempts, (mode, 'no compilation attempts observed')
            limit = 10 if mode == 'ice' else (2 if mode.startswith('ice_then_') else 1)
            assert all(n == limit for n in attempts), (mode, attempts)
            if mode in ('error_warning', 'ice_then_error'):
                assert '9' in p.stdout and '零告警' not in p.stdout, p.stdout
            print(f'WARN_GATE_SELFTEST case={mode} rc={p.returncode} units={len(attempts)}')
        for mode, expected, units, diagnostic in (
                ('version_failure', 2, 0, '无法查询编译器版本'),
                ('compile_timeout', 124, 1, '编译超时或被终止')):
            state = work / mode
            state.mkdir()
            env = dict(os.environ, CC=str(compiler), MOCK_STATE=str(state),
                       MOCK_MODE=mode, TMPDIR=str(work), LC_ALL='C')
            p = subprocess.run(['sh', str(ROOT / 'test/RUN_WARN_GATE.sh')],
                               cwd=ROOT, env=env, capture_output=True, text=True, timeout=15)
            assert p.returncode == expected and diagnostic in p.stderr, (mode, p.returncode, p.stderr)
            assert [int(f.read_text()) for f in state.iterdir()] == [1] * units
            print(f'WARN_GATE_SELFTEST case={mode} rc={p.returncode} units={units}')
        proc = work / 'proc override'
        proc.mkdir()
        state = work / 'proc-override-state'
        state.mkdir()
        env = dict(os.environ, CC=str(compiler), MOCK_STATE=str(state), MOCK_MODE='clean',
                   TMPDIR=str(work), BXROOT_PROC_DIR=str(proc), LC_ALL='C')
        args = ['sh', str(ROOT / 'test/RUN_WARN_GATE.sh')]
        p = subprocess.run(args, cwd=ROOT, env=env, capture_output=True, text=True, timeout=15)
        assert p.returncode == 2 and '缺少必需编译单元' in p.stderr and not list(state.iterdir()), p
        (proc / 'proc.c').write_text('/* mock-only source */\n')
        p = subprocess.run(args, cwd=ROOT, env=env, capture_output=True, text=True, timeout=15)
        proc_key = str(proc / 'proc.c').replace('/', '_')
        assert p.returncode == 0 and (state / proc_key).read_text() == '1', p
        print('WARN_GATE_PROC_OVERRIDE_PASS cases=2')
        assert not list(work.glob('bxroot-warn.*')), 'leftover diagnostic scratch file'
        bad_path = work / 'not-a-directory'
        bad_path.write_text('keep intact\n')
        state = work / 'bad-scratch'
        state.mkdir()
        env = dict(os.environ, CC=str(compiler), MOCK_STATE=str(state), MOCK_MODE='clean',
                   TMPDIR=str(bad_path), LC_ALL='C')
        p = subprocess.run(['sh', str(ROOT / 'test/RUN_WARN_GATE.sh')],
                           cwd=ROOT, env=env, capture_output=True, text=True, timeout=15)
        assert p.returncode == 2 and '无法创建告警诊断目录' in p.stderr, (p.returncode, p.stderr)
        assert not list(state.iterdir()), 'compiler ran without diagnostic scratch space'
        assert bad_path.read_text() == 'keep intact\n'
        print('WARN_GATE_SELFTEST case=bad_scratch rc=2 units=0')
        print('WARN_GATE_SELFTEST_PASS')
        return 0
    finally:
        # Delete only the exact private fixture that this process created.
        assert work.parent == ROOT and work.name.startswith('.tmp-warn-gate-')
        assert not work.is_symlink() and work.resolve() == ROOT / work.name
        shutil.rmtree(work)


if __name__ == '__main__':
    raise SystemExit(main())
