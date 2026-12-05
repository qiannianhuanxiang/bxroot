# Wait 测试 RTLD_NEXT 假设修正

旧日志的7个失败全部是 late-dlopen stub 计数为0；真实子进程状态、WNOHANG/WUNTRACED/WNOWAIT边界与ledger已经成功。将RTLD_GLOBAL的后加载顺序解释成必然RTLD_NEXT命中并不成立：scope、已加载libc、linker服务及缓存都会影响选择。句柄dlsym直接调用也不等价于LD_PRELOAD PLT注入。

源码归属须区分：src/proc/proc.c提供ledger以及其自己的px_dlsym；当前源码wait导出实现位于src/runtime/preload.c，px_wait_dlsym经bxroot_next_symbol走linker服务或原生dlsym。wait3可回落wait4。当前源码不保证late stub为后端；观察构建产物真实执行成功也不能仅凭计数0认定选用了裸syscall fallback，具体后端需部署链追踪。当时只修正了测试，未修改 runtime；第四批的运行时改动见下文。

修正后的两层验证：

- Runtime kernel-ledger：保留原有退出/信号/停止/WNOHANG/WNOWAIT/ECHILD/30轮账本断言，增加AArch64 inline svc wait4确认已回收的正PID再次返回ECHILD，防止只伪造返回值/账本却未等真实kernel。
- Independent stub：通过stub自身句柄直调waitpid/wait4/wait3/waitid；四入口检查真实退出状态及精确调用数1，waitid WNOWAIT后由裸kernel完成回收，再确认ECHILD。stub在AArch64使用inline svc，计数原子访问。late stub计数仅显示观察，不作为backend契约。

父进程隔离运行库构造副作用；所有测试kill检查正PID，只对fork的子进程操作。runner使用私有mktemp fixture、严格-Werror编译、timeout、唯一PASS标记；独立SIGKILL自检必须被父进程归类rc1，崩溃或缺完成标记不允许假PASS。

实际执行 `sh test/RUN_WAIT_TESTS.sh`：15 cases、69 checks、0 failed；stub四入口精确计数通过、runtime late stub仍0但kernel/ledger通过；崩溃自检rc1和wait四符号导出门禁通过。完整日志位于 /root/work/bxroot-wait-repaired.log。

仍不能证明：真实APK/guest LD_PRELOAD下PLT自动插入；真实fork hook自动ledger登记（本测试显式登记）；特定RTLD_NEXT/libc/raw fallback后端选择；跨线程并发解析安全性。需要在真实启动链另做调用者未显式dlsym的PLT注入测试，不能把本项PASS推广到该层。

## 第四批：确实回收才记账

- [wait 钩子](../src/runtime/preload.c) 对 `waitpid`、`wait4`、`wait3` 的 `status == NULL` 使用私有状态，不改变非空指针传递；只有底层返回正 PID 和终止状态才更新账本。`waitid` 按实际返回的 `si_pid` 记账，而不是进程组 ID、忽略的参数或 PIDFD。失败、空轮询、停止、继续以及 `waitid(WNOWAIT)` 不记账；`waitid(..., NULL, ...)` 仍原样转发，不凭选择器猜测退出的 PID。wait4 族原有的 `WNOWAIT` 兼容处理不变。
- [句柄回归](../test/test_wait_hooks.c) 同时核对真实内核回收和账本 `LIVE → REAPED`。用前三批代码加旧 wait 区块构建对照：五种新增调用均已从内核回收，但旧库仍留在 `LIVE`；新版通过相同的 21 个用例、103 条断言。新增用例只使用自然退出的私有子进程；停止事件复用已有测试夹具。
- [原生探针](../test/host/probe_native_fork_wait.c) 在标准 Linux 预加载下直接调用导入符号，供 [独立 ARM64 runner](../.github/workflows/native-arm64.yml) 验证，不代替 Android 自定义加载链。等待钩子的记账仍要获取互斥锁：如果 `SIGCHLD` 处理器打断同一线程的持锁区并再调用等待钩子，存在重入自锁风险；现在空状态路径也会执行此记账。未解决该风险、PID 重用竞态或未经过钩子的调用。
- 本批不改进程组策略。组长被回收不代表进程组已空；账本记录可能使既有组探测策略拒绝该组。PTC 的直接退出、管道收尾和进程组清理仍需分别验收。

## 第五批：扩容失败的自锁与退出边界

**已修复：** [账本插入](../src/proc/proc.c#L592-L639) 在扩容失败时已经持有互斥锁，不能再调用会重复取锁的公开淘汰入口。现在插入走内部已持锁的函数；独立调用公开入口仍正常加锁。淘汰仍只移除 `REAPED` 条目。用[分配失败夹具](../test/host/probe_ledger_pressure.c)对照：旧版在淘汰分支超时，新版可以淘汰已回收条目、保留全部 `LIVE` 条目；全是 `LIVE` 且表满时返回 `PX_EFULL`，恢复分配后可以继续扩容。

**当时复现的两个问题（`SIGCHLD` 已在后续集中修复中处理）：**

- [进程组探针](../test/host/probe_group_liveness.c)：组长已被内核回收后，成员仍能应答且仍在该组。内核的零信号探测成功，bxroot 按拒绝策略合成 `ESRCH`；等最后一个成员自然退出并回收，两侧才都返回 `ESRCH`。夹具手动登记、回收后更新账本并直调库里的钩子，不证明自动预加载或真实 PTC 使用该路径。为避免数字 PGID 被复用后经共享 `alive()` 检查扩大非零信号窗口，本轮保留该策略，不将内核探测作为生产活性或清理授权；这仍是明确待办。
- [SIGCHLD 探针](../test/host/probe_wait_sigchld.c)：在账本扩容的持锁区让自有子进程自然退出；未屏蔽时，处理器内的 `waitpid` 已回收子进程，但没从记账返回。预先屏蔽 `SIGCHLD` 并在锁区结束后解除的对照可正常返回，账本变为 `REAPED`。测试使用句柄直调和内核等待对照；第五批当时只做了这个定位对照，没有调整生产路径。

```sh
sh test/RUN_PROC_BOUNDARIES.sh --pressure
BXROOT_SO=/absolute/path/to/libbxroot-runtime.so sh test/RUN_PROC_BOUNDARIES.sh --observe
```

[运行器](../test/RUN_PROC_BOUNDARIES.sh) 的 `--pressure` 与 `--wait-sigchld` 是严格回归；`--observe` 仅报告开放生命周期限制，发现已知问题返回 3，夹具不完整返回 2。组探针结果是诊断，当前预期仍记录组长已回收但成员存活时的策略性 ESRCH；不证明 Android/PTC 自动绑定或组实例身份。

## 集中修复：同线程 `SIGCHLD` 重入

[账本锁](../src/proc/proc.c#L208-L251) 在取锁前用现有 `pthread_sigmask` 暂时阻塞当前线程的 `SIGCHLD`；释放锁后仅在原本未阻塞时解除该位。其他信号位、`errno`、账本规则和信号发送权限不变；不把额外屏蔽延伸到真正的等待或 `fork`/`exec`。若阻塞调用失败仍完成原有的加锁记账，此时不保证避免重入；若解除阻塞失败，该位可能保持阻塞。没有改动掩码策略，也不宣称 wait 钩子普遍具备异步信号安全性。

```sh
BXROOT_SO=/absolute/path/to/libbxroot-runtime.so sh test/RUN_PROC_BOUNDARIES.sh --wait-sigchld
```

[严格回归](../test/RUN_PROC_BOUNDARIES.sh) 要求初始阻塞与未阻塞的两种夹具均正常完成等待记账，核对内核已消费终止事件、账本变为 `REAPED`，并逐位检查掩码（含无关的 `SIGUSR1`）。旧库在未阻塞夹具超时，修复后两项通过。夹具直接调用库中的 wait 包装器，不能代替自动插入或 Android 验收。

组长被回收而组内仍有活成员的误判仍保留为独立待办：现有账本无法证明组实例身份或成员覆盖，不改返回值、等待或授权策略。新库 `--observe` 仍返回 3，报告这一项已知限制。
