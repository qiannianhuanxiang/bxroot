#!/bin/sh
# Exercise runner classification, summary aggregation, and health failure using
# only inert synthetic commands; never invoke the real regression matrix.
set -u
ROOT=$(CDPATH= cd -- "$(dirname "$0")/.." && pwd -P) || exit 1
RESULT_BASE=${BXROOT_RESULT_BASE:-$ROOT/build/runner-selftest}
case "$RESULT_BASE" in /tmp|/tmp/*) echo 'ERROR: selftest results must be outside /tmp' >&2; exit 1;; /*) ;; *) exit 1;; esac
mkdir -p "$RESULT_BASE" || exit 1
BASE=$(mktemp -d "$RESULT_BASE/selftest-XXXXXX") || exit 1

# Keep the original health-sabotage test: it proves a damaged runner stops
# immediately rather than cascading into misleading SKIPs.
rc=0
BXROOT_RESULT_BASE="$BASE" sh "$ROOT/test/RUN_ALL.sh" --runner-selftest >"$BASE/output.log" 2>&1 || rc=$?

# These modes execute only built-in mock commands and then call finish_summary,
# the same function used by an ordinary RUN_ALL invocation.
mkdir -p "$BASE/summary-scope" "$BASE/summary-failures" || exit 1
scope_rc=0
BXROOT_RESULT_BASE="$BASE/summary-scope" sh "$ROOT/test/RUN_ALL.sh" --runner-selftest-summary-scope \
    >"$BASE/summary-scope/output.log" 2>&1 || scope_rc=$?
failure_rc=0
BXROOT_RESULT_BASE="$BASE/summary-failures" sh "$ROOT/test/RUN_ALL.sh" --runner-selftest-summary-failures \
    >"$BASE/summary-failures/output.log" 2>&1 || failure_rc=$?

python3 -I - "$BASE" "$rc" "$scope_rc" "$failure_rc" <<'PY'
import pathlib, sys
base=pathlib.Path(sys.argv[1])
rc, scope_rc, failure_rc=map(int,sys.argv[2:])

def one_results(directory):
    files=list((base/directory).glob('quick-*/results.txt'))
    assert len(files)==1, (directory,files)
    rows=[r.split('|',2) for r in files[0].read_text().splitlines()]
    return files[0], rows

# Existing fail-closed runner check: unreviewed labels never run, ordinary
# result classification works, and runner health damage aborts with ERROR.
assert rc==1, ('expected infra failure',rc)
primary, rows=one_results('.')
blocked=['路径参数表实测审计','TRAP 号官方对照审计','审计修复回归','沙箱逃逸',
         '身份权限爆破','路径爆破边界','l2s fork 安全','小栈线程崩溃',
         'environ/system 崩溃','mock unreviewed']
assert [(r[0],r[1]) for r in rows[:len(blocked)]]==[('BLOCKED',n) for n in blocked],rows
assert [r[0] for r in rows[len(blocked):]]==['PASS','SKIP','FAIL','FAIL','ERROR'],rows
assert not (primary.parent/'unreviewed-ran').exists()
assert {p.name for p in primary.parent.glob('step-*.log')}=={
    f'step-{i}.log' for i in range(len(blocked)+1,len(rows)+1)
}
primary_out=(base/'output.log').read_text()
assert 'stop, log=' in primary_out,primary_out

# Direct/manual and missing-optional SKIPs must be counted, while a host ENV
# result is explicitly incomplete rather than being advertised as full success.
scope_file, scope_rows=one_results('summary-scope')
assert [r[0] for r in scope_rows]==['PASS','SKIP','SKIP','ENV'],scope_rows
assert [r[1] for r in scope_rows[1:3]]==['mock missing optional','mock direct skip'],scope_rows
assert scope_rc==0,('scope-only run should remain non-failing',scope_rc)
scope_out=(base/'summary-scope/output.log').read_text()
assert '通过 1 / 失败 0' in scope_out,scope_out
assert '跳过 2 / 隔离阻止 0 / 基础设施错误 0 / 环境限制 1 / 超时 0' in scope_out,scope_out
assert '回归范围不完整，未全部验证' in scope_out,scope_out
assert '全部通过' not in scope_out,scope_out

# The real summary exit path must fail closed for BLOCKED, FAIL, and TIMEOUT,
# even when other mocked outcomes include SKIP and ENV.
failure_file, failure_rows=one_results('summary-failures')
assert [r[0] for r in failure_rows]==['PASS','SKIP','ENV','BLOCKED','FAIL','TIMEOUT'],failure_rows
assert failure_rc==1,('BLOCKED/FAIL/TIMEOUT must make summary non-zero',failure_rc)
assert not (failure_file.parent/'summary-unreviewed-ran').exists()
failure_out=(base/'summary-failures/output.log').read_text()
assert '通过 1 / 失败 1' in failure_out,failure_out
assert '跳过 1 / 隔离阻止 1 / 基础设施错误 0 / 环境限制 1 / 超时 1' in failure_out,failure_out
assert '回归未通过或未完整执行' in failure_out,failure_out
assert '全部通过' not in failure_out,failure_out
print('RUNNER_SELFTEST_PASS evidence='+str(base))
PY
