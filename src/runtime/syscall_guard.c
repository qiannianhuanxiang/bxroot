/*
 * syscall_guard.c —— syscall() 符号接管层
 *
 * ====================================================================
 * 为什么必须有这一层
 * ====================================================================
 *
 * 两个独立的问题都由这一层解决：
 *
 * 【问题一】宿主 loader 用 seccomp 以 KILL_PROCESS 方式禁止了一批系统
 * 调用（实测逐个列举，425/426/427 在内而 424 不在）。io_uring 家族一旦
 * 发出就杀进程且**不投递信号**，因此 SIGSYS 处理器救不了，只能从源头
 * 不让它发出去。返回 ENOSYS 是 libuv 期望的回退信号（它会改用 epoll）。
 *
 * 【问题二】node 静态链接的 libuv **不经 libc 的 stat/statx 符号**，
 * 而是用 `syscall(291, AT_FDCWD, path, ...)` 直接发起。实测证据：
 * 开 BXROOT_SCG=1 时 node 的 statSync 产生"转发 291"，却**不产生任何
 * translate 日志** —— 它完全绕过了 stat 钩子，路径未被翻译，于是 /usr
 * 之类全部 ENOENT（而同样功能的 C 程序走符号，一切正常）。
 *
 * ====================================================================
 * 实现要点
 * ====================================================================
 *
 * 1. 转发必须用**裸 svc 内联汇编**：调用 libc 的 syscall() 会绕回本函数
 *    造成无限递归，而没有比 svc 更底层的手段。
 *
 * 2. 路径参数是**客户传来的指针**，必须做安全判定。踩过的坑：
 *    内核对这些参数是宽容的 ——
 *        statx(AT_FDCWD, NULL, AT_EMPTY_PATH, ...) → EFAULT（合法入参！）
 *        openat(fd, NULL, ...)                     → EFAULT
 *    而 `pth[0] == '/'` 直接解引用遇到 NULL 立即 SIGSEGV，症状是整个
 *    进程静默消失。判据因此收敛到 looks_like_guest_abs_path() 一处。
 *
 * 3. 参数位置用**表**而不是散落的 switch：猜错参数位置会把非指针参数
 *    当路径解引用，那比不翻译严重得多。表让"哪些调用被翻译"一目了然。
 *
 * 4. 诊断输出不用 stdio（构造函数早期不可用），由 BXROOT_SCG=1 门控。
 */

#define _GNU_SOURCE
#include <errno.h>
#include <stdarg.h>
#include <stdint.h>
#include <stddef.h>
#include <unistd.h>
#include <string.h>
#include <limits.h>   /* PATH_MAX：exec 转发判定用 */

/*
 * AT_FDCWD 的 ABI 值（-100）。
 *
 * 本文件刻意**不包含** <fcntl.h>（它只做裸系统调用，且要能被
 * 单测单独编译），所以这里自带常量 —— 与文件既有的
 * SG_AT_FDCWD 用法一致。
 */
#ifndef SG_AT_FDCWD
#define SG_AT_FDCWD (-100)
#endif

#include "syscall_guard.h"
#include "l2s-flags.h"

/*
 * l2s 层的 statx 结果补丁。前向声明而不是 #include "l2s-runtime.h"：
 * 本文件是**独立编译单元**，只要一个函数原型，不该为此把整个 l2s 头
 * （进而 <sys/stat.h>、l2s.h）拖进来 —— 编译单元之间保持最小耦合。
 *
 * ★ 必须声明为 weak ★
 *
 * 本文件有两种编译方式：
 *   ① 与 src/l2s/l2s-runtime.c 一起链进 libbxroot-runtime.so —— 正常路径；
 *   ② **单独**与 test/test_syscall_argpos.c / test_rename_link_argpos.c
 *      一起编译（这两个测试自带翻译桩，专门测"参数位置表"这一件事，
 *      不链接 l2s）。
 *
 * 方式 ② 下若用普通声明，链接器会报
 *     undefined reference to `l2s_rt_patch_statx_full'
 * 直接把两个既有测试打红。weak 声明让它在"没有 l2s 参与链接"时
 * 解析为 NULL，调用点判空跳过即可 —— 那两个测试本来也不测 l2s 伪装。
 *
 * 【为什么不用"复制一份实现"绕过】
 * 判据（是不是伪造链接、链长多少、要不要抹 S_IFLNK）只有 l2s 层有。
 * 在这里复制一份等于把同一套规则写两处，两边迟早漂移 —— 那正是本项目
 * 反复踩过的坑（"测试台的配置与真实部署不同"）。
 *
 * 实现体在 src/l2s/l2s-runtime.c。
 */
__attribute__((weak))
void l2s_rt_patch_statx_buf(void *sx, unsigned int statx_nlink_bit,
                            const char *path);

/*
 * l2s 目录项 d_type 补丁桥（实现体在 src/l2s/l2s-runtime.c）。
 * 与上面 statx 那条同源同理由：判据只有 l2s 层有，这里不复制。
 *
 * 为什么裸 syscall 路径**必须**单独接一次：
 *   node 静态链接的 libuv 走 `syscall(SYS_getdents64=61, fd, buf, len)`
 *   直接发系统调用，**不经 libc 的 readdir/scandir 符号**。所以 preload.c
 *   里挂的 readdir/scandir 钩子对它完全无效（这与 statx 必须在本文件补
 *   是同一个道理，见上面那段"node 静态链接的 libuv 不经 libc 符号"）。
 *
 *   本函数按内核 linux_dirent64 布局遍历结果缓冲，逐条按 l2s 判据改写
 *   d_type。参数：host_dir（该目录的宿主视角绝对路径）、buf、len（返回值）。
 */
__attribute__((weak))
int l2s_rt_patch_dents64(const char *host_dir, void *buf, long len);

/*
 * l2s 的 struct stat 缓冲补丁桥（实现体在 src/l2s/l2s-runtime.c）。
 * 与上面 statx 那条同源：node/静态链接程序走裸 syscall(newfstatat=79)，
 * 不经 libc 的 fstatat 符号钩子，所以 l2s 的硬链接 nlink 补丁在裸 79
 * 入口从未发生（早前只补了 291）。收 void* 是因为本文件不含 <sys/stat.h>。
 * weak：单测单独编译本文件时解析为 NULL，调用点判空跳过。
 */
__attribute__((weak))
void l2s_rt_patch_stat_buf(void *st, const char *path);

/*
 * fakeroot 的 struct stat / struct statx 结果补丁桥（实现体在 preload.c）。
 *
 * 【为什么裸 syscall 路径必须单独接】
 * fakeroot 的属主伪装此前只在 libc 的 stat/statx/fstatat 符号钩子里做
 * （preload.c 的 fakeroot_patch_stat/statx 调用点）。而绕过 libc 直接发
 * syscall(newfstatat=79) / syscall(statx=291) 的程序（node/libuv、静态
 * 链接 Go/Rust）只走本文件这条路 —— 于是 st_uid/st_gid 停在**内核真实
 * 属主**（本容器实测 10665 = Android app uid u0_a665），而 libc 符号入口
 * 报 0。同一进程两个入口自相矛盾。这与身份查询（getuid 那一组）在裸
 * syscall 层补齐是同一句教训：判据是"客户会走哪条路"。
 *
 * 收 void* 是因为本文件刻意不含 <sys/stat.h>/<linux/stat.h>；判据（记账
 * 查询 + OWNER 启发式）全在 fakeroot 层，guard 只搬运。
 * weak：单测单独编译本文件时解析为 NULL，调用点判空跳过。
 */
__attribute__((weak))
void bxroot_fakeroot_patch_stat_buf(void *st);
__attribute__((weak))
void bxroot_fakeroot_patch_statx_buf(void *stx);

/* __NR_getdents64（asm-generic / aarch64 均为 61，已按本机实测核对）。 */
#define SCG_NR_getdents64 61

/*
 * ★ stat 结果补丁重入守卫（跨编译单元共享，定义在此，preload.c extern）★
 * 由发起 l2s probe 的一方（l2s_real_lstat）在 probe 前后置位/清零。
 * 置位期间本函数对 79/291 只翻译路径、不做结果补丁 —— 见 syscall() 里
 * 的长注释。默认 0；__thread 保证并发线程各自独立、零锁。
 */
__thread int bxroot_scg_in_stat_probe;

/*
 * SIGSYS 防屏蔽所需的常量（本文件刻意不含 <signal.h>，与不含 <stdio.h>
 * 同理由：它只做裸系统调用，且要能被单独链接的测试直接编译）。
 *
 * 取值已按本机实测核对（`printf` 探针）：
 *     SIGSYS      = 31    → 位图里的**第 30 位**（0-based）
 *     SIG_BLOCK   = 0
 *     SIG_SETMASK = 2
 *     rt_sigprocmask 的 how 传的就是这三个值（内核 ABI，不是 libc 私有常量）
 *
 * 位图布局：内核与 glibc 的 sigset_t 都是 128 字节 = 16 个 unsigned long，
 * 位序为小端、bit N 对应信号 N+1。所以 SIGSYS(31) 落在
 * 第 31/64 = 0 个 word 的第 30 位。
 */
#define SCG_NR_rt_sigprocmask 135
#define SCG_SIGSYS_BIT_INDEX  30        /* SIGSYS=31 → 0-based 第 30 位 */
#define SCG_SIG_BLOCK         0
#define SCG_SIG_SETMASK       2

/*
 * AT_FDCWD 的 ABI 值（-100）。
 *
 * 本文件刻意**不包含** <fcntl.h>（它只做裸系统调用，且要能被
 * test_syscall_argpos.c 等单独链接的测试直接编译）。而 readlinkat 的
 * dirfd 需要一个"相对 cwd"的哨兵值，就用内核定义的这个常量。
 * 值来自 include/uapi/linux/fcntl.h，aarch64 与 x86_64 同为 -100。
 */
#define SCG_AT_FDCWD (-100)

/*
 * fakeroot 身份查询桥（实现体在 preload.c）。与本文件上面那条 weak 声明
 * **完全同一个理由**，这里不重复整段论述，只记差异：
 *
 *   - 上一条是"能不能伪装一个结构体"，这一条是"要不要伪装身份"；
 *   - 返回值约定：非 0 表示 fakeroot 已启用，并通过两个出参给出伪造的
 *     uid/gid；0 表示未启用（此时两个出参不被写）。
 *
 * ★ 为什么用出参而不是让本文件自己假设"假身份 = 0" ★
 * "假身份是多少"是 fakeroot 层的判据（它支持 BXROOT_FAKE_UID/GID 之类的
 * 扩展，且 setresuid 之后假身份会变）。在这里硬编码 0 等于把同一套规则
 * 写两处 —— 本项目在 statx 的 stx_mode 宽度与 fakeroot 的初始化顺序上
 * 都刚踩过这种漂移。本文件只搬运，不判断。
 */
__attribute__((weak))
int bxroot_fakeroot_ids(unsigned int *uid, unsigned int *gid);

/*
 * 缺口 B：`getresuid`/`getresgid`/`getgroups` 的**结果改写**入口。
 *
 * 【为什么不能复用 bxroot_fakeroot_ids】
 *
 * 那一个入口只给**一个** uid 和一个 gid。而 `getresuid` 要写**三个各不相同**
 * 的值（`setresuid(-1, 1000, -1)` 之后 r/e/s 互不相等），`getgroups` 要写
 * **一整个数组**。用单值入口填三个字段会让 `getgid` 也拿到 uid 的值 ——
 * 本项目刚在别处踩过"同一套规则写两处、两边漂移"。
 * 所以要**并列新增**入口，而不是改旧的。
 *
 * 【为什么不让 guard 自己写死"假身份就是 0"】
 *
 * 与 bxroot_fakeroot_ids 同一原则：guard 只**搬运**，判断属于 fakeroot 层。
 * fakeroot 状态里的 ruid/rgid 就是伪造值，将来若支持 `-i 1000:1000`
 * 之类，改 fakeroot 层即可，guard 不用动。
 *
 * 返回值：非 0 = 已填好（guard 可写回客户缓冲区）；0 = 未启用 fakeroot。
 */
__attribute__((weak))
int bxroot_fakeroot_res_ids(unsigned int *ruid, unsigned int *euid,
                            unsigned int *suid, unsigned int *rgid,
                            unsigned int *egid, unsigned int *sgid);

/*
 * `getgroups` 的伪造组表。
 *
 * `groups` 可为 NULL（此时只查询数量），`cap` 是客户给的容量（元素个数）。
 * 返回：非 0 = 已填好/已给出数量；0 = 未启用 fakeroot（原样透传）。
 * 填好后 `*count` 是**真实的组数**（可能 > cap，与内核语义一致：
 * 内核在 cap 不足时返回 EINVAL 而不是截断，见下方调用点的注释）。
 */
__attribute__((weak))
int bxroot_fakeroot_groups(unsigned int *groups, int cap, int *count);

/*
 * 缺口 C：降权族的**状态**接口（setuid/setgid/setgroups…）。
 *
 * 【为什么不是"让这几个号直接返回 0"】
 *
 * 实测官方**有用户态身份账本**：setter 生效后回读 getter 会变成新值：
 *
 *     ########## 官方 ##########            ########## bxroot ##########
 *     BEFORE: getuid=0 getgid=0              BEFORE: getuid=0 getgid=0
 *     setgid(999) rc=0  setuid(999) rc=0     setgid(999) rc=-1 errno=38
 *     AFTER : getuid=999 getgid=999          AFTER : getuid=0 getgid=0
 *
 * 所以修法**不是**"让几个号返回 0"，而是"让 setter 真正更新账本"。
 * 账本本身在 fakeroot 层**早已实现**（fakeroot_setuid/setgid/setgroups…），
 * 符号层钩子也已接上 —— 缺的只是**裸 syscall 层**这条路。
 *
 * `op` 用数字（1..9），与 fakeroot.c 的定义严格对应。用数字而非枚举是
 * 刻意的：guard 侧只需要数字，两处各定义一份枚举必然漂移。
 *
 * 返回：1 = 已模拟（out_ret/out_errno 是给客户的结果）；
 *       0 = fakeroot 未启用，guard 应原样透传；
 *      -1 = op 未知，应原样透传。
 */
__attribute__((weak))
int bxroot_fakeroot_setter(int op, unsigned long a0, unsigned long a1,
                           unsigned long a2, long *out_ret, int *out_errno);

/*
 * STATX_NLINK：避免为一个常量引入 <linux/stat.h>（见上面的耦合说明）。
 *
 * ★ 值必须是 0x4，不要写成 0x200 ★
 * 实测核对（gcc 打印 <linux/stat.h> 的常量）：
 *     STATX_TYPE  0x1    STATX_MODE  0x2    STATX_NLINK 0x4
 *     STATX_UID   0x8    STATX_GID   0x10   ...
 *     STATX_SIZE  0x200  STATX_BLOCKS 0x400
 * 写成 0x200 会拿 STATX_SIZE 当门控位。而在本环境里内核返回的
 * stx_mask 是 0x17ff —— 同时包含 0x4 与 0x200，于是判定照样通过，
 * 缺陷被**静默掩盖**，只在别的内核/掩码组合下才暴露。这类"碰巧能过"
 * 的常量错误必须靠核对常量本身排除，不能靠"跑起来是对的"下结论。
 */
#define SCG_STATX_NLINK 0x00000004u

/* __NR_statx（asm-generic / aarch64 均为 291，已按本机实测核对）。 */
#define SCG_NR_statx 291

/*
 * preload.c 提供的路径翻译桥（返回值约定与 translate_path 一致：
 * >0 已翻译 / ==0 无需翻译 / <0 失败）。与 preload.c 编进同一个 .so，
 * 直接调用即可，不需要 dlsym。
 */
int bxroot_translate_path(const char *path, char *out, size_t out_size);

/*
 * 符号链接解析桥（见 preload.c 里的完整说明）。
 * 只解析**中间组件**：叶子语义留给调用方的 flags。
 * >0 已改写 / ==0 无需改写 / <0 失败。
 *
 * ★ weak 声明 ★ 本文件会被若干**单测单独编译并链接**
 * （test/test_syscall_guard.c、test_rename_link_argpos.c、
 *  test_id_syscall_guard.c —— 见 RUN_ALL.sh 第 300 行附近），
 * 那时没有 preload.c，强符号会让链接直接失败：
 *
 *     undefined reference to `bxroot_resolve_intermediate_links'
 *
 * 与 proc.c 引用 bxroot_translate_path/bxroot_log 是同一种情形，
 * 项目里已有先例（proc.c 用 weak 符号 + 缺失时回落）。
 * 缺失时的语义是"不做额外解析" —— 与修复前的行为一致，安全。
 */
extern int bxroot_resolve_intermediate_links(const char *path, char *out,
                                             size_t out_size)
    __attribute__((weak));

/* 裸 syscall 专用的"解析到底"（叶子链接也展开；说明见 preload.c 的
 * bxroot_resolve_leaf_links）。同样是 weak：单测单独编译本文件时
 * 缺失即不解析 —— 与修复前行为一致，安全。 */
extern int bxroot_resolve_leaf_links(const char *path, char *out,
                                     size_t out_size)
    __attribute__((weak));

/* 读路径上的 l2s 懒启用（定义在 preload.c；说明见那里）。
 * weak 同上：单测单独编译本文件时缺失即不启用，安全。 */
extern int bxroot_l2s_lazy_enable(const char *host_path)
    __attribute__((weak));

/* 把 l2s 伪造链接解析成数据文件路径（O_NOFOLLOW 用；实现见
 * l2s-runtime.c）。weak 同上：缺失即不解析，与修复前一致。 */
extern int l2s_rt_resolve_fake_link(const char *path, char *out,
                                    size_t outsz)
    __attribute__((weak));

/* 相对路径按 cwd 绝对化（完整说明见 preload.c 的 bxroot_absolutize）。
 * 同样是 weak：若干单测单独编译本文件，缺失即不绝对化 —— 与修复前
 * 行为一致，安全。 */
extern int bxroot_absolutize(const char *path, char *out, size_t outsz)
    __attribute__((weak));
/* (dirfd, 相对路径) 按 dirfd 的客户视角路径绝对化（见 preload.c）。weak 同上。 */
extern int bxroot_absolutize_at(int dirfd, const char *path, char *out,
                                size_t outsz) __attribute__((weak));

/*
 * l2s 的 unlink 语义核心（实现见 l2s-runtime.c）：递减链长，归零回收
 * 中间层 / 数据文件 / .cnt。返回 0 = 已接管；L2S_RT_PASSTHRU = 与 l2s
 * 无关；-errno = 失败。weak 同上：单测单独编译本文件时缺失即透传。
 *
 * 【为什么裸 syscall 路径也必须接（上游 #131/#28 清理行为核查，
 *  2026-09-26 实测）】preload.c 的 unlink/unlinkat 符号钩子已经递减
 * 计数，但 `syscall(SYS_unlinkat, …)` 不经符号 —— 只走了本文件的路径
 * 翻译，然后把**符号链接本身**交给内核删掉。结果：
 *
 *     ln a b; syscall(unlinkat, a)
 *       官方  : b nlink=1                       ← 计数递减
 *       bxroot: b nlink=2（.cnt 仍是 2）        ← 计数漂移
 *     再 syscall(unlinkat, b) → .cnt 读到 2 → 只减到 1，不回收
 *       → 集中目录 / 客户目录里永久残留 .l2s.X0001 / .0002 / .cnt
 *
 * 与 statx / getdents64 在本文件补"缺的那一半"是同一句教训：判据是
 * "客户会走哪条路"，Go / Rust / 静态链接程序都可能裸调 unlinkat。
 */
#define L2S_RT_PASSTHRU_SG (-4096)      /* 与 l2s-runtime.h 的 L2S_RT_PASSTHRU 同值 */
#define SCG_NR_unlinkat 35
#define SCG_AT_REMOVEDIR 0x200
extern int l2s_rt_unlink(const char *path) __attribute__((weak));
extern int l2s_rt_enabled(void) __attribute__((weak));

/* 裸 renameat(38)/renameat2(276) 覆盖伪造链接时的记账（同上，实现与
 * 说明见 l2s-runtime.c 的 l2s_rt_rename_replace_prepare）。 */
#define SCG_NR_renameat  38
#define SCG_NR_renameat2 276
extern int l2s_rt_rename_replace_prepare(const char *oldpath, const char *newpath,
                                         char *out_mid, size_t midsz,
                                         char *out_final, size_t finalsz)
    __attribute__((weak));
extern int l2s_rt_rename_replace_commit(const char *mid, const char *final)
    __attribute__((weak));

/* ------------------------------------------------------------------ */
/* 裸系统调用                                                          */
/* ------------------------------------------------------------------ */

static long raw_syscall6(long nr, long a0, long a1, long a2,
                         long a3, long a4, long a5)
{

#if defined(__aarch64__)
    int saved_errno = errno;
    register long x8 __asm__("x8") = nr;
    register long x0 __asm__("x0") = a0;
    register long x1 __asm__("x1") = a1;
    register long x2 __asm__("x2") = a2;
    register long x3 __asm__("x3") = a3;
    register long x4 __asm__("x4") = a4;
    register long x5 __asm__("x5") = a5;

    __asm__ volatile(""
        "stp x1, x2, [sp, #-16]!\n\t"
        "stp x3, x4, [sp, #-16]!\n\t"
        "str x5,     [sp, #-16]!\n\t"
        "svc #0\n\t"
        "ldr x5,     [sp], #16\n\t"
        "ldp x3, x4, [sp], #16\n\t"
        "ldp x1, x2, [sp], #16\n"
        : "+r"(x0)
        : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5)
        : "memory", "cc");

    if (x0 < 0 && x0 > -4096) {
        errno = (int)(-x0);
        return -1;
    }
    /*
     * ★ 成功路径恢复**调用方进入时**的 errno（缺陷修复，2026-10-18 第五轮）★
     *
     * 前一版在成功时无条件 `errno = 0`。动机是对的（本层内部的路径
     * 翻译/探测会污染 errno，不能让客户读到本层的中间态），但做法过头：
     * glibc 的 syscall 包装成功时**完全不碰** errno，客户在调用前把
     * errno 置成某个值、成功后仍读到原值，是合法且常见的写法（例如
     * "先清 errno，调用后判 errno != 0" 的兼容层）。
     *
     * 实测（2026-10-18）：调用前 errno=16，getpid 成功后
     *   libc 路径 errno=16，本层裸路径 errno=0  ← 可观测的 ABI 偏离。
     *
     * 正确语义 = "入口值原样恢复"：既抹掉本层内部的中间污染，又与
     * glibc 逐位对齐。saved_errno 在函数入口捕获（svc 之前）。
     */
    errno = saved_errno;
    return x0;
#else
    /* Non-AArch64 fallback: the inline svc and x0..x5 register constraints
     * are AArch64-only. Route through libc and reproduce the same contract. */
    int saved_errno = errno;
    long r = syscall(nr, a0, a1, a2, a3, a4, a5);
    if (r < 0) {
        errno = (int)-r;
        return -1;
    }
    errno = saved_errno;
    return r;
#endif

}

/* ------------------------------------------------------------------ */
/* 客户指针可写性探测（缺陷修复，2026-10-18）                          */
/* ------------------------------------------------------------------ */

/*
 * ------------------------------------------------------------------
 * 为什么需要这个函数
 * ------------------------------------------------------------------
 *
 * 本层在 fakeroot 模式下代客户**填写输出参数**（getresuid / getresgid /
 * getgroups）。原实现是：
 *
 *     if (a0 != 0) *(volatile unsigned int *)(uintptr_t)a0 = fr;
 *
 * 只判了 NULL，**没判这个地址是否可写**。而内核对本应失败的指针写
 * （如 syscall(148, (void*)1, 0, 0)）会返回 -EFAULT；我们却直接解引用，
 * 结果把一次"内核会优雅拒绝"的调用变成了**本进程 SIGSEGV** —— 而且
 * 是发生在 syscall() 内部，客户的错误处理代码根本来不及跑。
 *
 * 同项目 shm-copyout.h 对同一问题的处理是防御式的：走
 * process_vm_writev(271) 写目标进程，**从不直接解引用**
 * （见该文件头注）。本层与它安全等级不一致，这里补齐。
 *
 * ------------------------------------------------------------------
 * 为什么不直接用 process_vm_writev
 * ------------------------------------------------------------------
 *
 * 1. 本层是**独立编译单元**（单测无 preload.c），拿不到 shm-copyout.h
 *    的封装；直接展开又会与该封装形成两套实现。
 * 2. 271 在部分 Android 宿主 seccomp 配置下被 KILL_PROCESS 拦截
 *    —— 见本文件头"问题一"的实测说明。用它会引入新的崩溃风险。
 *
 * 因此改用 /proc/self/maps 查权限位：成本可控、无新系统调用依赖，
 * 且"查不到就判不可写"是 fail-safe 方向（内核语义该失败时我们
 * 也失败，而不是崩溃）。
 *
 * ------------------------------------------------------------------
 * 局限（如实声明）
 * ------------------------------------------------------------------
 *
 * · 只覆盖**本进程**的映射（这里正是 self，够用）。
 * · 按页粒度判定：跨越可写/只读边界的多页写入，只校验首页所在段。
 *   调用方均为单字段/小数组写，实际不触发。
 * · 读 /proc/self/maps 失败时返回 0（不可写）→ 走 EFAULT，不崩溃。
 */
static int ptr_writable_or_default(const void *p, size_t len)
{
    char mapsbuf[4096];
    unsigned long addr, end;
    long fd, n, off, total = 0;
    unsigned long lo, hi;
    int ok = 0;

    if (p == NULL)
        return 0;
    addr = (unsigned long)(uintptr_t)p;
    if (len == 0)
        len = 1;
    end = addr + len - 1;
    if (end < addr)              /* 溢出 */
        return 0;

    /* O_RDONLY == 0（Linux 各架构一致）；本文件不含 <fcntl.h>，故写字面量 */
    fd = raw_syscall6(56 /*openat*/, SG_AT_FDCWD,
                      (long)(uintptr_t)"/proc/self/maps",
                      0 /*O_RDONLY*/, 0, 0, 0);
    if (fd < 0)
        return 0;

    for (;;) {
        n = raw_syscall6(63 /*read*/, fd, (long)(uintptr_t)mapsbuf,
                         (long)sizeof(mapsbuf) - 1, 0, 0, 0);
        if (n <= 0)
            break;
        mapsbuf[n] = '\0';
        off = 0;
        while (off < n) {
            /* 逐行解析：<start>-<end> <perms> ... */
            unsigned long s = 0, e = 0;
            int i = (int)off;
            while (i < n && mapsbuf[i] != '\n') {
                i++;
            }
            if (i >= n)
                break;
            {
                int j = (int)off;
                int d;
                /* 解析十六进制 start */
                for (s = 0, d = 0;
                     j < i && mapsbuf[j] != '-'; j++, d++)
                    s = s * 16 + (unsigned long)((mapsbuf[j] <= '9')
                                     ? mapsbuf[j] - '0'
                                     : (mapsbuf[j] | 32) - 'a' + 10);
                if (d > 0 && j < i && mapsbuf[j] == '-') {
                    j++;
                    for (e = 0, d = 0; j < i && mapsbuf[j] != ' '; j++, d++)
                        e = e * 16 + (unsigned long)((mapsbuf[j] <= '9')
                                         ? mapsbuf[j] - '0'
                                         : (mapsbuf[j] | 32) - 'a' + 10);
                    /* perms 紧跟在空格之后，第 2 个字符是 'w' 即可写 */
                    if (d > 0 && j + 1 < i && mapsbuf[j] == ' ' &&
                        mapsbuf[j + 1] == 'r' && mapsbuf[j + 2] == 'w') {
                        lo = s;
                        hi = e;
                        /*
                         * ★ 必须整个 [addr,end] 都落在同一段 rw 映射里 ★
                         *
                         * 原判据只看首地址 addr，于是"指针在页尾、写出
                         * 跨到下一页"时仍然判为可写：下一页即使只读或
                         * 根本未映射，本层也会自己往里写 → SIGSEGV，
                         * 而内核在同一参数下只返回 EFAULT（实测：
                         * getgroups 传页尾 4 字节，页内地址 rc=1 正常，
                         * 跨页地址整进程崩，裸 svc 返回 EFAULT）。
                         *
                         * 用 end 而不是 addr+len-1 的好处：溢出已在上面
                         * 判过，且 end 就是最后一个字节的地址。
                         */
                        if (addr >= lo && end < hi) {
                            ok = 1;
                            off = i;
                            break;
                        }
                    }
                }
            }
            off = i + 1;
            total++;
            if (total > 4096)    /* 防御：地图异常巨大时放弃 */
                break;
        }
        if (ok)
            break;
    }

    raw_syscall6(57 /*close*/, fd, 0, 0, 0, 0, 0);
    return ok;
}

/* ------------------------------------------------------------------ */
/* 诊断输出（不用 stdio，避免早期构造阶段不可用）                       */
/* ------------------------------------------------------------------ */

static int g_trace;
static int g_trace_init;
static unsigned long g_blocked;

static void log_str(const char *s)
{
    if (s != NULL) {
        ssize_t w = write(2, s, strlen(s));
        (void)w;
    }
}

static void log_num(const char *prefix, long v, const char *suffix)
{
    char buf[128];
    char digits[24];
    int n = 0, i, dn = 0;
    unsigned long u;

    while (prefix != NULL && prefix[n] != '\0' && n < 60)
        buf[n] = prefix[n], n++;

    u = (v < 0) ? (unsigned long)(-v) : (unsigned long)v;
    do { digits[dn++] = (char)('0' + (u % 10)); u /= 10; } while (u > 0);
    if (v < 0) buf[n++] = '-';
    for (i = dn - 1; i >= 0; i--) buf[n++] = digits[i];

    if (suffix != NULL)
        for (i = 0; suffix[i] != '\0' && n < 120; i++)
            buf[n++] = suffix[i];

    {
        ssize_t w = write(2, buf, (size_t)n);
        (void)w;
    }
}

static void init_trace(void)
{
    if (g_trace_init)
        return;
    g_trace_init = 1;
    {
        extern char **environ;
        char **e;
        for (e = environ; e != NULL && *e != NULL; e++) {
            if (e[0][0] == 'B' && e[0][1] == 'X' &&
                e[0][2] == 'R' && e[0][3] == 'O' &&
                e[0][4] == 'O' && e[0][5] == 'T' &&
                e[0][6] == '_' && e[0][7] == 'S' &&
                e[0][8] == 'C' && e[0][9] == 'G' &&
                e[0][10] == '=' && e[0][11] == '1') {
                g_trace = 1;
                break;
            }
        }
    }
}

/* ------------------------------------------------------------------ */
/* 入参安全判定                                                        */
/* ------------------------------------------------------------------ */

/*
 * 客户传进来的路径指针能不能安全地当字符串读？
 *
 * 这个函数的存在本身就是一个教训：先前直接写 `pth[0] == '/'`，
 * 遇到 `statx(AT_FDCWD, NULL, AT_EMPTY_PATH, ...)` 就 SIGSEGV ——
 * 而 NULL 对内核来说是**合法入参**（翻译成 EFAULT），不是编程错误。
 *
 * 只判定两件事：非 NULL、首字节是 '/'（相对路径由 at 系调用的 dirfd
 * 决定，不需要我们翻译）。
 *
 * 注意：**无法**在用户态安全探测任意指针可读性（sigsetjmp 方案会与
 * 客户自己的信号处理冲突）。实践上客户的路径参数要么是有效字符串、
 * 要么是 NULL；野指针不是我们要兜的场景 —— 那时内核自己也会 EFAULT，
 * 而客户程序本就是坏的。
 */
static int looks_like_guest_abs_path(const char *p)
{
    if (p == NULL)
        return 0;
    return p[0] == '/';
}

/* ------------------------------------------------------------------ */
/* 危险系统调用判定                                                    */
/* ------------------------------------------------------------------ */

static void init_trace(void);

/*
 * ====================================================================
 * BXROOT_RAW_SYSCALL —— "Android 策略中和"的透传开关（任务 3.6/8.3）
 * ====================================================================
 *
 * 【为什么需要它】
 * should_block() 里那几个号（io_uring 家族 425/426/427）是针对**本
 * 宿主 loader 的 seccomp 策略**实测得来的：在 Android 沙箱里这些调用
 * 一旦发出就 KILL_PROCESS 且不投递信号，必须从源头不发出。但在
 * **非 Android** 平台（例如通用 seccomp profile 的普通容器）并没有
 * 那条策略，恒定 ENOSYS 反而误伤合法调用（评估报告 3.6/8.3 记录的
 * apt 的 setgroups 报 ENOSYS 就是这一类症状）。
 *
 * 【语义】
 *   - BXROOT_RAW_SYSCALL=1 → 因 Android 策略而中和的调用**真透传**：
 *     照常发出 svc，由真实内核回答（支持就是支持，不支持就 ENOSYS，
 *     seccomp 要拦也按宿主自己的策略来）。我们不再替内核做决定。
 *   - BXROOT_RAW_SYSCALL=0 或未设 → 行为与历史版本**逐位一致**。
 *
 * 【为什么只放开 425/426/427，别的一概不放开 —— 判据写死在这里】
 * 本文件里"伪装"共有三类，性质完全不同：
 *
 *   ① Android 策略中和（should_block 的 425/426/427）：唯一一类
 *      "Android 没有就会误伤"的中和 —— 放开是安全的，内核自己会给出
 *      正确答案。★ 本开关只作用这一类。★
 *   ② 身份账本/降权族模拟（174..177、148/150、158、143..152/159）：
 *      与**能力无关的视图伪装**，不是 Android 策略 —— 客户"自认为
 *      root"依赖这套自洽视图（setgid 后 getgid 要变成新值），透传反而
 *      制造自相矛盾。保持原行为。
 *   ③ 路径翻译 + statx 结果补丁：容器的核心功能，放开了 l2s 硬链接
 *      模拟立刻失效。与开关无关，永远照做。
 *
 * 【读取方式为什么不用 getenv】
 * 与 init_trace() 同一理由（构造函数极早期可能被调用，且本文件
 * 不用 stdio），直接扫 environ 找精确的 "BXROOT_RAW_SYSCALL=1"。
 * 扫描结果缓存：环境变量在进程生命周期内不会变，每条 syscall 都扫
 * environ 是可测的纯开销。
 */
/*
 * 开关缓存。放文件作用域而不是函数内 static：源码级单元测试
 * （test/probe_raw_syscall.c）需要重置 g_raw_init 来驱动
 * "重扫 environ"，函数内 static 在外部不可见。
 */
static int g_raw_init;
static int g_raw_enabled;

static int raw_passthrough_enabled(void)
{
    if (!g_raw_init) {
        extern char **environ;
        char **e;

        g_raw_init = 1;
        /* 重扫 = 重算：先清旧结论，否则上一轮的 1 会跨轮泄漏
         * （源码级单测 test/probe_raw_syscall.c 组 4 钉的就是这条）。 */
        g_raw_enabled = 0;
        for (e = environ; e != NULL && *e != NULL; e++) {
            if (e[0][0] == 'B' && e[0][1] == 'X' &&
                e[0][2] == 'R' && e[0][3] == 'O' &&
                e[0][4] == 'O' && e[0][5] == 'T' &&
                e[0][6] == '_' && e[0][7] == 'R' &&
                e[0][8] == 'A' && e[0][9] == 'W' &&
                e[0][10] == '_' && e[0][11] == 'S' &&
                e[0][12] == 'Y' && e[0][13] == 'S' &&
                e[0][14] == 'C' && e[0][15] == 'A' &&
                e[0][16] == 'L' && e[0][17] == 'L' &&
                e[0][18] == '=' && e[0][19] == '1') {
                g_raw_enabled = 1;
                break;
            }
        }
    }
    return g_raw_enabled;
}

/*
 * ====================================================================
 * 宿主 loader 的 seccomp 策略以 KILL_PROCESS 禁止的调用
 * ====================================================================
 *
 * 编号取自 asm-generic（aarch64 使用同一套编号）：
 *   425 io_uring_setup / 426 io_uring_enter / 427 io_uring_register
 *
 * 这三个是已实测确认被 宿主 loader 的 seccomp 策略以 KILL_PROCESS
 * 方式禁止的。libuv 在启动事件循环时会尝试 io_uring_setup；返回
 * ENOSYS 后它会**自动回退到 epoll**，这是它既有的代码路径。
 *
 * 【判据 —— 哪些放行、哪些必须伪装（任务 3.6/8.3 要求写明）】
 * 本名单只收"**因 Android 策略而中和**"的调用：它们被禁的原因是
 * 宿主 seccomp 过滤器会杀进程，而不是内核缺能力。因此：
 *   - BXROOT_RAW_SYSCALL=1 时原样放行（见 raw_passthrough_enabled）：
 *     真透传、不做 ENOSYS 伪装，在非 Android 平台上由真实内核回答；
 *   - 未置位时维持恒定 ENOSYS（Android 上不伪装 = 进程被杀）。
 *
 * 与架构/能力相关、**必须保持伪装**的调用不在本名单内（判据见
 * raw_passthrough_enabled 注释里的三类划分）：
 *   - 身份/降权族（174..177、148/150、158、143..152、159）——
 *     视图伪装 + 用户态账本，透传会让"自认为 root"的世界自相矛盾；
 *   - 路径翻译（path_arg_mask 表内各号）与 statx(291) 结果补丁 ——
 *     容器核心功能，不是 Android 策略中和。
 */
static int g_clone3_init;
static int g_clone3_enabled;

/*
 * Android 11-14 (API 30-34) 兼容开关：与 livepatch.c 的 BXROOT_PATCH_CLONE3 对齐。
 * 同样不调 getenv/stdio，直接扫描 environ 匹配 "BXROOT_PATCH_CLONE3=<non-zero>"。
 */
static int clone3_patch_enabled(void)
{
    if (!g_clone3_init) {
        extern char **environ;
        char **e;

        g_clone3_init = 1;
        g_clone3_enabled = 0;
        for (e = environ; e != NULL && *e != NULL; e++) {
            const char *s = *e;
            if (strncmp(s, "BXROOT_PATCH_CLONE3=", 20) == 0) {
                const char *v = s + 20;
                while (*v == ' ' || *v == '\t')
                    v++;
                if (*v == '+' || *v == '-')
                    v++;
                while (*v == '0')
                    v++;
                if (*v >= '1' && *v <= '9')
                    g_clone3_enabled = 1;
                break;
            }
        }
    }
    return g_clone3_enabled;
}

static int should_block(long nr)
{
    if (raw_passthrough_enabled())
        return 0;

    switch (nr) {
    case 425:
    case 426:
    case 427:
        return 1;
    case 435: /* clone3: Android 11-14 seccomp traps 435; opt-in via BXROOT_PATCH_CLONE3=1 */
        return clone3_patch_enabled();
    default:
        return 0;
    }
}

/*
 * rt_sigprocmask 的入参改写：把待屏蔽集合里的 SIGSYS 位清掉。
 *
 * 【为什么抽成独立函数】原先是内联在 syscall() 里的一段。抽出来有两个
 * 直接好处：
 *   1. 可被 test/probe_sigsys_raw_guard.c 按"include 源码"的方式直接
 *      驱动 —— 本容器 LD_PRELOAD 惰性，端到端探针容易受环境影响，
 *      这一层契约要能不依赖 interpose 地钉住（与 should_block 同理）。
 *   2. 判据只有一处：syscall() 只负责"在发 svc 之前调它"。
 *
 * 【参数】与内核 ABI 一致（how, set, sigsetsize 由调用方从 a0/a1/a3 取）：
 *     how         SIG_BLOCK=0 / SIG_UNBLOCK=1 / SIG_SETMASK=2
 *     set         客户传的集合指针（可为 NULL）
 *     sigsetsize  客户声明的集合大小（内核只接受 8）
 *     out         改写后的集合副本（仅当返回 1 时有效）
 *
 * 【返回】1 = 已改写（调用方应把本次调用的 set 指向 *out）
 *         0 = 无需改写（原样透传）
 *
 * 只处理 how == SIG_BLOCK / SIG_SETMASK：SIG_UNBLOCK 是"解除屏蔽"的请求，
 * 改写它会把客户想解除的东西改坏。这与 sigsys.c 的 sigsys_strip 逐字一致。
 *
 * sigsetsize != 8 时不动：那种调用内核自己会回 EINVAL，我们不假装理解
 * 它的布局（glibc sigset_t 是 128 字节，客户真传 128 时语义全由内核裁决）。
 */
static int sigsys_strip_raw(int how, const void *set, long sigsetsize,
                            unsigned long *out)
{
    unsigned long w;

    if (set == NULL || out == NULL)
        return 0;
    if (sigsetsize != (long)sizeof(unsigned long))
        return 0;
    if (how != SCG_SIG_BLOCK && how != SCG_SIG_SETMASK)
        return 0;

    memcpy(&w, set, sizeof w);
    if ((w & (1UL << SCG_SIGSYS_BIT_INDEX)) == 0)
        return 0;

    w &= ~(1UL << SCG_SIGSYS_BIT_INDEX);
    memcpy(out, &w, sizeof *out);
    return 1;
}

/* ------------------------------------------------------------------ */
/* 路径型系统调用的参数位置                                             */
/* ------------------------------------------------------------------ */

/*
 * 返回该系统调用的**路径参数位掩码**：bit N 置位表示 aN 是路径指针，
 * 返回 0 表示不是路径型调用。
 *
 * 只列出**参数位置实测确定**的那些。不猜、不试探 —— 猜错会把非指针参数
 * （典型是 dirfd，一个 int）当路径解引用，那是比"不翻译"严重得多的故障
 * （整进程静默消失，现场无任何输出）。
 *
 * ====================================================================
 * 为什么是位掩码而不是"一个下标"
 * ====================================================================
 *
 * 早先这里返回 `int`（0 或 1），表达能力只有"a0 或 a1"。这带来两个后果：
 *
 * ① renameat / renameat2 / linkat 各有**两个**路径参数
 *    （oldpath 在 a1、newpath 在 a3），旧接口只能表达一个，
 *    于是 newpath 长久没被翻译 —— 跨目录改名、建硬链接时目标路径
 *    落到宿主真实命名空间，客户看到"文件没动"或 ENOENT。
 *
 * ② symlinkat 的 linkpath 在 **a2**，旧接口完全表达不了。当时为了
 *    不出错，选择**整条不列入**（见下面 case 36 的长注释）——
 *    也就是"创建符号链接"这个入口在裸 syscall 形态下一直没有翻译，
 *    而 l2s 层（硬链接模拟）大量依赖它。
 *
 * 位掩码同时解决这两件事，并且把"表能表达什么"和"有哪些调用"解耦：
 * 再出现 a2/a3 上的路径参数时，只需改一行，不必重构调用方。
 */
static unsigned path_arg_mask(long nr)
{
    switch (nr) {
    /* ---- 传统接口（逐条核对过参数位置）---- */
    case 291:  return 1u << 1;  /* statx(dfd, path, flags, mask, buf)  */
    case 79:   return 1u << 1;  /* newfstatat(dfd, path, buf, flags)   */
    case 78:   return 1u << 1;  /* readlinkat(dfd, path, buf, sz)      */
    case 48:   return 1u << 1;  /* faccessat(dfd, path, mode)          */
    case 56:   return 1u << 1;  /* openat(dfd, path, flags, mode)      */
    case 35:   return 1u << 1;  /* unlinkat(dfd, path, flags)          */
    case 34:   return 1u << 1;  /* mkdirat(dfd, path, mode)            */
    case 221:  return 1u << 0;  /* execve(path, argv, envp) —— a0 是路径 */

    /*
     * ---- 现代内核新增的路径型接口 ----
     *
     * 审计发现的缺口：这张表最初只列了传统调用，而**走裸 `syscall()`
     * 的静态链接程序**（本层存在的全部理由）会用新接口。不列进来 =
     * 那些调用绕过路径翻译，客户看到宿主路径不存在。
     *
     * 【编号逐个实测核对】本机（Android 6.1 内核 + aarch64）。
     *
     * ★ 本轮把整张表拿本机头文件常量逐条重新核对了一遍，因为发现了
     *   一处**真错误**（见下）。核对方法与结果：
     *     gcc 编译期打印 SYS_xxx，与表中号码比对；再对可疑项做行为判决。
     *     291 statx == SYS_statx ✅      79 newfstatat == SYS_newfstatat ✅
     *      78 readlinkat ✅              48 faccessat ✅   56 openat ✅
     *      35 unlinkat ✅                34 mkdirat ✅    221 execve ✅
     *     439 faccessat2 ✅             281 execveat ✅   276 renameat2 ✅
     *      38 renameat ✅                36 symlinkat ✅
     *
     * ★★ case 260 曾是**错的**，已删除 ★★
     *
     * 原表把它当 linkat 并翻译其 a1。实测（行为判决，不是查表）：
     *
     *     fork 一个 _exit(42) 的子进程，
     *     syscall(260, pid, &wstatus, 0, NULL)
     *       → 返回 pid，wstatus 被内核写入，WIFEXITED=1、WEXITSTATUS=42
     *
     * 只有 wait4 会写 wstatus，所以 **260 是 wait4**（asm-generic 编号），
     * 而本机 `SYS_linkat == 37`。原注释里那句"260 linkat → EPERM（存在）"
     * 是把"随便发一个号得到 EPERM"当成了存在性证据 —— 那个推论是无效的。
     *
     * 后果不是"少翻译一条"，而是**主动制造故障**，机制值得记录：
     *   wait4 的 a1 是 `int *wstatus`。guard 的 looks_like_guest_abs_path()
     *   只看首字节是不是 '/'。而被信号 47 终止的子进程 wstatus 恰好是
     *   47 = 0x2F = '/' —— 实测复现：
     *       wstatus=0x0000002f 首字节=0x2f('/') → 判定为路径 → 送去翻译
     *   于是内核把退出状态**写进了 guard 的临时缓冲**，调用方那个
     *   wstatus 永远保持原值。表现是"wait 拿到的退出状态莫名其妙"，
     *   而这个故障只在信号号恰好让首字节变成 '/' 时出现 —— 极难排查。
     *
     * 这正是"猜参数位置比不翻译更危险"的实例：非路径参数被当路径，
     * 不只是崩溃一条路，还可能是**静默的数据错写**。
     *
     *     437 openat2    → **ENOSYS** ← 本内核不支持，故**不列入**
     *    1024 (旧 open)  → **ENOSYS** ← aarch64 无此编号（那是 i386 的）。
     *                              原表里的这一项已按实测**删除**。
     *                              注：它不构成内存缺陷 —— 内核在派发前用
     *                              `nr > __NR_syscalls` 挡掉，永不进入本函数；
     *                              但它会让人误以为 open 已被覆盖。
     *
     * 【双路径参数：本轮已覆盖】
     * renameat2 / renameat / linkat 各有**两个**路径参数
     * （oldpath 在 a1、newpath 在 a3），旧接口表达不了，长久只翻 oldpath。
     * 现在用位掩码一次表达两个，见下面各自的注释。
     */
    case 439:  return 1u << 1;          /* faccessat2(dfd, path, mode, flags) */
    case 281:  return 1u << 1;          /* execveat(dfd, path, argv, envp, flags) */

    /*
     * ---- 双路径调用：a1 = oldpath，a3 = newpath ----
     *
     *   renameat (int olddirfd, const char *oldpath,
     *             int newdirfd, const char *newpath)
     *                a0              a1            a2            a3
     *   renameat2(... 同上 ..., unsigned int flags)               a4 = flags
     *   linkat   (... 同上 ..., int flags)                        a4 = flags
     *
     * 【实测锁定 a3（本轮新增的关键证据）】只翻 a1 是不够的，
     * 但 a3 的位置**必须实测**而不能照抄。本机实测（见下表"方法"列）：
     *
     *   ① 效果：syscall(276, AT_FDCWD, SRC, AT_FDCWD, DST, 0)
     *           → r=0，DST 出现且内容等于 SRC 原内容、SRC 消失。
     *           证明 a3 是被创建/被写入的那个名字。
     *   ② a2 是 dirfd 而非路径：syscall(276, AT_FDCWD, SRC, 999999, "rel", 0)
     *           → r=-1 errno=EBADF。若 a2 是路径指针，内核会 EFAULT。
     *   ③ a3 相对于 a2 解析：a2=真实目录 fd、a3="c_in_sub"
     *           → r=0 且文件落在该目录里（而不是 cwd）。
     *           这条同时证明 a3 是路径、a2 是 dirfd，且二者配对。
     *   ④ a1 相对于 a0 解析：a0=真实目录 fd、a1="d_src"
     *           → r=0，证明 a1 与 a0 配对。
     *   ⑤ a4 是 flags：syscall(276, ..., 1 即 RENAME_NOREPLACE) 且目标已存在
     *           → errno=EEXIST；换成 0 则成功。证明 a4 是 flags。
     *   38 (renameat) 用 ①③⑤ 同法复核，结论一致。
     *
     * 【a0 / a2 永远不是路径 —— 不许"顺手也翻一下"】
     * 它们是 dirfd，合法值 AT_FDCWD 是 **-100**（0xffffffffffffff9c）。
     * 把 -100 当指针解引用就是历史上 symlinkat 那次整进程静默消失的
     * 同一个 bug。所以掩码里**只有 a1 与 a3**，a0/a2 绝不出现在掩码中。
     * 传 AT_FDCWD 时走"相对路径、由 dirfd 决定"的逻辑，我们原样透传。
     */
    case 276:  return (1u << 1) | (1u << 3);   /* renameat2: oldpath + newpath */
    case 38:   return (1u << 1) | (1u << 3);   /* renameat:  oldpath + newpath */

    /*
     * ---- linkat 的**号码**：37，不是 260 ----
     *
     * 本机 SYS_linkat == 37。判定用效果证据而非查表：
     *     syscall(37, AT_FDCWD, A, AT_FDCWD, B, 0)
     *       → r=0，A 与 B 的 st_ino 相同、st_nlink 都是 2（真硬链接）。
     *
     * 【linkat 的翻译有一处必须写清的偏差】
     * linkat 的 a3 在语义上不是"新路径"而是**新链接的名字**，
     * 它和 a1 一样受 dirfd 规则支配；两个路径**都要翻译**，
     * 与 renameat 同构。实测 ③④ 两条对 37 同样成立
     * （a2 伪 dirfd → EBADF；a3 相对 a2 解析）。
     * a4 是 flags（实测 AT_SYMLINK_FOLLOW=0x400 被接受）。
     */
    case 37:   return (1u << 1) | (1u << 3);   /* linkat: oldpath + newlinkpath */

    /*
     * ★ case 36 (symlinkat) —— 曾经**刻意不列入**，本轮改为列入，且只翻 a2。
     *
     * 这是我自己引入过的一次致命回归，记录在此防止重犯：
     *
     *   symlinkat(const char *target, int newdirfd, const char *linkpath)
     *                ↑ a0              ↑ a1            ↑ a2
     *
     * 我先前按"a1 是路径"列了 `case 36: return 1` —— **错**。
     * a1 是 `newdirfd`（一个 int）。于是 guard 会把 `AT_FDCWD`
     * （= -100 = 0xffffffffffffff9c）**当成路径指针解引用**
     * → 每一次走裸 syscall 的 symlinkat 都 SIGSEGV。
     *
     * 【实测证据 —— 注意取证方式】
     * 我第一次写的证据是 "syscall(36, target, AT_FDCWD, linkpath) → ENOTDIR"，
     * 那是**错的、复现不出来**：绝对 linkpath 时内核**忽略 dirfd**，
     * 该调用会成功。后来者照抄会得到相反结果，从而怀疑结论。
     *
     * 能确证 a1 是 dirfd 的最小实验必须用**相对 linkpath**（本轮复跑一致）：
     *     syscall(36, "tgt", 999999, "rel-l")  → EBADF   （伪 dirfd 被拒）
     *     syscall(36, "tgt", <文件fd>, "rel-l") → ENOTDIR（不是目录）
     * 两条都说明 a1 被当作目录 fd，而不是路径。
     *
     * 【为什么当初选"不列入"】旧接口只能返回 0 或 1（表示 a0 或 a1），
     * symlinkat 的 linkpath 在 a2，表**表达不了**；硬塞会再次翻错。
     * 当时的取舍是"不翻译"胜过"翻错"（不翻译只是绕过，翻错是崩溃）。
     *
     * 【本轮为什么可以列入了】接口已升级为位掩码，能精确表达 a2。
     * 于是这条从"已知缺口"变成"已覆盖"：
     *
     *     case 36: return 1u << 2;   ← 只翻 linkpath（a2）
     *
     * ★ target（a0）**刻意不翻**：它是**链接内容**，不是待解析的路径。
     *   若在建立时把它改写成宿主路径，客户 readlink 就会看到宿主路径
     *   （例如 /data/local/tmp/rootfs/usr/lib），泄漏翻译层内部布局，
     *   而且同一个链接在 guest 里表示的含义就错了。
     *   这一点与 preload.c 的 symlinkat 钩子**逐字一致**：
     *   那个钩子同样只翻 linkpath、原样保留 target。两处必须同语义。
     *
     * 【同类核对结论】其余带 dirfd 的调用 a1 确实是路径，均正确：
     *     linkat(olddirfd, oldpath, ...)     → a1 = oldpath ✅
     *     renameat(olddirfd, oldpath, ...)   → a1 = oldpath ✅
     *     renameat2(olddirfd, oldpath, ...)  → a1 = oldpath ✅
     *     faccessat2(dfd, path, ...)         → a1 = path    ✅
     *     execveat(dfd, path, ...)           → a1 = path    ✅
     * symlinkat 是**唯一**把 target 放 a0、linkpath 放 a2 的，所以只有它特殊。
     */
    case 36:   return 1u << 2;         /* symlinkat: 只翻 linkpath（a2），target(a0) 是链接内容，不翻 */

    /*
     * ---- 2026-09-18 补齐：审计器实测出的 25 项路径型调用 ----
     *
     * 【缺口如何被发现】`test/test_syscall_table_audit.c`（用裸 svc 对内核
     * 逐号实测的工具）报出 25 个"内核确有、参数位置已实测/手册确认、
     * 但本表未列"的路径型调用。不列入的后果是**静默绕过翻译**：
     * 静态链接或直发 `syscall()` 的程序（本层存在的全部理由）对它们会
     * 拿到宿主路径，表现为"文件明明在容器里却 ENOENT"。
     *
     * 【为什么不是"多此一举"】符号路径（hook 层 preload.c）已覆盖其中
     * 多数（chdir/truncate/xattr 族等），但裸 syscall 路径**只**经过本表。
     * 两类客户在真机上都存在（node 静态 libuv 就是裸 syscall 客户）。
     *
     * 【位置判据】
     *   [实测] 审计器在本机确认：伪指针位置产生 EFAULT，或基线调用返回
     *          可解释的 errno（成功/ENOENT/EEXIST）；
     *   [手册] 本机被 seccomp 仿真层遮挡（mount 族/name_to_handle_at 等），
     *          位置取自 aarch64 编号表与手册，审计器标"存疑"并允许；
     *          这些调用在生产 seccomp 放开后必须复核。
     */

    /* xattr 族：路径在 a0（无 dirfd 版本） */
    case 5:    return 1u << 0;   /* setxattr(path, name, value, size, flags)   [实测] */
    case 6:    return 1u << 0;   /* lsetxattr                                   [实测] */
    case 8:    return 1u << 0;   /* getxattr                                    [实测] */
    case 9:    return 1u << 0;   /* lgetxattr                                   [实测] */
    case 11:   return 1u << 0;   /* listxattr                                   [实测] */
    case 12:   return 1u << 0;   /* llistxattr                                  [实测] */
    case 14:   return 1u << 0;   /* removexattr                                 [实测] */
    case 15:   return 1u << 0;   /* lremovexattr                                [实测] */

    /* 其余单路径 a0 */
    case 43:   return 1u << 0;   /* statfs(path, buf)                           [实测] */
    case 45:   return 1u << 0;   /* truncate(path, length)                      [实测] */
    case 49:   return 1u << 0;   /* chdir(path)                                 [实测] */

    /* 带 dirfd：路径在 a1 */
    case 27:   return 1u << 1;   /* inotify_add_watch(fd, path, mask)           [实测] */
    case 33:   return 1u << 1;   /* mknodat(dirfd, path, mode, dev)             [实测] */
    case 53:   return 1u << 1;   /* fchmodat(dirfd, path, mode, flags)          [实测] */
    case 54:   return 1u << 1;   /* fchownat(dirfd, path, owner, group, flags)  [实测] */
    case 88:   return 1u << 1;   /* utimensat(dirfd, path, times, flags)        [实测] */
    case 452:  return 1u << 1;   /* fchmodat2(dirfd, path, mode, flags)         [实测] */
    case 437:  return 1u << 1;   /* openat2(dirfd, path, how, size)             [实测] */

    /* seccomp 遮挡组：[手册] 位置确定但本环境无法实测 */
    case 51:   return 1u << 0;   /* chroot(path)                                [手册] */
    case 264:  return 1u << 1;   /* name_to_handle_at(dfd, path, h, m, f)       [手册] */
    case 428:  return 1u << 1;   /* open_tree(dfd, path, flags)                 [手册] */

    /* 双路径 / mount 族（[手册]，真机复核） */
    case 39:   return 1u << 0;               /* umount2(target, flags)          [手册] */
    case 40:   return (1u << 0) | (1u << 1); /* mount(source, target, ...)      [手册] */
    case 41:   return (1u << 0) | (1u << 1); /* pivot_root(new_root, put_old)   [手册] */
    case 429:  return (1u << 1) | (1u << 3); /* move_mount(from_dfd, from_path, to_dfd, to_path, flags) [手册] */

    default:   return 0;
    }
}

/*
 * ★ 测试钩子 —— 让"路径参数表"这件最要命的事变得可回归 ★
 *
 * 背景：本项目出过两次**同类致命缺陷**，都在这张表上：
 *   1. `case 36 (symlinkat): return 1` —— a1 其实是 `newdirfd`（int），
 *      于是 guard 把 `AT_FDCWD`(-100) 当指针解引用，**每一次**裸 syscall
 *      的 symlinkat 都 SIGSEGV；
 *   2. `case 260` 被当成 linkat —— aarch64 上 260 是 **wait4**，它的 a1
 *      是 `int *wstatus`。被信号 47 终止的子进程 wstatus==0x2f，首字节
 *      恰好是 `'/'` → guard 判定为路径 → 内核把退出状态写进 guard 的
 *      临时缓冲，**调用方的 wstatus 永远不被写入**（静默数据错写，
 *      比 SIGSEGV 更难查）。
 *
 * 而当时的回归**测不到这张表**：`test/test_syscall_argpos.c` 只编自己，
 * 从不链接本文件（实测 `nm` 里 0 个 guard 符号），它测的是**内核 ABI**，
 * 不是我们的表。红队复核时把 `path_arg_index()` 改回 `return 1`
 * （历史缺陷本体），该项仍然 PASS、门禁 0 条、全回归绿 ——
 * **这套回归声称能防的那个具体缺陷，它防不住**。
 *
 * 这个钩子就是为此而加：把 `path_arg_mask` 暴露成可链接、可断言的入口，
 * 让测试能直接钉住"哪些参数位置是路径"。
 *
 * ★ 命名与导出 ★
 * 用 `bxroot_test_` 前缀并在头文件里声明，生产代码不调用它。
 * 它不改变任何行为（纯查表），只是把 static 函数转出来。
 * 之所以不直接把 `path_arg_mask` 改成非 static：那会让它进入动态符号
 * 表，而本项目有一条硬约束 —— **不要导出无意义的符号**（官方符号表里
 * 那些空壳就是反例）。
 */
unsigned bxroot_test_path_arg_mask(long nr)
{
    return path_arg_mask(nr);
}

/*
 * 路径参数 → 与之配对的 dirfd 参数位置（-1 = 无 dirfd，相对 cwd）。
 *
 * ★ 必须按调用号显式列出，不能用 "i - 1" 推断 ★
 * 早先的写法默认"路径前一位就是 dirfd"，只把 inotify_add_watch 当例外。
 * 但 mount(40) / pivot_root(41) 的 a1 也是路径，而 a0 是**路径指针**；
 * 把指针截成 int 当 dirfd 交给 bxroot_absolutize_at → fstat 失败 →
 * 整条调用以 EBADF 失败（PR #1 合并后复审，实测外层 EPERM/ENOSYS 变 EBADF）。
 * 同理 umount2/chroot/statfs/truncate/chdir/xattr 族/execve 都没有 dirfd。
 *
 * 只有真正带 dirfd 的 *at 族才返回非负值；新增路径型调用时必须同步
 * 这里，否则按 cwd 解析（与内核对"无 dirfd 调用"的语义一致，安全侧）。
 */
static int path_arg_dirfd(long nr, int i)
{
    switch (nr) {
    /* dirfd 在 a0、路径在 a1 */
    case 291: case 79: case 78: case 48: case 56: case 35: case 34:
    case 439: case 281: case 33: case 53: case 54: case 88: case 452:
    case 437: case 264: case 428:
        return i == 1 ? 0 : -1;

    /* 双路径：a0/a1 与 a2/a3 两对（renameat / renameat2 / linkat / move_mount） */
    case 38: case 276: case 37: case 429:
        if (i == 1) return 0;
        if (i == 3) return 2;
        return -1;

    /* symlinkat(target, newdirfd, linkpath)：linkpath(a2) 配 a1 */
    case 36:
        return i == 2 ? 1 : -1;

    /* 其余（inotify_add_watch 的 a0 是 inotify fd、mount/pivot_root/
     * umount2/chroot/statfs/truncate/chdir/xattr/execve）均无 dirfd */
    default:
        return -1;
    }
}

int bxroot_test_path_arg_dirfd(long nr, int i)
{
    return path_arg_dirfd(nr, i);
}

/* ------------------------------------------------------------------ */
/* 对外接口                                                            */
/* ------------------------------------------------------------------ */

/* proc.c 的 exec 钩子（强符号在 runtime 里；单测里为 NULL） */
extern int bxroot_exec_hook_execve(const char *, char *const[], char *const[])
    __attribute__((weak));
extern int bxroot_exec_hook_execveat(int, const char *, char *const[],
                                     char *const[], int) __attribute__((weak));

/* ------------------------------------------------------------------ */
/* 翻译槽位池：按线程归属分片（slab）                                   */
/* ------------------------------------------------------------------ */

/*
 * ★ 为什么要有这一层（缺陷修复，2026-10-18）★
 *
 * 旧的全局轮转池只有 16 个槽位，取号器是**进程级**的一个计数器：
 *
 *     seq = __atomic_fetch_add(&sg_pool_seq_all, 1, RELAXED);
 *     buf = pool + (seq % 16) * SLOT_SIZE;
 *
 * 任何两个线程只要取号相差 16 的整数倍，就拿到**同一块**缓冲：写路径
 * 与随后的 svc 之间被别的线程插进 16 次取号，内核读到的就是别人的路径。
 * 实测（8 线程 × 20000 次 openat）：wrong-content 25~33 次；中间组件解析
 * 再取一号（每调用 2 个号）时撞车窗口砍半，错得更频繁。
 *
 * ★ 修法：线程归属分片 ★
 *
 * 每个 slab = SG_SLAB_SLOTS(16) 个槽位，用 gettid 认领，认领后**永不释放**：
 *   · 同一 slab 只属于一个 tid → 槽位绝不跨线程串味；
 *   · 分片内仍是过 16 次调用才回到同一块 → "缓冲不立即复用"的性质不变
 *     （历史判决实验：4KB×8 槽的快速复用会段错误，因为调用方在内核返回
 *     后仍持有该指针）；
 *   · 线程结束后 slab 保持归属。tid 不会被两个**活**线程同时占用，所以
 *     不会串味；新线程若复用旧 tid，接着用同一 slab 的计数器即可。
 *
 * ★ 为什么不释放 / 为什么不用 TLS、锁、malloc ★
 *
 *   · _Thread_local：本机加载器 TLS 不完整（rodata 里有 "tls: runtime
 *     static TLS surplus exhausted"），实测写坏相邻数据；
 *   · pthread_mutex：syscall() 会在信号处理器上下文被调用（SIGSYS 处理器
 *     就会），加锁 = 自死锁；
 *   · malloc/free：信号上下文里破坏堆，且"每次分配"实测泄漏（libuv 模块
 *     探测连发数百次 statx，每次 4KB → 数 MB → OOM）；
 *   · 故只在 .bss 里加静态数组 + __atomic_*，全程无锁、可重入。
 *
 * 内存：SG_SLAB_COUNT(64) × 128 KiB = 8 MiB .bss（另有 128 KiB 回退池）。
 * 按需分页：只有被认领的 slab 会被写到，RSS ≈ 活跃线程数 × ≤128 KiB。
 * 64 位地址空间下 8 MiB 虚拟占用可忽略 —— 这是"零锁零分配"的代价。
 * 线程数超过 SG_SLAB_COUNT 时回退到旧的全局轮转（保底，不会失败）。
 */

#define SG_SLOT_SIZE (PATH_MAX * 2)   /* == MAX_PATH_LEN（src/runtime/config.h） */
#define SG_SLAB_SLOTS 16              /* 每分片槽位数（保持旧的 16 次节奏） */
#define SG_SLAB_SIZE  (SG_SLOT_SIZE * SG_SLAB_SLOTS)
#define SG_SLAB_COUNT 64              /* 分片数 = 可无锁归属的线程数上限 */
#define SG_FB_SLOTS 16                /* 回退池：gettid 不可用 / 分片耗尽时用 */

static char sg_slab_mem[SG_SLAB_SIZE * SG_SLAB_COUNT];
static unsigned int sg_slab_owner[SG_SLAB_COUNT];  /* 0 = 空闲，否则归属 tid */
static unsigned int sg_slab_seq[SG_SLAB_COUNT];    /* 分片局部取号器 */
static char sg_fb_pool[SG_SLOT_SIZE * SG_FB_SLOTS];
static unsigned int sg_pool_seq_all;               /* 仅供回退路径 */

/*
 * 裸 gettid 的号码。用裸号而不是 SYS_gettid：本文件刻意独立编译
 * （不引 <sys/syscall.h>），sigsys.c 里已有 178 的先例。
 * 若在认不出的架构上编译，SG_NR_gettid 退化为 0 → 只用回退池，
 * 行为回到"旧版全局轮转"，不会更糟。
 */
#if defined(__aarch64__)
#  define SG_NR_gettid 178
#elif defined(__x86_64__)
#  define SG_NR_gettid 186
#elif defined(__arm__) || defined(__i386__)
#  define SG_NR_gettid 224
#else
#  define SG_NR_gettid 0
#endif

/* 本线程 tid；0 = 取不到（调用方据此走回退池）。 */
static unsigned int sg_self_tid(void)
{
#if SG_NR_gettid == 0
    return 0;
#else
    long r = raw_syscall6(SG_NR_gettid, 0, 0, 0, 0, 0, 0);

    return (r > 0) ? (unsigned int)r : 0;
#endif
}

/* 从分片 k 内取下一个槽位。只有归属线程（及其信号处理器）会走到这里。 */
static char *sg_slab_take(unsigned int k)
{
    /*
     * 仍然用 fetch_add：同一线程的**信号处理器**可以打断这里，普通
     * `++` 的读-改-写会让两者拿到同一个槽。RELAXED 足够 —— 计数器只
     * 用于选槽，槽与槽之间没有数据依赖。
     */
    unsigned int s = __atomic_fetch_add(&sg_slab_seq[k], 1, __ATOMIC_RELAXED);

    return sg_slab_mem + (size_t)k * SG_SLAB_SIZE
         + (size_t)(s % SG_SLAB_SLOTS) * SG_SLOT_SIZE;
}

/*
 * 取一块翻译缓冲。
 *
 * tid_cache 指向**调用栈上的**缓存（0 = 本次调用还没取过 tid）：一次
 * syscall() 里最多 4 处取号，gettid 只该发一次。不能用 static 变量缓存
 * 它 —— 那是进程级共享，会把线程 A 的 tid 当成线程 B 的。
 *
 * 顺序：先线性探测找自己的分片（认领时优先占 tid % COUNT，多数情况
 * 1 次命中）；找不到再认领空闲分片；都不行才回退到全局轮转。
 */
static char *sg_slot_alloc(unsigned int *tid_cache)
{
    unsigned int tid = *tid_cache;
    unsigned int i, first_free = SG_SLAB_COUNT;

    if (tid == 0) {
        tid = sg_self_tid();
        *tid_cache = tid;
    }
    if (tid != 0) {
        unsigned int h = tid % SG_SLAB_COUNT;
        unsigned int k;

        for (i = 0; i < SG_SLAB_COUNT; i++) {
            unsigned int owner;

            k = h + i;
            if (k >= SG_SLAB_COUNT)
                k -= SG_SLAB_COUNT;
            owner = __atomic_load_n(&sg_slab_owner[k], __ATOMIC_ACQUIRE);
            if (owner == tid)
                return sg_slab_take(k);
            if (owner == 0 && first_free == SG_SLAB_COUNT)
                first_free = k;
        }
        /*
         * 本线程还没有分片：**先认领再取槽**。CAS 把 owner 从 0 改成自己
         * 的 tid，失败说明别的线程先到，继续往后找 —— 全程无锁，在信号
         * 处理器里也是"重试"而非"阻塞"，不会死锁。
         */
        if (first_free != SG_SLAB_COUNT) {
            for (i = 0; i < SG_SLAB_COUNT; i++) {
                unsigned int expect = 0;

                k = first_free + i;
                if (k >= SG_SLAB_COUNT)
                    k -= SG_SLAB_COUNT;
                if (__atomic_load_n(&sg_slab_owner[k], __ATOMIC_ACQUIRE) == tid)
                    return sg_slab_take(k);
                if (__atomic_compare_exchange_n(&sg_slab_owner[k], &expect, tid,
                                                0, __ATOMIC_ACQ_REL,
                                                __ATOMIC_ACQUIRE))
                    return sg_slab_take(k);
            }
        }
    }

    /*
     * 回退：分片用尽（线程数 > SG_SLAB_COUNT）或 gettid 不可用。这是**旧版
     * 的全局轮转** —— 多线程下仍可能串味，但只作用于溢出线程；主路径
     * （≤ SG_SLAB_COUNT 个线程）不受影响。
     */
    {
        unsigned int seq = __atomic_fetch_add(&sg_pool_seq_all, 1, __ATOMIC_RELAXED);

        return sg_fb_pool + (size_t)(seq % SG_FB_SLOTS) * SG_SLOT_SIZE;
    }
}

long syscall(long number, ...)
{
    va_list ap;
    long a0, a1, a2, a3, a4, a5;
    long *args[6];
    unsigned pmask;
    int i;
    /* 本次调用的线程分片缓存（0 = 还没取过 tid，见 sg_slot_alloc） */
    unsigned int sg_tid = 0;

    /*
     * ★ stat 结果补丁的**重入守卫**（跨编译单元共享）★
     *
     * 【为什么必须有，且必须共享】l2s / fakeroot 的结果补丁内部要 probe
     * 磁盘：l2s 的 lstat ops（preload.c 的 l2s_real_lstat）**正是**
     * `syscall(SYS_newfstatat, …)`（aarch64 无 SYS_lstat）。补 79 结果后：
     *
     *   ① 本函数自身补 79 时内部 probe 会重入本函数 → 若不挡则无限递归
     *      栈溢出 SIGSEGV（实测 /tmp/sameproc，fp 链每 4 帧循环）。
     *   ② 更隐蔽：**符号层**的 stat 钩子（preload.c 的 newfstatat/statx）
     *      也会调 l2s_rt_patch_stat → l2s_real_lstat → syscall(79)。这条
     *      进入本函数时 TLS 标志是 0，于是本函数**把 probe 自己的 lstat
     *      结果也补了** —— probe_fake_link 靠 S_ISLNK 识别伪造链接，被抹掉
     *      S_IFLNK 后 probe 失败，符号层 l2s 随之失效（实测：stat 命令
     *      nlink 从 3 掉回 1）。这就是"补 79 反而打穿了 79 补丁依赖的探测"。
     *
     * 因此守卫必须由**发起 probe 的一方**（l2s_real_lstat）设置，覆盖无论
     * 从符号层还是裸 syscall 层进入的 probe。这里定义为非 static 的
     * __thread 变量，preload.c 的 l2s_real_lstat extern 引用它并在 probe
     * 前后置位/清零。置位期间本函数对 79/291 只做路径翻译（probe 传的已是
     * 宿主绝对路径，翻译对其幂等无副作用），**不做结果补丁** —— 正是
     * probe 需要的"内核真值"。__thread 保证并发线程各自独立、零锁。
     */

    /*
     * ★ 需要"叶子解析"的路径槽位（补丁段末尾用；说明见 pmask 循环内
     *   "顺序约束"的注释）。-1 = 不需要。
     */
    const char *leaf_pre = NULL;   /* 叶子解析前的路径（l2s 补丁 probe 用） */

    /*
     * ★ 裸 unlinkat(35) 的宿主视角路径（缺陷修复，2026-10-18）★
     *
     * 翻译循环里改的是 `*args[i]`，而本函数后半段的 l2s 记账读的是
     * **局部副本 a1** —— 两者不会同步。原记账段直接用 a1 去 probe，
     * 只有 tr > 0 时才对得上（见记账段注释）。这里由一个**位置绑定**
     * 的标志捕获"a1 已被翻译成宿主路径"这一事实：
     *
     *   0  = 未翻译（要么没进翻译门，要么 tr <= 0）→ 记账段跳过；
     *   1  = args[1] 已是宿主视角路径 → 记账段用 *args[1]。
     *
     * 为什么不是"记账段自己再翻译一次"：再翻一次得到的是同一份结果，
     * 但会**自行判断** tr 的取值，而 tr <= 0 的两种情形含义完全不同
     * （guest 绝对路径的"特殊路径透传" vs 相对路径）—— 判据只该有一处，
     * 就是翻译循环。这里只搬运事实。
     */
    int sg_unlinkat_host = 0;



    /*
     * ★ 翻译槽位池：提升到文件作用域（按线程分片）★
     *
     * 原先声明在 pmask 循环内的块里，后来"叶子解析"挪到了
     * raw_syscall6 之后的补丁段（必须在 l2s 结果补丁之后，见那里
     * 的注释），补丁段也要从池里取槽 —— 块作用域够不着。
     * 后来又改成按线程分片的分配器（sg_slot_alloc，见文件作用域段落）：
     * 位置继续留在文件作用域，尺寸仍由 SG_SLOT_SIZE 给出。
     *
     * ★ SG_SLOT_SIZE 必须 >= MAX_PATH_LEN（缺陷修复，2026-10-18）★
     *
     * 原先 SG_SLOT_SIZE = 4096，而翻译层单条路径的上限是
     * MAX_PATH_LEN = PATH_MAX * 2 = 8192（src/runtime/config.h）。
     * bxroot_translate_path(src, tbuf, need) 的 need 传的就是
     * SG_SLOT_SIZE，于是**任何长于 4096 的翻译结果都会返回 -1**，
     * 而调用侧是 `if (tr > 0) *args[i] = tbuf;` —— 返回 -1 时静默
     * 跳过翻译，把**客户的 guest 路径原样交给内核**。
     *
     * 后果是静默的、且方向危险（fail-open）：
     *   · Android app 私有目录前缀本身就有 ~60 字节；
     *   · 深层 node_modules / 长包名极易越过 4096；
     *   · 表现为"某些路径莫名读到了宿主文件"，极难排查。
     *
     * 现在把槽位尺寸对齐到翻译层的路径上限。
     *
     * 【为什么写成 PATH_MAX * 2 而不是 include config.h】
     * 本文件是**刻意独立编译**的单元（见文件头："本文件刻意不含
     * <fcntl.h>（单测独立编译）"），不引入项目的 config.h 以保持
     * 可单测。PATH_MAX 已由本文件第 48 行引入，故直接按 config.h
     * 里 MAX_PATH_LEN 的定义式（PATH_MAX * 2）取值，并在此注明
     * 与源头的对应关系；若 config.h 的定义变了，这行要同步。
     */
    /*
     * 池的数组与取号器已改为**文件作用域 + 按线程分片**（见文件里的
     * "翻译槽位池：按线程归属分片" 段落与 sg_slot_alloc）：
     * 全局轮转下，任意两线程取号相差 16 的整数倍就会拿到同一块缓冲。
     * 尺寸宏 SG_SLOT_SIZE 仍在文件作用域可见，下面的栈上缓冲继续用它。
     *
     * ★ 全部取槽点共**同一套**分配（审计 SG-2）★
     * 同一次调用里 tbuf / rbuf / lbuf 依次取号，落在**不同槽**，不会
     * 互相覆写已交给内核的路径。
     */

    init_trace();

    va_start(ap, number);
    a0 = va_arg(ap, long);
    a1 = va_arg(ap, long);
    a2 = va_arg(ap, long);
    a3 = va_arg(ap, long);
    a4 = va_arg(ap, long);
    a5 = va_arg(ap, long);
    va_end(ap);

    /*
     * 参数寄存器数组 —— 让"第 i 个参数"可以用下标寻址。
     * 翻译分支据此按下标回写，不必为每个位置写一条 if。
     * a0..a5 都是局部变量，取地址安全，且不会逃逸出本函数。
     */
    args[0] = &a0; args[1] = &a1; args[2] = &a2;
    args[3] = &a3; args[4] = &a4; args[5] = &a5;

    /*
     * Android 策略中和（io_uring 家族）：未置 BXROOT_RAW_SYSCALL=1 时
     * 在此回 ENOSYS；置位后 should_block() 对它们返回 0，继续向下走
     * path_arg_mask() == 0 的路径，最后由 raw_syscall6 发出真实 svc ——
     * 由真实内核/宿主 seccomp 策略给出答案（真透传，无伪装）。
     */
    if (should_block(number)) {
        g_blocked++;
        if (g_trace)
            log_num("[bxroot] syscall_guard: 拦截 ", number, " -> ENOSYS\n");
        errno = ENOSYS;
        return -1;
    }

    /*
     * ★ 裸 syscall(SYS_execve / SYS_execveat) 交给 exec 钩子 ★
     *
     * 【缺陷（2026-09-25 实测）】exec 必须走 trampoline（guest 可执行文件
     * 在 app_data_file 目录，内核禁止直接 exec），而 `syscall(221/281, …)`
     * 原先只做路径翻译就发真 svc → 恒 EACCES。libc 钩子早已覆盖
     * execve/execveat/fexecve（proc.c），这里把两个号转过去即可 ——
     * 同一套 trampoline / shebang / 静态 ELF 逻辑，不再维护第二份。
     * 用 weak 引用：单独编译本文件的单测里没有它们，退回原路径。
     */
    /* Opt-in native dispatch also covers already translated /system paths.
     * Internal trampoline/host exec use inline svc, so this cannot recurse. */
    {
        extern int bx_host_world_enabled(void) __attribute__((weak));
        if (bx_host_world_enabled != NULL && bx_host_world_enabled()) {
            if (number == 221 && bxroot_exec_hook_execve != NULL)
                return bxroot_exec_hook_execve((const char *)a0,
                    (char *const *)a1, (char *const *)a2);
            if (number == 281 && bxroot_exec_hook_execveat != NULL)
                return bxroot_exec_hook_execveat((int)a0, (const char *)a1,
                    (char *const *)a2, (char *const *)a3, (int)a4);
        }
    }
    if (number == 221 /* execve */ && bxroot_exec_hook_execve != NULL) {
        const char *ep = (const char *)a0;
        /*
         * ★ 只转**容器内**目标（rootfs 内 guest 路径）★
         *
         * 【回归（2026-09-25 实测）】首版无条件转发，把**宿主视角**目标
         * 也推进了 trampoline：
         *     syscall(SYS_execve, "/proc/self/root/system/bin/sh", …)
         *       旧行为（翻译后发真 svc）: status=0   ✅（宿主 sh 起得来）
         *       无条件转发后            : status=512 ❌（被 linker 拒绝）
         * 而宿主程序**本来就不该**走容器装载链 —— 它不在 rootfs 内，
         * 由内核直接加载即可。trampoline 是为绕开 app_data_file 的
         * exec 限制而存在的，与宿主路径无关。
         *
         * 判据用 bxroot_translate_path 的返回值（约定与 translate_path
         * 一致）：>0 = 需要加 rootfs 前缀 = 容器内目标 → 转发；
         * ==0 = 无需翻译（宿主视角/相对名）→ 保持旧行为发真 svc。
         */
        if (ep != NULL && ep[0] == '/') {
            char tr[PATH_MAX * 2];
            if (bxroot_translate_path(ep, tr, sizeof(tr)) > 0)
                return bxroot_exec_hook_execve(ep, (char *const *)a1,
                                               (char *const *)a2);
        }
    }
    if (number == 281 /* execveat */ && bxroot_exec_hook_execveat != NULL) {
        const char *ep = (const char *)a1;
        int dfd = (int)a0;
        /*
         * ★ execveat 的三种形态都要覆盖 ★
         *
         *   ① 绝对路径            → 与 execve 同判据（rootfs 内才转发）
         *   ② 真 dirfd + 相对路径 → 本层还原不了（要 dirfd），直接转发，
         *      由 proc.c 的 execveat 用 readlink(/proc/self/fd/N) 还原
         *   ③ AT_EMPTY_PATH + ""  → **必须转发**：fd 指向的是容器内可执行
         *      文件，只有 exec 钩子那条路能走 trampoline。
         *      首版用 `ep[0] == '/'` 判定，把这一形态排除在外 → 实测
         *      `syscall(SYS_execveat, fd, "", …, AT_EMPTY_PATH)` 恒 EACCES。
         *
         * 只有"宿主视角绝对路径"（/proc/self/root/…、/system/…）需要
         * 留在本地发真 svc —— 与 execve 分支同一个理由。
         */
        if (ep == NULL) {
            /* 空指针：交给下面的翻译分支（它会如实报 EFAULT） */
        } else if (ep[0] == '\0' || dfd != SG_AT_FDCWD || ep[0] != '/') {
            /* ②③ 与"真 dirfd 相对"：容器内可能性高，一律转发 */
            return bxroot_exec_hook_execveat(dfd, ep, (char *const *)a2,
                                             (char *const *)a3, (int)a4);
        } else {
            char tr[PATH_MAX * 2];
            if (bxroot_translate_path(ep, tr, sizeof(tr)) > 0)
                return bxroot_exec_hook_execveat(dfd, ep, (char *const *)a2,
                                                 (char *const *)a3, (int)a4);
        }
    }

    pmask = path_arg_mask(number);
    if (pmask != 0) {
        /*
         * ============================================================
         * 逐个处理被标记为路径的寄存器
         * ============================================================
         *
         * 【为什么是循环而不是把 a1 / a3 写死】
         * 掩码是"哪些参数是路径"的**唯一**表述处，翻译逻辑只写一份。
         * 将来再遇到多路径调用，只需改表一行，不必在翻译分支里
         * 再补一条 if —— 而"补 if"正是 newpath 长久漏翻的成因：
         * 当初只有一个 `pidx == 0 ? a0 : a1` 的三目表达式，
         * a3 根本没有位置可写。
         *
         * 【顺序】i 从小到大（对 renameat 即 a1 先于 a3），与客户
         * 传参顺序一致。两条路径各自独立取缓冲槽位，互不覆盖。
         */
        for (i = 0; i < 6; i++) {
            const char *pth;

            if (!(pmask & (1u << i)))
                continue;

            /*
             * ★ dirfd 永远不在掩码里 ★
             * 掩码只由 path_arg_mask() 产生，而该表对每个带 dirfd 的
             * 调用都只标路径位（a1/a2/a3），绝不标 a0/a2 里的 dirfd。
             * 这是历史事故（symlinkat 把 AT_FDCWD=-100 当指针）的防线：
             * 一旦有人往掩码里加了 dirfd 位，这里就会解引用 -100。
             */
            pth = (const char *)(uintptr_t)*args[i];

            /*
             * ============================================================
             * ★ NULL 路径：直接回 EFAULT，不交给翻译层 ★
             * ============================================================
             *
             * 【为什么必须在这里判，而不是靠下面的 looks_like_guest_abs_path】
             * 那个函数对 NULL 返回 0（"不是 guest 绝对路径"），于是控制流
             * 会**跳过翻译、把 NULL 原样发给内核**。绝大多数情况下这没错
             * —— 实测内核对这些调用的 NULL 路径统一返回 EFAULT：
             *
             *     renameat (AT_FDCWD, NULL, AT_FDCWD, p)  → EFAULT
             *     renameat (AT_FDCWD, p, AT_FDCWD, NULL)  → EFAULT
             *     renameat2(同上两种)                     → EFAULT
             *     linkat   (同上两种)                     → EFAULT
             *     symlinkat("tgt", AT_FDCWD, NULL)        → EFAULT
             *
             * 但仍然显式判一次，理由有二：
             *
             * ① **不要把正确性寄托在"下面那个函数恰好返回 0"上。**
             *    这是隐式契约：将来若有人把 looks_like_guest_abs_path
             *    改成对 NULL 返回 1（例如"NULL 当空路径处理"这种看起来很
             *    合理的改动），翻译层就会去读 NULL → SIGSEGV。
             *    显式判空把这条依赖变成**代码里看得见**的事实。
             *
             * ② 语义精确。EFAULT 是内核给 NULL 路径的**规范答复**，
             *    我们提前给出同一个 errno，客户观察到的行为完全一致；
             *    而"不翻译直接透传"在**两个路径参数**的新形态下还有个
             *    副作用：若 a1 是 NULL 而 a3 是有效 guest 路径，
             *    透传会让 a3 不被翻译，客户拿到 ENOENT 而不是 EFAULT ——
             *    错误码就与原生行为**不一致**了。显式判空后，
             *    errno 与原生逐位一致。
             *
             * 【为什么返回 -1 而不是继续处理另一个路径】
             * 内核先解 oldpath，oldpath 为 NULL 时立即 EFAULT，
             * 第二个路径根本不看（已实测）。提前返回复刻这一顺序，
             * 也避免为一个注定失败的调用做无用的翻译。
             *
             * 注：这里**不**设置 errno 后继续 —— 直接 return -1。
             * 与 raw_syscall6 的约定一致（返回 -1、errno 已设）。
             */
            if (*args[i] == 0) {
                if (g_trace)
                    log_num("[bxroot] syscall_guard: a", i, " 路径为 NULL -> EFAULT\n");
                errno = EFAULT;
                return -1;
            }

        /*
         * ============================================================
         * 重入守卫（防御性）
         * ============================================================
         *
         * `translate_path` 内部用 `snprintf` 拼路径。虽然实测 glibc 的
         * 格式化不会回头调 stat 系系统调用，但这条链**理论上**可以
         * 闭合：任何一次内部 stat 都会重新进入本函数。
         *
         * 加这道守卫的成本是一个 thread_local 读写，收益是把
         * "无限递归到栈溢出"这个**不可调试**的故障模式彻底排除。
         *
         * 【一个必须记录的方法论教训】
         * 我最初的诊断代码是这样写的：
         *
         *     static _Thread_local int d291;
         *     if (number == 291) { d291++; printf("depth=%d", d291); }
         *
         * 它输出了 depth=1,2,3,...,400 —— 我据此判定"无限递归"。
         * **但那个结论是错的**：`d291` 只增不减，所以顺序调用也会
         * 让它单调递增。真正区分"嵌套"与"顺序"要在**函数返回前递减**。
         *
         * 实测（libuv 连续探测数百个 node_modules 子目录）是**顺序**调用，
         * 不是嵌套。这道守卫因此**没有**解决当初的段错误 —— 保留它
         * 是因为它防的是另一件事（理论上的递归），而且成本可忽略。
         *
         * 【为什么必须是 thread_local（历史说明，当前实现已改池化）】
         * `syscall` 会被多线程并发调用。用**全局**标志的话：
         * A 线程正在翻译时，B 线程的翻译会被误判为重入而跳过 ——
         * 表现为"随机某些路径不翻译"，比崩溃更难排查。
         *
         * 【为什么不用 pthread_key】
         * 这是 LD_PRELOAD 层，构造函数极早期就可能被调用，
         * 那时 pthread_key_create 未必可用。`_Thread_local` 由
         * TLS 直接支撑，无此问题。
         *
         * 注：下面这段"重入守卫"的**叙述**保留（它是判据的由来），
         * 但目标缓冲最终没有采用 TLS —— 见紧接着的缓冲选型说明。
         */
        /*
         * ============================================================
         * ★★ 目标缓冲：**不用 _Thread_local、不用 malloc** ★★
         * ============================================================
         *
         * 这里踩过一个非常隐蔽的坑，值得完整记录。
         *
         * 【症状】`dsh web --help` 段错误，崩溃在 glibc 的 `strlen`：
         *     x0 = 0xffffffffffffffff   （即 strlen((char*)-1)）
         * 而 `dsh --help` / `--version` 完全正常。
         *
         * 【判决实验】同一份源码，只改"把翻译结果放哪"：
         *     静态 _Thread_local 缓冲  → 崩溃（2/2 复现）
         *     堆上 malloc 的拷贝       → 正常（3/3 复现）
         * 两者唯一差别就是**缓冲的位置**。
         *
         * 【根因】bxroot 运行在 proroot 的**自研 ELF 加载器**之下
         * （`libproroot-linker.so`，不是 glibc 的 ld.so）。那个加载器
         * 对 TLS 的支持不完整 —— 它的 rodata 里明确带着这条字符串：
         *
         *     tls: runtime static TLS surplus exhausted
         *
         * 也就是说：动态加载的库里，`_Thread_local` 的存储可能**没有
         * 被正确分配**。对它的读写会落到错误的地址，破坏相邻数据
         * （包括 node 自己的指针），最终表现为在 `strlen` 里读到 -1。
         *
         * 这解释了为什么症状如此"挑剔"：
         *   - `--version` 不走多少 statx，碰不到这个缓冲；
         *   - `web` profile 的模块解析要连续探测数百个目录，
         *     每次都写这个坏掉的 TLS 缓冲，很快踩坏关键数据。
         *
         * 【修法】改用**普通静态缓冲池 + 轮转索引**：
         *   - 不依赖 TLS（绕开加载器的缺陷）
         *   - 不 malloc（不会泄漏，也不会在信号处理器里死锁）
         *   - 轮转多个槽位：即使某个调用方短暂持有上一次的指针，
         *     也要过 N 次调用才会被覆写，实践中足够
         *
         * 代价：32 KB 静态内存（8 × 4 KB），每线程共享同一池。
         * 极端并发下仍可能互相覆写 —— 但那是**旧的**风险（原实现的
         * 全局静态缓冲也有），而 TLS 方案的风险是**内存被写坏**，
         * 严重得多。
         */
        /*
         * ★ 相对路径先绝对化，**再**过 guest 门 ★
         *
         * 【缺陷（实测，2026-09-20，第十五轮验收 /tmp/relprobe）】
         * 门 `looks_like_guest_abs_path()` 只认 `p[0]=='/'`。把绝对化
         * 放在**门内**的话，相对路径根本进不来 —— `statx(AT_FDCWD,
         * "absleaf")` 直接原样透传，`absleaf -> /etc/hosts` 按真实根
         * 展开读外层 56 字节（实测 REL 3 条全 FAIL，ABS 全 PASS）。
         *
         * 【为什么 cwd 可靠】chdir 钩子（preload.c）已把工作目录钉在
         * 容器内，getcwd 钩子做反向翻译 —— absolutize 拿到的 cwd 已是
         * 客户视角路径，translate_path 能正确处理它。
         *
         * 【缓冲】absb 必须在门**外**声明（这里就声明了）；
         * 绝不能把输入与输出共用一块缓冲（历史回归见门内注释）。
         */
        {
            char absb[8192];
            const char *src = pth;

            /*
             * ★ 只有"相对于 cwd"的相对路径才能按 cwd 绝对化（审计 SG-1）★
             * *at 族的路径参数前一位是 dirfd（symlinkat 的 a2 前是 a1，
             * renameat/linkat 的 a3 前是 a2，规律一致）；inotify_add_watch(27)
             * 的 a0 是 inotify fd 而非 dirfd，路径确实相对 cwd。
             *   - 真 dirfd + 相对路径：应相对 dirfd 解析，按 cwd 拼会作用到
             *     错误文件（unlinkat 删错）；
             *   - 空串（AT_EMPTY_PATH，作用于 fd 本身）：拼成 cwd 会把
             *     statx(fd,"",AT_EMPTY_PATH) 变成 stat(cwd)。
             * 这两种都保持原样交给内核。
             */
            int dfd_ = SG_AT_FDCWD;
            {
                /* 配对 dirfd 位置按调用号查表（见 path_arg_dirfd），不推断 */
                int dpos = path_arg_dirfd(number, i);
                if (dpos >= 0)
                    dfd_ = (int)*args[dpos];
            }

            if (pth[0] == '\0' || pth[0] == '/') {
                /* 空串作用于 fd 本身；绝对路径与 dirfd 无关 */
            } else if (dfd_ == SG_AT_FDCWD) {
                if (bxroot_absolutize != NULL &&
                    bxroot_absolutize(pth, absb, sizeof(absb)) > 0)
                    src = absb;
            } else if (bxroot_absolutize_at != NULL) {
                int ar = bxroot_absolutize_at(dfd_, pth, absb, sizeof(absb));
                if (ar > 0) {
                    /* 真 dirfd：按 dirfd 的客户视角路径拼，翻译层再夹紧 `..` */
                    src = absb;
                } else if (ar < 0) {
                    /*
                     * dirfd 无效 / 非目录 / 过长：调用必须以该错误失败。
                     * 退回原样透传会让内核按宿主视角解析（PR #1 审核 P1）。
                     */
                    errno = -ar;
                    return -1;
                }
            }

        if (looks_like_guest_abs_path(src)) {
            /*
             * 环形池：**每个线程一个分片**，只在本线程分片内前进，到末尾
             * 回绕（分片 = 16 槽 × SG_SLOT_SIZE，见 sg_slot_alloc 段落）。
             * 每次调用消耗 2 个号（tbuf/rbuf），所以同一块缓冲仍要过 8 次
             * 调用才回到原处 —— 与旧全局池的复用节奏同量级，但**不再被
             * 别的线程吃掉**，这才是"内核读到别人路径"的根因。
             *
             * 为什么不是小池（8 × 4KB）：实测表明**调用方会在内核返回后
             * 继续持有该指针**。判决实验（三种策略，其他条件完全相同）：
             *
             *     静态 8 槽轮转池   → 段错误
             *     堆 + 只分配一次   → 段错误
             *     堆 + 每次分配     → 正常
             *
             * 唯一变量是"缓冲是否被复用"。所以覆写周期必须足够长 ——
             * 64 KB 意味着要经过 16 次以上调用才会回到同一块，
             * 而 libuv 持有路径指针的时间远短于此。
             *
             * 为什么不用"每次 malloc"（实测可行）：**会泄漏**。
             * libuv 探测模块时连续调用数百次 statx，每次 4 KB 就是
             * 数 MB；长跑必然 OOM。环形池是零泄漏的等价方案。
             *
             * 为什么不用 _Thread_local：本机加载器是自研的，TLS 支持
             * 不完整（rodata 里有 "tls: runtime static TLS surplus
             * exhausted"），用它反而会写坏相邻数据。
             */
            /* 池与宏已提升到函数作用域（见函数头部的说明）。 */
            /*
             * ★ 槽位索引用**原子取号**，不是"读-改-写"。
             *
             * 【为什么必须有这一步】
             * `syscall()` 会被多线程并发调用 —— 而 node/libuv 正是多线程的，
             * 模块探测时数个线程同时发 statx。先前写成：
             *
             *     if (sg_pool_off + need > SG_POOL_SIZE) sg_pool_off = 0;
             *     tbuf = sg_pool + sg_pool_off;
             *     sg_pool_off += need;          ← 非原子读-改-写
             *
             * 两个线程可能读到同一个 off，拿到**同一个缓冲**：
             * 一方正在写路径、另一方把它覆盖 —— 内核最终读到一个
             * 半截或完全错乱的路径。这与本项目先前记录过的
             * "复用缓冲会崩"是同一类故障（那次是单线程复用，
             * 这次是并发撞车）。
             *
             * 【为什么用原子而不是锁】
             * 1. 不能加互斥锁：syscall 可能在**信号处理器**上下文被调用
             *    （我们的 SIGSYS 处理器就会），锁会导致自死锁。
             * 2. 不能用 _Thread_local：本机加载器 TLS 不完整（其 rodata 里
             *    有 "tls: runtime static TLS surplus exhausted"），
             *    实测用它会写坏相邻数据。
             * 3. `__atomic_fetch_add` 在 aarch64 上编译成 ldxr/stxr 循环，
             *    无锁、可重入、在信号处理器里安全。
             *
             * 【槽位与轮转】
             * 固定 SG_SLOT_SIZE 槽位（= PATH_MAX*2 = 翻译层路径上限
             * MAX_PATH_LEN，与调用方给的 need 一致）。此前该值是 4096，
             * 小于翻译上限 8192，导致长路径翻译返回 -1 后被**静默跳过**
             * —— 见文件内 SG_SLOT_SIZE 处的修复说明（2026-10-18）。
             * 取号对槽位数取模实现轮转 —— 16 个槽位意味着要过 16 次调用
             * 才回到同一块，而调用方持有路径指针的时间远短于此。
             */

            char *tbuf = sg_slot_alloc(&sg_tid);
            size_t need = SG_SLOT_SIZE;

            int tr;
            /*
             * ★ 相对路径要先按 cwd 绝对化，否则整个翻译被跳过 ★
             *
             * 【缺陷（实测，2026-09-20，第十三轮验收）】
             * `looks_like_guest_abs_path()` 只认 `p[0]=='/'`，而
             * **`AT_FDCWD` + 相对名** 是最常见的形态 —— dash 的
             * `< file` 重定向、工具的裸 syscall 都这么调：
             *
             *     cd /tmp/tarw && ln -s /etc D
             *     cat < D/hosts | wc -c   → 56  ❌（外层 /system/etc/hosts）
             *     cat D/hosts | wc -c     → 0   ✅
             *
             * 【为什么必须在这里修】裸 syscall 不经 libc 符号，
             * libc 那侧的 statx/open 钩子管不到它。
             *
             * 【★ 我曾在这里引入的回归 —— 务必引以为戒 ★】
             * 第一版写成 `bxroot_translate_path(tbuf, tbuf, need)`：
             * 输入与输出**同一个缓冲**。translate_path 是"把 rootfs
             * 前缀前插"，一边读源一边写目标，同缓冲时源被自己的输出
             * 覆盖 → 截断/错乱的路径。症状比原缺陷更糟：
             *     statx(ABS 无链接 /etc/hosts) → 56 或 -1  ❌
             *     statx(ABS 相对目标链接)      → -1        ❌
             * 即**从"读到错误数据"退化成"直接报错"，并波及根本没有
             * 符号链接的路径**。
             *
             * 【正确写法】绝对化已在**门外**完成（src 就是最终源），
             * 这里只做前缀翻译。历史教训仍然有效：输入与输出
             * 绝不复用同一块空间。
             */
            tr = bxroot_translate_path(src, tbuf, need);

            /*
             * ★ 翻译之后还要解析**中间组件**的符号链接 ★
             *
             * 【缺陷（实测，2026-09-20，第九轮验收）】
             * 只加 rootfs 前缀的话，路径里的绝对目标目录链接会被内核
             * 按**真实根**展开 → 跑到外层命名空间：
             *
             *     raw syscall(SYS_statx, …, "<dir>/dlabs/f", …)
             *       宿主 : rc=0
             *       bxroot: rc=-1 ENOENT
             *     真实命中 /usr/lib/ssl/certs/ca-certificates.crt
             *     （/usr/lib/ssl/certs -> /etc/ssl/certs）
             *
             * 只有**裸 syscall** 会踩到；符号钩子各有自己的解析。
             *
             * 解析结果仍放槽位池（与 tr 同款），保持无锁与信号安全。
             */
            if (tr > 0) {
                char *rbuf = sg_slot_alloc(&sg_tid);

                if (bxroot_resolve_intermediate_links != NULL &&
                    bxroot_resolve_intermediate_links(tbuf, rbuf,
                                                      SG_SLOT_SIZE) > 0)
                    memcpy(tbuf, rbuf, strlen(rbuf) + 1);
            }

            /*
             * ★ 末端组件的符号链接：statx(291) / newfstatat(79) 且
             *   **flags==0**（跟随叶子）时必须解析到底 ★
             *
             * 【缺陷（实测，2026-09-20，第十五轮验收 /tmp/relprobe）】
             * 上面那步只解析**中间组件**，叶子留给内核。内核跟随
             * `absleaf -> /etc/hosts` 时，绝对目标按**真实根**展开：
             *
             *     libc stat()   （stat_pre_resolve 解析到底）→ 0 字节 ✅
             *     裸 statx()                              → 56 字节 ❌
             *
             * 同一路径两条入口 size 不同 —— AGREE 断言失败，Ubuntu
             * 24.04 coreutils（stat/ls/wc 全走 statx）全部读到外层。
             *
             * 【为什么只在 flags==0 时做】
             * AT_SYMLINK_NOFOLLOW 位存在时客户明确要看叶子本身，
             * 内核自会处理 —— 我们展开反而是语义改写。flags 的位置
             * 两个调用**不同**：statx(dfd, path, flags, mask, buf)
             * 在 a2，newfstatat(dfd, path, buf, flags) 在 a3 ——
             * 不能写成统一的 i+1（那对 newfstatat 是 buf 指针，
             * 恰好常为 0，会误判成"跟随叶子"）。
             *
             * 解析到底复用 resolve_symlink_full（含 ELOOP 环检测），
             * 与 libc 钩子同一条链，保证两入口最终路径一致。
             *
             * ★★ 顺序约束：叶子解析必须在 svc **之前**（在这里就地
             *    执行），同时把**解析前**的路径留给 l2s 结果补丁 ★★
             *
             * 【同一处代码被两次实测逼着改 —— 完整记录】
             *
             * 第一版（/tmp/hl4c 判决）：叶子解析放在这里就地改 tbuf。
             * 结果 l2s 的结果补丁（raw_syscall6 之后）的
             * probe_fake_link() 拿到的是**已展开的数据文件路径**，
             * lstat 不再是 S_IFLNK → probe 失败 → stx_nlink 停在 1
             * （libc stat=2、裸 statx=1 自相矛盾）。
             *
             * 第二版（/tmp/hlx 判决）：为保住 l2s probe，把叶子解析
             * 挪到 svc **之后**改 args[i]。结果普通符号链接
             * （absleaf -> /etc/hosts）的内核结果在 svc 时已写成
             * 外层 56 字节，事后改 args 对**本次调用**毫无意义 ——
             * 外层泄漏复现（relprobe 9/11）。
             *
             * 【正解】两个需求分别服务两类路径，都要满足：
             *   a) 普通符号链接：内核必须在 svc 前看到**叶子已展开**
             *      的路径 —— 解析必须在 svc 前；
             *   b) l2s 伪造链接：结果补丁的 probe 需要在 svc 后看到
             *      **原始链接形态** —— 解析前的路径必须留存。
             * 实现：svc 前就地解析并把结果写进**新槽**，args[i] 指向
             * 新槽（满足 a）；tbuf 保留解析前的形态，其指针存入
             * leaf_pre（满足 b），l2s 补丁段改用 leaf_pre 做 probe。
             */
            int need_leaf = 0;
            if (tr > 0 &&
                bxroot_resolve_leaf_links != NULL) {
                /*
                 * 各调用的"要不要展开叶子 / flags 在哪"逐条判定：
                 *   statx(291)      flags=a2，==0 时跟随叶子
                 *   newfstatat(79)  flags=a3（a2 是 buf），==0 时跟随
                 *   openat(56)      flags=a2，O_NOFOLLOW(0x800) 未置
                 *                   时跟随叶子（与 libc openat 语义
                 *                   一致 —— 那边 O_NOFOLLOW 也不展开）
                 * 判据是"客户这次调用会不会让内核跟随叶子"：会，就
                 * 必须由我们在 svc 前展开完，否则绝对目标按真实根
                 * 解析 → 外层泄漏（实测 /tmp/openat_abs 探针，
                 * 第十六轮验收子代理复核发现）。
                 */
                if (number == 291)
                    need_leaf = (*args[2] == 0);
                else if (number == 79)
                    need_leaf = (*args[3] == 0);
                else if (number == 56)
                    /* O_NOFOLLOW 的 ABI 值**按架构不同**！
                     * aarch64（本机）：0100000 = 0x8000（内核实测
                     * ELOOP 判定，/tmp/nfo.c 对照实验）。
                     * asm-generic/fcntl.h 的 00400000 在本平台是另一
                     * 个位 —— 历史教训：第一版写 0x800（O_APPEND，
                     * 错），第二版写 00400000（asm-generic，也错，
                     * v15 验收探针抓到）。两次都是"不核对就写数"。
                     * 本文件刻意不含 <fcntl.h>（单测独立编译），
                     * 所以只能写实测值并钉住证据；换架构必须重测。 */
                    need_leaf = ((*args[2] & 0100000 /*O_NOFOLLOW aarch64*/) == 0)
                                 ? 1    /* 跟随叶子：svc 前展开（a)） */
                                 : -1;  /* NOFOLLOW：不展开叶子，但 l2s
                                           伪造链接要先替换成数据文件
                                           （见 need_leaf < 0 分支）——
                                           l2s 链接对客户是普通文件，
                                           官方 NOFOLLOW 语义是成功；
                                           不替换内核就 ELOOP */
            }

            if (tr > 0) {
                *args[i] = (long)(uintptr_t)tbuf;
                if (g_trace) {
                    log_num("[bxroot] syscall_guard: 翻译 a", i, " ");
                    log_str(pth);
                    log_str(" -> ");
                    log_str(tbuf);
                    log_str("\n");
                }

                /*
                 * ★ 把"a1 已翻译"这一事实带给下面的 l2s 记账（缺陷修复，
                 *   2026-10-18）★
                 *
                 * 记账段读的是局部副本 a1，而这里改的是 *args[1] ——
                 * 不同步。原记账段假定"走到那里 a1 已是宿主路径"，
                 * 只有 tr > 0 成立；tr == 0 时 a1 仍是客户 guest 路径。
                 * 这里在**同一处判据**（tr > 0）上记下事实，记账段据此
                 * 决定用 *args[1] 还是干脆不做（判据只有一个来源）。
                 *
                 * 只对 unlinkat 的 a1 置位：这是记账段唯一的消费方，
                 * 别的调用/槽位置位只会误导。
                 */
                if (number == SCG_NR_unlinkat && i == 1)
                    sg_unlinkat_host = 1;
            }

            if (need_leaf == 1) {
                char *lbuf = sg_slot_alloc(&sg_tid);

                if (bxroot_resolve_leaf_links(tbuf, lbuf, SG_SLOT_SIZE) > 0) {
                    *args[i] = (long)(uintptr_t)lbuf;   /* a) 内核见展开后 */
                    leaf_pre = tbuf;                    /* b) l2s 见原始 */
                }
            } else if (need_leaf == -1) {
                /*
                 * openat + O_NOFOLLOW：官方语义是"l2s 伪造链接对客户是
                 * 普通文件，打开应成功"（cp -a 的 TOCTOU 防护就靠它）。
                 * 不替换路径的话内核看到磁盘上的符号链接 → ELOOP。
                 * 判据在 l2s 层（l2s_rt_resolve_fake_link），这里只
                 * 搬运 —— 与本文件其余 l2s 协作同一模式。用户自己的
                 * 真符号链接不会被命中，保持 ELOOP。
                 */
                if (l2s_rt_resolve_fake_link != NULL) {
                    char *lbuf = sg_slot_alloc(&sg_tid);

                    if (bxroot_l2s_lazy_enable != NULL)
                        (void)bxroot_l2s_lazy_enable(tbuf);
                    if (l2s_rt_resolve_fake_link(tbuf, lbuf, SG_SLOT_SIZE) == 1)
                        *args[i] = (long)(uintptr_t)lbuf;
                }
            }
        }   /* if (looks_like_guest_abs_path(src)) */
        }   /* 相对路径绝对化块结束 */
        }   /* for (i = 0; i < 6; i++) */
    }       /* if (pmask != 0) */

    /* Invalid unlinkat flags must reach the kernel before l2s mutates a name
     * or count. Use translated argument slots, but skip the emulation. */
    if (number == SCG_NR_unlinkat &&
        !bxroot_unlinkat_flags_valid((unsigned int)a2))
        return raw_syscall6(number, *args[0], *args[1], *args[2],
                            *args[3], *args[4], *args[5]);

    /*
     * ================================================================
     * 裸 unlinkat(35) 的 l2s 记账 —— 与 libc 钩子 unlink/unlinkat 同一条
     * 语义（见文件头 SCG_NR_unlinkat 处的实测记录）
     * ================================================================
     *
     * 放在翻译**之后**：中间层与数据文件都在宿主侧，l2s 层只认宿主视角
     * 路径；放在 svc **之前**：这是"接管"而不是"结果补丁"—— 一旦 l2s
     * 认领，内核不再看到这次调用。
     *
     * ★ 缺陷修复（2026-10-18）：记账必须用**宿主路径**，不是 a1 ★
     *
     * 原写法把 "a1 此时已是宿主视角路径" 当成既成事实 —— 它是局部副本
     * （函数开头 va_arg 读出），翻译循环改的是 `*args[1]`，二者并不同步。
     * 翻译层是 `if (tr > 0) *args[i] = tbuf;`，所以：
     *
     *   tr > 0   a1 仍是 **guest** 路径，*args[1] 才是宿主路径；
     *   tr == 0  没有翻译（/proc /sys /dev 特殊路径透传、bind 源、
     *            相对名、已带 rootfs 前缀）—— a1 与 *args[1] **相同**，
     *            都是 guest 路径。
     *
     * `tr > 0 ⇔ a1 != *args[1]` 在两个分支上恒成立，这就是绑定标志
     * `sg_unlinkat_host` 的来源（它在 tr > 0 处置位，判据不复制一份）。
     *
     * 【tr == 0 时原写法的危害】l2s 层的一切 FS 操作都在宿主侧
     * （l2s_rt_unlink → probe_fake_link → g_ops->lstat），拿 guest 路径
     * 去 lstat 会落到**宿主根**下的同名路径：
     *
     *   · 落空 → PASSTHRU → 内核照常发 svc，看的是**翻译后**的路径
     *     （相对名按已翻译的 cwd 落在 rootfs 内；/proc /sys /dev 本来就
     *     透传）→ 删掉的是磁盘上的**符号链接本体**，而不是递减伪造链接
     *     的引用计数 —— `.cnt` 漂移、中间层/数据文件/`.cnt` 永久残留；
     *   · 落到**宿主的另一个同名文件**上 → 不但错误地递减甚至回收
     *     l2s 文件，更糟的是紧接着的 `urc == 0` 分支会**直接 return 0**
     *     把这次调用吃掉：内核 svc 根本不发，客户本该删掉的那个文件
     *     **留在原地**，而 unlinkat 报成功 —— 静默的假成功，比残留更坏。
     *
     * 原注释把第二种情形当成"必然落空"。这不是必然：rootfs 之外的
     * 路径（bind 源、`/sdcard` 类）在宿主与 guest 视角下是同一个位置，
     * 那里 l2s 可能真有文件。
     *
     * 【修法：tr == 0 就不记账，交给内核】本层在 tr == 0 时**拿不到**
     * "内核将要对之操作的那个字符串" —— 它可能是宿主 cwd 的翻译结果，
     * 取决于本次进程的 cwd；凭 guest 串去猜，要么猜错（假成功），要么
     * 引入 cwd 依赖的不可预期行为。与其猜，不如按 libc 钩子的**同一
     * 分歧**处理：preload.c 的 unlink 在 translate_path 返回 0 时同样
     * 不做 l2s 记账（`if (translate_path(...) > 0) p = translated;`
     * 之后直接调 l2s_rt_unlink），两条入口对同一情形必须给同一答案。
     *
     * 残留风险评估：tr == 0 且确实是 l2s 伪造链接只有一条现实路径 ——
     * guest 路径落在 rootfs 之外（bind 源），而 l2s 的产物就在那里。
     * 该场景下 libc 入口同样不记账，客户用 `rm` 删也一样残留；两入口
     * 一致比"裸 svc 比 libc 多记一笔（而且记错）"安全得多。要真正覆盖
     * 它，得让翻译循环把"该发出去的最终路径"暴露给消费方（相对名按
     * cwd 翻译那次的结果），那是另一件事，不在本次缺陷范围。
     *
     * 门控：
     *   flags 带 AT_REMOVEDIR 的是 rmdir 语义，与硬链接无关，不碰；
     *   a1 为 0 时上面的 EFAULT 分支已经返回，这里再判一次是防御；
     *   sg_unlinkat_host 为 0 时不记账（见上，交内核）。
     * 懒启用：纯读进程（从未 link 过）里 l2s 可能尚未启用，而它删的
     * 可能正是别的进程留下的伪造链接 —— 与 O_NOFOLLOW / statx 补丁同款。
     */
    if (number == SCG_NR_unlinkat && a1 != 0 &&
        bxroot_unlinkat_l2s_supported((unsigned int)a2) && l2s_rt_unlink != NULL &&
        sg_unlinkat_host &&
        /* 真 dirfd + 相对名：本层无法还原目录，交给内核（与修前一致） */
        ((int)a0 == SG_AT_FDCWD ||
         ((const char *)(uintptr_t)a1)[0] == '/')) {
        /*
         * 用 *args[1]（翻译后的宿主路径），不用 a1 —— 见上。l2s 只认
         * 宿主视角形态，guest 串 probe 不到乃至误中宿主同名文件。
         */
        const char *up = (const char *)(uintptr_t)*args[1];
        int urc;

        if (bxroot_l2s_lazy_enable != NULL &&
            (l2s_rt_enabled == NULL || !l2s_rt_enabled())) {
            int lazy_rc = bxroot_l2s_lazy_enable(up);
            if (lazy_rc < 0) { errno = -lazy_rc; return -1; }
        }
        urc = l2s_rt_unlink(up);
        if (urc == 0)
            return 0;
        if (urc != L2S_RT_PASSTHRU_SG) {
            errno = -urc;
            return -1;
        }
        /* PASSTHRU：普通文件，照常发 svc */
    }

    if (number == SCG_NR_renameat2 &&
        !bxroot_renameat2_flags_valid((unsigned int)a4))
        return raw_syscall6(number, *args[0], *args[1], *args[2],
                            *args[3], *args[4], *args[5]);
    /* Probe both usable operands after the existing path translation.
     * A relative name under an unresolved real dirfd is not cwd-relative. */
    if ((number == SCG_NR_renameat || number == SCG_NR_renameat2) &&
        bxroot_l2s_lazy_enable != NULL && l2s_rt_enabled != NULL && !l2s_rt_enabled()) {
        const char *source = (const char *)(uintptr_t)a1;
        const char *destination = (const char *)(uintptr_t)a3;
        int lazy_rc = 0;
        if (source != NULL && ((int)a0 == SG_AT_FDCWD || source[0] == '/'))
            lazy_rc = bxroot_l2s_lazy_enable(source);
        if (lazy_rc >= 0 && destination != NULL &&
            ((int)a2 == SG_AT_FDCWD || destination[0] == '/'))
            lazy_rc = bxroot_l2s_lazy_enable(destination);
        if (lazy_rc < 0) { errno = -lazy_rc; return -1; }
    }
    /* WHITEOUT changes the source entry into a marker; no matching refcount
     * transition exists yet. Refuse only while l2s is active. */
    if (number == SCG_NR_renameat2 &&
        bxroot_renameat2_l2s_whiteout_unsupported((unsigned int)a4)) {
        if (l2s_rt_enabled != NULL && l2s_rt_enabled()) {
            errno = EOPNOTSUPP;
            return -1;
        }
    }

    /*
     * 裸 renameat(38) / renameat2(276) **覆盖**伪造链接：与 libc 的
     * rename/renameat/renameat2 钩子同一条记账（prepare 在 svc 前，
     * commit 在 svc 成功后）。只有 plain flags=0 语义支持覆盖记账；
     * 其它有效 flags 交给内核，不允许伪造 PREPARE_NOOP 成功。
     */
    {
        char rmid[SG_SLOT_SIZE], rfin[SG_SLOT_SIZE];
        int rpre = 0;
        long ret2;

        if ((number == SCG_NR_renameat || number == SCG_NR_renameat2) &&
            a1 != 0 && a3 != 0 &&
            l2s_rt_rename_replace_prepare != NULL &&
            l2s_rt_rename_replace_commit != NULL &&
            (number == SCG_NR_renameat ||
             bxroot_renameat2_l2s_replace_supported((unsigned int)a4)) &&
            ((int)a0 == SG_AT_FDCWD || ((const char *)(uintptr_t)a1)[0] == '/') &&
            ((int)a2 == SG_AT_FDCWD || ((const char *)(uintptr_t)a3)[0] == '/')) {
            const char *ro = (const char *)(uintptr_t)a1;
            const char *rn = (const char *)(uintptr_t)a3;

            rpre = l2s_rt_rename_replace_prepare(ro, rn, rmid, sizeof(rmid),
                                                 rfin, sizeof(rfin));
            if (rpre == 2)
                return 0;
        }
        if (rpre == 1) {
            ret2 = raw_syscall6(number, a0, a1, a2, a3, a4, a5);
            if (ret2 == 0)
                (void)l2s_rt_rename_replace_commit(rmid, rfin);
            return ret2;
        }
    }

    {
        /*
         * ================================================================
         * SIGSYS 防屏蔽 —— 裸 syscall 路径上缺失的那一半
         * ================================================================
         *
         * 【问题】sigsys.c 只在 **4 个 libc 符号**上剔除 SIGSYS：
         *     sigprocmask / pthread_sigmask / signal / sigaction
         * 而绕过 libc 直接发裸系统调用的程序（Go 运行时风格代码、部分
         * Rust/静态链接程序）走的是
         *     syscall(SYS_rt_sigprocmask=135, SIG_BLOCK, &set, 8)
         * 这条路没有任何剔除。一旦 SIGSYS 被屏蔽，而某个被宿主 seccomp
         * 过滤器 TRAP 的系统调用发生，内核**直接杀进程**（TRAP + 屏蔽位
         * = 死亡，不投递信号，处理器救不了），现场只有 rc=159。
         *
         * 【为什么必须在本层做】裸 syscall 不经符号 —— 与上面 statx /
         * 下面 getdents64 必须在本文件补是同一个道理。
         *
         * 【为什么在 raw_syscall6 之前】这是**入参**改写，不是结果改写：
         * 必须在 svc 发出前清掉集合里的 SIGSYS 位。方向与下面两个结果
         * 补丁相反，别被"补丁都在 raw_syscall6 之后"的印象带偏。
         *
         * ★ 参数下标极易写错，这里记死 ★
         * rt_sigprocmask 的 ABI 是 (how, set, oldset, sigsetsize)：
         *     a0 = how     （SIG_BLOCK=0 / SIG_UNBLOCK=1 / SIG_SETMASK=2）
         *     a1 = **set**（要屏蔽/设置的集合 —— 就是它要被改写）
         *     a2 = oldset  （出参；客户常传 NULL）
         *     a3 = sigsetsize（内核只接受 sizeof(unsigned long) = 8）
         * 本段代码**第一版把 set 写成了 a2**，于是条件恒假、整段从未执行
         * —— 编译通过、符号导出、行为不变，探针原样报 masked=1（实测）。
         * 裸系统调用没有类型检查，写错下标只会静默不生效。
         *
         * 【a3 门控】sigsetsize 不是 8 时**不动**：那种调用内核自己会回
         * EINVAL，我们不假装理解它的布局（glibc 的 sigset_t 是 128 字节，
         * 客户若真传 128，语义完全由内核裁决，与本层无关）。
         *
         * 【为什么 copy 出去而不是原地改】a1 是客户的指针。原地改会污染
         * 客户的结构体 —— 客户之后读回自己的 set 会看到少了 SIGSYS 位，
         * 而它并没有要求我们改它的数据。改到本地副本、只把**本次调用**
         * 指向副本，客户的无状态视图保持不变（与 sigsys.c 的 sigsys_strip
         * 用调用方栈上 tmp 是同一手法）。
         */
        unsigned long sigtmp;
        long ret;

        if (number == SCG_NR_rt_sigprocmask &&
            sigsys_strip_raw((int)a0, (const void *)(uintptr_t)a1,
                             a3, &sigtmp)) {
            /*
             * 只把**本次调用**指向改写后的副本；客户的 set 结构体不动
             * （原地改会污染客户数据 —— 它之后读回自己的 set 会少一位，
             * 而它并没要求我们改它的数据）。
             */
            a1 = (long)(uintptr_t)&sigtmp;
        }

        ret = raw_syscall6(number, a0, a1, a2, a3, a4, a5);

        /*
         * ============================================================
         * statx 的**结果补丁** —— 裸 syscall 路径上缺失的那一半
         * ============================================================
         *
         * 【问题】libuv（node 的 FS 层）**故意绕开 libc**：
         *
         *     static int uv__fs_statx(int fd, const char* path, ...) {
         *         struct statx statxbuf;
         *         int ret = syscall(SYS_statx, fd, path, flags, mask, &statxbuf);
         *         ...
         *     }
         *
         * 实测证据：node 每次 statSync/lstatSync 都是本函数的
         * `number=291`，而 preload.c 里那个 statx() **符号钩子一次都
         * 没被调用**。node 二进制里 24 条 svc、0 处引用 newfstatat/statx
         * 符号 —— 它只走这条路。
         *
         * 后果：路径翻译那一半（本函数上面的 pmask 分支）**是生效的**，
         * 而结果伪装那一半从未发生。于是 l2s 的硬链接模拟在 node 眼里
         * 等于不存在：st_nlink 停在 1、stx_mode 带 S_IFLNK。
         * pnpm 正是靠 st_nlink 判断 store 里的文件是否已链接，看到 1
         * 就认为没链接，退化成完整复制 —— 这正是 DSHA 被迫使用
         * package-import-method=copy 的根因。
         *
         * 本文件头【问题二】早就记下了"libuv 用 syscall(291) 直接发起"
         * 这件事，但当时只做了翻译、没做伪装。这里补上缺的那一半。
         *
         * 【为什么放在 raw_syscall6 之后】
         * 补丁必须作用于**内核已经写好**的结构体。放在调用前，
         * 内核随后会把真实值覆盖回去，等于白写。
         *
         * 【为什么必须在这里做，而不是"让 libuv 改走 libc"】
         * 客户代码不可改。LD_PRELOAD 层的职责就是在客户选择的路径上
         * 补齐语义，而不是要求客户换路径。
         *
         * 【与 l2s_rt_patch_statx_full 的分工】
         * 本函数只负责"在哪补"（结果缓冲的确切地址 = a4，这是 statx
         * ABI 里 struct statx * 的位置）。"补成什么"全部交给 l2s 层 ——
         * 判据（是不是伪造链接、链长多少、要不要抹 S_IFLNK）只有它有，
         * 这里不复制任何判据。
         *
         * 【门控条件，一条都不能少】
         *   ret == 0   失败时内核没写 buf，改它就是碰运气
         *   number==291 只碰 statx，绝不影响其他系统调用
         *   a4 != 0    客户可能传空指针（statx 会回 EFAULT），
         *              解引用它就是 SIGSEGV
         *   a1 != 0    路径为空指针时 l2s 层无从 probe，直接跳过
         *
         * ★ 参考实现在同一位置做同一件事 ★
         * 实测（同一个裸 statx 探针，同一颗 node 环境）：
         *     官方: mode=0100600 nlink=2 islnk=0   ← 已伪装
         *     bxroot(修前): mode=0120777 nlink=1 islnk=1
         */
        if (ret == 0 && number == SCG_NR_statx && a4 != 0 && a1 != 0 &&
            !bxroot_scg_in_stat_probe &&
            l2s_rt_patch_statx_buf != NULL) {
            /*
             * ★ 懒启用必须在补丁**之前** ★
             *
             * 【缺陷（实测，2026-09-20，第十五轮验收 /tmp/hlu-hlw）】
             * l2s 是**进程级**状态：新进程里若从未 link 过，
             * l2s_rt_enabled()==0，l2s_rt_patch_statx_buf 内部第一行
             * 就 return —— 补丁静默失效，stx_nlink 停在内核值 1。
             * 更隐蔽的是**进程内时序**：同一进程里先调过 libc
             * stat/lstat（那些钩子挂了懒启用）的话本补丁就"看起来
             * 正常"—— 探针单测裸 statx 时稳定 nlink=1，混测时又
             * 是 2，极易误判为随机。
             *
             * 实测判决（同进程对照）：
             *     冷裸 statx            → nlink=1 ❌
             *     一次 libc lstat 后    → nlink=2 ✅
             * 差异只有 l2s 是否已启用。
             *
             * preload.c 的 statx 符号钩子早有同款处理（"statx 也要
             * 懒启用"注释），裸 syscall 这条是**最后一个没挂的入口**
             * —— 同一句教训第三次应验：判据是"客户会走哪条路"，
             * 不是"我在哪条路上修过"。
             */
            if (bxroot_l2s_lazy_enable != NULL)
                (void)bxroot_l2s_lazy_enable((leaf_pre != NULL) ? leaf_pre
                                             : (const char *)(uintptr_t)a1);
            /*
             * ★ 用 `_buf` 版本（传整个结构体指针）★
             *
             * 早前这里调的是三指针版本（nlink/mask/mode），后来发现那
             * 三个字段**不够**：stx_size / stx_ino / stx_blocks 同样必须
             * 回填 —— 否则 `stat` 命令（走 statx）看到的是符号链接的
             * size，`tar` 因而按符号链接归档、`cp -a` 报 ELOOP。
             *
             * 现在把 `a4`（客户传的 struct statx *）整个交给 l2s 层，
             * 由它按 offsetof 实测的偏移访问各字段。
             * 好处是**字段布局知识只存在于一处** —— 这里不再重复硬编码偏移，
             * 也不会出现"调用方与实现方对同一布局有两套理解"的漂移
             * （本项目在 statx 的 stx_mode 宽度上刚踩过一次）。
             */
            /*
             * ★ probe 路径：优先用"叶子解析前"的形态 ★
             *
             * probe_fake_link() 需要看到 a 在磁盘上是**符号链接**
             * （S_IFLNK）才能识别伪造链接。上面 svc 前的叶子解析已把
             * args[1] 指到展开后的数据文件 —— 用它 probe 必然失败
             * （实测 /tmp/hl4c：nlink 停在 1）。leaf_pre 保存了解析前
             * 的原始形态（"顺序约束"注释里的需求 b）。
             */
            l2s_rt_patch_statx_buf((void *)(uintptr_t)a4,
                                   SCG_STATX_NLINK,
                                   (leaf_pre != NULL) ? leaf_pre
                                       : (const char *)(uintptr_t)a1);

            /*
             * ★ fakeroot 属主伪装 —— 裸 statx 路径上缺失的那一半 ★
             *
             * 必须在 l2s 之后：l2s 会回填 stx_ino/size/blocks（伪造链接
             * 指向数据文件），但**不动 uid/gid**（它注释里明说保留属主给
             * fakeroot）；fakeroot 只改 uid/gid/mode 属主，二者互不覆盖，
             * 顺序与 preload.c 的 statx 符号钩子一致（先 fakeroot 后 l2s
             * 也可，因为 l2s 不碰属主 —— 这里放最后，语义等价且清晰）。
             *
             * 【为什么补这里】libc 的 statx 符号钩子（preload.c:7076）会把
             * stx_uid/gid 改成伪造身份，但 node/libuv 的裸 syscall(291)
             * 不经符号钩子，于是属主停在内核真值（实测 10665 = Android
             * app uid），与 libc 入口自相矛盾。判据全在 fakeroot 层。
             */
            if (bxroot_fakeroot_patch_statx_buf != NULL)
                bxroot_fakeroot_patch_statx_buf((void *)(uintptr_t)a4);
        }

        /*
         * ============================================================
         * newfstatat(79) 的**结果补丁** —— 裸 syscall 路径上缺失的那一半
         * ============================================================
         *
         * 【与 statx(291) 完全同构，只是结构体是 struct stat、buf 在 a2】
         * node/libuv、静态链接程序也会走 syscall(SYS_newfstatat=79) 直接
         * 发起，不经 libc 的 fstatat 符号钩子。于是两件伪装都没发生：
         *   ① l2s 硬链接：st_nlink 停在内核值 1（伪造链接磁盘上是 symlink）
         *   ② fakeroot 属主：st_uid/st_gid 停在内核真值（实测 10665）
         * preload.c 的 newfstatat 符号钩子（:3840/:3843）两件都做了，
         * 裸 79 这条是最后一个没补的入口 —— 与 statx 同一句教训。
         *
         * 【buf 在 a2，flags 在 a3】newfstatat(dfd, path, buf, flags)。
         * 这与 statx(dfd, path, flags, mask, buf) 的 buf=a4 **不同**，
         * 别照抄（本文件"号码表/参数位置"出过两次事故，见 case 260）。
         *
         * 【probe 路径与 statx 同款】flags==0（跟随叶子）时 svc 前已把
         * a1 展开成数据文件路径，probe 需要解析前的原始 symlink 形态，
         * 所以优先用 leaf_pre；NOFOLLOW 时 a1 未被展开，直接用 a1。
         *
         * 【门控，一条不少】
         *   ret == 0   失败时内核没写 buf
         *   number==79 只碰 newfstatat
         *   a2 != 0    buf 空指针（内核回 EFAULT）不可解引用
         *   a1 != 0    路径空指针时 l2s 无从 probe
         *
         * 【l2s 懒启用必须在补丁之前】与 statx 同款：纯读进程里 l2s
         * 可能尚未启用，patch 内部第一行会 return。但注意 flags==0 时
         * a1 已是数据文件（非 symlink），lazy_enable(a1) 认不出 l2s
         * 产物 —— 所以用 leaf_pre（原始 symlink）触发懒启用，与 probe
         * 用同一路径。
         */
        if (ret == 0 && number == 79 && a2 != 0 && a1 != 0 &&
            !bxroot_scg_in_stat_probe) {
            const char *probe_path = (leaf_pre != NULL)
                ? leaf_pre : (const char *)(uintptr_t)a1;

            if (bxroot_l2s_lazy_enable != NULL)
                (void)bxroot_l2s_lazy_enable(probe_path);
            if (l2s_rt_patch_stat_buf != NULL)
                l2s_rt_patch_stat_buf((void *)(uintptr_t)a2, probe_path);
            /* fakeroot 属主：与 statx 同理，放在 l2s 之后（l2s 不碰属主）。 */
            if (bxroot_fakeroot_patch_stat_buf != NULL)
                bxroot_fakeroot_patch_stat_buf((void *)(uintptr_t)a2);
        }


        /*
         * ============================================================
         * getdents64 的**结果补丁** —— 裸 syscall 路径上缺失的那一半
         * ============================================================
         *
         * 【与 statx 完全同构，只是补的是"目录项流"】
         * 上面那条补的是 `statx` 返回的结构体；这条补的是 `getdents64`
         * 写入的结果缓冲。两者的 d_type/mode 必须**一致**，否则客户同时
         * 看到"目录里这是个符号链接"（d_type=DT_LNK）和"lstat 说它是普通
         * 文件"，自相矛盾 —— 上游 #407 + #418（pnpm / Turbopack 报
         * "Invalid symlink"）就是这个矛盾的两种观测形态。
         *
         * 【为什么这里也要接一次】
         * preload.c 里已挂了 readdir / scandir 的钩子，但 node 静态链接的
         * libuv 走的是 `syscall(SYS_getdents64=61, fd, buf, len)`，**不经
         * 任何 libc 符号** —— 与 statx 那条是同一个原因，实测 node 二进制
         * 里 24 条 svc、0 处引用 readdir/readdir64 符号。
         *
         * 【三条门控，一条都不能少】
         *   ret > 0      失败/目录结束时内核没写缓冲（ret<=0），改它就是碰运气
         *   number==61   只碰 getdents64
         *   a1 != 0      客户可能传空 buf（内核回 EFAULT），解引用即 SIGSEGV
         *
         * 【目录路径怎么来】靠 a0（目录 fd）读 /proc/self/fd/<fd>。
         * 读回的是**宿主视角**路径，正是 l2s 判据需要的形态（中间层与
         * 数据文件都在宿主侧，guest 路径永远 probe 不到）。
         * 这里用 raw_syscall6 nr=78（readlinkat）而不是 libc readlink()：
         * 本文件是"裸系统调用路径"，走 libc 会绕回我们自己的钩子。
         */
        if (ret > 0 && number == SCG_NR_getdents64 && a1 != 0 &&
            l2s_rt_patch_dents64 != NULL) {
            char dirbuf[4096];
            char proc[64];
            long rl;

            /*
             * 手工拼 "/proc/self/fd/<a0>"，**不用 snprintf**。
             *
             * 本文件刻意不 include <stdio.h>（见文件头实现要点第 4 条：
             * 诊断输出不走 stdio，构造函数早期不可用）。为这一个常量前缀
             * 引入整个 stdio 不划算，而前缀是编译期固定的，手工拼最直接。
             * 数字部分用十进制逐位生成，避免依赖任何库函数。
             */
            {
                static const char pfx[] = "/proc/self/fd/";
                size_t k;
                long v = (a0 < 0) ? -a0 : a0;
                char digits[24];
                int nd = 0;

                for (k = 0; k < sizeof(pfx) - 1; k++)
                    proc[k] = pfx[k];
                if (a0 < 0)
                    proc[k++] = '-';
                do {
                    digits[nd++] = (char)('0' + (int)(v % 10));
                    v /= 10;
                } while (v > 0 && nd < (int)sizeof(digits));
                while (nd > 0 && k < sizeof(proc) - 1)
                    proc[k++] = digits[--nd];
                proc[k] = '\0';
            }

            rl = raw_syscall6(78 /*readlinkat*/, SCG_AT_FDCWD,
                              (long)(uintptr_t)proc,
                              (long)(uintptr_t)dirbuf,
                              (long)sizeof(dirbuf) - 1, 0, 0);
            if (rl > 0 && rl < (long)sizeof(dirbuf)) {
                dirbuf[rl] = '\0';
                l2s_rt_patch_dents64(dirbuf, (void *)(uintptr_t)a1, ret);
            }
        }

        /*
         * ============================================================
         * 身份伪装在**裸 syscall 路径**上缺失的那一半
         * ============================================================
         *
         * 【问题】fakeroot 只在 libc 符号层伪装身份：
         *
         *     preload.c  uid_t getuid(void) { if (g_config.fakeroot) return 0; ... }
         *
         * 而**绕过 libc 直接发 `syscall(174)` 的程序**（静态链接的
         * Go/Rust、部分 libuv 代码，以及大量"我是不是 root"的自检逻辑）
         * 看到的是**真实 uid**。实测三层探针：
         *
         *     官方 : libc getuid=0   syscall(174)=0        ← 已覆盖
         *     bxroot(修前): libc getuid=0   syscall(174)=10655   ← 未覆盖
         *
         * 【后果不是"少个功能"，而是程序走错分支】
         * 自检"非 root"→ 尝试降权（setgroups 等）→ 撞上 宿主 loader 的
         * seccomp 过滤器。现场表现（docs/裸syscall身份伪造修复.md 记录）：
         *     官方  : chage -l root 正常输出（它自认为已是 root，跳过降权）
         *     bxroot: chage: failed to drop privileges (Function not implemented)
         *
         * 【为什么放在 raw_syscall6 之后】
         * 与上面 statx 那条同一个道理，但方向相反：身份是**返回值**而非
         * 结构体字段。必须等内核把真值写进 x0、本函数拿到 ret 之后再改，
         * 放在调用前等于白改（内核随后会覆盖回去）。
         * 好消息是 raw_syscall6 的 x0 是 `"+r"` 读写操作数且函数 `return x0`，
         * 所以"改写返回值"是本文件**现成可做**的事，不需要动内联汇编。
         *
         * 【与官方机制不同，但外部行为一致 —— 这一点必须写清】
         * 官方反汇编显示它把 syscall(174) 转发到内部特权层（0x8740）。
         * bxroot 没有那一层，用"调用后改写返回值"达到同样的可观测行为。
         * **差异只在真·裸 svc 上**：本函数改不到 `svc #0` 内联汇编
         * （那不经任何 C 代码）。实测官方**也**改不到 —— 用运行时 JIT
         * 生成的 svc 探针测两侧，getuid 都返回 10655 真值。且内核在身份
         * 上是"自己人"（本进程 uid 就是 10655），不存在第三方能伪造它。
         * 所以"裸 svc 不伪造"是与官方**对齐**的，不是缺口。
         *
         * 【门控条件，一条都不能少】
         *   1. bxroot_fakeroot_ids != NULL —— weak 声明，本文件被单独链接
         *      （test_syscall_argpos.c / test_rename_link_argpos.c 不链
         *      preload.c）时为 NULL，必须跳过而不是调用空指针；
         *   2. 它返回非 0 —— 未启用 fakeroot 时**原样透传**，不碰 ret；
         *   3. number 精确落在 174..177 —— 不用范围判断，避免把邻近号
         *      （172 getpid / 178 gettid）卷进来。本项目在这张"号码表"上
         *      有过两次事故（36 把 dirfd 当路径、260 把 wait4 当 linkat），
         *      所以这里刻意逐个列出而不是写 `>= 174 && <= 177`；
         *   4. ret >= 0 —— 失败时（理论上不会，但内核可以回 -EPERM 之类）
         *      必须保留失败语义，不能把错误伪装成成功。
         *
         * 【errno 为什么不用管】
         * raw_syscall6 只在 x0 落在 -4095..-1 时才写 errno。成功路径
         * （我们改写的那条）根本不碰 errno，所以"改写身份"不会污染它。
         *
         * 【覆盖范围与已知缺口】
         * 本轮覆盖 174..177、148/150（getresuid/getresgid）、158（getgroups）。
         * **未覆盖**：
         *   - 降权族（setuid/setgid/setgroups…，见"降权族"一节）。
         * 这些缺口已逐条登记在 docs/裸syscall身份伪造回归.md。
         *
         * ★ 门控为什么分成两层 ★
         *
         * 174..177 是"内核成功 → 改写返回值"，所以要求 `ret >= 0`。
         * 但 148/150 有个**关键差异**：容器内核对"部分 NULL"返回
         * -EFAULT，而官方**返回 0**（实测，见下）。若沿用 `ret >= 0`，
         * 那条路径永远进不来，客户的 `getresuid(&r, NULL, NULL)` 会拿到
         * EFAULT 而官方给 0 —— 行为不一致。
         *
         * 所以 148/150 单独走一个分支，**不看 ret**：
         * 我们自己有完整的伪造值，根本不需要内核的答复；
         * 只要能证明"这次调用合法"，就自己填好并返回 0。
         *
         * ★ 这里**不判** bxroot_fakeroot_ids 是否为 NULL ★
         *
         * 原先的门控是 `if (bxroot_fakeroot_ids != NULL) { switch ... }`，
         * 但那会让**降权族（缺口 C）永远进不来** —— 它是另一组 weak 符号
         * （bxroot_fakeroot_setter），而某些编译方式下（单测只给部分强定义）
         * bxroot_fakeroot_ids 为 NULL 而 bxroot_fakeroot_setter 非 NULL。
         * 门控放到**每个 case 内部**各自判自己的符号，才不会互相连坐。
         */
        {
            unsigned int fuid = 0, fgid = 0;

            switch (number) {
            /*
             * 逐个列出而不是范围判断：号码表是本文件出过两次致命事故的
             * 地方，"精确"比"简短"重要。174..177 在 asm-generic 与
             * aarch64 上一致（本机 gcc 打印 SYS_getuid..SYS_getegid 核对过）。
             */
            case 174:   /* getuid  */
                /*
                 * ★ 这两条仍要求 `ret >= 0` ★
                 * 与 148/150 不同：这里没有"客户缓冲区"要填，纯粹是改写
                 * 内核给的返回值。内核失败时（理论不会，但可以回 -EPERM）
                 * 必须保留失败语义，不能把错误伪装成成功。
                 *
                 * ★ 显式判 NULL ★ 每个 weak 符号各自判（见 148/150 的
                 * 崩溃记录：漏判会跳到地址 0）。
                 */
                if (bxroot_fakeroot_ids == NULL)
                    break;
                if (ret >= 0 && bxroot_fakeroot_ids(&fuid, NULL)) {
                    if (g_trace)
                        log_num("[bxroot] syscall_guard: 伪装 uid ", number, " ");
                    ret = (long)fuid;
                }
                break;
            case 175:   /* geteuid */
                /*
                 * ★ geteuid 必须回 **euid**，不是 ruid ★
                 * 【实测缺陷（RUN_FUZZ_ID.sh 爆破）】原先 174/175 共用
                 * bxroot_fakeroot_ids（只给 ruid），于是 `seteuid(1234)`
                 * 后裸 syscall(175) 仍回 0，而官方回 1234 —— 裸 syscall
                 * 层与 libc geteuid 钩子自相矛盾。改用 res_ids 取真正的 euid。
                 */
                if (bxroot_fakeroot_res_ids == NULL)
                    break;
                {
                    unsigned int feuid = 0;
                    if (ret >= 0 &&
                        bxroot_fakeroot_res_ids(NULL, &feuid, NULL,
                                                NULL, NULL, NULL)) {
                        if (g_trace)
                            log_num("[bxroot] syscall_guard: 伪装 euid ",
                                    number, " ");
                        ret = (long)feuid;
                    }
                }
                break;
            case 176:   /* getgid  */
                if (bxroot_fakeroot_ids == NULL)
                    break;
                if (ret >= 0 && bxroot_fakeroot_ids(NULL, &fgid)) {
                    if (g_trace)
                        log_num("[bxroot] syscall_guard: 伪装 gid ", number, " ");
                    ret = (long)fgid;
                }
                break;
            case 177:   /* getegid */
                /* getegid 必须回 egid，与 175/geteuid 同理。 */
                if (bxroot_fakeroot_res_ids == NULL)
                    break;
                {
                    unsigned int fegid = 0;
                    if (ret >= 0 &&
                        bxroot_fakeroot_res_ids(NULL, NULL, NULL,
                                                NULL, &fegid, NULL)) {
                        if (g_trace)
                            log_num("[bxroot] syscall_guard: 伪装 egid ",
                                    number, " ");
                        ret = (long)fegid;
                    }
                }
                break;

            /*
             * ========================================================
             * 缺口 B：getresuid / getresgid（一次写三个字段）
             * ========================================================
             *
             * 【语义（实测，三侧对照见 docs/身份查询与降权族-原始数据.md）】
             *
             *   1. 三个指针**可以任意组合为 NULL** —— 内核只写非 NULL 的。
             *      `getresuid(&r, NULL, NULL)` 是**合法**调用。
             *   2. ★ 容器内核对"部分 NULL"返回 **-EFAULT**（实测 -14），
             *      而**官方返回 0**。这个差异来自外层 proroot 容器对
             *      syscall 的处理，不是内核规范行为（容器外原生返回 0）。
             *      所以本分支**不看 `ret`** —— 我们自己有完整的伪造值，
             *      只要能证明"调用合法"就直接填好并返回 0，与官方对齐。
             *   3. 唯一要保留的失败语义：**三个指针全 NULL** —— 那种调用
             *      没有任何输出位置，原生也是 EFAULT。保留它，避免把
             *      "调用方写错了"伪装成成功。
             *   4. 返回值是 0，失败为负 errno。
             *
             * 【为什么必须逐项判空 + 逐个写回】
             *
             * 客户的三个指针是**客户地址空间**的地址。写之前必须判 NULL；
             * 且**只写 4 字节**（`uid_t` 是 unsigned int），不能写成 8 字节
             * （`long`）—— 那会破坏相邻内存。这是本项目"数宽度写错"的
             * 同类风险（statx 的 stx_mode 是 u16 也踩过）。
             *
             * 【为什么不用 memcpy 一次写三个】
             *
             * 客户传的**不是**一个连续数组，而是三个**独立**指针，
             * 可以指向任意位置（实测 `&r` 与 `&e` 可以相隔很远）。
             * 所以只能逐个解引用写。
             *
             * 【为什么不用 `ret >= 0` 做门控】
             *
             * 那会让"部分 NULL"这条**合法**调用永远进不来（容器内核给
             * -EFAULT），于是客户拿到 EFAULT 而官方给 0 —— 正是我们要
             * 消灭的那类不一致。
             */
            case 148:   /* getresuid */
            case 150:   /* getresgid */
            {
                unsigned int fr = 0, fe = 0, fs = 0;
                int ok;

                /*
                 * ★ 每个 weak 符号都要单独判 NULL ★
                 *
                 * 这是**实测踩到的崩溃**：本文件有三种编译方式，其中
                 * 单测（test_syscall_argpos.c / test_rename_link_argpos.c）
                 * **不链 preload.c**，于是**所有** bxroot_fakeroot_* 都是 NULL。
                 * 而身份单测 test_id_syscall_guard.c 只提供
                 * bxroot_fakeroot_ids 的强定义 —— 另两个仍是 NULL。
                 *
                 * 若只在最外层判 `bxroot_fakeroot_ids != NULL` 就进来，
                 * 这里对 NULL 函数指针的调用会**跳到地址 0**：
                 *     [proroot] SIGSEGV pc=0x0 ... x8=0x94(=148)
                 * 外层那个判据**不能**替代内层的 —— 三个符号是独立解析的。
                 */
                if (bxroot_fakeroot_res_ids == NULL)
                    break;

                /*
                 * 全 NULL → 没有任何输出位置，是调用方的错误。
                 * 原生语义是 EFAULT，保留它（不伪装成成功）。
                 */
                if (a0 == 0 && a1 == 0 && a2 == 0)
                    break;

                if (number == 148)
                    ok = bxroot_fakeroot_res_ids(&fr, &fe, &fs,
                                                 NULL, NULL, NULL);
                else
                    ok = bxroot_fakeroot_res_ids(NULL, NULL, NULL,
                                                 &fr, &fe, &fs);
                if (ok) {
                    /*
                     * 逐个写：指针来自客户，可能是 NULL 表达"不关心这一项"。
                     * 用 volatile 让编译器**不要**把"解引用客户指针"优化掉
                     * （它是可观测副作用），也不要合并多次写。
                     *
                     * ★ 写之前必须探测可写性（缺陷修复，2026-10-18）★
                     *
                     * 原实现只判 NULL。客户若传入不可写地址
                     * （如 syscall(148, (void*)1, 0, 0)），内核对本应
                     * 失败的指针写会返回 -EFAULT，而我们直接解引用会
                     * 让**本进程 SIGSEGV**。现在先探测，任一不可写就整体
                     * 按内核语义失败，绝不崩溃。
                     * 探测函数见文件上部 ptr_writable_or_default()。
                     *
                     * 【★ errno 约定：必须 ret = -1 而不是 -EFAULT ★】
                     * syscall() 是 libc 符号，不是裸入口 —— 出错时**返回
                     * -1 并把错误码放 errno**。直接 ret = -EFAULT 会把
                     * 原始内核值 -14 当返回值抛给客户，而调用方普遍写
                     * `if (syscall(...) < 0) {... perror ...}`，拿到 -14
                     * 也判负、看似无事，但任何比较具体值的代码（如
                     * `== -1`）都会走错分支。
                     * 实测（真机探针 probe_fakeroot_ptr_safety.c）：
                     * 写 -EFAULT 时返回 -14；写 -1 时返回 -1 且
                     * errno=EFAULT —— 与同函数 getgroups 分支一致。
                     */
                    if ((a0 != 0 && !ptr_writable_or_default(
                             (const void *)(uintptr_t)a0, sizeof(unsigned int))) ||
                        (a1 != 0 && !ptr_writable_or_default(
                             (const void *)(uintptr_t)a1, sizeof(unsigned int))) ||
                        (a2 != 0 && !ptr_writable_or_default(
                             (const void *)(uintptr_t)a2, sizeof(unsigned int)))) {
                        errno = EFAULT;
                        ret = -1;
                        break;
                    }
                    if (a0 != 0) *(volatile unsigned int *)(uintptr_t)a0 = fr;
                    if (a1 != 0) *(volatile unsigned int *)(uintptr_t)a1 = fe;
                    if (a2 != 0) *(volatile unsigned int *)(uintptr_t)a2 = fs;
                    /*
                     * ★ 必须自己把 ret 归零并清 errno ★
                     *
                     * 容器内核对"部分 NULL"回了 -EFAULT，ret 此刻是负的；
                     * 我们已经自己填好了所有输出位置，这次调用就是**成功**。
                     * 不清 errno 会留下"函数返回 0 但 errno=EFAULT"的怪异
                     * 状态 —— 严格的程序（或 -D_FORTIFY 的检查）可能据此
                     * 判失败。
                     */
                    ret = 0;
                    errno = 0;
                    if (g_trace)
                        log_num("[bxroot] syscall_guard: 伪装 res-id ", number,
                                " ");
                }
                break;
            }

            /*
             * ========================================================
             * 缺口 B：getgroups（双重返回语义）
             * ========================================================
             *
             * 【内核语义（实测）】
             *
             *   1. `cap == 0`（且 list 可为 NULL）→ 返回**组数**，不写任何数组。
             *      容器内实测 `getgroups(0,NULL)` = 6（真值），
             *      官方 = **1**（伪造出一个 root 主组）。
             *   2. `cap > 0` → 返回组数，并把组写进 list。
             *      实测 `getgroups(1,buf)` 在真实组数为 6 时返回 **-EINVAL**
             *      （**不是**截断！内核要求 cap 足够大，否则报错）。
             *
             * 【为什么不能直接返回伪造组数就完事】
             *
             * 要同时满足两条：
             *   - 查询（cap==0）：返回伪造组数
             *   - 取值（cap>0）：写进伪造组表，且 cap 不足时**回 EINVAL**、
             *     不写任何内容
             * 只做前半会得到"数出来 1 个，取出来还是 6 个"的自相矛盾 ——
             * 正是本项目反复出现的"两层给出不同答案"。
             *
             * 【为什么失败时要保留 ret 而不是强行写成成功】
             *
             * cap 不足时客户拿到 EINVAL 是**正确行为**（内核就这么做），
             * 我们要复刻它，而不是"帮客户成功"。
             */
            case 158:   /* getgroups */
            {
                unsigned int gbuf[64];
                int gcount = 0;

                /* 同 148/150：独立 weak 符号，必须单独判 NULL（见那里的崩溃记录） */
                if (bxroot_fakeroot_groups == NULL)
                    break;

                if (bxroot_fakeroot_groups(NULL, 0, &gcount) && gcount >= 0) {
                    if (a0 == 0) {
                        /* 查询模式：只返回数量 */
                        ret = (long)gcount;
                        errno = 0;      /* 见下方"errno 必须清"的说明 */
                        if (g_trace)
                            log_num("[bxroot] syscall_guard: 伪装 group 数 ",
                                    gcount, " ");
                    } else if ((long)gcount > a0) {
                        /*
                         * 容量不足：内核语义是 EINVAL，且**不写数组**。
                         * 实测容器内核 `getgroups(1,buf)` 在真实组数为 6 时
                         * 返回 -22，所以这里复刻它而不是"帮客户成功"。
                         * ★ 但注意：伪造后的组数是 1，所以正常客户传 cap=1
                         *   就够 —— 只有 cap=0 以外的过小值才触发。★
                         */
                        errno = EINVAL;
                        ret = -1;
                    } else {
                        int filled = 0;
                        /*
                         * ★ 两处修复（2026-10-18）★
                         *
                         * ① 原判据是 `a1 != 0`，但 getgroups 的 ABI 是
                         *    getgroups(int gidsetsize, gid_t *list)：
                         *    a0 = 容量，**a1 = 缓冲指针**。这里判 a1
                         *    是把它当成了"指针非空"的守卫，语义碰巧
                         *    对得上（缓冲确实在 a1），保留但写清；
                         *    真正的隐患在下一条。
                         *
                         * ② `filled == gcount` 这个严格相等要求会让
                         *    **绝大多数情况静默不填充**：伪造组数是 1，
                         *    而 bxroot_fakeroot_groups 回填的 filled 与
                         *    它并不总是相等。此时函数仍返回 gcount
                         *    (=1)，客户于是拿到"成功返回 1 个组，但
                         *    数组里是未初始化数据"——正是本文件反复
                         *    强调要消灭的那类不一致。
                         *    改为：按实际能填多少填多少（min(filled,
                         *    gcount)），并在写入前做可写性探测。
                         */
                        if (bxroot_fakeroot_groups(gbuf, 64, &filled) &&
                            filled > 0 && a1 != 0) {
                            int k;
                            int nfill = (filled < gcount) ? filled : gcount;
                            unsigned int *dst =
                                (unsigned int *)(uintptr_t)a1;

                            if (!ptr_writable_or_default(
                                    (const void *)dst,
                                    (size_t)nfill * sizeof(unsigned int))) {
                                errno = EFAULT;
                                ret = -1;
                                break;
                            }
                            for (k = 0; k < nfill; k++)
                                *(volatile unsigned int *)(dst + k) = gbuf[k];
                        }
                        ret = (long)gcount;
                        /*
                         * ★ errno 必须清 ★
                         *
                         * 内核刚才那次真实 getgroups 很可能**失败**了
                         * （我们在伪造前已经发过一次 syscall），于是
                         * raw_syscall6 写了 errno。我们既然自己给出了
                         * 正确结果，这次调用就是成功的 —— 留着陈旧的
                         * errno 会得到"返回 1 但 errno=EINVAL"的怪异状态。
                         */
                        errno = 0;
                        if (g_trace)
                            log_num("[bxroot] syscall_guard: 伪装 group 表 ",
                                    gcount, " ");
                    }
                }
                break;
            }

            /*
             * ========================================================
             * 缺口 C：降权族（setuid/setgid/setgroups/...）
             * ========================================================
             *
             * 【缺陷】这些号在 bxroot 下统一返回 ENOSYS：
             *
             *     官方 : syscall(144 setgid) = 0  且账本被更新
             *     bxroot: syscall(144) = -38 (ENOSYS，sigsys.c 统一回绝)
             *
             * 现场后果：`chage -l root` 官方 rc=0、bxroot rc=1
             * （`failed to drop privileges`）。
             *
             * 【机制（实测，见 docs/身份查询与降权族-原始数据.md）】
             * 官方这些号**全部被 seccomp TRAP**，但它在 SIGSYS 处理器里
             * 改写 x0 为成功 —— 也就是说它有一套**用户态身份账本**。
             * bxroot 的 sigsys.c 策略是统一回 ENOSYS（那是让 libuv 回退
             * epoll 的**关键契约**，不能动），所以这条路必须在本函数补。
             *
             * 【为什么是"更新账本"而不是"直接返回 0"】
             * 只返回 0 会让程序看到自相矛盾的世界（"降权成功"但回读仍是
             * 原身份）。官方实测是**自洽**的：setgid(999) 后 getgid()=999。
             * 账本在 fakeroot 层早已实现，这里只是把它接到 syscall 层。
             *
             * 【为什么每个号单独列】
             * 号码表是本文件出过两次致命事故的地方（36 把 dirfd 当路径、
             * 260 把 wait4 当 linkat）。而且这里的号**不连续**
             * （143..147、149、151、152、159），范围判断必然卷错。
             *
             * 【`147 setresuid` 为什么也在表里】
             * 先前调查说它"未被 TRAP、不能一刀切"—— 那是说在**官方**的
             * SIGSYS 路径里收不到它（内核在 seccomp 前就查了权限）。
             * 但 bxroot 这里走的是 `syscall()` **符号层**，与 seccomp 无关，
             * 所以它同样应该被模拟（否则 `setresuid` 与 `setuid` 行为不一致）。
             */
            case 143:   /* setregid   (r, e)          */
            case 144:   /* setgid     (gid)           */
            case 145:   /* setreuid   (r, e)          */
            case 146:   /* setuid     (uid)           */
            case 147:   /* setresuid  (r, e, s)       */
            case 149:   /* setresgid  (r, e, s)       */
            case 151:   /* setfsuid   (fsuid)         */
            case 152:   /* setfsgid   (fsgid)         */
            case 159:   /* setgroups  (n, list)       */
            {
                long sret = 0;
                int serr = 0;
                int sop;
                int src;

                /* 独立 weak 符号，单独判 NULL（见 148/150 的崩溃记录） */
                if (bxroot_fakeroot_setter == NULL)
                    break;

                switch (number) {
                /*
                 * ★ 143 = setregid、145 = setreuid（asm-generic/unistd.h）★
                 * 曾写反（143→setreuid、145→setregid），实测后果
                 * （2026-09-25）：syscall(SYS_setregid, 777, 777) 在 bxroot
                 * 下把 **uid** 改成 777/777/777、gid 纹丝不动；官方为
                 * uid 0/0/0、gid 777/777/0。回归钉：RUN_ID_SYSCALL 的
                 * 「143/145 号码表」用例，按 <sys/syscall.h> 的 SYS_ 宏比对。
                 */
                case 143: sop = 4; break;   /* setregid  */
                case 144: sop = 2; break;   /* setgid    */
                case 145: sop = 3; break;   /* setreuid  */
                case 146: sop = 1; break;   /* setuid    */
                case 147: sop = 5; break;   /* setresuid */
                case 149: sop = 6; break;   /* setresgid */
                case 151: sop = 8; break;   /* setfsuid  */
                case 152: sop = 9; break;   /* setfsgid  */
                default:  sop = 7; break;   /* 159 setgroups */
                }

                src = bxroot_fakeroot_setter(sop, (unsigned long)a0,
                                             (unsigned long)a1,
                                             (unsigned long)a2, &sret, &serr);
                if (src == 1) {
                    /*
                     * 已模拟。注意 `setfsuid`/`setfsgid` 的返回值是**旧值**
                     * （man 明确），不是 0 —— fakeroot 层已经处理好，
                     * 这里原样透传即可。
                     */
                    ret = sret;
                    errno = serr;
                    if (g_trace)
                        log_num("[bxroot] syscall_guard: 模拟降权号 ", number,
                                " -> ");
                }
                /* src == 0（未启用）或 -1（未知 op）：不动 ret，原样透传 */
                break;
            }

            default:
                /*
                 * 走到这里说明 number 不是身份调用 —— **不动 ret**。
                 * 保留这个 default 分支是刻意的：将来若有人往上面的
                 * case 列表里加号，编译器不会因为"少一个 default"而
                 * 报错，但这里的显式"什么都不做"让语义一目了然。
                 */
                break;
            }
        }

        return ret;
    }
}
unsigned long bxroot_syscall_guard_blocked(void)
{
    return g_blocked;
}
