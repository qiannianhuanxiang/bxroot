# 原生 ARM64 验证入口

## 已准备

`.github/workflows/native-arm64.yml` 在 `ubuntu-24.04-arm` 执行：原生 l2s 与 fakeroot 协同、mock 同名竞争、真实文件系统 B16–B17 限制见证、集中 l2s 跨进程事务锁回归、SHM 文件后端、copyout 两模式、OFD claim、ID ABA、fork 门窗口、static exec fd/映射、实际 SHM TRAP、原生 Linux LD_PRELOAD 自动 fork/wait。B16–B17 直接调用 runtime，展示未持外层锁时底层旧快照仍能复现；`RUN_L2S_TRANSACTION.sh` 则检验 flock 协议自身互斥，二者不证明任意外部写者被序列化。权限仅 `contents: read`，checkout 不持久化认证，不发布或部署。执行型回归必须成功退出并输出唯一的精确完成标记；超时、缺失、重复或无法读取标记都不计通过。

[运行器](../test/RUN_NATIVE_CI.sh) 的 `run` 模式拒绝 DSHA/Android/PRoot 环境标记、设备路径、被追踪进程以及进程祖先中的 PRoot。环境检查路径或进程祖先不可读时也会明确拒绝；不能把不可读按「不存在」处理。`--compile-only` 不运行探针，当前 AArch64 工作区可以进行编译验证，但它不证明原生文件系统或 TRAP 行为。

日志根目录由 `BXROOT_NATIVE_CI_OUTPUT` 指定，未指定则为临时根下独立结果目录。编译和执行各有独立账本，记录退出码、精确标记命中数和日志路径；仅按退出码判定的编译步骤记 `marker_hits=-`，标记读取错误记 `marker_hits=error` 并失败。账本以 `status` 区分 `PASS`、`FAIL`、`TIMEOUT`（124）、`KILLED`（137）及依赖未满足的 `BLOCKED`；非零退出不会因打印了成功标记而通过。`metadata.txt` 区分干净和有本地改动的源码树，不把后者当作已提交的 `HEAD` 证据。verified runtime 或 fork probe 编译失败时，依赖项记 `BLOCKED`，不拿旧库或未生成的探针补跑。运行模式在本轮私有源码副本中生成 verified 库，绑定校验后的 SHA-256 与所有后续消费者，避免另一次构建或 clean 替换共享库；该分支的[私有构建入口](../tools/build-native-ci-verified.sh)已单独验证：配置、摘要、ELF 和函数导出均通过，元数据以不覆盖已有目标的硬链接保存在同轮结果目录。完整运行仍待独立 ARM64 runner。

工作流显式安装 GCC、libc 开发文件（含静态库）、binutils 与 Python 3，保存工具链、两阶段的总日志和 runtime 编译器日志。结果/日志和构建产物不会在退出时删除，手工重复执行 compile-only 会在每个私有 run 目录保留 runtime/probe 二进制；CI runner 在 job 后清理临时磁盘。CI 工件只上传 `.log`、`results.txt`、`metadata.txt`，不上传 DSHA APK、源码、设备日志或构建二进制。

第二批增加 [l2s 真实计数后端故障回归](../test/RUN_L2S_COUNT.sh) 和 [回入口执行回归](../test/RUN_HOST_ENTER.sh)。回入口须在同一作业中完成静态 helper 和 Linux 解释器下的 freestanding PIE 两段，才输出成功标记。该项不等价于 Android `/system/bin/linker64` 或 APK 验收，也不能把仅编译结果当成执行结果。

第三批增加 [ULX 信号掩码对照回归](../test/RUN_ULX_SIGMASK.sh)。它用同一个本地探针对照真实 `execve` 和 ULX 交接，检查普通信号的阻塞位、未阻塞对照和待决位。直接执行基线异常算失败，不归因为 ULX，也不计作通过；`--compile-only` 不提供执行证据。

本地 AArch64 容器中，旧版 ULX 成功到达探针入口，但把 `SIGUSR1`、`SIGTERM` 的阻塞位从 `0x4200` 清成 `0`；修复后，空掩码、阻塞无待决、阻塞有待决三种情况都与同一探针的直接执行结果一致。另用正式 `-O2`、16 KiB 对齐的 ULX 重跑通过。这是对加载器交接点的验证，不是独立 runner、Android APK 或 PTC 验收。

第四批在运行时构建后增跑 [wait 钩子回归](../test/RUN_WAIT_TESTS.sh)，并扩展 [原生 fork/wait 探针](../test/host/probe_native_fork_wait.c)：普通符号调用验证 `waitpid(NULL)` 和 `waitid(P_ALL/P_PGID)`，同时检查自动登记、`WNOWAIT` 后保持 `LIVE`、真正回收后转为 `REAPED`。句柄回归和自动插入分开留证；后者在本地只验证了编译及符号导入，未运行独立 ARM64 作业，不等价于 Android APK 或 PTC 验收。

第五批增加 [进程账本压力回归](../test/RUN_PROC_BOUNDARIES.sh)：CI 执行 `--pressure`，断言扩容失败时只淘汰已回收条目、满表能返回错误而不自锁。`--compile-only` 也编译两个诊断探针；`--observe` 是单独的本地诊断，复现已知问题时返回非零，不作为 CI 的通过项。见 [进程回收测试说明](TEST-wait-resolution.md)。

集中修复加入两项严格门禁：[独立静态加载的信号继承](../test/RUN_STATIC_SIGMASK.sh) 和 [账本 `SIGCHLD` 重入](../test/RUN_PROC_BOUNDARIES.sh) 的 `--wait-sigchld`。前者在正常生成的非重叠 `ET_DYN` 上比较内核 `execve` 与真实静态加载函数，测试初始空、阻塞、阻塞且待决三种状态；还单独验证 `ET_EXEC` 同址重装和遇到外部占页时安全回退。这不是重装提交后所有错误路径的覆盖。后者要求在初始阻塞和未阻塞两种情况下都正确完成记账；不把 `--observe` 报告的进程组误判当作 PASS。集成库和这些有界夹具已在本地 AArch64 验证；独立原生作业及 Android 真机仍待运行。

[运行器](../test/RUN_NATIVE_CI.sh) 也登记了两个契约夹具：ULX 通过 mock 检查映射预留返回地址与 `AT_SECURE` 保留（不实际重映射或执行客体），SHM 检查私有目录权限与缓存目录身份。两者在 compile-only 只编译，run 模式分别要求唯一的 `ULX_CONTRACTS_PASS` 和 `SHM_ANCHOR_IDENTITY_PASS`。

## 当前实证

| 验证层 | 已取得的证据 | 不包含 |
|---|---|---|
| DSHA 本地 ARM64 构建 | 完整纯编译门禁 26/26 项通过；运行库配置、摘要及 16 KiB ELF 对齐通过 | 未执行原生 CI 探针 |
| Android ARM64 Termux（Bionic） | 最新完整快照 15/15 项通过，含严格 atfork、静态 SHM TRAP、锁 inode 固定、描述符保留/关闭对照及 l2s 文件系统回归 | 不证明 glibc preload 或 APK guest 行为 |
| 独立 Linux ARM64（glibc） | 工作流和运行入口已准备 | 未取得独立运行账本；当前 DSHA 环境被守卫拒绝 |
| 目标 APK guest | 无完整验收结果 | 不据此启用生产 SHM 能力开关 |

- 工作流经现有 YAML parser 解析，runner/triggers/只读权限检查通过。
- `sh -n test/RUN_NATIVE_CI.sh` 通过。完整 l2s 与 l2s/fakeroot 协同现复用各自的运行入口做真实链接，分别输出 `L2S_FULL_COMPILE_PASS` 与 `INTEGRATION_COMPILE_PASS`，不执行探针。最新完整纯编译运行还执行了 mock、计数、事务锁和元数据多入口夹具的独立编译链接；新增静态描述符联合夹具编译，26 项账本均记录 `status=PASS`，要求标记的步骤各出现一次（证据目录：`/tmp/bxroot-stage-final.n9XnPl/run-BGIzP4`，同轮保存了实际 GCC 的完整版本输出）。这是该次源码快照的构建证据，不覆盖后续修改或钩子执行。
- `CI=true ... --compile-only` 输出 `NATIVE_CI_COMPILE_PASS`；除语法检查外，还对 D3、realpath、raw-syscall、proc-fd、count、transaction 与 preload hook fixture 做完整 compile/link 检查，各自要求唯一 `COMPILE PASS` 标记，不运行这些 probe；此外会在该次 run 的独立结果目录内从当前源码重建 default runtime，并核验 preload smoke 使用的 hook/transaction 导出符号及静态重置对接的 `bxroot_l2s_transaction_preserve_fd`（`L2S_PRELOAD_RUNTIME_EXPORTS_PASS`）；不会覆盖共享的 `build/libbxroot-runtime.so`。
- 在 DSHA ARM64 工作区使用独立输出目录构建 default runtime 和七件配套产物，8/8 通过 AArch64 与 16 KiB PT_LOAD 对齐检查；配套产物统一 Make 告警参数后重建零告警。这是构建证据，未运行 APK 或安装产物。
- [编译告警门禁](../test/RUN_WARN_GATE.sh) 加入版本探测和单次编译时限后，在 DSHA ARM64 工作区用 GCC 13 重新真实编译全部 24 个单元，零告警、退出 0；[状态自测](../test/test_warn_gate.py) 覆盖版本失败、超时与 ICE 区分。随后修复了必需源码缺失被跳过及 `BXROOT_PROC_DIR` 含空格时被拆分的问题：12 项自测通过，真实编译再次覆盖 24/24 个单元、零告警。最近一次全覆盖复跑发现并修复了构造期诊断的 `write()` 返回值告警，随后 24/24 单元再次零告警（日志：`/tmp/bxroot-warnings-current.Pns2Yz/warn.log`）；懒启用与诊断的 21 项契约自测通过。
- DSHA 工作区尝试 `run` 模式，在测试前因 `DSH_HOME` 明确拒绝，rc1。
- Android ARM64 原生 Termux（Bionic）使用 [Termux 专用入口](../test/RUN_TERMUX_NATIVE.sh) 在私有源码快照中执行。最新完整账本为 `$HOME/bxroot-native-check.5okvLR/termux-results-5xSjUQ`：15 项全部通过、退出 0。完整 l2s 32 例、447 项断言；mock 16 例、334 项断言；元数据多入口 27 项；标志判定 17 项。事务锁输出 `L2S_TRANSACTION_RECHECK_PASS`、`L2S_TRANSACTION_LOCK_PASS` 和 `L2S_TRANSACTION_ATFORK_PASS`，静态描述符输出 `STATIC_SHM_FD_PASS`。这些是 Termux 夹具证据，不是 glibc preload 或 APK guest 验收。
- 早期 Termux 快照曾验证：继承 `L2S_MOCK_ONLY=1` / `L2S_MP_ONLY=1` 不会缩减完整 l2s 覆盖；继承 `BXROOT_COMPILE_ONLY=1` 不会使 Termux 计数及事务锁项只编译不执行。那些快照的断言数随迭代变化，不作为最新整跑结果。
- 静态 SHM 探针用真实 SIGSYS 交付计数区分 `TRAP_UNREACHED` 与已到达处理器；收到信号后默认 gate 的 `ENOSYS` 作为正确关闭，verified 模式的错误作为失败。
- PRoot 下 syscall 的绝对路径对照已证实原因：裸 `mkdirat/openat` 返回 `-ENOENT`，而把相同私有 fixture 放在当前仓库工作目录的相对目录后，fd 探针通过。修复已在 fd/syscall 两个 runner 中使用随机名、0700、路径身份检查的相对私有目录。
- 本轮执行 `sh test/RUN_STATIC_SIGMASK.sh`，六组信号状态加 ET_EXEC 同址重装与外部占页安全拒绝均通过；这是本地 AArch64 Linux fixture，不等价于 Android/独立 runner。
- 本轮执行 `sh test/RUN_L2S_MP_WINDOW.sh`：真实文件系统多进程 B16–B17 两个确定交错、42 条检查通过，复现旧 rename commit 可破坏新代、旧 unlink 可移除新代客户名字；这是缺陷见证，不代表生产竞态已修复。CI 单独记录这项已知窗口观察。
- 集中 l2s 事务锁在稳定 absolute `BXROOT_L2S_DIR` 下用固定 flock inode 串行化参与的 runtime hook；不适用于散落布局、不同 store、raw syscall 或外部写者，锁 inode 不得被外部替换。`RUN_L2S_TRANSACTION.sh` 本地证明独立进程互斥；同一线程嵌套 acquire 返回 `EDEADLK`；首次成功获取后固定锁 inode，之后缺失/替换必须 `EIO` 失败关闭。等候 `flock` 返回后还会复核目录权限及命名锁文件身份；集成的 `L2S_TRANSACTION_RECHECK_PASS` 夹具验证首次复核失败不固定 inode，恢复权限后可重新获取。外层 PRoot 会绕过 standalone probe 的 libc `pthread_atfork`，故本地显示 `L2S_TRANSACTION_FORK_WAIT_SKIP`。Native CI 设 `BXROOT_REQUIRE_ATFORK=1`，要求实际观察 prepare 回调，并检查另一个线程的 fork 等待释放；持锁线程自己 fork 时则断言子进程以 127 退出且父线程仍可正常解锁。
- Native CI run 模式也执行 `RUN_L2S_COUNT.sh`：覆盖 count token/缓冲区边界、原子发布与故障注入、多进程更新；若 worker 测试断言失败，fixture 会先终止并回收已启动子进程，再由 runner 清理目录。
- [集中布局真实 hook smoke](../test/RUN_L2S_PRELOAD_LOCK.sh) 通过 `dlopen` 和 link-map 核对 hook 入口的归属，直接调用 runtime 的 link/unlink/remove/stat/renameat。它检查物理客户路径确为 symlink、`remove` 后剩余别名的 `st_nlink` 确实下降，并以双进程握手验证持锁期间竞争 link 不返回。新编译的 AArch64 runtime 反汇编显示 `remove` 到 `lstat`/`unlink`/`rmdir` 的分派走三个库内实现，不经这三个公开符号的 PLT；这是链接证据，不是 hook 执行证据。Native CI compile-only 链接探针但不运行；在本工作区 DSHA/PRoot 下 smoke 按设计 SKIP，原生 hook 行为仍待独立 ARM64 运行验证。它也不单独证明标准 PLT interposition。
- [IPC_STAT 运行器](../test/RUN_RUNTIME_STAT.sh) 在一个私有目录内执行 copyout 关闭和开启两种构建，各需退出 0 并输出一次 `RUNTIME_IPC_STAT_PASS`，然后才打印唯一汇总 `RESULT: runtime IPC_STAT both modes PASS`。本地两种模式各 8 组通过，原生门禁只匹配汇总行，不把两条子标记误计为重复汇总。SHM claim 两模式和 ID ABA 同样通过，实际夹具现在留在各自的运行器目录内。[claim 探针](../test/shm/probe_shm_claim.c) 的失败路径先关闭管道让持锁子进程退出，再回收子进程和清理文件；用临时探针在持锁握手后注入失败，验证了退出码保留、子进程已回收且夹具目录被清理。
- 远程权限核验命令 `GIT_TERMINAL_PROMPT=0 git push --dry-run origin HEAD:refs/heads/fix/shm-hardening-guest-reentry` 返回128：当前HTTPS GitHub身份不可用。没有实际push。

## 运行条件

原生进程必须能读取自身和祖先的 `/proc` 信息，并能确定设备路径标记不存在。普通非 root runner 若无法查验 `/root/.dsh/.bridge_headers`（例如上级目录不可遍历），会明确拒绝并保存原因；这不是通过项，不应靠忽略 `EACCES` 或把全部测试改用 root 来换取绿灯。该权限前提和完整运行仍须在实际 runner 上验证。

恢复既有仓库GitHub认证后可推送该分支，通过PR触发原生作业。`workflow_dispatch` 手动入口需先让GitHub在默认分支注册该workflow，不能假定仅在新分支新增文件就已有手动入口。此前公开bxroot仓库的授权不等于当前会话仍有可用凭据；不得把凭据写进仓库、日志或URL。没有认证或真实runner结果时，本文件只能说明入口准备完成，不能声称剩余原生测试通过。

### 独立 ARM64 验收交接

在符合上述条件的独立 Linux AArch64 runner 上，以待验收的同一份源码运行以下命令。当前 DSHA/Termux 不是该 `run` 模式的替代环境，不要清除设备标记、改变权限或关闭守卫以求通过。

```sh
export CI=true
export BXROOT_NATIVE_CI_OUTPUT="$(mktemp -d)"
sh test/RUN_NATIVE_CI.sh --compile-only && sh test/RUN_NATIVE_CI.sh run
```

保留两次运行的 `metadata.txt`、`results.txt`、`compiler-version.log` 和运行库元数据；执行模式须退出 0，账本无 `FAIL`、`TIMEOUT`、`KILLED` 或 `BLOCKED`，且输出 `NATIVE_CI_PASS`。重点核对 preload、严格 atfork 及原生 fork/wait 的独立日志；纯编译的标记不可替代它们。即使独立 Linux 回归通过，仍须单独完成[目标 APK 能力验收](BUILD-runtime-capability-matrix.md#gate-开启条件)，再考虑生产 gate-on 发布。

### 当前环境的限制

后续只读核查还确认：GH_TOKEN/GITHUB_TOKEN不存在，git credential helper未配置，Docker/Podman均不可用；公共Actions API读取被网络工具拒绝（api.github.com解析为非公网地址）。没有读取/输出凭据值，没有重复push认证失败，也没有换通道绕过网络工具拒绝。

`test/RUN_ISOLATED_AUDITS.sh` 是另一条外部受限Docker审计入口，需要预加载arm64工具镜像、rootless/userns-remap、builtin seccomp等条件。当前Docker vfs/无网络变体在离线镜像导入时因vfs layerdb错误退出。之后直接使用 `unshare -Urmpf --mount-proc` 创建私有user/mount/PID namespace；探测成功，并在其中运行 `RUN_L2S_MOCK.sh`、`RUN_SHM_CLAIM.sh`、`RUN_SHM_ID_ABA.sh`、`RUN_SHM_FORK_GATE.sh` 全部通过。该namespace继承外层PRoot进程树，所以不改变原生l2s/SIGSYS证据；mount/chroot/全号扫描仍未执行。其余结果即使收集成功也标记受限观测/不完整原生语义，不用来替代APK应用UID的最终seccomp/ABI验证。
