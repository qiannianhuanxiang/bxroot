# Android / bionic 集成指南

> 面向想把 bxroot 打进 APK（一键 Linux 启动器等）的集成方。
> 本文沉淀 v0.1.1 在 bionic 工具链下的实测编译结论与部署契约。

---

## 一、组件与编译矩阵

| 组件 | bionic (NDK r26+ clang) | 说明 |
|---|---|---|
| `libbxroot-linker.so` | ✅ 零改动 | 无 glibc 专属 API |
| `libbxroot-bridge.so` | ✅ 零改动 | 同上 |
| `libbxroot-stub-loader.so` | ✅ 零改动 | 同上 |
| `libbxroot.so`（launcher） | ⚠️ 见 §二 | 静态链接需 `-latomic`；推荐动态形态 |
| `libbxroot-runtime.so` | ⚠️ 见 §三 | v0.1.1 起主要冲突已条件编译隔离 |

工具链实测：aarch64 原生 clang + NDK bionic sysroot（`--target=aarch64-linux-android21`）。
NDK 不再带 `libgcc.a`，需 `-nodefaultlibs` 规避自动 `-lgcc`。

## 二、launcher 链接形态

- **静态**（`-static`）：bionic 静态 libc 缺 LSE 原子内置
  （`__aarch64_ldadd/cas/swp`）与 `pthread_atfork`，需 `-latomic` 或
  `-Wl,--whole-archive -lc -Wl,--no-whole-archive`。
- **动态**（推荐）：`-shared -fPIE`，随 App `jniLibs` 被 linker 定位。
  launcher 本来就用 `dirname(self)` 找兄弟 `.so`，动态化零源码改动。

## 三、runtime 的 glibc/bionic 边界（v0.1.1 已处理）

| 冲突 | 状态 |
|---|---|
| `ioctl` 与 bionic `overloadable` 声明冲突 | ✅ `#ifndef __ANDROID__` 跳过该钩子（Android 上 ioctl 语义由 ldso 服务提供，路径翻译不依赖它） |
| `dlvsym`（glibc 扩展，bionic 无） | ✅ `#ifdef __ANDROID__` 走 `dlsym`；该降级分支在 Android 本不该走到 |
| `__libc_sigaction`（GLIBC_PRIVATE） | ✅ 弱引用 + 探测，bionic 下退化为不安装 SIGSYS 防护层 |
| `_GNU_SOURCE` 重定义告警 | ✅ `#ifndef` 包裹 |

## 四、部署契约（硬约束）

1. **5 个 `.so` 放同一目录**（APK `jniLibs/arm64-v8a/`，安装后即
   `nativeLibraryDir`）。launcher 用 `dirname(/proc/self/exe)` 找兄弟
   runtime —— 不可拆分目录。
2. **launcher 必须能被 exec**。`nativeLibraryDir` 满足 SELinux 的
   `system_app_data_file` execute 例外（app_data_file 不可 exec）。
3. **rootfs 放 app 私有目录**（`files/`），首次启动从 assets 解压。
4. **SELinux 禁止 `link(2)`** → 必须 `--link2symlink`（DSHA 生产即
   无条件启用）；`link()` 失败时 l2s 也会自动启用，但显式传更稳。
5. **环境变量**：`BXROOT_ROOTFS`（rootfs 绝对路径）、`BXROOT_TMP_DIR`、
   `BXROOT_FAKEROOT=1`、`BXROOT_GUEST_EXE`（guest 视角完整路径）。
6. **execve 用内核视图路径**：给 bridge 的组件路径**不带**
   `/proc/<pid>/root` 前缀（带前缀会让加载器算错 lib_dir → SIGSEGV）。

## 五、X11 / 图形

- GUI 依赖外部 X server（Termux:X11 / XSDL）。bind 形态：
  `bxroot -b /tmp/.X11-unix:/tmp/.X11-unix -e DISPLAY=:0 ...`
- AF_UNIX 的 `bind`/`connect` 路径翻译已内建（上游 proot issue #8 的
  对应能力）；抽象命名空间不受影响。
- GPU 加速（DRM/GBM/vGPU）属于宿主 App 层能力，bxroot 不提供 ——
  纯软件渲染的桌面/终端可跑，硬件加速需 App 侧图形栈配合。

## 六、已知边界

- `pam` 登录族不可用（proot 上游 #156/#174 同样，非 bxroot 缺陷）。
- 静态链接的 guest 二进制拿不到 LD_PRELOAD 注入（upstream 同限制）。
- 内核最低版本未系统验证（Android GKI 4.14/4.19 为主流，欢迎反馈）。

## 七、复现/自查命令

见 `docs/` 的 Android 实测报告（bionic 编译命令逐条可粘贴）。

---

## 八、Android 应用集成实战补充（Ubuntu 24.04 / Node 24 / 静态 musl）

以下经验来自独立 Android 原生应用在 Android 11 / 16 / 17 真机上以 `bxroot` 运行 Ubuntu 24.04 + Node.js 24 + 静态 musl 工具的实测沉淀：

### 1. `/data/user/0` 与 `/data/data` 规范路径

- Android 的 `Context.filesDir` 通常返回 `/data/user/0/<pkg>/files`，而部分系统路径、日志或历史版本运行时习惯 `/data/data/<pkg>/files`。
- 在 **v0.2.5** 中，init selftest 的 `[3] ldso` 与 `[4] rootfs` 直接调用受 `LD_PRELOAD` 拦截的 `stat()`，传入 `/data/user/0/...` 时可能触发假 `ENOENT`（`selftest HAS-FAILURE (fail=1)`）。
- 本仓库已将 `[3] ldso` / `[4] rootfs` 改为与 `[2] ulx` 一致的优先裸 `newfstatat` 检查（嵌套容器下回退 `stat()`）；若需兼容已发布的 v0.2.5 预编译包，启动器仍可将 `/data/user/0/` 规范化为 `/data/data/` 后再传入 `-r`。

### 2. DNS 解析、`/etc/resolv.conf` 与 CA 证书

- **清除悬挂符号链接**：Ubuntu 24.04 base rootfs 默认的 `/etc/resolv.conf` 常指向未运行的 `systemd-resolved`（悬挂符号链接），初始化 rootfs 时应删除符号链接并写入真实 `nameserver` 条目（如 `223.5.5.5`、`119.29.29.29`、`8.8.8.8`）。
- **Node.js DNS 兜底预加载**：`bxroot` 的 `livepatch` path-relay 会重定向 glibc 内联 `openat`，但在关闭 path-relay（`BXROOT_NO_PATHRELAY=1`）或 ASLR 导致 `libc.so.6` 与 `libbxroot-runtime.so` 间距超过 `bl` 指令 ±128 MB 范围时，glibc `getaddrinfo()` 仍可能返回 `EAI_AGAIN`。仓库提供了零依赖的通用兜底脚本 [`tools/node-dns-preload.cjs`](../tools/node-dns-preload.cjs)，可通过 `NODE_OPTIONS="--require=/opt/bxroot/node-dns-preload.cjs"` 在 `dns.lookup` 失败时自动回退到走标准 libc `open()` 的 Node `c-ares` Resolver + `/etc/hosts`（支持用 `BXROOT_DNS_FALLBACK_SERVERS` 自定义兜底 DNS）。
- **TLS CA 证书**：精简 Ubuntu rootfs 不一定自带 `ca-certificates` 包，建议打包 Mozilla CA bundle 至 `/etc/ssl/certs/ca-certificates.crt` 并注入 `SSL_CERT_FILE=/etc/ssl/certs/ca-certificates.crt`。

### 3. 静态 musl / Rust 二进制访问容器内 `AF_UNIX` 套接字

- 动态程序已由 `preload.c` 提供 `AF_UNIX` `bind`/`connect`/`sendto`/`sendmsg` 路径翻译。
- 对于无 `PT_INTERP` 的静态 ELF（例如 `aarch64-unknown-linux-musl` 编译的轻量 MCP/RPC 中继），`static_exec.c` 与 `seccomp_fallback.c` 现已补齐 `bind(200)` / `connect(203)` 的 `AF_UNIX` 路径翻译（跳过抽象命名空间、拒绝超长截断并返回 `-ENAMETOOLONG`）。
- **注意 musl 的取消点调用形态**：musl 的 `connect()` 经过 `__syscall_cp`（系统调用号从寄存器加载，不是 `mov x8,#203 ; svc #0` 立即数形态）。在默认关闭 `BXROOT_SVC_ALL` / `BXROOT_SECCOMP_FALLBACK` 的配置下，静态 musl 进程连容器内 bind 挂载的 UDS（如 `/run/bridge/app.sock`）有两条兼容方案：
  1. 显式启用 `BXROOT_SVC_ALL=1` 或 `BXROOT_SECCOMP_FALLBACK=1`（见 `docs/已知限制与架构能力边界.md` §2.17 的未验证边界说明）；
  2. 更保守且零额外开销的做法：由宿主启动器向容器注入宿主机绝对 UDS 路径环境变量（如 `MYAPP_BRIDGE_HOST_SOCK=/data/data/<pkg>/files/bridge/app.sock`），静态中继优先直连宿主路径，再回退容器内路径。

### 4. Node.js 24 `NODE_COMPILE_CACHE` 零字节缓存保护

- 在容器内启用 `NODE_COMPILE_CACHE=/root/.cache/v8` 可显著加速 Node.js 24 / CLI 工具冷启动。
- 实测部分 Android 环境或 `pwritev` 兼容异常可能留下全部为 0 字节的缓存文件；建议启动器在注入 `NODE_COMPILE_CACHE` 前做一次目录自检，若已有 `≥ 5` 个缓存文件且全部为 `0` 字节则自动降级跳过该变量。

### 5. 最小 bind 集与凭据隔离

- `bxroot` 是兼容运行时，不是安全沙箱，guest 与宿主 App 共享同一 Android UID。
- 生产集成建议只 bind `/dev`、`/proc`、`/sys` 与 `0700` 的私有 UDS 桥接目录（可选单个显式工作区），**默认不 bind `/sdcard`**；App 侧 Keystore 密文、配对密钥与审计日志放在 bind 集之外的私有目录（如 `files/security/`），并确保 UDS 文件权限为 `0600`。

### 6. Android 11–14（API 30–34）App seccomp 与 `clone3(435)` 兼容（`BXROOT_PATCH_CLONE3=1`）

- **现象与根因**：
  - 在 Android 11（API 30，Phh-Treble GSI，内核 `4.19.127`）与 Android 14（API 34，`vivo V2136A`）上，通过 `untrusted_app` 启动 Ubuntu 24.04（glibc 2.39）+ Node 24 时，`node -v` 可通过，但凡涉及多线程（如 `pthread_create` / libuv / V8 worker）均以 **`exit=159`（`SIGSYS`）** 终止；而同一套包在 `run-as`（无 App zygote seccomp）或 Android 15 / 16 / 17 真机均正常。
  - 对照 AOSP `SECCOMP_ALLOWLIST_COMMON.TXT` 核实：`clone3(435)` **直到 Android 15（API 35）才加入应用白名单**（并非 Android 12）。Android 11–14 的 App seccomp 策略对 `clone3(435)` 触发 `SECCOMP_RET_TRAP`，而 glibc 2.34+ 的 `pthread_create()` 在发起 `clone3` 前已屏蔽全部信号，进程在拿到 `-ENOSYS` 回退 `clone(2)` 之前即被内核以 `SIGSYS` 直接杀死。
- **应对方式（默认关闭、按需启用）**：
  - 启动器在检测到 **`Build.VERSION.SDK_INT < 35`**（Android 11–14）时注入环境变量 **`BXROOT_PATCH_CLONE3=1`**（建议同时配 `UV_USE_IO_URING=0`）；在 Android 15+（API 35+）不设置该变量，保持原生 `clone3` 零开销路径。
  - 开启 `BXROOT_PATCH_CLONE3=1` 后：
    1. `livepatch.c` 的运行期指令扫描会把 libc 中 `mov x8, #435` 的内联 `svc #0` 原地改写为 `mov x0, #-38`（`0x928004a0`，返回 `-ENOSYS`），促使 glibc 立即回退到 `clone(2)`，同时导出 `bxroot_livepatch_clone3_hits()` 供诊断；
    2. `syscall_guard.c` 同步对经 `syscall(435, ...)` 发起的调用直接返回 `-1 / errno=ENOSYS`（`BXROOT_RAW_SYSCALL=1` 时仍透传）。
- **验证边界**：ARM64 Ubuntu 24.04 容器中已验证 `RUN_LIVEPATCH_SCAN.sh` / `RUN_LIVEPATCH_AUDIT.sh` 全过、`QEMU_STRACE=1` 下 C 多线程 / `posix_spawn` / Node 24（`worker_threads`、`node-pty`）的 `clone3(435)` 系统调用数归零；官方 Android 14 模拟器（`SELinux Enforcing`、`untrusted_app`）已验证 `mprotect` 改写 `libc.so.6` 零 `execmod` 拒绝。因 `x86_64` 模拟器经 `libndk_translation` 转译（剥离了 guest 代码映射 `x` 位并在用户态自行拦截 `clone3`），原生 ARM64 Android 11–14 真机端到端复测仍待真机闭环。
