/*
 * l2s-runtime.c -- link-to-symlink 硬链接模拟的运行时层
 *
 * 见 l2s-runtime.h 的设计说明。本文件的铁律：**不直接调用任何系统调用**，
 * 一切 FS 操作都走注入的 l2s_rt_ops。
 *
 * 参考实现：上游 参考实现 的 src/extension/link2symlink/link2symlink.c
 *   move_and_symlink_path()  -- 第 484-638 行
 *   decrement_link_count()   -- 第 646-755 行
 *   handle_sysexit_end()     -- 第 758-905 行的 stat 补丁分支
 *
 * SPDX-License-Identifier: MIT
 */
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>

#include "l2s-runtime.h"

/* ------------------------------------------------------------------ */
/* 状态                                                                */
/* ------------------------------------------------------------------ */

static const l2s_rt_ops *g_ops = NULL;
static l2s_config g_cfg;
static volatile int g_enabled = 0;
static int g_hide_symlink = 1;
static l2s_rt_stats g_stats;
/*
 * 前缀必须能装下最长的一种：".proot.l2s." 是 11 个字符，加结尾 NUL 共 12。
 * 早先这里写成 8，会把 USERLAND 前缀截成 ".proot.l" —— 前缀比较就此全错，
 * 而且是静默的。缓冲区尺寸与 L2S_PREFIX_USERLAND 绑定，改前缀时不会漏。
 */
static char g_prefix[sizeof(L2S_PREFIX_USERLAND) > sizeof(L2S_PREFIX)
                     ? sizeof(L2S_PREFIX_USERLAND) : sizeof(L2S_PREFIX)];

/* ------------------------------------------------------------------ */
/* 小工具                                                              */
/* ------------------------------------------------------------------ */

/* 取 basename（不修改入参）。 */
static const char *base_of(const char *path)
{
    const char *slash = strrchr(path, '/');
    return slash == NULL ? path : slash + 1;
}

/*
 * 把 `target` 表示成"相对于 `ref` 所在目录"的路径。
 *
 * 【为什么需要】符号链接的 target 是**相对链接所在目录**解析的。
 * 当 target 与链接**不在同一目录**时，必须给出正确的相对路径，
 * 否则内核会拼错（本文件曾因此产生断链，见
 * docs/缺陷-l2s中间层相对路径断链导致git不可用.md）。
 *
 * 【为什么不用绝对路径】绝对路径会让中间层在 rootfs 迁移、
 * 绑定挂载变化后失效；相对路径天然免疫。
 *
 * 【边界】
 *   - 两者都相对 cwd，且目的端需要回退的分量均为实际目录时，按层级计算；
 *   - 绝对路径、无法验证的目录分量或空间不足时返回 -1，由调用方处理。
 *
 * 返回 0 成功，-1 失败（out 未定义）。
 */
static int l2s_relpath(const char *target, const char *ref,
                       char *out, size_t outsz)
{
    enum { MAX_SEGMENTS = 64 };
    char tdir[L2S_PATH_MAX], rdir[L2S_PATH_MAX];
    const char *tp, *rp;
    const char *tseg[MAX_SEGMENTS], *rseg[MAX_SEGMENTS];
    int tn = 0, rn = 0, i, common;
    size_t used = 0;

    if (target == NULL || ref == NULL || out == NULL || outsz == 0)
        return -1;

    /* 绝对路径无法用相对形式安全表达 → 交调用方处理 */
    if (target[0] == '/' || ref[0] == '/')
        return -1;

    /* 拆出各自的目录部分（不含 basename） */
    {
        const char *sl;
        size_t n;

        sl = strrchr(target, '/');
        if (sl == NULL) {
            tdir[0] = '\0';
        } else {
            n = (size_t)(sl - target);
            if (n >= sizeof(tdir))
                return -1;
            memcpy(tdir, target, n);
            tdir[n] = '\0';
        }

        sl = strrchr(ref, '/');
        if (sl == NULL) {
            rdir[0] = '\0';
        } else {
            n = (size_t)(sl - ref);
            if (n >= sizeof(rdir))
                return -1;
            memcpy(rdir, ref, n);
            rdir[n] = '\0';
        }
    }

    /* 逐段切分。空段与 "." 忽略；".." 保留（语义上要弹栈）。 */
    tp = tdir;
    while (*tp != '\0') {
        const char *e = strchr(tp, '/');
        size_t n = (e != NULL) ? (size_t)(e - tp) : strlen(tp);
        if (n != 0 && !(n == 1 && tp[0] == '.')) {
            if (tn == MAX_SEGMENTS)
                return -1;
            tseg[tn++] = tp;
        }
        if (e == NULL)
            break;
        tp = e + 1;
    }
    rp = rdir;
    while (*rp != '\0') {
        const char *e = strchr(rp, '/');
        size_t n = (e != NULL) ? (size_t)(e - rp) : strlen(rp);
        if (n != 0 && !(n == 1 && rp[0] == '.')) {
            if (rn == MAX_SEGMENTS)
                return -1;
            rseg[rn++] = rp;
        }
        if (e == NULL)
            break;
        rp = e + 1;
    }

    /* 公共前缀长度（按整段比较，需要段长度相同且内容相同） */
    common = 0;
    while (common < tn && common < rn) {
        const char *a = tseg[common], *b = rseg[common];
        const char *ae = strchr(a, '/');
        const char *be = strchr(b, '/');
        size_t al = (ae != NULL) ? (size_t)(ae - a) : strlen(a);
        size_t bl = (be != NULL) ? (size_t)(be - b) : strlen(b);
        if (al != bl || strncmp(a, b, al) != 0)
            break;
        common++;
    }

    /*
     * 每个 ref 剩余段 → 一个 "../"。
     *
     * ★ 写 3 字节就要推进 3 ★ 初版写成 `memcpy(...,"../",3); used += 2;`
     * （把 "../" 当 2 字节），于是下一轮从第 2 个字符 ' .' 开始覆盖，
     * 产出 `..src/.l2s.a0001` 这种少一个斜杠的路径 → 仍然断链。
     * 实测：`cp -al src dst` 后 `dst/a -> ..src/.l2s.a0001`。
     */
    for (i = common; i < rn; i++) {
        char *r = rdir + (rseg[i] - rdir);
        char *end = strchr(r, '/');
        struct stat st;
        int ordinary_dir;

        /* Neither '..' nor a symlink component can be undone by adding
         * one '..' to a path resolved from the destination directory. */
        if (r[0] == '.' && r[1] == '.' && (r[2] == '/' || r[2] == '\0'))
            return -1;
        if (end != NULL)
            *end = '\0';
        ordinary_dir = g_ops->lstat(rdir, &st) == 0 && S_ISDIR(st.st_mode);
        if (end != NULL)
            *end = '/';
        if (!ordinary_dir)
            return -1;
        if (used + 3 >= outsz)
            return -1;
        memcpy(out + used, "../", 3);
        used += 3;
    }
    /* 每个 target 剩余段原样 */
    for (i = common; i < tn; i++) {
        const char *a = tseg[i];
        const char *ae = strchr(a, '/');
        size_t al = (ae != NULL) ? (size_t)(ae - a) : strlen(a);
        if (used + al + 1 >= outsz)
            return -1;
        memcpy(out + used, a, al);
        used += al;
        out[used++] = '/';
    }
    /* target 的 basename */
    {
        const char *b = strrchr(target, '/');
        b = (b != NULL) ? b + 1 : target;
        if (used + strlen(b) + 1 > outsz)
            return -1;
        memcpy(out + used, b, strlen(b) + 1);
    }
    return 0;
}


/*
 * 判断名字是否带 l2s 前缀。
 *
 * 用前缀比较而不是 strstr：USERLAND 布局的名字是 ".proot.l2s.x"，它并不
 * 以 ".l2s." 开头（第 6 个字符起才是 "l2s."），用 strstr 会把两种布局
 * 混为一谈，编解码就会错位。
 */
static int has_prefix(const char *name)
{
    if (g_prefix[0] == '\0')
        return 0;
    return strncmp(name, g_prefix, strlen(g_prefix)) == 0;
}

/*
 * 从 `.cnt` 旁路读出链接数。
 *
 * 返回 0 成功；-ENOENT 表示旁路不存在（即从未建过链）。
 */
/* ------------------------------------------------------------------ */
/* .cnt 读-改-写的互斥（缺陷修复，2026-10-18）                          */
/* ------------------------------------------------------------------ */

/*
 * 【问题】引用计数是"读 .cnt → ±1 → 写回"，而 ops 只提供独立的
 * read_small / write_small 两个回调，中间没有任何互斥。两个线程/进程
 * 各自 link 同一个 mid 时：都读到 2、都写回 3，实际引用已是 4 → 计数
 * 少 1 → 之后 rm 掉足够多个名字会**提前回收仍被引用的 final**（丢数据）。
 *
 * 【为什么用进程内自旋锁而不是 flock】
 *   · l2s-runtime.c 是**刻意保持能独立编译**的单元（单测直接编译它），
 *     不能引入 pthread；
 *   · 真跨进程互斥需要改 ops 接口（把 read+write 合并成一个带锁的
 *     update 回调），改动面大、回归风险高；
 *   · 而实践中绝大多数丢更新发生在**同一进程的多线程**（node worker、
 *     pnpm 并发 link），进程内锁已能覆盖主要场景。
 *
 * 跨进程窗口仍存在（两个 bxroot 进程同时 link），此处如实标注为
 * 已知残留，不做无声掩盖。
 *
 * 用 __atomic 自旋：与 syscall_guard.c 的同款做法，不引入新依赖。
 * 不加超时的理由：临界区只有两个小文件读写，持有时间极短；万一持锁
 * 线程崩了，整个进程也就没了，不存在"别人等它"的问题。
 */
static volatile int g_cnt_lock;

static void cnt_lock(void)
{
    while (__atomic_exchange_n(&g_cnt_lock, 1, __ATOMIC_ACQUIRE))
        ;   /* 短暂自旋；临界区极短 */
}

static void cnt_unlock(void)
{
    __atomic_store_n(&g_cnt_lock, 0, __ATOMIC_RELEASE);
}

/*
 * ★ fork 后复位 cnt_lock（fork 安全修复，2026-10-26）★
 *
 * g_cnt_lock 是**进程内**自旋锁（位于堆/数据段，随 fork 被子进程继承）。
 * 若线程 A 持锁时线程 B 调 fork，子进程里只剩 B，而锁位仍为 1、
 * 永远没人释放 —— B 之后第一次走到 read/write 回退分支就永久自旋。
 *
 * 与 fakeroot / sysvshm 同款处理：**只在子进程回调里复位**。
 * prepare/parent 里清零都是错的：prepare 时父进程其它线程
 * 照常运行，清零会让它们同时进临界区；parent 里清零等于
 * 抢走 A 的锁。只有子进程里"父进程的持锁者已不存在"这个
 * 前提才成立。
 *
 * 它由 preload.c 的 bxroot_preload_fork_child 以 weak 引用调用
 * （与 bxroot_fakeroot_atfork_child / bxroot_sysvshm_fork_child 同一机制）。
 */
void bxroot_l2s_fork_child(void)
{
    __atomic_store_n(&g_cnt_lock, 0, __ATOMIC_RELEASE);
}

static int read_nlink(const char *final_path, unsigned int *out)
{
    char cnt[L2S_PATH_MAX];
    char buf[32];
    size_t len = 0;
    unsigned long v;
    int rc;

    rc = l2s_refcount_path(final_path, cnt, sizeof(cnt));
    if (rc != L2S_OK)
        return -ENAMETOOLONG;

    rc = g_ops->read_small(cnt, buf, sizeof(buf), &len);
    if (rc != 0)
        return rc;

    if (l2s_parse_count(buf, len, &v) != L2S_OK)
        return -EINVAL;
    if (v < 1 || v > L2S_NLINK_MAX)
        return -ERANGE;

    *out = (unsigned int)v;
    return 0;
}

/* 把链接数写进 `.cnt` 旁路。 */
static int write_nlink(const char *final_path, unsigned int n)
{
    char cnt[L2S_PATH_MAX];
    char buf[16];
    size_t len;
    int rc;

    rc = l2s_refcount_path(final_path, cnt, sizeof(cnt));
    if (rc != L2S_OK)
        return -ENAMETOOLONG;

    rc = l2s_format_count(n, buf, sizeof(buf));
    if (rc != L2S_OK)
        return -EINVAL;
    len = strlen(buf);

    return g_ops->write_small(cnt, buf, len);
}

/*
 * ★ 原子的"读-改-写"：优先走注入方的 update_small ★
 * （缺陷修复，2026-10-18：跨进程丢更新）
 *
 * 返回 0 才表示更新成功，*out 为新值；失败返回负 errno。
 *
 * 【为什么保留回退分支】l2s-runtime.c 是能独立编译的单元，单测与既有
 * 注入方可能只实现了 read/write。回退路径用进程内锁覆盖读和写，所以
 * "没有 update_small"不是错误，只是锁的覆盖范围回到线程级。
 *
 * 【delta 的语义】只有 ±1：基于有效的现有计数更新，加一不能超过上限，
 * 减一允许 1 -> 0；调用方必须确认更新成功后才能使用新值。
 */
static int cnt_add(const char *final_path, int delta, unsigned int *out)
{
    char cnt[L2S_PATH_MAX];
    unsigned int v;
    int rc;

    rc = l2s_refcount_path(final_path, cnt, sizeof(cnt));
    if (rc != L2S_OK)
        return -ENAMETOOLONG;

    if (g_ops->update_small != NULL) {
        unsigned int nv = 0;
        rc = g_ops->update_small(cnt, delta, &nv);
        if (rc != 0)
            return rc;
        *out = nv;
        return 0;
    }

    /* ---- 回退：进程内锁 + read/write（修前行为） ---- */
    cnt_lock();
    rc = read_nlink(final_path, &v);
    if (rc == 0) {
        long nv = (long)v + delta;
        if (nv < 0) {
            rc = -ERANGE;
        } else if (nv > (long)L2S_NLINK_MAX) {
            rc = -EMLINK;
        } else {
            if (nv != (long)v)
                rc = write_nlink(final_path, (unsigned int)nv);
            if (rc == 0)
                *out = (unsigned int)nv;
        }
    }
    cnt_unlock();
    return rc;
}

/* ------------------------------------------------------------------ */
/* 生命周期                                                            */
/* ------------------------------------------------------------------ */

int l2s_rt_init(const l2s_rt_ops *ops, const l2s_config *cfg)
{
    if (ops == NULL || ops->lstat == NULL || ops->symlink == NULL ||
        ops->rename == NULL || ops->unlink == NULL || ops->readlink == NULL ||
        ops->read_small == NULL || ops->write_small == NULL)
        return -EINVAL;

    __atomic_store_n(&g_enabled, 0, __ATOMIC_RELEASE);
    g_ops = ops;
    g_cfg = cfg != NULL ? *cfg : (l2s_config)L2S_CONFIG_DEFAULT;

    /*
     * 把前缀物化到本文件自己的缓冲区。
     *
     * 这里有一个曾经踩过的坑：只在前缀为 NULL 时才填充 g_prefix，会让
     * 调用方显式传入前缀时 g_prefix 保持空串，于是
     *     strncmp(name, "", 0) == 0
     * 恒真 —— 任何名字都被当成 l2s 产物，解析全错。所以无论前缀来自
     * 哪里，都必须落到 g_prefix。
     */
    snprintf(g_prefix, sizeof(g_prefix), "%s",
             g_cfg.prefix != NULL ? g_cfg.prefix : L2S_PREFIX);
    g_cfg.prefix = g_prefix;

    /*
     * ================================================================
     * ★ 命名族归一化：本层只写 PROOT 式名字，所以只按 PROOT 式名字读 ★
     * ================================================================
     *
     * 【为什么必须在这里强制，而不是信任 cfg.scheme】
     *
     * 本层的**创建**与**识别**曾经走两套不同的判据，于是可以被配置成
     * 一个必然自坏的状态：
     *
     *   创建（l2s_rt_link -> l2s_make_paths_ex）
     *       只看 cfg.prefix 与 cfg.l2s_dir，**完全不看 scheme**，
     *       永远产出 PROOT 式的 ".l2s.<name>GGGG[.NNNN]"。
     *
     *   识别（probe_fake_link / resolve_final -> l2s_classify）
     *       看 scheme：PROROOT 时**跳过** parse_l2s_name()，
     *       只认 16 位 hex 的元数据树键。
     *
     * 两者一组合，scheme=PROROOT 就得到一个荒谬的结果：本层写出的
     * 中间层，本层自己认不出来。症状**不在创建那一半**（建档不经过
     * 分类器，link() 照样成功、目录里也照样出现 .l2s.* 中间文件），
     * 而在伪装那一半 —— probe_fake_link() 一律返回 0，于是
     *     l2s_rt_patch_stat()  直接 return（st_nlink 停在 1、st_mode 仍是 S_IFLNK）
     *     l2s_rt_rewrite_readlink() 直接 return 0（客户看到中间层名）
     * 客户于是看到"link() 成功，但 stat 说这不是硬链接"这种自相矛盾的
     * 元数据 —— pnpm 会据此判定"没链接上"，退化成整份复制。
     *
     * 【为什么归一化到 PROOT 是无损的，而不是"猜一个能用的值"】
     *
     * l2s_classify() 在 scheme=PROOT 下的分支是：
     *     parse_l2s_name() 失败 -> 落到 parse_proroot_meta_name()
     * 即 **PROOT 分支已经包含 PROROOT 的识别能力**，是严格超集：
     * 元数据树的名字在 PROOT 配置下照样解析得出（见 l2s.c:520-526）。
     * 反过来则不成立。所以强制 PROOT 不丢任何识别能力，只多认出本层
     * 自己写的那一族名字。
     *
     * 【为什么不是"返回错误让调用方改"】
     *
     * 本层根本没有元数据树的**写**能力（全文件不引用 l2s_key16 /
     * l2s_meta_entry / L2S_PROROOT_META_DIR），所以 PROROOT 对本层
     * 而言不是一个"尚未实现、将来会实现"的选项，而是一个**永远无法
     * 自洽**的选项。与其让调用方拿着一个静默失效的配置跑，不如在
     * 入口处把不变量钉死：**本层写什么名字，就按什么名字读**。
     *
     * 【实测证据】同一份代码、同一颗 node、只换这一个字段：
     *     scheme=PROOT   -> nlink=2  isSymbolicLink=false   ← 与官方一致
     *     scheme=PROROOT -> nlink=1  isSymbolicLink=true    ← 缺陷复现
     * 见 docs/l2s-stat伪装修复.md 与 test/test_l2s_scheme_guard.c。
     */
    g_cfg.scheme = L2S_SCHEME_PROOT;

    /*
     * 集中目录布局时，l2s_dir 也可能为 NULL（"中间层放在原文件旁边"），
     * 由 l2s 纯逻辑层处理，这里不需要额外动作。
     */
    __atomic_store_n(&g_enabled, 1, __ATOMIC_RELEASE);
    return 0;
}

int l2s_rt_enabled(void)
{
    return __atomic_load_n(&g_enabled, __ATOMIC_ACQUIRE) && g_ops != NULL;
}

void l2s_rt_shutdown(void)
{
    __atomic_store_n(&g_enabled, 0, __ATOMIC_RELEASE);
    g_ops = NULL;
}

void l2s_rt_set_hide_symlink(int on)
{
    g_hide_symlink = on ? 1 : 0;
}

const l2s_rt_stats *l2s_rt_get_stats(void)
{
    return &g_stats;
}

void l2s_rt_reset_stats(void)
{
    memset(&g_stats, 0, sizeof(g_stats));
}

/* ------------------------------------------------------------------ */
/* 探测：路径是不是伪造链接                                            */
/* ------------------------------------------------------------------ */

/*
 * lstat(path)；不是符号链接或读不到就返回 0（与 l2s 无关）。
 * 是符号链接时读出它的目标，判断目标是不是指向 l2s 中间层。
 * 命中返回 1 并把中间层路径写进 out_mid。
 */
static int probe_fake_link(const char *path, char *out_mid, size_t outsz)
{
    struct stat st;
    char target[L2S_PATH_MAX];
    ssize_t n;

    if (g_ops->lstat(path, &st) != 0)
        return 0;
    if (!S_ISLNK(st.st_mode))
        return 0;

    n = g_ops->readlink(path, target, sizeof(target) - 1);
    /* A full readlink buffer may be a truncated path, never classify it. */
    if (n <= 0 || (size_t)n >= sizeof(target) - 1 ||
        memchr(target, '\0', (size_t)n) != NULL)
        return 0;
    target[n] = '\0';

    /*
     * 客户路径 -> 中间层。中间层的 basename 必须带前缀，否则这是用户
     * 自己建的普通符号链接，与我们无关。
     */
    if (!has_prefix(base_of(target)))
        return 0;

    /* 光看名字不够：还要确认它就是指向本路径的那条链，避免把用户手工
     * 创建的、恰好同名的符号链接当成伪造链接。 */
    if (strlen(target) >= outsz)
        return 0;

    /*
     * ★ 返回**锚定到 path 所在目录**的 mid，而不是裸 basename ★
     *
     * 【缺陷（实测，2026-09-20，第十轮复核用判决性实验钉死）】
     *
     * 内核 readlink() 返回的 target 是**记录在链接里的字符串**；当它是
     * 纯 basename（本层的正常布局）时，下游所有用它拼路径的地方都会
     * **按进程 cwd 解析** —— 而正确基准是**链接所在目录**。
     *
     *     cwd=/tmp/piw,  文件在 sub/
     *       cwd/.l2s.tmpX0001.0002.cnt = 9      ← decoy
     *       sub/.l2s.tmpX0001.0002.cnt = 2      ← 真文件
     *     unlink("sub/tmpX") 后：
     *       cwd/...cnt = 8   ★ l2s 减的是 cwd 里那个 ★
     *       sub/...cnt = 2   （真文件没动）
     *
     * 后果：read_nlink 读不到 → -EINVAL → git 报
     * `unable to unlink '…': Invalid argument`；`.cnt` 计数错乱。
     *
     * 【为什么锚点取 path 的 dirname 而不是 target 的】
     * target 是 basename（没有目录）；而 path 是客户给的完整路径，
     * 它的 dirname 就是链接所在目录 —— 这正是内核解析 target 的基准。
     *
     * 【为什么在这里锚定，而不是在 read_nlink/write_nlink 里】
     * 这两个函数的入参叫 `final_path`，语义就是"可解析的路径"。
     * 在**源头**把它变成可解析的，所有调用点（共 6 处）自动受益，
     * 不需要逐个改签名 —— 少一个改动点就少一次"漏一个入口"的机会。
     */
    /*
     * ★ 只在 target 确实是**相对名**时才锚定 ★
     *
     * 上游的 readlink 钩子会把中间层路径做**反向翻译**（剥 rootfs 前缀），
     * 于是这里可能拿到**已经是绝对路径**的 target。那种情况下再拼一次
     * dirname 就是**双重锚定**：
     *
     *     <rootfs>/tmp/l2sx/ + <rootfs>/tmp/l2sx/.l2s.a0002
     *     = <rootfs>/tmp/l2sx/<rootfs>/tmp/l2sx/.l2s.a0002   ← 不存在
     *
     * 实测症状（加诊断后一眼可见）：
     *     PSDBG mid=<rootfs>/tmp/l2sx//data/data/.../tmp/l2sx/.l2s.a0002
     *     PSDBG resolve_final FAILED
     * 于是 `l2s_rt_patch_stat` 静默 return，**st_nlink/st_mode 的伪装
     * 完全不发生** → lstat 报 islink=1 size=64（符号链接的 size）。
     *
     * 只有首字符为 '/' 才是绝对路径；诸如 '../src/.l2s.*' 仍须锚定。
     */
    if (target[0] != '/') {
        const char *sl = strrchr(path, '/');
        size_t dlen = (sl != NULL) ? (size_t)(sl - path) + 1 : 0;

        if (dlen > 0) {
            /* 相对路径（如 ".git/objects/45/a"）也要锚定，否则下游按 cwd 解析 */
            if (path[0] != '/') {
                char cwd[L2S_PATH_MAX];
                if (getcwd(cwd, sizeof(cwd)) != NULL) {
                    size_t cl = strlen(cwd);
                    if (cl + 1 + dlen + strlen(target) >= outsz)
                        return 0;
                    memcpy(out_mid, cwd, cl);
                    out_mid[cl] = '/';
                    memcpy(out_mid + cl + 1, path, dlen);
                    memcpy(out_mid + cl + 1 + dlen, target,
                           strlen(target) + 1);
                    return 1;
                }
            }
            if (dlen + strlen(target) >= outsz)
                return 0;
            memcpy(out_mid, path, dlen);
            memcpy(out_mid + dlen, target, strlen(target) + 1);
            return 1;
        }
    }

    memcpy(out_mid, target, strlen(target) + 1);
    return 1;
}

/*
 * 由中间层读出数据文件（final）路径。
 */
static int resolve_final(const char *mid, char *out_final, size_t outsz)
{
    char target[L2S_PATH_MAX];
    ssize_t n;
    int saved_errno = errno;

    /* A failing backend that leaves errno untouched must not inherit an
     * error from the earlier destination lookup. */
    errno = 0;
    n = g_ops->readlink(mid, target, sizeof(target) - 1);
    if (n < 0)
        return errno != 0 ? -errno : -EIO;
    errno = saved_errno;
    if (n == 0)
        return -EINVAL;
    if ((size_t)n >= sizeof(target) - 1)
        return -ENAMETOOLONG;
    if (memchr(target, '\0', (size_t)n) != NULL)
        return -EINVAL;
    target[n] = '\0';

    /*
     * 中间层必须指向一个数据文件（带 ".NNNN" 尾巴），指向别处说明链
     * 已经损坏 —— 按 参考实现 的做法静默跳过，反正调用方本来就要删它。
     *
     * ★ 但 target 可能是**纯 basename** ★ 内核按"相对 mid 所在目录"
     * 解析它（这是 symlink 的语义），而 l2s_decode_ex 需要能自证的
     * 形态。历史产物的 target 只有 basename，此处补上 mid 的目录前缀
     * 再解码，避免把"格式能识别但缺上下文"误判成"链已损坏"。
     */
    {
        l2s_info info;
        int rc = l2s_decode_ex(&g_cfg, target, NULL, &info);
        if (rc != L2S_OK || info.kind != L2S_KIND_FINAL) {
            if (target[0] != '/') {
                char joined[L2S_PATH_MAX];
                const char *sl = strrchr(mid, '/');
                size_t dlen = (sl != NULL) ? (size_t)(sl - mid) + 1 : 0;
                if (dlen > 0 && dlen + strlen(target) < sizeof(joined)) {
                    memcpy(joined, mid, dlen);
                    memcpy(joined + dlen, target, strlen(target) + 1);
                    rc = l2s_decode_ex(&g_cfg, joined, NULL, &info);
                    if (rc == L2S_OK && info.kind == L2S_KIND_FINAL) {
                        if (strlen(joined) >= outsz)
                            return -ENAMETOOLONG;
                        memcpy(out_final, joined, strlen(joined) + 1);
                        return 0;
                    }
                }
            }
            return -EINVAL;
        }
    }

    /*
     * ★ 出口统一锚定：把相对名变成"相对 mid 所在目录"的可解析路径 ★
     *
     * 【缺陷】readlink 给的是链接里记录的**字面量**。本层布局下它是纯
     * basename（`.l2s.x0001.0002`），下游 `read_nlink`/`write_nlink`
     * 会拿它拼 `.cnt` 并用**裸 syscall(openat, AT_FDCWD, …)** 打开 ——
     * 于是按**进程 cwd** 解析，而正确基准是**链接所在目录**。
     *
     * 判决性实验（第十轮复核提供）：cwd 放一个同名 decoy，
     * `unlink(sub/tmpX)` 减掉的是 **cwd 里那个** `.cnt`，真文件没动。
     *
     * 【为什么在这里锚定而不是改 read_nlink 签名】调用点共 6 处，
     * 在出口统一锚定，全部受益 —— 少一个改动点就少一次漏入口的机会。
     */
    if (target[0] != '/') {
        const char *sl = strrchr(mid, '/');
        size_t dlen = (sl != NULL) ? (size_t)(sl - mid) + 1 : 0;
        size_t len = strlen(target);
        if (dlen >= outsz || len >= outsz - dlen)
            return -ENAMETOOLONG;
        memcpy(out_final, mid, dlen);
        memcpy(out_final + dlen, target, len + 1);
        return 0;
    }

    if (strlen(target) >= outsz)
        return -ENAMETOOLONG;
    memcpy(out_final, target, strlen(target) + 1);
    return 0;
}

/*
 * 把一个伪造链接的路径解析成它背后的最终数据文件路径。
 *
 * 【为什么需要这个入口（实测缺陷）】
 *
 * 客户从 lstat 得知伪造链接是**普通文件**，于是 coreutils 的 `cp -a`
 * 会用 `open(path, O_RDONLY|O_NOFOLLOW)` 打开它 —— 这是 cp 保护自己
 * 不被 TOCTOU 掉包的标准做法。但内核看到的是**符号链接**，O_NOFOLLOW
 * 直接回 ELOOP：
 *
 *     cp -a a c
 *       → /usr/bin/cp: cannot open '/tmp/x/a' for reading:
 *         Too many levels of symbolic links
 *
 * 参考实现不会：它在系统调用入口就把路径换成了数据文件
 * （link2symlink.c 的 translated_path()），内核根本见不到那条链接。
 *
 * 本层是 LD_PRELOAD 方案，只能在钩子里补：既然客户明确说了"别跟随
 * 符号链接"，而这条路径在我们的模拟里**本来就是普通文件**，那就把它
 * 换成真正的普通文件（数据文件）再交给内核。
 *
 * 【返回约定】
 *   1  = 已解析，out 里是宿主侧的数据文件路径
 *   0  = 该路径不是伪造链接，调用方原样使用
 *  <0  = 出错（调用方按原路径继续，不要因此让客户的调用失败 ——
 *         模拟层不该因为自己的内部状态把客户的操作弄坏）
 *
 * ★ 判据复用 probe_fake_link / resolve_final，不新造第二套规则 ★
 */
int l2s_rt_resolve_fake_link(const char *path, char *out, size_t outsz)
{
    char mid[L2S_PATH_MAX];
    char final[L2S_PATH_MAX];

    if (!l2s_rt_enabled() || path == NULL || out == NULL || outsz == 0)
        return 0;

    if (!probe_fake_link(path, mid, sizeof(mid)))
        return 0;

    if (resolve_final(mid, final, sizeof(final)) != 0)
        return 0;

    if (strlen(final) >= outsz)
        return -ENAMETOOLONG;

    memcpy(out, final, strlen(final) + 1);
    return 1;
}

/* ------------------------------------------------------------------ */
/* link()                                                             */
/* ------------------------------------------------------------------ */

/* Isolate each observation from stale errno and return a negative status. */
static int checked_lstat(const char *path, struct stat *st)
{
    int saved_errno = errno;
    errno = 0;
    int rc = g_ops->lstat(path, st);
    int error = errno;
    errno = saved_errno;
    return rc == 0 ? 0 : (error != 0 ? -error : -EIO);
}

/* Namespace callbacks share the same error contract as lstat. */
static int checked_path_op(int (*op)(const char *, const char *),
                           const char *from, const char *to)
{
    int saved_errno = errno;
    errno = 0;
    int rc = op(from, to);
    int error = errno;
    errno = saved_errno;
    return rc == 0 ? 0 : (error != 0 ? -error : -EIO);
}

static int checked_unlink(const char *path)
{
    int saved_errno = errno;
    errno = 0;
    int rc = g_ops->unlink(path);
    int error = errno;
    errno = saved_errno;
    return rc == 0 ? 0 : (error != 0 ? -error : -EIO);
}

/* lstat 不跟随悬空中间层；只有 ENOENT 才能证明槽位空闲。 */
static int entry_occupied(const char *path)
{
    struct stat st;
    int rc = checked_lstat(path, &st);
    return rc == 0 ? 1 : (rc == -ENOENT ? 0 : rc);
}

/* 旧故障或中途退出可能只留下 final 或 .cnt，不能覆盖它们。先用独占
 * symlink 认领 mid，再复核数据与计数；不依赖一次路径探测来实现互斥。 */
static int claim_generation(const char *oldpath, char *mid, char *final)
{
    char cnt[L2S_PATH_MAX];

    for (unsigned int gen = L2S_GEN_FIRST; gen <= L2S_GEN_LAST; gen++) {
        int rc = l2s_make_paths_ex(&g_cfg, oldpath, gen, 2, NULL, mid, final);
        if (rc != L2S_OK)
            return rc == L2S_ENAMETOOLONG ? -ENAMETOOLONG : -EINVAL;
        if (l2s_refcount_path(final, cnt, sizeof(cnt)) != L2S_OK)
            return -ENAMETOOLONG;
        rc = entry_occupied(mid);
        if (rc == 0)
            rc = entry_occupied(final);
        if (rc == 0)
            rc = entry_occupied(cnt);
        if (rc < 0)
            return rc;
        if (rc > 0)
            continue;
        /* mid 与 final 在同一目录，用 basename 避免搬迁后失效。 */
        rc = checked_path_op(g_ops->symlink, base_of(final), mid);
        if (rc == -EEXIST)
            continue;
        if (rc != 0)
            return rc;
        rc = entry_occupied(final);
        if (rc == 0)
            rc = entry_occupied(cnt);
        if (rc == 0)
            return 0;
        int unlink_rc = checked_unlink(mid);
        if (unlink_rc != 0 && unlink_rc != -ENOENT)
            return unlink_rc;
        if (rc < 0)
            return rc;
    }
    return -ENOSPC;
}

/* 释放尚未发布到客户名字的代号：保持 mid 到计数清理完为止。 */
static void discard_generation(const char *mid, const char *final)
{
    char cnt[L2S_PATH_MAX];

    if (l2s_refcount_path(final, cnt, sizeof(cnt)) != L2S_OK)
        return;
    int rc = checked_unlink(cnt);
    if (rc != 0 && rc != -ENOENT)
        return;
    (void)checked_unlink(mid);
}

/* 仅用于还没有发布任何客户链接的链。归还内容失败时保留内部文件。 */
static void rollback_unpublished_link(const char *oldpath, const char *mid,
                                      const char *final)
{
    /* 不主动覆盖已经重新出现的原名字；路径检查和改名不是一个事务。 */
    if (entry_occupied(oldpath) != 0 || g_ops->rename(final, oldpath) != 0)
        return;
    discard_generation(mid, final);
}

/* A cwd-relative path must never be stored verbatim in a symlink in
 * another directory. If relative construction fails, use a checked absolute
 * form; callers prepare the target before changing data or refcounts. */
static int make_link_target(const char *mid, const char *linkpath,
                            char *out, size_t outsz)
{
    char cwd[L2S_PATH_MAX];
    int n;

    if (mid[0] == '/') {
        n = snprintf(out, outsz, "%s", mid);
    } else if (l2s_relpath(mid, linkpath, out, outsz) == 0) {
        return 0;
    } else {
        if (getcwd(cwd, sizeof(cwd)) == NULL)
            return -errno;
        n = snprintf(out, outsz, "%s/%s", cwd, mid);
    }
    return n >= 0 && (size_t)n < outsz ? 0 : -ENAMETOOLONG;
}

int l2s_rt_link(const char *oldpath, const char *newpath)
{
    char mid[L2S_PATH_MAX];
    char final[L2S_PATH_MAX];
    char new_target[L2S_PATH_MAX];
    struct stat st;
    unsigned int count;
    int rc, is_fake;

    if (!l2s_rt_enabled())
        return L2S_RT_PASSTHRU;
    if (oldpath == NULL || newpath == NULL)
        return -EINVAL;

    /*
     * ★ 客户在搬运**本层的内部文件**时必须透传 ★
     *
     * 【缺陷（实测，2026-09-20，v10 验收的 make test 抓到）】
     * `cp -al src dst` 会对 src 里**每一个文件**做 link()，包括本层
     * 自己的中间层与数据文件：
     *
     *     link("./sub/.l2s.f0001",     "../dst2/./sub/.l2s.f0001")
     *     link("./sub/.l2s.f0001.0002","../dst2/./sub/.l2s.f0001.0002")
     *
     * 这些**不是**客户语义的硬链接 —— 客户（cp）只是想把整个目录树
     * （其中恰好含本层的内部文件）原样复制一份。若按 l2s 语义处理，
     * 会把内部文件再"建档"一次：计数错乱、嵌套链接、
     * `cannot create hard link … .l2s.f0001' to './sub/.l2s.f0001'`。
     *
     * 【判据】oldpath 的 **basename 以 `.l2s.` 开头** ⇒ 它是本层内部
     * 文件，link 它不是客户语义 → 交内核直传（让 cp 拿到它想要的
     * "普通文件之间的硬链接"）。
     *
     * 为什么不判断 newpath：newpath 是 cp 自己造的目标名，同样以
     * `.l2s.` 开头 —— 判任一侧即可，判 oldpath 语义更直接。
     */
    {
        const char *ob = strrchr(oldpath, '/');
        ob = (ob != NULL) ? ob + 1 : oldpath;
        if (strncmp(ob, L2S_PREFIX, strlen(L2S_PREFIX)) == 0)
            return L2S_RT_PASSTHRU;
    }

    /* 目录不能硬链接。 */
    rc = checked_lstat(oldpath, &st);
    if (rc != 0)
        return rc;
    if (S_ISDIR(st.st_mode))
        return -EPERM;

    /* Preserve the usual EEXIST behavior without touching the source.
     * Creation still has to handle EEXIST after this probe. */
    rc = entry_occupied(newpath);
    if (rc != 0)
        return rc > 0 ? -EEXIST : rc;
    is_fake = probe_fake_link(oldpath, mid, sizeof(mid));

    if (!is_fake) {
        /* ---- 首次链接：建档 ---- */
        const char *base = base_of(oldpath);
        char old_target[L2S_PATH_MAX];

        if (!S_ISLNK(st.st_mode) && base[0] == '\0')
            return -EINVAL;

        rc = claim_generation(oldpath, mid, final);
        if (rc != 0)
            return rc;
        rc = make_link_target(mid, oldpath, old_target, sizeof(old_target));
        if (rc == 0)
            rc = make_link_target(mid, newpath, new_target, sizeof(new_target));
        if (rc != 0) {
            /* Only the reservation symlink exists; no data or count yet. */
            (void)g_ops->unlink(mid);
            return rc;
        }
        /* 先初始化计数，再移动源文件。锁失败或写回失败时，原名从未变动。 */
        rc = write_nlink(final, 2);
        if (rc != 0) {
            discard_generation(mid, final);
            return rc;
        }
        /* 拒绝已经观察到的源名字替换；这不是原子的 compare-and-rename。 */
        {
            struct stat current;
            rc = checked_lstat(oldpath, &current);
            if (rc == 0 && (current.st_dev != st.st_dev || current.st_ino != st.st_ino ||
                            (current.st_mode & S_IFMT) != (st.st_mode & S_IFMT)))
                rc = -EAGAIN;
            if (rc == 0)
                rc = checked_path_op(g_ops->rename, oldpath, final);
            if (rc != 0) {
                discard_generation(mid, final);
                return rc;
            }
        }

        /*
         * 客户路径 -> 中间层，此时 oldpath 已经空出来。
         *
         * ★ target 必须**相对 oldpath 所在目录**（不是相对 cwd）★
         *
         * 【缺陷（实测，2026-09-20，第十轮验收）】这里原先直接把 `mid`
         * 当 target。而 `mid` 是从 `oldpath` 派生的**含目录的**路径：
         *
         *     cd /tmp/lf && ln d1/a d1/b
         *       oldpath = d1/a       mid = d1/.l2s.a0001
         *       symlink("d1/.l2s.a0001", "d1/a")
         *       ⇒ 内核按**链接所在目录**（d1/）解析 target
         *       ⇒ d1/a -> d1/d1/.l2s.a0001   ★断链★
         *
         * 症状极具迷惑性：`link()` 返回 rc=0，**新名字 b 能读**，
         * 而**原始名字 a 读不了**（ENOENT）—— 看起来像数据丢失。
         * 只有**不含目录**的相对名（`ln a b`）恰好正确。
         *
         * 【为什么之前漏了】第一环只修了「中间层 -> 数据文件」那一处
         * （`symlink(use, mid)`），这处「客户路径 -> 中间层」是**另一个
         * 调用点**，当时没一并处理。子代理两轮都点出来了。
         *
         * 【修法】用 `l2s_relpath(mid, oldpath, …)`：oldpath 与 mid
         * **恒同目录**（mid 由 oldpath 派生）⇒ 正确结果就是 basename。
         */
        {
            rc = checked_path_op(g_ops->symlink, old_target, oldpath);
            if (rc != 0) {
                rollback_unpublished_link(oldpath, mid, final);
                return rc;
            }
        }

        g_stats.link_first++;
    } else {
        /* ---- 后续链接：只把旁路计数加一 ---- */
        rc = make_link_target(mid, newpath, new_target, sizeof(new_target));
        if (rc != 0)
            return rc;
        rc = resolve_final(mid, final, sizeof(final));
        if (rc != 0)
            return rc;

        /*
         * ★ 加一必须是原子的读-改-写（缺陷修复，2026-10-18）★
         * 走 cnt_add：有 update_small 时由注入方在跨进程锁下完成，
         * 否则回退到进程内锁 + 读 + 写（修前行为）。
         */
        {
            int addrc = cnt_add(final, +1, &count);
            if (addrc != 0)
                return addrc;
        }

        /*
         * 关键：**不动数据文件的名字，也不动中间层**。
         *
         * 原设计把链接数编进文件名（.0002 -> .0003），每次加链长都要
         * rename 数据文件、重建中间层。那恰好命中参考实现 运行时的
         * 一个缓存缺陷 —— 已被 open 过的路径，在目标改名后永久 ENOENT。
         * 详见 agents/_shared/官方运行时缺陷-符号链接改名后失效.md。
         *
         * 改用旁路计数后，数据文件名从建立那天起就不再变化，缺陷无从触发。
         */
        g_stats.link_more++;
    }

    /*
     * 为 newpath 建一条指向同一中间层的符号链接 —— 这就是「硬链接」。
     *
     * ★ target 必须是**相对于 newpath 所在目录**的路径 ★
     *
     * 【缺陷（实测，2026-09-20）】`mid` 是从 `oldpath` 派生的
     * **cwd 相对路径**。当 `newpath` 与 `oldpath` **不同目录**时
     * （`cp -al src dst` 正是如此），直接把 `mid` 当 target 会被
     * 内核按"相对 newpath 所在目录"解析 → 多一层目录 → 断链：
     *
     *     $ cp -al src dst
     *     $ cat dst/a
     *     cat: dst/a: No such file or directory
     *     $ readlink dst/a
     *     src/.l2s.a0001          ← 从 dst/ 解析变成 dst/src/... 不存在
     *
     * 宿主上是真硬链接，看不出问题。
     */
    {
        rc = checked_path_op(g_ops->symlink, new_target, newpath);
        if (rc != 0) {
            unsigned int unused;
            /* 原来的链接已对外可见，其他进程可能已经加链。只退回本次
             * 未发布的新引用；失败时保守保留计数，绝不拆已发布的链。 */
            (void)cnt_add(final, -1, &unused);
            return rc;
        }
    }

    return 0;
}

/* ------------------------------------------------------------------ */
/* unlink()                                                           */
/* ------------------------------------------------------------------ */

/* Keep at least one old entry until the previous cleanup can no longer
 * touch a reused slot. claim_generation() checks all three before reuse. */
static void reap_generation(const char *mid, const char *final)
{
    char cnt[L2S_PATH_MAX];

    int rc = checked_unlink(mid);
    if (rc != 0 && rc != -ENOENT)
        return;
    rc = checked_unlink(final);
    if (rc != 0 && rc != -ENOENT)
        return;
    if (l2s_refcount_path(final, cnt, sizeof(cnt)) == L2S_OK) {
        rc = checked_unlink(cnt);
        if (rc == 0 || rc == -ENOENT)
            g_stats.unlink_free++;
    }
}

int l2s_rt_unlink(const char *path)
{
    char mid[L2S_PATH_MAX];
    char final[L2S_PATH_MAX];
    unsigned int count;
    int rc;

    if (!l2s_rt_enabled())
        return L2S_RT_PASSTHRU;
    if (path == NULL)
        return -EINVAL;

    if (!probe_fake_link(path, mid, sizeof(mid)))
        return L2S_RT_PASSTHRU;

    rc = resolve_final(mid, final, sizeof(final));

    /* 先删除客户要求的名字；失败时该名字可能仍引用数据，不能动计数。 */
    int unlink_rc = checked_unlink(path);
    if (unlink_rc != 0)
        return unlink_rc;
    if (rc != 0) {
        /* 链已损坏：客户路径已删除，没有可回收的已知数据。 */
        g_stats.unlink_free++;
        return 0;
    }

    /* 名字已经删除，即使记账失败也返回成功；不猜计数或回收共享数据。 */
    if (cnt_add(final, -1, &count) != 0)
        return 0;
    if (count > 0) {
        g_stats.unlink_dec++;
        return 0;
    }

    reap_generation(mid, final);
    return 0;
}

/* ------------------------------------------------------------------ */
/* rename()                                                           */
/* ------------------------------------------------------------------ */

/*
 * 改名**故意透传**。
 *
 * 直觉上会想「把中间层与数据文件一起搬走」，但那是错的，而且偏离参考实现。
 * 参考实现 的 translated_path()（link2symlink.c 第 985-996 行）明确把
 * rename/renameat/renameat2 排除在路径翻译之外：
 *
 *     if (sysnum == PR_rename || sysnum == PR_renameat || sysnum == PR_renameat2)
 *             return;
 *
 * 于是内核直接搬走那条**符号链接**。链依然解析：客户路径变了，中间层与
 * 数据文件原地不动，引用关系完好。中间层的名字里虽然还带着旧 basename，
 * 但那只是内部记账用的名字，客户看不见，也不影响解析。
 *
 * 我原先的实现会重建中间层，反而引入两个风险：中途失败留下悬空链接；
 * 以及 nlink 记账挂在中间层上，换名等于换账本。透传没有这些问题。
 *
 * 改名**覆盖**到伪造链接上的情形（内核用新文件替换那条符号链接）曾被
 * 本注释记作"参考实现同样存在、接受的残留"。2026-09-26 实测**不成立**
 * —— 见下面 l2s_rt_rename_replace_prepare/commit：不需要反向扫描，
 * 只需在 rename 前 probe 一次 newpath，成功后对其 final 做 unlink 同款
 * 的递减/回收。
 */
int l2s_rt_rename(const char *oldpath, const char *newpath)
{
    (void)oldpath;
    (void)newpath;
    return L2S_RT_PASSTHRU;
}

/*
 * ★ 改名**覆盖**伪造链接时的记账（上游 #131/#28 清理行为核查，
 *   2026-09-26 实测）★
 *
 * 上面那段注释里"已知且接受的残留"实测**不成立**：官方 runtime 导出
 * link2symlink_pre_rename_replace / link2symlink_pre_rename_move 两个
 * 符号，`ln a b; echo zz > c; mv c b` 之后官方 `stat a` 报 nlink=**1**，
 * 而 bxroot 报 **2**、`.cnt` 仍是 2；随后 `rm a` 只把计数减到 1，
 * 中间层 / 数据文件 / .cnt 三个文件**永久残留**（集中目录或客户目录）。
 * 这正是 #131/#28 抱怨的"l2s 中间文件越积越多"的一条成因。
 *
 * 【为什么拆成 prepare / commit 两步而不是在 l2s_rt_rename 里做】
 * 本层不发系统调用（文件头铁律）；而"内核是否真的覆盖成功"只有调用
 * 方知道（RENAME_NOREPLACE 会 EEXIST，权限不足会 EACCES）。所以：
 *   prepare（svc 前）：判定 newpath 是不是伪造链接，记下它的 mid/final；
 *   commit （svc 成功后）：对那条 final 做与 unlink 相同的递减/回收。
 * 客户路径本身已被内核用新文件顶掉，不必再删。
 *
 * prepare 返回：
 *   0  newpath 不是伪造链接（或未启用）→ 调用方照常 rename，不必 commit
 *   1  是伪造链接，mid/final 已填 → rename 成功后必须 commit
 *   2  old 与 new 是**同一条链**的两个名字 → Linux 对指向同一 inode 的
 *      两个硬链接 rename 的语义是"什么都不做并返回成功"，调用方直接
 *      return 0，不要发 svc（否则内核会把一个名字删掉、计数漂移）
 */
int l2s_rt_rename_replace_prepare(const char *oldpath, const char *newpath,
                                  char *out_mid, size_t midsz,
                                  char *out_final, size_t finalsz)
{
    char omid[L2S_PATH_MAX];

    if (!l2s_rt_enabled() || oldpath == NULL || newpath == NULL ||
        out_mid == NULL || out_final == NULL)
        return 0;
    if (!probe_fake_link(newpath, out_mid, midsz))
        return 0;
    if (resolve_final(out_mid, out_final, finalsz) != 0)
        return 0;                       /* 链已损坏：让内核照常覆盖 */
    if (probe_fake_link(oldpath, omid, sizeof(omid)) &&
        strcmp(omid, out_mid) == 0)
        return 2;
    return 1;
}

int l2s_rt_rename_replace_commit(const char *mid, const char *final)
{
    unsigned int count;

    if (!l2s_rt_enabled() || mid == NULL || final == NULL)
        return 0;
    /*
     * 与 unlink 同一条理由：减一必须是原子的（缺陷修复，2026-10-18）。
     * 若先读后写，两个进程可能都读到 1 而都判定"我是最后一条"。
     */
    {
        int addrc = cnt_add(final, -1, &count);
        if (addrc != 0)
            return -EINVAL;
    }
    if (count > 0) {
        g_stats.unlink_dec++;
        return 0;
    }
    reap_generation(mid, final);
    return 0;
}

/* ------------------------------------------------------------------ */
/* readlink 反转译                                                     */
/* ------------------------------------------------------------------ */

/*
 * 客户 readlink 一个伪造链接时，内核返回中间层路径（客户从没听说过这
 * 个名字）。
 *
 * ================================================================
 * ★ 2026-09-16 语义反转：不再「还原成客户名」，而是报告 EINVAL ★
 * ================================================================
 *
 * 【旧行为及其后果（实测，不是推理）】
 * 旧实现把中间层名解装饰后返回成功，即 `readlink(a)` →
 * "/data/data/.../tmp/x/a" —— 恰好等于客户查询的那个路径，形似自环。
 * 当时的设计理由是「不把内部名泄露给客户」。
 *
 * 但那个返回值与 lstat 的伪装**自相矛盾**：
 *
 *     lstat(a) → st_mode = S_IFREG   （本层刚抹掉 S_IFLNK）
 *     readlink(a) → 成功返回一个路径 （只有符号链接才会成功）
 *
 * 工具据此判定"它是符号链接"，于是：
 *     tar cf  → 按符号链接归档，并把**宿主绝对路径**
 *               （/data/data/com.dsh.client/files/...）写进归档
 *     cp -a   → cannot open '...': Too many levels of symbolic links
 *   （后者是因为 cp 会拿 readlink 的结果自己去解析，形成自环）
 *
 * 【参考实现的实测行为】
 * 它不刻意让 readlink 失败 —— 失败是**结构性**的：官方在系统调用入口
 * 就把伪造链接替换成最终数据文件（link2symlink.c 的 translated_path()），
 * 所以内核看到的已经是普通文件，readlink 自然回 EINVAL。这正是
 * 「mode 与 readlink 自洽」的来源。
 *
 * 【本函数的契约】
 *   命中伪造链接        → 返回 L2S_RT_READLINK_FAKE（调用方转 EINVAL）
 *   不是伪造链接        → 返回 0，调用方原样返回内核结果
 *                          （用户自己的真符号链接走这条，不受影响）
 *
 * ★ 为什么必须由调用方转 EINVAL，而不是这里直接返回 -EINVAL ★
 * 本层不碰 errno（见文件头的设计铁律：不直接做任何系统操作）。而且
 * 0 与负数在本层有既定含义，用 -EINVAL 会和"普通错误"混在一起，调用方
 * 无法区分"该失败"与"出错了"。所以用一个专属的正数哨兵。
 *
 * out 参数保留但不再被写入 —— 签名不变，避免破坏既有调用方。
 */
int l2s_rt_rewrite_readlink(const char *path, const char *raw_target,
                            char *out, size_t outsz)
{
    l2s_info info;
    const char *base;
    char mid[L2S_PATH_MAX];
    int rc;

    (void)out;
    (void)outsz;

    if (!l2s_rt_enabled())
        return 0;
    if (path == NULL || raw_target == NULL)
        return 0;

    base = base_of(raw_target);

    /*
     * 判据一：内核返回的目标带 l2s 前缀（"<...>/.l2s.<name>0001" 或
     * 数据文件 "<...>/.l2s.<name>0001.0002"）。不带前缀的是用户自己的
     * 符号链接，原样返回 —— **这一条保证了 reallink=true 不回归**。
     */
    if (!has_prefix(base))
        return 0;

    /*
     * 判据二：raw_target 必须是**指向本 path 的那条**伪造链接，而不是
     * 碰巧同名的东西。
     *
     * ★ 这里不能只靠 raw_target 的前缀判断 ★
     *
     * path 是客户查询的路径，raw_target 是内核告诉我们的链接目标。
     * 对伪造链接，raw_target 指向中间层。但用户完全可能手工建一条
     * 指向 ".l2s.xxx" 的符号链接 —— 那条在客户眼里就是**普通符号链接**，
     * readlink 必须正常返回它的目标。
     *
     * 判据与 stat 补丁完全一致（复用 probe_fake_link，不新造第二套规则）：
     * 它 lstat(path) 确认是符号链接、读它的目标、确认目标是带前缀的
     * l2s 名。命中即"这条路径确实是伪造链接"。
     *
     * ★ 这道判据同时挡掉 /proc/self/fd/N 的误伤 ★
     *
     * 【实测缺陷】把 readlink 改成失败后，`readlink("/proc/self/fd/N")`
     * 也跟着 EINVAL 了 —— 而那是**必须正常**的：它是客户拿 fd 反查名字
     * 的标准手段（node 的 uv_exepath、coreutils 的多处都在用）。实测：
     *     官方: readlink(/proc/self/fd/N 指向数据文件) = OK "/tmp/p5/a"
     *     bxroot(误伤时)                              = EINVAL
     *
     * 为什么会误伤：l2s 把伪造链接**透传**给内核时，客户路径 a 在磁盘上
     * 是符号链接，指向数据文件；内核对 /proc/self/fd/N 解析后返回的是
     * 数据文件路径（<...>/.l2s.a0001.0002），它**带 l2s 前缀**，于是
     * 只判前缀的实现就把它当成"伪造链接"了。
     *
     * 但 probe_fake_link(path=p, ...) 里的 p 是 /proc/self/fd/N ——
     * 它不是符号链接（是魔法链接），lstat 得到的不是 S_ISLNK，于是
     * 返回 0，本函数跟着返回 0，readlink 正常返回内核结果。**这正是
     * 官方行为**。
     */
    if (!probe_fake_link(path, mid, sizeof(mid)))
        return 0;

    if (l2s_decode_ex(&g_cfg, raw_target, NULL, &info) != L2S_OK)
        return 0;

    /*
     * ★ 判据三：只有「指向**中间层**」的才是客户可见的伪造链接 ★
     *
     * 【为什么必须区分中间层与数据文件（实测缺陷）】
     *
     * 磁盘布局是两级：
     *     a  ->  <dir>/.l2s.a0001            （中间层，KIND_INTERMEDIATE）
     *     <dir>/.l2s.a0001 -> <dir>/.l2s.a0001.0002   （数据文件，KIND_FINAL）
     *
     * 客户查询 `readlink(a)` 时，内核返回的是 **a 自己的目标** —— 中间层，
     * 即 KIND_INTERMEDIATE。这才是"客户正对着一条伪造链接"，应当 EINVAL。
     *
     * 但 `readlink("/proc/self/fd/N")` 不是：内核对 fd 做的解析会**穿透**
     * 整条链，返回**数据文件**路径（KIND_FINAL）。若对它也回 EINVAL，
     * 就误伤了 fd 反查名字这条标准手段 —— 实测（probe5）：
     *
     *     官方: readlink(/proc/self/fd/N) = OK   "/tmp/p5/a"
     *     bxroot(误伤时)                  = EINVAL
     *
     * 同一个误伤也解释了为什么必须保留**还原成客户名**的能力：对
     * KIND_FINAL 的情形，客户需要拿到一个它认识的名字。
     */
    if (info.kind == L2S_KIND_INTERMEDIATE) {
        g_stats.readlink_fixed++;
        return L2S_RT_READLINK_FAKE;
    }

    /*
     * KIND_FINAL（/proc/self/fd/N 的解析结果）：还原成客户本来的名字。
     *
     * ★ 这与上面那条并不矛盾 ★
     *
     * 客户看到的 `a` 是**普通文件**，所以 `readlink(a)` 必须失败；
     * 但 `/proc/self/fd/N` 是客户拿 fd 反查"这个 fd 是哪个文件"，
     * 内核对 fd 的解析穿透了整条链，客户理应得到它自己用的那个名字。
     * 官方两条都这么做（probe5 实测：前者 EINVAL，后者返回客户路径）。
     */
    if (info.orig_name[0] == '\0')
        return 0;

    if (info.dir_known && info.orig_dir[0] != '\0')
        rc = snprintf(out, outsz, "%s/%s", info.orig_dir, info.orig_name);
    else
        rc = snprintf(out, outsz, "%s", info.orig_name);

    if (rc < 0 || (size_t)rc >= outsz)
        return -ENAMETOOLONG;

    g_stats.readlink_fixed++;
    return 1;
}

/* ------------------------------------------------------------------ */
/* stat 补丁                                                           */
/* ------------------------------------------------------------------ */

/*
 * 让伪造链接看起来像真实硬链接：
 *   - st_nlink 改成链长（磁盘上是符号链接，内核只会给 1）
 *   - 抹掉 S_IFLNK（客户不该知道这是符号链接）
 *
 * 注意 st_size/st_ino 的取舍：参考实现 只改 nlink，并把 stat 的其余部分
 * 换成数据文件的（见 handle_sysexit_end 的 finalStat）。本层采取同样
 * 的最小改动，只动 nlink 与 mode 的 S_IFLNK 位，其余字段保持内核给的
 * 值 —— 因为本层拿不到 data 文件的 stat（那需要一次额外的 lstat，
 * 在 stat 热路径上代价太高）。
 */
void l2s_rt_patch_stat(struct stat *st, const char *path)
{
    char mid[L2S_PATH_MAX];
    char final[L2S_PATH_MAX];
    unsigned int count;

    if (!l2s_rt_enabled() || st == NULL || path == NULL)
        return;

    if (!probe_fake_link(path, mid, sizeof(mid)))
        return;

    if (resolve_final(mid, final, sizeof(final)) != 0)
        return;

    if (read_nlink(final, &count) != 0)
        return;

    /*
     * ★ 回填数据文件的真实元数据 ★
     *
     * 【为什么必须做】
     *
     * 此前这里只改 `st_nlink` 与 `st_mode` 的 S_IFLNK 位，**其余字段保留
     * 内核给的** —— 而内核给的是**符号链接的** stat，于是：
     *
     *     st_size = 符号链接目标字符串的长度（几十字节）
     *     真实文件可能只有 5 字节
     *
     * 实测后果（不是理论）：
     *     tar tvf  → 把伪造链接按**符号链接**归档，并把**宿主绝对路径**
     *                写进归档（/data/data/com.dsh.client/files/...）
     *     cp -a    → ELOOP（Too many levels of symbolic links）
     * 参考实现在同场景下 tar 输出普通文件、cp -a 成功。
     *
     * 【参考实现 的权威做法】
     * `src/extension/link2symlink/link2symlink.c:860-890` 是**整体替换**：
     *     status = lstat(final, &finalStat);
     *     finalStat.st_nlink = <链长>;
     *     finalStat.st_mode = statl.st_mode;   // 保留客户原本的
     *     finalStat.st_uid  = statl.st_uid;
     *     finalStat.st_gid  = statl.st_gid;
     *     write_data(..., &finalStat, sizeof(finalStat));
     *
     * 即：把客户的整个结构体换成**数据文件的**，只保留 mode/uid/gid。
     *
     * 【这里为什么不整体替换，而是逐字段回填】
     *
     * 因为调用方的顺序是「先 fakeroot 后 l2s」（见 preload.c 的钩子）：
     *     fakeroot_patch_stat(buf, ...);   // 已把 uid/gid 伪装成 0
     *     l2s_rt_patch_stat(buf, p);       // 本函数
     * 若整体替换，`st_uid`/`st_gid` 会被数据文件的真实属主覆盖，
     * **把 fakeroot 的伪装抹掉** —— 那会让依赖 uid=0 的场景（apt/dpkg/
     * pnpm）出问题。所以 uid/gid 必须保留 `st` 当前值。
     *
     * 【回填哪些字段】
     *   st_size / st_ino / st_blocks —— 来自数据文件（这是本次要修的）
     *   st_nlink —— 用读出的链长（下面的 l2s_patch_nlink_value）
     *   st_mode  —— ★ 权限位取数据文件的，类型位置 S_IFREG ★
     *   st_uid / st_gid —— ★ 保留不动（fakeroot 的成果）
     *   时间戳 / st_dev / st_rdev —— 数据文件的（与参考实现一致）
     *
     * ★ st_mode 的权限位为什么必须取数据文件的（实测缺陷）★
     *
     * 内核给符号链接的权限位**恒为 0777**（Linux 规定，S_IFLNK 的权限位
     * 无意义）。早前这里只抹类型位、保留权限位，于是客户看到
     *     0100777   ← 一个"权限全开"的普通文件
     * 而官方是
     *     0100600   ← 数据文件本身（0640 建、被 umask 收敛后）的权限
     *
     * 实测后果（不是理论）：
     *     stat $D/a   → bxroot: -rwxrwxrwx  官方: -rw-------
     *     tar cf      → bxroot: rc=2 "Cannot open: Too many levels of
     *                   symbolic links"      官方: rc=0
     * 权限位是 lstat 全字段里**唯一**与官方不一致的字段（逐字段 diff
     * 确认过），也是 tar 判定异常的最后一环。
     *
     * 数据文件的 mode 就在手边 —— final_st 已经为了 size/ino/blocks
     * lstat 过一次，直接用，不额外付代价。
     */
    {
        struct stat final_st;

        if (g_ops->lstat(final, &final_st) == 0) {
            st->st_size   = final_st.st_size;
            st->st_ino    = final_st.st_ino;
            st->st_blocks = final_st.st_blocks;
            st->st_blksize= final_st.st_blksize;
            st->st_dev    = final_st.st_dev;
            st->st_rdev   = final_st.st_rdev;
            st->st_atim   = final_st.st_atim;
            st->st_mtim   = final_st.st_mtim;
            st->st_ctim   = final_st.st_ctim;
            /*
             * 权限位取数据文件的，类型位按 g_hide_symlink 决定。
             * st_uid / st_gid 仍不在这里 —— 它们保留 fakeroot 的结果。
             */
            if (g_hide_symlink)
                st->st_mode = (final_st.st_mode & ~(mode_t)S_IFMT) | S_IFREG;
            else
                st->st_mode = final_st.st_mode;
        } else if (g_hide_symlink) {
            /* 拿不到数据文件时退化成旧行为：只改类型位 */
            st->st_mode = (st->st_mode & ~(mode_t)S_IFMT) | S_IFREG;
        }
    }

    if (l2s_patch_nlink_value(st, count) > 0)
        g_stats.nlink_patched++;
}

/*
 * ★ 裸 syscall(newfstatat=79) 专用的 struct stat 缓冲补丁桥 ★
 *
 * 与 l2s_rt_patch_statx_buf 完全同源同理由：syscall_guard.c 是独立编译
 * 单元、刻意不含 <sys/stat.h>，无法构造 struct stat 形参。这里提供一个
 * 只收 void* 的入口，内部转回 struct stat* 再复用 l2s_rt_patch_stat ——
 * 判据（probe_fake_link / read_nlink / S_IFLNK 抹除）只在一处，guard 不
 * 复制任何规则。
 *
 * node/静态链接程序的 uv__fs 走 syscall(79)，完全不经 libc 的 fstatat
 * 符号钩子 —— 与 statx(291) 是同一个原因，早前只补了 291，79 漏了。
 */
void l2s_rt_patch_stat_buf(void *st, const char *path)
{
    l2s_rt_patch_stat((struct stat *)st, path);
}

/* 公共实现：stx_mode 为 NULL 时只补 nlink（历史行为，向后兼容）。 */
static void patch_statx_impl(unsigned int *stx_nlink, unsigned int *stx_mask,
                             uint16_t *stx_mode,
                             unsigned int statx_nlink_bit, const char *path)
{
    char mid[L2S_PATH_MAX];
    char final[L2S_PATH_MAX];
    unsigned int count;

    if (!l2s_rt_enabled() || stx_nlink == NULL || stx_mask == NULL ||
        path == NULL)
        return;

    if ((*stx_mask & statx_nlink_bit) == 0)
        return;

    if (!probe_fake_link(path, mid, sizeof(mid)))
        return;

    if (resolve_final(mid, final, sizeof(final)) != 0)
        return;

    if (read_nlink(final, &count) != 0)
        return;

    *stx_nlink = count;

    /*
     * ★ stx_mode：类型位抹成 S_IFREG，权限位取数据文件的 ★
     *
     * statx 的 stx_mode 与 stat 的 st_mode 是同一个东西。磁盘上伪造链接
     * 是符号链接，客户眼里必须是普通文件。只改 nlink 而留 S_IFLNK，客户
     * 一句 lstatSync().isSymbolicLink() 就得到 true —— 而这个 API 正是
     * 本模块要骗过的那一个。
     *
     * 【实测证据】裸 syscall(291) 探针（node/libuv 走的正是这条路）：
     *     参考实现: mode=0100600 nlink=2 islnk=0
     *     bxroot      : mode=0120777 nlink=1 islnk=1   ← 修前
     *                   mode=0100777 nlink=2 islnk=0   ← 只抹类型位
     *                   mode=0100600 nlink=2 islnk=0   ← 权限位也取数据文件后
     *
     * 最后那一跳的必要性与 l2s_rt_patch_stat() 完全相同（那里有完整实测）：
     * 符号链接的权限位恒为 0777，客户看到的必须是数据文件的权限位。
     *
     * 精确的 2 字节写（stx_mode 是 __u16）。见 l2s-runtime.h 的类型说明 ——
     * 早前按 4 字节写会越界覆盖 __spare0，属未定义行为。
     */
    if (stx_mode != NULL && g_hide_symlink) {
        struct stat final_st;

        if (g_ops->lstat(final, &final_st) == 0)
            *stx_mode = (uint16_t)((final_st.st_mode & ~(mode_t)S_IFMT) | S_IFREG);
        else
            *stx_mode = (uint16_t)((*stx_mode & ~(uint16_t)S_IFMT) | (uint16_t)S_IFREG);
    }

    g_stats.nlink_patched++;
}

/*
 * 4 参数版本：只补 nlink。**签名保持不变**，因为 preload.c 现有的
 * statx 钩子按这个签名调用，改签名会让别人的编译单元直接编不过。
 */
/* ------------------------------------------------------------------ */
/* statx：传整个结构体的版本                                            */
/* ------------------------------------------------------------------ */

/*
 * struct statx 的字段偏移（offsetof 实测，不是推算）。
 *
 * 这里**刻意不包含 <linux/stat.h>** —— 它会与 <sys/stat.h> 冲突
 * （两者都定义 statx 相关类型）。本项目的 syscall_guard.c 早就采用了
 * "只记偏移、不引头文件"的做法，这里保持一致。
 */
#define L2S_STX_MASK_OFF    0u
#define L2S_STX_NLINK_OFF  16u
#define L2S_STX_MODE_OFF   28u
#define L2S_STX_INO_OFF    32u
#define L2S_STX_SIZE_OFF   40u
#define L2S_STX_BLOCKS_OFF 48u

#define L2S_STX_U16(base, off) (*(uint16_t *)(void *)((unsigned char *)(base) + (off)))
#define L2S_STX_U32(base, off) (*(uint32_t *)(void *)((unsigned char *)(base) + (off)))
#define L2S_STX_U64(base, off) (*(uint64_t *)(void *)((unsigned char *)(base) + (off)))

void l2s_rt_patch_statx_buf(void *sx, unsigned int statx_nlink_bit,
                            const char *path)
{
    char mid[L2S_PATH_MAX];
    char final[L2S_PATH_MAX];
    unsigned int count;
    struct stat final_st;
    int have_final = 0;

    if (!l2s_rt_enabled() || sx == NULL || path == NULL)
        return;

    /* mask 未声明 NLINK 时不该改写（与 statx 语义一致：
     * 未声明的字段是未定义的，写进去会让客户读到垃圾）。 */
    if ((L2S_STX_U32(sx, L2S_STX_MASK_OFF) & statx_nlink_bit) == 0)
        return;

    if (!probe_fake_link(path, mid, sizeof(mid)))
        return;

    if (resolve_final(mid, final, sizeof(final)) != 0)
        return;

    if (read_nlink(final, &count) != 0)
        return;

    /*
     * 回填数据文件的真实元数据 —— 与 l2s_rt_patch_stat 同源同理由。
     *
     * 只改 nlink/mode 是不够的：`stx_size` 会是符号链接目标字符串的长度，
     * 于是 `tar` 判断"这是链接"（它看 readlink 有结果 + size 异常），
     * 把宿主绝对路径写进归档；`cp -a` 则直接 ELOOP。
     *
     * ★ 不改 stx_uid / stx_gid ★
     * 调用方是「先 fakeroot 后 l2s」（preload.c 的钩子顺序），
     * fakeroot 已经把 uid/gid 伪装成 0，覆盖它会抹掉伪装。
     */
    if (g_ops->lstat(final, &final_st) == 0) {
        have_final = 1;
        L2S_STX_U64(sx, L2S_STX_INO_OFF)    = (uint64_t)final_st.st_ino;
        L2S_STX_U64(sx, L2S_STX_SIZE_OFF)   = (uint64_t)final_st.st_size;
        L2S_STX_U64(sx, L2S_STX_BLOCKS_OFF) = (uint64_t)final_st.st_blocks;
    }

    L2S_STX_U32(sx, L2S_STX_NLINK_OFF) = count;

    /*
     * stx_mode 是 __u16（2 字节）—— 精确写，别越界覆盖其后的 padding。
     *
     * 权限位取数据文件的（与 patch_statx_impl / l2s_rt_patch_stat 同一
     * 道理，那里有完整实测证据）：符号链接的权限位恒为 0777，只抹类型位
     * 会让客户看到 0100777，而官方是数据文件的 0100600。
     */
    if (g_hide_symlink) {
        if (have_final) {
            L2S_STX_U16(sx, L2S_STX_MODE_OFF) =
                (uint16_t)((final_st.st_mode & ~(mode_t)S_IFMT) | S_IFREG);
        } else {
            uint16_t m = L2S_STX_U16(sx, L2S_STX_MODE_OFF);
            L2S_STX_U16(sx, L2S_STX_MODE_OFF) =
                (uint16_t)((m & ~(uint16_t)S_IFMT) | (uint16_t)S_IFREG);
        }
    }

    g_stats.nlink_patched++;
}

void l2s_rt_patch_statx(unsigned int *stx_nlink, unsigned int *stx_mask,
                        unsigned int statx_nlink_bit, const char *path)
{
    patch_statx_impl(stx_nlink, stx_mask, NULL, statx_nlink_bit, path);
}

/*
 * 5 参数版本：连 stx_mode 的 S_IFLNK 一起抹掉。
 *
 * 给裸 syscall(291) 那条路用（node/libuv 的 uv__fs_statx() 走的就是它，
 * 完全不经过 libc 的 statx() 包装），也给 preload.c 的 statx 钩子升级用。
 * 原有的 4 参数版本保留，是为了让调用方可以分步迁移、不必一次改两处。
 */
void l2s_rt_patch_statx_full(unsigned int *stx_nlink, unsigned int *stx_mask,
                             uint16_t *stx_mode,
                             unsigned int statx_nlink_bit, const char *path)
{
    patch_statx_impl(stx_nlink, stx_mask, stx_mode, statx_nlink_bit, path);
}

/* ------------------------------------------------------------------ */
/* 目录项 d_type 补丁                                                  */
/* ------------------------------------------------------------------ */

/*
 * d_type 常量：本文件不 include <dirent.h>（保持"不碰系统头"的惯例，
 * 且 <dirent.h> 的 struct dirent 与内核 linux_dirent64 布局不同，混用
 * 极容易出错）。取值来自内核 include/uapi/linux/dirent.h：
 *     DT_UNKNOWN 0, DT_FIFO 1, DT_CHR 2, DT_DIR 4, DT_BLK 6,
 *     DT_REG 8, DT_LNK 10, DT_SOCK 12, DT_WHT 14
 */
#define L2S_DT_UNKNOWN 0
#define L2S_DT_REG     8

int l2s_rt_dirent_type(const char *host_dir, const char *name)
{
    char full[L2S_PATH_MAX];
    char mid[L2S_PATH_MAX];

    if (!l2s_rt_enabled() || !g_hide_symlink)
        return L2S_DT_UNKNOWN;
    if (host_dir == NULL || name == NULL || name[0] == '\0')
        return L2S_DT_UNKNOWN;
    /* 目录项名里不可能有斜杠；有斜杠说明调用方给错了，别去拼路径 */
    if (strchr(name, '/') != NULL)
        return L2S_DT_UNKNOWN;

    /* 拼 <host_dir>/<name>，并检查截断（截断后再去 probe 会查错文件） */
    if (snprintf(full, sizeof(full), "%s/%s", host_dir, name)
            >= (int)sizeof(full))
        return L2S_DT_UNKNOWN;

    /*
     * 判据复用 probe_fake_link —— 与 stat/statx 的伪装**同一把尺子**。
     * 只有它认了（路径是符号链接、且 target 的 basename 带 .l2s. 前缀）
     * 才改写；用户自己建的普通符号链接必须原样报 DT_LNK。
     */
    if (!probe_fake_link(full, mid, sizeof(mid)))
        return L2S_DT_UNKNOWN;

    return L2S_DT_REG;
}

/*
 * 内核 linux_dirent64 布局（aarch64，与 x86_64 同）：
 *
 *     struct linux_dirent64 {
 *         u64  d_ino;        // 0
 *         s64  d_off;        // 8
 *         u16  d_reclen;     // 16
 *         u8   d_type;       // 18
 *         char d_name[];     // 19
 *     };
 *
 * ★ 不能直接 include <dirent.h> 并按 struct dirent 访问 ★
 * glibc 的 `struct dirent` 是它自己的布局（d_ino/d_off/d_reclen/d_type/
 * d_name 的顺序与宽度不同），按它遍历内核缓冲会读错字段 —— 这类错误
 * 不会崩，只会静默改错字节。所以这里按**内核**布局手写偏移。
 */
#define L2S_DENT_D_RECLEN_OFF 16u
#define L2S_DENT_D_TYPE_OFF   18u

int l2s_rt_patch_dents64(const char *host_dir, void *buf, long len)
{
    unsigned char *p = (unsigned char *)buf;
    long off = 0;
    int changed = 0;

    if (!l2s_rt_enabled() || !g_hide_symlink)
        return 0;
    if (host_dir == NULL || buf == NULL || len <= 0)
        return 0;

    while (off + (long)L2S_DENT_D_TYPE_OFF < len) {
        unsigned char *e = p + off;
        unsigned short reclen;
        unsigned char dtype;
        const char *name;

        memcpy(&reclen, e + L2S_DENT_D_RECLEN_OFF, sizeof(reclen));
        /* reclen 为 0 或越界说明缓冲不可信 —— 立即停手，不要继续走
         * （继续走会越读，且改的是任意内存） */
        if (reclen == 0 || off + (long)reclen > len)
            break;

        dtype = e[L2S_DENT_D_TYPE_OFF];
        name = (const char *)(e + L2S_DENT_D_TYPE_OFF + 1);

        /* ．/.. 不必查（它们永远是真目录，且 probe 也会否） */
        if (dtype == 10 /* DT_LNK */ &&
            !(name[0] == '.' && (name[1] == '\0' ||
                                 (name[1] == '.' && name[2] == '\0')))) {
            if (l2s_rt_dirent_type(host_dir, name) == L2S_DT_REG) {
                e[L2S_DENT_D_TYPE_OFF] = (unsigned char)L2S_DT_REG;
                changed++;
            }
        }

        off += (long)reclen;
    }

    if (changed > 0)
        g_stats.dents64_patched++;
    return changed;
}
