# Bxroot 顶层 Makefile
# 构建所有 8 个组件（DSHA bxroot 原生库接口）

CC = aarch64-linux-gnu-gcc-13
BUILD_DIR = build

# GCC 13.3.0 在 DSHA 容器里有间歇性 ICE，尤其是 -O2 的 native enter。
# Make 仍默认 -O2；可显式用 OPT_LEVEL=-O1 构建，不重试或吞掉编译错误。
# 正式的 runtime 构建走 ./BUILD_RUNTIME.sh（含 profile、元数据与符号验收）。
OPT_LEVEL ?= -O2
DEBUG_OPT_LEVEL ?= -O0
DEBUG_CFLAGS ?=
# Match the warning gate: the empty feature-macro definition matches units
# that define it themselves; nonnull checks are intentional in libc hooks.
COMMON_CFLAGS = $(OPT_LEVEL) -Wall -Wextra -Wformat=2 -Wno-nonnull-compare -Wno-unused-parameter -D_GNU_SOURCE= $(CFLAGS) $(DEBUG_CFLAGS)
SO_CFLAGS = -shared -fPIC $(COMMON_CFLAGS)
# ★ 16KB 页对齐（Android 15+ 16KB 内核设备硬要求；DSHA 集成的
#   调研报告 §六.2 点名缺失）。对静态 launcher 同样需要——
#   可执行文件的加载段对齐由链接器按 max-page-size 决定。
SO_LDFLAGS = -ldl -nostartfiles -Wl,-z,max-page-size=16384 -Wl,--version-script=src/proc/bxroot-hooks.ver
LAUNCH_LDFLAGS = -static -Wl,-z,max-page-size=16384 -Wl,-e,bx_early_start
# ★ ulx 必须编成 static-PIE（ET_DYN），不能与 guest 抢 0x400000 ★
#
# 实测（Termux 真机，Android 16）：ulx 若按 -static 编成 ET_EXEC，它的
# LOAD 段就落在 0x400000；而 load_elf() 给 ET_EXEC 形态的 guest 做
# MAP_FIXED_NOREPLACE 预留的地址也正是 guest 自己的 p_vaddr(通常 0x400000)。
# 两者冲突 → 预留失败 → load_elf 返回失败 → 对外表现为无声 SIGILL(132)。
#
#   ET_DYN guest          → 正常
#   ET_EXEC @0x400000     → SIGILL 132   ← node 就是这种
#   ET_EXEC @0x10000000   → 正常（换基址即可，证实是地址冲突）
#
# static-PIE 保持"静态、无 PT_INTERP、可独立 exec"的全部性质，只是加载
# 基址由内核选到高地址，把 0x400000 空出来给 guest。
ULX_LDFLAGS = -static-pie -fPIE -Wl,-z,max-page-size=16384 -Wl,-e,bx_early_start
# bx-host 不依赖 libc：它要在 guest 的 static-exec 路径中自举，且所有
# 检查/exec 都发 raw svc，避免再次进入 bxroot 的 exec hook。
# -ffixed-x18：x18 在 Android 上是平台保留寄存器（shadow call stack），bx-host
# 不得把活值放在里面跨 svc；runtime 跳板也会保存它，两侧各自守住。
HOST_CFLAGS = $(COMMON_CFLAGS) -ffreestanding -fno-stack-protector -fno-pie -ffixed-x18
HOST_LDFLAGS = -static -nostdlib -Wl,-z,max-page-size=16384 -Wl,-e,_start

ENTER_CFLAGS = $(COMMON_CFLAGS) -DBX_ENTER_NATIVE -ffreestanding -fno-builtin -fno-stack-protector -fPIE -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=0
ENTER_LDFLAGS = -nostdlib -pie -Wl,--dynamic-linker=/system/bin/linker64 -Wl,-e,bx_native_start -Wl,-z,max-page-size=16384 -Wl,--no-undefined

# D4 进程管理层的源目录（proc.c / proc.h）。
#
# 优先仓库内的 src/proc —— 克隆下来即可构建，不依赖仓库外的兄弟目录。
# 回退到 ../proc 是开发期布局（D4 曾是独立子项目）。
# 可用 `make PROC_DIR=/path/to/proc` 显式覆盖。
PROC_DIR ?= $(if $(wildcard src/proc/proc.c),src/proc,$(abspath $(CURDIR)/../proc))

# DSHA 原生库目录（通过 /proc 访问）
DSHA_PID = 862
DSHA_LIB_DIR = /proc/$(DSHA_PID)/root/data/app/~~INREEqnMsX1sE4wB1AwTNA==/com.dsh.client-vawFPvwroDwIUExBFG9INw==/lib/arm64

# 目标文件
RUNTIME_TARGET = $(BUILD_DIR)/libbxroot-runtime.so
COMPANION_TARGETS = \
	$(BUILD_DIR)/libbxroot.so \
	$(BUILD_DIR)/libbxroot-linker.so \
	$(BUILD_DIR)/libbxroot-bridge.so \
	$(BUILD_DIR)/libbxroot-stub-loader.so \
	$(BUILD_DIR)/libbxroot-ulx.so \
	$(BUILD_DIR)/bx-host \
	$(BUILD_DIR)/libbxroot-enter.so
TARGETS = $(RUNTIME_TARGET) $(COMPANION_TARGETS)

.PHONY: all companions check-elf clean install install-dsha debug runtime test test-quick
.DELETE_ON_ERROR:

all: $(TARGETS)

# 与正式 runtime 构建搭配；不覆盖 BUILD_RUNTIME.sh 生成的产物。
companions: $(COMPANION_TARGETS)

# 检查现有的八件产物：缺件立即报错，不隐式重编或替换被检查的 runtime。
check-elf:
	python3 tools/check-arm64-elf.py $(TARGETS)

# 推荐入口：带 ICE 重试与优化级回退的 default 运行时构建。
# verified 必须显式调用 BUILD_RUNTIME.sh，不覆盖 make 的产物集合。
runtime:
	@CC='$(CC)' BXROOT_PROC_DIR='$(PROC_DIR)' BXROOT_BUILD_PROFILE=default \
		BXROOT_BUILD_OUTPUT_DIR='$(abspath $(BUILD_DIR))' sh ./BUILD_RUNTIME.sh '$(OPT_LEVEL)'

# === Launcher (静态二进制，伪装为 libbxroot.so) ===
$(BUILD_DIR)/libbxroot.so: src/launcher/launcher.c src/host/host-world.c src/host/host-world.h src/host/host-common.h src/bind-limits.h src/ldr/early_sigsys.h
	@mkdir -p $(BUILD_DIR)
	$(CC) $(COMMON_CFLAGS) $(LAUNCH_LDFLAGS) -o $@ src/launcher/launcher.c src/host/host-world.c

# === 用户态 exec 加载器（静态可执行，伪装为 .so；见 src/ldr/ulx.c） ===
$(BUILD_DIR)/libbxroot-ulx.so: src/ldr/ulx.c src/ldr/early_sigsys.h src/ldr/ulx-libpath.h
	@mkdir -p $(BUILD_DIR)
	$(CC) $(COMMON_CFLAGS) $(ULX_LDFLAGS) -o $@ src/ldr/ulx.c

# === Explicit host-world entry (Android bionic) ===
$(BUILD_DIR)/bx-host: src/host/bx-host.c src/host/host-common.h
	@mkdir -p $(BUILD_DIR)
	$(CC) $(HOST_CFLAGS) $(HOST_LDFLAGS) -o $@ $<

# === Native return to the original guest session ===
$(BUILD_DIR)/libbxroot-enter.so: src/host/bx-enter.c src/host/session.c src/host/enter-libc.c src/host/session.h src/host/host-world.h src/host/host-common.h src/bind-limits.h src/ldr/early_sigsys.h
	@mkdir -p $(BUILD_DIR)
	$(CC) $(ENTER_CFLAGS) $(ENTER_LDFLAGS) -o $@ src/host/bx-enter.c src/host/session.c src/host/enter-libc.c

# === Runtime (LD_PRELOAD hook + l2s 硬链接模拟 + D4 进程管理) ===
#
# l2s 层（src/l2s/）编进同一个 .so：它挂在 link/linkat/unlink 上，
# 与被 hook 的路径翻译共享同一份状态，拆成两个 .so 反而要跨库调用。
#
# D4 进程管理层（agents/proc/proc.c）同样是**独立编译单元**编进本 .so：
#   - 它提供 execve/execv/execvp/execvpe（**已从 preload.c 删除**，
#     否则同名符号 multiple definition）、fork/vfork/posix_spawn*/
#     kill 家族/system/popen；
#   - preload.c 通过 weak 桥 bxroot_translate_path/bxroot_log 与它对接，
#     保证两层只有一套路径翻译语义。
#   - 链接期还需要一个 __dso_handle（定义在 preload.c 内）：
#     -nostartfiles 排除了 crtbeginS.o，而 proc.c 的 pthread_atfork
#     经 libc_nonshared.a 需要它。
L2S_SRC = src/l2s/l2s.c src/l2s/l2s-runtime.c src/l2s/l2s-count.c src/l2s/l2s-transaction.c
FR_SRC  = src/runtime/fakeroot.c
CR_SRC  = src/runtime/crash.c
SG_SRC  = src/runtime/sigsys.c src/runtime/syscall_guard.c src/runtime/livepatch.c \
          src/runtime/static_exec.c

PROC_SRC  = $(PROC_DIR)/proc.c

# 注意这里的两个宏**语义不同、必须共存**：
#   -DFAKEROOT_PURE_LOGIC  存在性宏（#ifndef）→ fakeroot 只编纯逻辑
#   -DPX_PURE_LOGIC=0       取值宏（#if !PX_PURE_LOGIC）→ proc.c 编钩子层
# ★ 必须是 =0，不能只写 -DPX_PURE_LOGIC ★（后者会让钩子层声明被跳过
#   而实现仍编译 → 整片 unknown type name 'px_rtconfig'）
$(BUILD_DIR)/libbxroot-runtime.so: src/runtime/preload.c src/runtime/config.h \
        $(L2S_SRC) src/l2s/l2s.h src/l2s/l2s-runtime.h src/l2s/l2s-count.h src/l2s/l2s-transaction.h \
        src/runtime/fakeroot.c src/runtime/fakeroot.h \
        src/runtime/crash.c src/runtime/crash.h \
        src/runtime/sigsys.c src/runtime/sigsys.h \
        src/runtime/shm-copyout.h src/runtime/sysvshm.c src/runtime/shm-fork.h \
        src/runtime/syscall_guard.c src/runtime/syscall_guard.h src/runtime/l2s-flags.h \
        src/runtime/livepatch.c src/runtime/livepatch.h \
        src/runtime/static_exec.c src/runtime/static_exec.h src/runtime/seccomp_fallback.c \
        src/runtime/termux_compat.h \
        src/host/host-world.c src/host/host-world.h src/host/host-common.h \
        src/host/session.c src/host/session.h src/host/native-session.c \
        src/bind-limits.h src/proc/bxroot-hooks.ver $(PROC_SRC) $(PROC_DIR)/proc.h \
        $(PROC_DIR)/tramp-config.h
	@mkdir -p $(BUILD_DIR)
	$(CC) $(SO_CFLAGS) -Isrc/l2s -I$(PROC_DIR) -Isrc/host -DFAKEROOT_PURE_LOGIC \
	    -DPX_PURE_LOGIC=0 \
	    -o $@ src/runtime/preload.c $(L2S_SRC) $(FR_SRC) $(CR_SRC) $(SG_SRC) \
	    src/host/host-world.c src/host/session.c src/host/native-session.c \
	    $(PROC_SRC) $(SO_LDFLAGS)

# === Linker (dlopen/dlsym 拦截) ===
$(BUILD_DIR)/libbxroot-linker.so: src/linker/linker.c src/proc/bxroot-hooks.ver
	@mkdir -p $(BUILD_DIR)
	$(CC) $(SO_CFLAGS) -o $@ src/linker/linker.c $(SO_LDFLAGS)

# === Bridge (host/guest 桥接) ===
$(BUILD_DIR)/libbxroot-bridge.so: src/bridge/bridge.c src/proc/bxroot-hooks.ver
	@mkdir -p $(BUILD_DIR)
	$(CC) $(SO_CFLAGS) -o $@ src/bridge/bridge.c $(SO_LDFLAGS)

# === Stub Loader (静态程序加载器) ===
$(BUILD_DIR)/libbxroot-stub-loader.so: src/stub-loader/stub-loader.c src/proc/bxroot-hooks.ver
	@mkdir -p $(BUILD_DIR)
	$(CC) $(SO_CFLAGS) -o $@ src/stub-loader/stub-loader.c $(SO_LDFLAGS)

# A change to compiler flags or recipes must invalidate existing artifacts.
# Add this after the build rules so their first prerequisite remains the source.
$(TARGETS): Makefile

# === 安装到本地测试目录 ===
INSTALL_DIR = /data/local/tmp/bxroot

install: all
	@mkdir -p $(INSTALL_DIR)
	cp $(BUILD_DIR)/libbxroot.so $(INSTALL_DIR)/
	cp $(BUILD_DIR)/libbxroot-ulx.so $(INSTALL_DIR)/
	cp $(BUILD_DIR)/bx-host $(INSTALL_DIR)/
	cp $(BUILD_DIR)/libbxroot-enter.so $(INSTALL_DIR)/
	cp $(BUILD_DIR)/libbxroot-runtime.so $(INSTALL_DIR)/
	cp $(BUILD_DIR)/libbxroot-linker.so $(INSTALL_DIR)/ 2>/dev/null || true
	cp $(BUILD_DIR)/libbxroot-bridge.so $(INSTALL_DIR)/ 2>/dev/null || true
	cp $(BUILD_DIR)/libbxroot-stub-loader.so $(INSTALL_DIR)/ 2>/dev/null || true
	@echo "安装到: $(INSTALL_DIR)"
	@ls -la $(INSTALL_DIR)/

# === 部署到 DSHA 原生库目录（替换原 proroot 库） ===
install-dsha: all
	@echo "部署到 DSHA nativeLibraryDir..."
	@echo "目标: $(DSHA_LIB_DIR)"
	cp $(BUILD_DIR)/libbxroot.so $(DSHA_LIB_DIR)/
	cp $(BUILD_DIR)/bx-host $(DSHA_LIB_DIR)/
	cp $(BUILD_DIR)/libbxroot-enter.so $(DSHA_LIB_DIR)/
	cp $(BUILD_DIR)/libbxroot-runtime.so $(DSHA_LIB_DIR)/
	cp $(BUILD_DIR)/libbxroot-linker.so $(DSHA_LIB_DIR)/ 2>/dev/null || true
	cp $(BUILD_DIR)/libbxroot-bridge.so $(DSHA_LIB_DIR)/ 2>/dev/null || true
	cp $(BUILD_DIR)/libbxroot-stub-loader.so $(DSHA_LIB_DIR)/ 2>/dev/null || true
	cp $(BUILD_DIR)/libbxroot-ulx.so $(DSHA_LIB_DIR)/
	@echo "部署完成！重启 DSHA 应用以生效。"
	@ls -la $(DSHA_LIB_DIR)/libbxroot*

# === 清理 ===
clean:
	rm -f -- $(TARGETS)
	@echo "清理完成"

# === 调试版本 ===
# 并行 make 中 clean/all 不能是并列前置目标。构建阶段仍用 jobserver 并行。
# 调试默认 -O0，便于单步且规避 GCC 13 优化时的 ICE；可显式覆盖 DEBUG_OPT_LEVEL。
debug:
	$(MAKE) clean
	$(MAKE) all OPT_LEVEL='$(DEBUG_OPT_LEVEL)' DEBUG_CFLAGS='-DBXROOT_VERBOSE=1 -g'

# === 测试 ===
#
# ★ 修正 ★ 原规则写的是 `bash test/full_test.sh`，而**该文件从不存在** ——
# 也就是说过去谁执行 `make test` 都只会拿到 "No such file or directory"，
# 全量回归实际上从没从 make 入口跑起来过（历史"全绿"记录均来自手敲的
# gcc 命令）。现指向真实的回归入口 test/RUN_ALL.sh，它串起 9 组测试：
# 告警门禁 / l2s / 协同 / fakeroot / 参数位置 / crash / D4 / wait / 构建。
#
# `make test-quick` 跳过耗时的运行时构建。

test:
	sh test/RUN_ALL.sh

test-quick:
	sh test/RUN_ALL.sh --quick
