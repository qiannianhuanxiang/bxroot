/*
 * test_l2s_rt.c -- l2s 运行时层的测试
 *
 * 两类测试：
 *
 *   A. 真实文件系统端到端（主要证据）
 *      因为本层把 FS 操作全部经 l2s_rt_ops 注入，测试可以把它们接到**真实的**
 *      libc 调用上，于是能在真实 f2fs 目录里跑完整的 link/unlink/readlink 场景。
 *      这不是 LD_PRELOAD 模拟 —— 本层本来就不是 LD_PRELOAD，它只是一个库，
 *      所以这条路径在本容器里是完全可信的。这正是「注入式 ops」这个设计的回报。
 *
 *   B. 故障注入（错误路径）
 *      内存 FS 可以精确制造 ENOSPC/EPERM/ENOENT，验证错误传播与回滚。
 *
 * SPDX-License-Identifier: MIT
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/syscall.h>
#include <unistd.h>

#include "l2s-runtime.h"
#include "bx_tmpdir.h"

/* ------------------------------------------------------------------ */
/* 断言框架                                                            */
/* ------------------------------------------------------------------ */

static int g_cases, g_failed, g_checks;

#define CHECK(cond) do {                                              \
        g_checks++;                                                   \
        if (!(cond)) {                                                \
            g_failed++;                                               \
            fprintf(stderr, "  FAIL %s:%d: %s\n",                     \
                    __FILE__, __LINE__, #cond);                       \
        }                                                             \
    } while (0)

#define CHECK_EQ_I(a, b) do {                                         \
        g_checks++;                                                   \
        long _a = (long)(a), _b = (long)(b);                          \
        if (_a != _b) {                                               \
            g_failed++;                                               \
            fprintf(stderr, "  FAIL %s:%d: %s=%ld, expected %s=%ld\n",\
                    __FILE__, __LINE__, #a, _a, #b, _b);              \
        }                                                             \
    } while (0)

#define CASE(name) do {                                               \
        g_cases++;                                                    \
        printf("- %s\n", name);                                       \
    } while (0)

/* ------------------------------------------------------------------ */
/* A. 真实文件系统 ops                                                 */
/* ------------------------------------------------------------------ */

static int real_lstat(const char *p, struct stat *st) { return lstat(p, st); }
static int real_symlink(const char *t, const char *l) { return symlink(t, l); }
static int real_rename(const char *o, const char *n) { return rename(o, n); }
static int real_unlink(const char *p) { return unlink(p); }
static ssize_t real_readlink(const char *p, char *b, size_t s) { return readlink(p, b, s); }
static int real_access(const char *p, int m) { return access(p, m); }

static int real_read_small(const char *p, char *buf, size_t bufsz, size_t *out_len)
{
    int fd = open(p, O_RDONLY);
    ssize_t n;
    if (fd < 0)
        return -errno;
    n = read(fd, buf, bufsz - 1);
    close(fd);
    if (n < 0)
        return -errno;
    buf[n] = '\0';
    *out_len = (size_t)n;
    return 0;
}

static int real_write_small(const char *p, const char *buf, size_t len)
{
    int fd = open(p, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    ssize_t n;
    if (fd < 0)
        return -errno;
    n = write(fd, buf, len);
    close(fd);
    return n == (ssize_t)len ? 0 : -EIO;
}

static const l2s_rt_ops REAL_OPS = {
    real_lstat, real_symlink, real_rename, real_unlink,
    real_readlink, real_access,
    real_read_small, real_write_small,
    NULL    /* update_small：本测试固定走"进程内锁 + 读/写"回退路径 */
};

/* ------------------------------------------------------------------ */
/* 测试沙箱                                                            */
/* ------------------------------------------------------------------ */

static char g_root[PATH_MAX];
static struct stat g_root_identity;

/* 递归删除，跳过符号链接（不能跟随，否则会删到链目标）。 */
static void rm_tree(const char *path)
{
    struct stat st;
    DIR *d;
    struct dirent *e;

    if (lstat(path, &st) != 0)
        return;
    if (!S_ISDIR(st.st_mode)) {
        unlink(path);
        return;
    }
    d = opendir(path);
    if (d != NULL) {
        while ((e = readdir(d)) != NULL) {
            char child[PATH_MAX];
            if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
                continue;
            int n = snprintf(child, sizeof(child), "%s/%s", path, e->d_name);
            if (n >= 0 && (size_t)n < sizeof(child))
                rm_tree(child);
        }
        closedir(d);
    }
    rmdir(path);
}

static void sandbox_make(const char *tag)
{
    char tmpl[64];
    int n = snprintf(tmpl, sizeof(tmpl), "l2srt-%s-XXXXXX", tag);
    if (n < 0 || (size_t)n >= sizeof(tmpl) ||
        bx_tmppath(g_root, sizeof(g_root), tmpl) != 0) {
        fputs("fixture path too long\n", stderr);
        exit(2);
    }
    if (mkdtemp(g_root) == NULL || lstat(g_root, &g_root_identity) != 0) {
        fprintf(stderr, "cannot create sandbox %s: %s\n", g_root, strerror(errno));
        exit(2);
    }
}

static void sandbox_drop(void)
{
    struct stat current;

    if (lstat(g_root, &current) != 0 || !S_ISDIR(current.st_mode) ||
        current.st_dev != g_root_identity.st_dev || current.st_ino != g_root_identity.st_ino ||
        current.st_uid != g_root_identity.st_uid || (current.st_mode & 0777) != 0700) {
        fputs("fixture directory changed; not cleaning it\n", stderr);
        exit(2);
    }
    rm_tree(g_root);
}

/* 在沙箱里拼一个绝对路径 */
static void sp(char *out, size_t outsz, const char *rel)
{
    int n = snprintf(out, outsz, "%s/%s", g_root, rel);
    if (n < 0 || (size_t)n >= outsz) {
        fprintf(stderr, "sandbox path too long: %s/%s\n", g_root, rel);
        exit(2);
    }
}

static void write_file(const char *path, const char *text)
{
    FILE *f = fopen(path, "w");
    if (f == NULL) {
        fprintf(stderr, "cannot write %s: %s\n", path, strerror(errno));
        exit(2);
    }
    fputs(text, f);
    fclose(f);
}

static void read_file(const char *path, char *out, size_t outsz)
{
    FILE *f = fopen(path, "r");
    size_t n;
    if (f == NULL) {
        out[0] = '\0';
        return;
    }
    n = fread(out, 1, outsz - 1, f);
    out[n] = '\0';
    fclose(f);
}

/*
 * 用 l2s_dir = NULL（中间层生成在原文件旁边）建配置。
 * 这样中间层与数据文件都在沙箱内，便于直接观察。
 */
static l2s_config cfg_beside(void)
{
    l2s_config c = L2S_CONFIG_DEFAULT;
    c.l2s_dir = NULL;
    c.scheme = L2S_SCHEME_PROOT;
    return c;
}

/* 用集中目录（模拟 DSHA 生产的 PROOT_L2S_DIR） */
static l2s_config cfg_central(void)
{
    static char dir[PATH_MAX];
    l2s_config c = L2S_CONFIG_DEFAULT;
    sp(dir, sizeof(dir), ".l2s");
    mkdir(dir, 0700);
    c.l2s_dir = dir;
    /*
     * 必须与生产一致：L2S_SCHEME_PROOT。
     *
     * 这里原先写的是 L2S_SCHEME_PROROOT，于是测试台的配置与真实部署
     * 不同 —— 第一次链接照样成功（建档不经过分类器），所以看不出来；
     * 第二次链接才暴露出分类器认不出中间层。测试配错 scheme 等于
     * 用一把假钥匙去试锁。
     */
    c.scheme = L2S_SCHEME_PROOT;
    return c;
}

/* ================================================================== */
/* A1. 首次链接：内容搬家 + 三层结构                                    */
/* ================================================================== */

static void require_l2s_init(const l2s_rt_ops *ops, const l2s_config *cfg)
{
    int rc = l2s_rt_init(ops, cfg);
    if (rc != 0) {
        fprintf(stderr, "FAIL: l2s fixture initialization rc=%d\n", rc);
        exit(2);
    }
}

static void t_first_link(void)
{
    l2s_config cfg = cfg_beside();
    char a[PATH_MAX], b[PATH_MAX], mid[PATH_MAX], final[PATH_MAX];
    char buf[256];
    struct stat st;
    int rc;

    CASE("A1 首次链接建立三层结构，两个客户路径都能读到内容");
    sandbox_make("first");
    require_l2s_init(&REAL_OPS, &cfg);
    l2s_rt_reset_stats();

    sp(a, sizeof(a), "a.txt");
    sp(b, sizeof(b), "b.txt");
    write_file(a, "hello-l2s");

    rc = l2s_rt_link(a, b);
    CHECK_EQ_I(rc, 0);

    /* 两个客户路径都能读到同一份内容 */
    read_file(a, buf, sizeof(buf));
    CHECK(strcmp(buf, "hello-l2s") == 0);
    read_file(b, buf, sizeof(buf));
    CHECK(strcmp(buf, "hello-l2s") == 0);

    /* a 和 b 都应是符号链接（伪造硬链接在磁盘上就是符号链接） */
    CHECK(lstat(a, &st) == 0 && S_ISLNK(st.st_mode));
    CHECK(lstat(b, &st) == 0 && S_ISLNK(st.st_mode));

    /* 用 l2s 纯逻辑算出期望的中间层与数据文件路径，逐一核对 */
    rc = l2s_make_paths_ex(&cfg, a, 1, 2, NULL, mid, final);
    CHECK_EQ_I(rc, L2S_OK);
    CHECK(lstat(mid, &st) == 0 && S_ISLNK(st.st_mode));   /* 中间层是链接 */
    CHECK(lstat(final, &st) == 0 && S_ISREG(st.st_mode)); /* 数据文件是普通文件 */
    read_file(final, buf, sizeof(buf));
    CHECK(strcmp(buf, "hello-l2s") == 0);

    CHECK_EQ_I(l2s_rt_get_stats()->link_first, 1);
    sandbox_drop();
}

/* ================================================================== */
/* A2. 后续链接：链接数递增，数据文件改名                               */
/* ================================================================== */

static void t_more_links(void)
{
    l2s_config cfg = cfg_beside();
    char a[PATH_MAX], b[PATH_MAX], c[PATH_MAX], mid[PATH_MAX], f2[PATH_MAX];
    char buf[256];
    struct stat st;
    int rc;

    CASE("A2 再次链接只改旁路计数，数据文件名恒定不变");
    sandbox_make("more");
    require_l2s_init(&REAL_OPS, &cfg);
    l2s_rt_reset_stats();

    sp(a, sizeof(a), "x");
    sp(b, sizeof(b), "y");
    sp(c, sizeof(c), "z");
    write_file(a, "shared");

    /* 首次链接：代号 1、初始链接数 2 */
    CHECK_EQ_I(l2s_rt_link(a, b), 0);
    rc = l2s_make_paths_ex(&cfg, a, 1, 2, NULL, mid, f2);
    CHECK_EQ_I(rc, L2S_OK);
    CHECK(lstat(f2, &st) == 0 && S_ISREG(st.st_mode));

    /* 记住数据文件的 inode 与 mtime，稍后证明它没被搬动过 */
    struct stat before;
    CHECK(lstat(f2, &before) == 0);

    CHECK_EQ_I(l2s_rt_link(a, c), 0);

    /* 三条路径都读得到 */
    read_file(a, buf, sizeof(buf)); CHECK(strcmp(buf, "shared") == 0);
    read_file(b, buf, sizeof(buf)); CHECK(strcmp(buf, "shared") == 0);
    read_file(c, buf, sizeof(buf)); CHECK(strcmp(buf, "shared") == 0);

    /*
     * 核心不变式：数据文件的路径名、inode 都没变。
     * 这正是不触发官方运行时缓存缺陷的充要条件。
     */
    {
        struct stat after;
        CHECK(lstat(f2, &after) == 0);          /* 同一个名字仍在 */
        CHECK_EQ_I(after.st_ino, before.st_ino); /* 同一个 inode */
    }

    /* 旁路计数应为 3 */
    {
        char cnt[PATH_MAX], cbuf[32];
        size_t clen = 0;
        CHECK_EQ_I(l2s_refcount_path(f2, cnt, sizeof(cnt)), L2S_OK);
        CHECK_EQ_I(REAL_OPS.read_small(cnt, cbuf, sizeof(cbuf), &clen), 0);
        cbuf[clen] = '\0';
        CHECK(strcmp(cbuf, "3") == 0);
    }

    CHECK_EQ_I(l2s_rt_get_stats()->link_first, 1);
    CHECK_EQ_I(l2s_rt_get_stats()->link_more, 1);
    sandbox_drop();
}

/* ================================================================== */
/* A3. unlink 递减                                                      */
/* ================================================================== */

static void t_unlink_decrement(void)
{
    l2s_config cfg = cfg_beside();
    char a[PATH_MAX], b[PATH_MAX], c[PATH_MAX];
    char buf[256];
    struct stat st;
    char f3[PATH_MAX], mid[PATH_MAX];
    int rc;

    CASE("A3 删掉一条链接只是递减旁路计数，其余路径仍可读");
    sandbox_make("unlink");
    require_l2s_init(&REAL_OPS, &cfg);
    l2s_rt_reset_stats();

    sp(a, sizeof(a), "p");
    sp(b, sizeof(b), "q");
    sp(c, sizeof(c), "r");
    write_file(a, "payload");

    CHECK_EQ_I(l2s_rt_link(a, b), 0);
    CHECK_EQ_I(l2s_rt_link(a, c), 0);

    rc = l2s_make_paths_ex(&cfg, a, 1, 2, NULL, mid, f3);
    CHECK_EQ_I(rc, L2S_OK);

    /* 删 c：链长 3 -> 2 */
    CHECK_EQ_I(l2s_rt_unlink(c), 0);
    CHECK(lstat(c, &st) != 0);              /* c 没了 */
    read_file(a, buf, sizeof(buf)); CHECK(strcmp(buf, "payload") == 0);
    read_file(b, buf, sizeof(buf)); CHECK(strcmp(buf, "payload") == 0);
    CHECK(lstat(f3, &st) == 0 && S_ISREG(st.st_mode));

    /* 删 b：链长 2 -> 1 */
    CHECK_EQ_I(l2s_rt_unlink(b), 0);
    read_file(a, buf, sizeof(buf)); CHECK(strcmp(buf, "payload") == 0);

    /* 删 a：最后一条，中间层与数据文件都回收 */
    CHECK_EQ_I(l2s_rt_unlink(a), 0);
    CHECK(lstat(a, &st) != 0);
    CHECK(lstat(mid, &st) != 0);   /* 中间层没了 */
    CHECK(lstat(f3, &st) != 0);    /* 数据文件也没了 */

    CHECK_EQ_I(l2s_rt_get_stats()->unlink_dec, 2);
    CHECK_EQ_I(l2s_rt_get_stats()->unlink_free, 1);
    sandbox_drop();
}

/* ================================================================== */
/* A3b. 针对官方 proroot 运行时缺陷的回归用例（本项目的存在理由之一）    */
/* ================================================================== */

static void t_no_rename_regression(void)
{
    l2s_config cfg = cfg_beside();
    char a[PATH_MAX], b[PATH_MAX], c[PATH_MAX], mid[PATH_MAX], fin[PATH_MAX];
    char buf[256];
    struct stat before, after;
    int rc;

    CASE("A3b 回归：加链长不得改动数据文件名（否则命中官方运行时缓存缺陷）");
    sandbox_make("norename");
    require_l2s_init(&REAL_OPS, &cfg);

    sp(a, sizeof(a), "orig");
    sp(b, sizeof(b), "l1");
    sp(c, sizeof(c), "l2");
    write_file(a, "content");

    CHECK_EQ_I(l2s_rt_link(a, b), 0);
    rc = l2s_make_paths_ex(&cfg, a, 1, 2, NULL, mid, fin);
    CHECK_EQ_I(rc, L2S_OK);
    CHECK(lstat(fin, &before) == 0);

    /*
     * 先真读一次 —— 这正是官方运行时建立路径缓存的时机。
     * 换成 proot 的旧设计（加链长时 rename 数据文件），
     * 下面这次读取会返回 ENOENT。
     */
    read_file(a, buf, sizeof(buf));
    CHECK(strcmp(buf, "content") == 0);

    CHECK_EQ_I(l2s_rt_link(a, c), 0);   /* 加链长 */

    /* 数据文件必须还在原处、还是同一个 inode */
    CHECK(lstat(fin, &after) == 0);
    CHECK_EQ_I(after.st_ino, before.st_ino);

    /* 老路径照样能读 —— 这就是缺陷不再触发的直接证据 */
    read_file(a, buf, sizeof(buf));
    CHECK(strcmp(buf, "content") == 0);
    read_file(b, buf, sizeof(buf));
    CHECK(strcmp(buf, "content") == 0);
    read_file(c, buf, sizeof(buf));
    CHECK(strcmp(buf, "content") == 0);

    sandbox_drop();
}

/* ================================================================== */
/* A4. readlink 反转译                                                  */
/* ================================================================== */

/*
 * A11. `patch_stat` 必须回填**真实文件大小**，而不是符号链接自身的长度。
 *
 * 【为什么这条必须单独测】
 *
 * `l2s_rt_patch_stat` 修的是「让伪造链接看起来像真实硬链接」。此前的实现
 * 只改 `st_nlink` 与 `st_mode` 的 S_IFLNK 位，**其余字段保持内核给的** ——
 * 而内核给的是**符号链接的** stat，于是：
 *
 *     st_size = 符号链接目标字符串的长度（几十字节）
 *     真实文件可能只有 5 字节
 *
 * 【后果（实测，不是理论）】
 * 用真实工具链探针发现的：
 *     tar tvf → 把伪造链接按**符号链接**归档，并把**宿主绝对路径**写进归档
 *     cp -a  → 直接失败
 * 官方 proroot 在同场景下 `tar` 输出的是普通文件、大小正确。
 *
 * 【PRoot 的做法（权威参照）】
 * `src/extension/link2symlink/link2symlink.c:860-890` —— 它是**整体替换**
 * 客户的 `struct stat` 为**数据文件的**，只保留 `mode` / `uid` / `gid`。
 * 所以 `st_size` / `st_ino` / `st_blocks` 全部来自数据文件。
 *
 * 【本测试钉住什么】
 *   ① `st_size` 等于真实内容长度（不是链接目标的长度）
 *   ② 普通文件不受影响（其 size 本就是对的）
 *   ③ `st_nlink` / `st_mode` 的既有行为不回归
 */
static void t_stat_size_is_real(void)
{
    l2s_config cfg = cfg_beside();
    char a[PATH_MAX], b[PATH_MAX];
    struct stat st;
    const char *content = "hello";     /* 5 字节 —— 与链接目标长度差别明显 */

    CASE("A11 patch_stat 回填真实 size（不是链接长度）");
    sandbox_make("statsize");
    require_l2s_init(&REAL_OPS, &cfg);
    l2s_rt_reset_stats();

    sp(a, sizeof(a), "s.txt");
    sp(b, sizeof(b), "t.txt");
    write_file(a, content);
    CHECK_EQ_I(l2s_rt_link(a, b), 0);

    /* 内核视角：符号链接，其 st_size 是**目标字符串长度**（远大于 5） */
    CHECK(lstat(a, &st) == 0);
    CHECK(S_ISLNK(st.st_mode));
    {
        /*
         * 先确认"内核给的 size 确实不等于内容长度" —— 否则本测试没有
         * 判别力（若链接目标恰好 5 字节，就测不出回填是否发生）。
         * 这是一个**前提断言**：它保证下面的断言有意义。
         */
        CHECK(st.st_size != (off_t)strlen(content));
    }

    /* 客户视角：普通文件，size 必须是真实内容长度 */
    l2s_rt_patch_stat(&st, a);
    CHECK(S_ISREG(st.st_mode));
    CHECK_EQ_I(st.st_nlink, 2);
    CHECK_EQ_I(st.st_size, (off_t)strlen(content));

    /* 普通文件不受影响 */
    {
        char plain[PATH_MAX];
        struct stat pst;
        sp(plain, sizeof(plain), "plainfile");
        write_file(plain, content);
        CHECK(lstat(plain, &pst) == 0);
        l2s_rt_patch_stat(&pst, plain);
        CHECK(S_ISREG(pst.st_mode));
        CHECK_EQ_I(pst.st_size, (off_t)strlen(content));
        CHECK_EQ_I(pst.st_nlink, 1);
    }

    sandbox_drop();
}

/*
 * A4. readlink 对伪造链接返回「失败」哨兵（2026-09-16 语义反转）
 *
 * 【本用例为什么改了断言（原断言固化的是缺陷行为）】
 *
 * 原断言要求：
 *     rc == 1                        （改写成功）
 *     strstr(out, "orig.txt") != NULL（还原出客户本来的名字）
 * 即把「readlink 成功返回一个客户名」当成期望行为。
 *
 * 实测证明那个返回值会造成**数据完整性缺陷**：
 *   - 客户的 lstat 说 S_IFREG（本层抹掉了 S_IFLNK），而 readlink 却成功
 *     —— 两个信号自相矛盾，工具据此判定"它是符号链接"
 *   - `tar cf`   → 按符号链接归档，并把**宿主绝对路径**
 *                  （/data/data/com.dsh.client/files/...）写进归档
 *   - `cp -a`    → ELOOP（cp 拿 readlink 的结果自己去解析，形成自环）
 * 官方 proroot 对同一路径返回 EINVAL（它不刻意如此，而是因为它在
 * 系统调用入口就把伪造链接换成了数据文件，内核看到的已是普通文件）。
 *
 * 所以断言改为反映**新契约**：命中伪造链接 → L2S_RT_READLINK_FAKE。
 * 后半段（用户自己的真符号链接不被改写）保持不变 —— 那是必须守住的
 * 回归点，也是一刀切关掉 readlink 时最容易破坏的地方。
 */
static void t_readlink_rewrite(void)
{
    l2s_config cfg = cfg_beside();
    char a[PATH_MAX], b[PATH_MAX];
    char raw[PATH_MAX], out[PATH_MAX];
    ssize_t n;
    int rc;

    CASE("A4 readlink 对伪造链接报告失败哨兵，真符号链接不受影响");
    sandbox_make("readlink");
    require_l2s_init(&REAL_OPS, &cfg);
    l2s_rt_reset_stats();

    sp(a, sizeof(a), "orig.txt");
    sp(b, sizeof(b), "link.txt");
    write_file(a, "data");

    CHECK_EQ_I(l2s_rt_link(a, b), 0);

    /* 内核返回的是中间层路径 */
    n = readlink(a, raw, sizeof(raw) - 1);
    CHECK(n > 0);
    if (n > 0) {
        raw[n] = '\0';
        /* 内核视角确实带 l2s 装饰 */
        CHECK(strstr(raw, ".l2s.") != NULL);

        /*
         * 客户视角：a 是普通文件，readlink 必须失败。
         * 返回 L2S_RT_READLINK_FAKE，由钩子转成 errno=EINVAL。
         */
        rc = l2s_rt_rewrite_readlink(a, raw, out, sizeof(out));
        CHECK_EQ_I(rc, L2S_RT_READLINK_FAKE);
    }

    /* 同一个链的第二个名字也必须失败（两条都是伪造链接） */
    {
        char raw2[PATH_MAX];
        n = readlink(b, raw2, sizeof(raw2) - 1);
        CHECK(n > 0);
        if (n > 0) {
            raw2[n] = '\0';
            rc = l2s_rt_rewrite_readlink(b, raw2, out, sizeof(out));
            CHECK_EQ_I(rc, L2S_RT_READLINK_FAKE);
        }
    }

    /*
     * 用户自己的普通符号链接**必须仍然正常**（rc == 0 → 调用方透传
     * 内核结果）。这是修复"伪造链接的 readlink 应失败"时最容易破坏的
     * 一点：一刀切地让 readlink 全部失败，就会把正常功能一起关掉。
     */
    {
        char plain_link[PATH_MAX], plain_tgt[PATH_MAX];
        sp(plain_link, sizeof(plain_link), "plain");
        CHECK(symlink("orig.txt", plain_link) == 0);
        n = readlink(plain_link, plain_tgt, sizeof(plain_tgt) - 1);
        CHECK(n > 0);
        if (n > 0) {
            plain_tgt[n] = '\0';
            rc = l2s_rt_rewrite_readlink(plain_link, plain_tgt, out, sizeof(out));
            CHECK_EQ_I(rc, 0);                   /* 不碰 */
        }
    }

    sandbox_drop();
}

/* ================================================================== */
/* A5. stat 补丁：伪造链接看起来像真硬链接                              */
/* ================================================================== */

static void t_stat_patch(void)
{
    l2s_config cfg = cfg_beside();
    char a[PATH_MAX], b[PATH_MAX], c[PATH_MAX];
    struct stat st;

    CASE("A5 stat 报出链长而不是 1，且不再是符号链接");
    sandbox_make("stat");
    require_l2s_init(&REAL_OPS, &cfg);
    l2s_rt_reset_stats();

    sp(a, sizeof(a), "s1");
    sp(b, sizeof(b), "s2");
    sp(c, sizeof(c), "s3");
    write_file(a, "body");
    CHECK_EQ_I(l2s_rt_link(a, b), 0);
    CHECK_EQ_I(l2s_rt_link(a, c), 0);

    /* 内核视角：符号链接，nlink 为 1 */
    CHECK(lstat(a, &st) == 0);
    CHECK(S_ISLNK(st.st_mode));
    CHECK_EQ_I(st.st_nlink, 1);

    /* 客户视角：普通文件，nlink 3 */
    l2s_rt_patch_stat(&st, a);
    CHECK(S_ISREG(st.st_mode));
    CHECK_EQ_I(st.st_nlink, 3);

    /* 普通文件不受影响 */
    {
        char plain[PATH_MAX];
        struct stat pst;
        sp(plain, sizeof(plain), "notalink");
        write_file(plain, "x");
        CHECK(lstat(plain, &pst) == 0);
        l2s_rt_patch_stat(&pst, plain);
        CHECK(S_ISREG(pst.st_mode));
        CHECK_EQ_I(pst.st_nlink, 1);
    }

    CHECK(l2s_rt_get_stats()->nlink_patched >= 1);
    sandbox_drop();
}

/* ================================================================== */
/* A5b/A5c. 目录项 d_type：必须与 stat 的伪装自洽（上游 #407 / #418）    */
/* ================================================================== */

/*
 * 【为什么必须单独测这一项】
 *
 * 伪造链接在磁盘上是**符号链接**，所以目录项流（getdents64 / readdir /
 * scandir）如实报 DT_LNK，而 lstat 经 l2s_rt_patch_stat 之后报 DT_REG。
 * 客户**同时看到两个互相矛盾的事实** —— pnpm / Turbopack 据此报
 * "Invalid symlink" 而构建失败（上游 #407 与 #418 两条独立 issue 同根）。
 *
 * 判据不是"看名字像不像中间层"，而是复用 probe_fake_link（看 target）。
 * 所以这里必须同时验证**真符号链接不被误改** —— 那才是这个修复最容易
 * 破坏的地方（用户自建的同名链接必须原样报 DT_LNK）。
 */
static void t_dirent_type(void)
{
    l2s_config cfg = cfg_beside();
    char a[PATH_MAX], b[PATH_MAX], real[PATH_MAX], decoy[PATH_MAX];
    char dir[PATH_MAX];
    char namebuf[64];

    CASE("A5b 目录项 d_type：伪造链接报普通文件，真符号链接不受影响");
    sandbox_make("dtype");
    require_l2s_init(&REAL_OPS, &cfg);
    l2s_rt_reset_stats();

    sp(a, sizeof(a), "f1");
    sp(b, sizeof(b), "f2");
    sp(real, sizeof(real), "real.lnk");
    write_file(a, "body");

    CHECK_EQ_I(l2s_rt_link(a, b), 0);
    /* 用户自建的普通符号链接（相对 target） */
    CHECK(symlink("f1", real) == 0);

    snprintf(dir, sizeof(dir), "%s", g_root);

    /* 伪造链接 → DT_REG（这就是本项修复的核心断言） */
    snprintf(namebuf, sizeof(namebuf), "%s", strrchr(a, '/') + 1);
    CHECK_EQ_I(l2s_rt_dirent_type(dir, namebuf), DT_REG);

    /* 第二个伪造链接同样 */
    snprintf(namebuf, sizeof(namebuf), "%s", strrchr(b, '/') + 1);
    CHECK_EQ_I(l2s_rt_dirent_type(dir, namebuf), DT_REG);

    /* ★ 真符号链接 → DT_UNKNOWN（表示"我不改"，调用方保留内核给的原值）★ */
    snprintf(namebuf, sizeof(namebuf), "%s", strrchr(real, '/') + 1);
    CHECK_EQ_I(l2s_rt_dirent_type(dir, namebuf), DT_UNKNOWN);

    /* 不存在的名字、目录自身都不该被认成伪造链接 */
    CHECK_EQ_I(l2s_rt_dirent_type(dir, "no-such-entry"), DT_UNKNOWN);
    CHECK_EQ_I(l2s_rt_dirent_type(dir, "."), DT_UNKNOWN);
    CHECK_EQ_I(l2s_rt_dirent_type(dir, ".."), DT_UNKNOWN);

    /* 带斜杠的"名字"是调用方给错了 —— 拒绝而非拼路径去 probe */
    snprintf(namebuf, sizeof(namebuf), "sub/../%s", strrchr(a, '/') + 1);
    CHECK_EQ_I(l2s_rt_dirent_type(dir, namebuf), DT_UNKNOWN);

    /* 关闭伪装后一律不改（诊断开关要真的生效） */
    l2s_rt_set_hide_symlink(0);
    snprintf(namebuf, sizeof(namebuf), "%s", strrchr(a, '/') + 1);
    CHECK_EQ_I(l2s_rt_dirent_type(dir, namebuf), DT_UNKNOWN);
    l2s_rt_set_hide_symlink(1);

    /* 未初始化/参数错时安全返回 */
    CHECK_EQ_I(l2s_rt_dirent_type(NULL, "x"), DT_UNKNOWN);
    CHECK_EQ_I(l2s_rt_dirent_type(dir, NULL), DT_UNKNOWN);

    (void)decoy;
    sandbox_drop();
}

/*
 * A5c. 裸 getdents64 结果缓冲的遍历（内核 linux_dirent64 布局）
 *
 * 【为什么用**手工构造**的缓冲测】
 * 这里测的是"按内核布局走缓冲"这段最容易静默出错的代码：写错偏移不会崩，
 * 只会改错字节（本项目对此有过教训 —— stx_mode 曾被当成 4 字节写）。
 * 手工构造能精确覆盖边界：reclen 为 0、reclen 超长，这些在真实目录里
 * 很难稳定造出来，而它们正是"越读/改错内存"的入口。
 */
static void t_dents64_buffer(void)
{
    l2s_config cfg = cfg_beside();
    char a[PATH_MAX], b[PATH_MAX], dir[PATH_MAX];
    const char *fa, *fb;
    unsigned char buf[512];
    long off = 0;
    int n;

    CASE("A5c getdents64 缓冲改写：只改伪造链接，损坏缓冲立即停手");
    sandbox_make("dents");
    require_l2s_init(&REAL_OPS, &cfg);

    sp(a, sizeof(a), "g1");
    sp(b, sizeof(b), "g2");
    write_file(a, "body");
    CHECK_EQ_I(l2s_rt_link(a, b), 0);
    snprintf(dir, sizeof(dir), "%s", g_root);
    fa = strrchr(a, '/') + 1;
    fb = strrchr(b, '/') + 1;

    /* 手工造两条 linux_dirent64：d_ino(0) d_off(8) d_reclen(16)
     * d_type(18) d_name(19)，reclen 按 8 字节对齐 */
    memset(buf, 0, sizeof(buf));
    {
        size_t nl = strlen(fa) + 1;
        unsigned short rl = (unsigned short)((19 + nl + 7) & ~(size_t)7);
        memcpy(buf + off + 16, &rl, 2);
        buf[off + 18] = DT_LNK;
        memcpy(buf + off + 19, fa, nl);
        off += rl;
    }
    {
        size_t nl = strlen(fb) + 1;
        unsigned short rl = (unsigned short)((19 + nl + 7) & ~(size_t)7);
        memcpy(buf + off + 16, &rl, 2);
        buf[off + 18] = DT_LNK;
        memcpy(buf + off + 19, fb, nl);
        off += rl;
    }

    n = l2s_rt_patch_dents64(dir, buf, off);
    CHECK_EQ_I(n, 2);
    CHECK_EQ_I(buf[18], DT_REG);
    {
        unsigned short rl1;
        memcpy(&rl1, buf + 16, 2);
        CHECK_EQ_I(buf[rl1 + 18], DT_REG);
    }

    /* 幂等：再跑一次不改任何东西（已不是 DT_LNK） */
    CHECK_EQ_I(l2s_rt_patch_dents64(dir, buf, off), 0);

    /* ★ 损坏缓冲必须立即停手 ★ */
    {
        unsigned char bad[64];
        unsigned short huge = 4096;

        /* reclen = 0 → 立刻 break（否则会死循环） */
        memset(bad, 0, sizeof(bad));
        CHECK_EQ_I(l2s_rt_patch_dents64(dir, bad, (long)sizeof(bad)), 0);

        /*
         * reclen 超出 len → break，且**不得改写**。
         *
         * ★ 这一条必须放一个**真实的伪造链接名** ★
         *
         * 本用例第一版只把 d_type 设成 DT_LNK 而 d_name 留空，结果这条
         * 断言**没有判别力**：即使把实现里的 `off + reclen > len` 越界
         * 检查删掉，空名字 probe 不到，照样返回 0 —— 实测注入缺陷后
         * 仍 PASS。钉子的价值全在"能区分正反例"，所以这里放真名字：
         * 若实现少了越界检查，它会继续走进下一条（off 已越界）并把
         * 这条文件名 probe 成功、改写 d_type → 断言立刻失败。
         */
        memset(bad, 0, sizeof(bad));
        memcpy(bad + 16, &huge, 2);
        bad[18] = DT_LNK;
        memcpy(bad + 19, fa, strlen(fa) + 1);   /* 真实伪造链接名 */
        CHECK_EQ_I(l2s_rt_patch_dents64(dir, bad, 32), 0);
        CHECK_EQ_I(bad[18], DT_LNK);
    }

    /* len <= 0 / NULL 一律安全返回 0 */
    CHECK_EQ_I(l2s_rt_patch_dents64(dir, buf, 0), 0);
    CHECK_EQ_I(l2s_rt_patch_dents64(dir, NULL, 64), 0);
    CHECK_EQ_I(l2s_rt_patch_dents64(NULL, buf, off), 0);

    sandbox_drop();
}

/* ================================================================== */
/* A6. 集中目录布局（DSHA 生产的 PROOT_L2S_DIR）                        */
/* ================================================================== */

static void t_central_dir(void)
{
    l2s_config cfg = cfg_central();
    char a[PATH_MAX], b[PATH_MAX], c[PATH_MAX], mid[PATH_MAX], final[PATH_MAX];
    char buf[256];
    struct stat st;
    int rc;

    CASE("A6 集中目录布局：中间层落在 PROOT_L2S_DIR 里，不在文件旁边");
    sandbox_make("central");
    cfg = cfg_central();           /* 沙箱换过了，重建 */
    require_l2s_init(&REAL_OPS, &cfg);
    l2s_rt_reset_stats();

    sp(a, sizeof(a), "f1");
    sp(b, sizeof(b), "f2");
    write_file(a, "central");

    CHECK_EQ_I(l2s_rt_link(a, b), 0);
    read_file(a, buf, sizeof(buf)); CHECK(strcmp(buf, "central") == 0);
    read_file(b, buf, sizeof(buf)); CHECK(strcmp(buf, "central") == 0);

    /* 中间层必须在集中目录里 */
    rc = l2s_make_paths_ex(&cfg, a, 1, 2, NULL, mid, final);
    CHECK_EQ_I(rc, L2S_OK);
    CHECK(strncmp(mid, cfg.l2s_dir, strlen(cfg.l2s_dir)) == 0);
    CHECK(lstat(mid, &st) == 0);
    CHECK(lstat(final, &st) == 0 && S_ISREG(st.st_mode));
    read_file(final, buf, sizeof(buf));
    CHECK(strcmp(buf, "central") == 0);

    /*
     * 必须再做一次链接。
     *
     * 这一条是被真实事故补上的：集中目录布局下，第二次 link() 依赖
     * l2s_classify() 能识别出第一种命名形状。曾经因为 scheme 配错，
     * 分类器不去解析它，resolve_final() 认不出数据文件，第二次链接
     * 直接失败 —— 而当时的 A6 只做了一次链接，完全没覆盖到，
     * 测试全绿却漏掉了这个必然失败的生产路径。
     */
    sp(c, sizeof(c), "f3");
    CHECK_EQ_I(l2s_rt_link(a, c), 0);
    read_file(c, buf, sizeof(buf));
    CHECK(strcmp(buf, "central") == 0);
    CHECK_EQ_I(l2s_rt_get_stats()->link_more, 1);

    /* 链长应报 3 */
    {
        struct stat cst;
        CHECK(lstat(a, &cst) == 0);
        l2s_rt_patch_stat(&cst, a);
        CHECK_EQ_I(cst.st_nlink, 3);
    }

    sandbox_drop();
}

/* ================================================================== */
/* A7. 两个客户路径互相链接（链的正常用法）                              */
/* ================================================================== */

static void t_link_from_fake(void)
{
    l2s_config cfg = cfg_beside();
    char a[PATH_MAX], b[PATH_MAX], c[PATH_MAX];
    char buf[256];
    struct stat st;

    CASE("A7 从一个已是伪造链接的路径再链接，仍走加链长分支");
    sandbox_make("fromfake");
    require_l2s_init(&REAL_OPS, &cfg);
    l2s_rt_reset_stats();

    sp(a, sizeof(a), "base");
    sp(b, sizeof(b), "one");
    sp(c, sizeof(c), "two");
    write_file(a, "shared-body");

    CHECK_EQ_I(l2s_rt_link(a, b), 0);   /* 首次 */
    CHECK_EQ_I(l2s_rt_link(b, c), 0);   /* b 已是伪造链接 -> 加链长 */

    read_file(a, buf, sizeof(buf)); CHECK(strcmp(buf, "shared-body") == 0);
    read_file(b, buf, sizeof(buf)); CHECK(strcmp(buf, "shared-body") == 0);
    read_file(c, buf, sizeof(buf)); CHECK(strcmp(buf, "shared-body") == 0);

    CHECK(lstat(a, &st) == 0);
    l2s_rt_patch_stat(&st, a);
    CHECK_EQ_I(st.st_nlink, 3);

    CHECK_EQ_I(l2s_rt_get_stats()->link_first, 1);
    CHECK_EQ_I(l2s_rt_get_stats()->link_more, 1);
    sandbox_drop();
}

/* ================================================================== */
/* A7b. 跨目录和混合路径下的链接与计数                                   */
/* ================================================================== */

static void t_relative_aliases(void)
{
    l2s_config cfg = cfg_beside();
    char cwd[PATH_MAX], absolute[PATH_MAX], deep[256] = "dst";
    char buf[32];
    struct stat st;
    int saved = open(".", O_RDONLY | O_DIRECTORY);

    CASE("A7b 相对跨目录、混合绝对路径和深目录中的别名可读且共享计数");
    if (saved < 0)
        exit(2);
    sandbox_make("relative");
    if (chdir(g_root) != 0 || getcwd(cwd, sizeof(cwd)) == NULL)
        exit(2);
    if (mkdir("src", 0700) != 0 || mkdir("dst", 0700) != 0)
        exit(2);
    for (int i = 0; i < 65; ++i) {
        strcat(deep, "/d");
        if (mkdir(deep, 0700) != 0)
            exit(2);
    }
    strcat(deep, "/alias");
    int n = snprintf(absolute, sizeof(absolute), "%s/dst/absolute", cwd);
    if (n < 0 || (size_t)n >= sizeof(absolute))
        exit(2);

    require_l2s_init(&REAL_OPS, &cfg);
    write_file("src/a", "same-body");
    CHECK_EQ_I(l2s_rt_link("src/a", "dst/relative"), 0);
    CHECK_EQ_I(l2s_rt_link("dst/relative", absolute), 0);
    CHECK_EQ_I(l2s_rt_link("src/a", deep), 0);
    const char *aliases[] = { "src/a", "dst/relative", absolute, deep };
    for (size_t i = 0; i < sizeof(aliases) / sizeof(aliases[0]); ++i) {
        read_file(aliases[i], buf, sizeof(buf));
        CHECK(strcmp(buf, "same-body") == 0);
        if (lstat(aliases[i], &st) == 0) {
            l2s_rt_patch_stat(&st, aliases[i]);
            CHECK_EQ_I(st.st_nlink, 4);
        } else {
            CHECK(0);
        }
    }
    n = snprintf(absolute, sizeof(absolute), "%s/dst/first", cwd);
    if (n < 0 || (size_t)n >= sizeof(absolute))
        exit(2);
    write_file("src/first", "first-body");
    CHECK_EQ_I(l2s_rt_link("src/first", absolute), 0);
    read_file(absolute, buf, sizeof(buf));
    CHECK(strcmp(buf, "first-body") == 0);

    /* Parent components at the destination cannot be reversed by adding
     * another '..'. The fallback still links to the original file. */
    CHECK_EQ_I(l2s_rt_link("src/a", "dst/../dst/parent"), 0);
    read_file("dst/parent", buf, sizeof(buf));
    CHECK(strcmp(buf, "same-body") == 0);
    CHECK_EQ_I(l2s_rt_unlink("dst/relative"), 0);
    CHECK(lstat("dst/relative", &st) == -1 && errno == ENOENT);
    read_file("dst/parent", buf, sizeof(buf));
    CHECK(strcmp(buf, "same-body") == 0);
    if (lstat("src/a", &st) == 0) {
        l2s_rt_patch_stat(&st, "src/a");
        CHECK_EQ_I(st.st_nlink, 4);
    } else {
        CHECK(0);
    }
    /* One lexical component leads to a directory two levels deep. */
    if (symlink("dst/d", "outdir") != 0)
        exit(2);
    CHECK_EQ_I(l2s_rt_link("src/a", "outdir/symlink-parent"), 0);
    read_file("dst/d/symlink-parent", buf, sizeof(buf));
    CHECK(strcmp(buf, "same-body") == 0);
    CHECK_EQ_I(l2s_rt_unlink("outdir/symlink-parent"), 0);
    CHECK(lstat("dst/d/symlink-parent", &st) == -1 && errno == ENOENT);
    if (lstat("src/a", &st) == 0) {
        l2s_rt_patch_stat(&st, "src/a");
        CHECK_EQ_I(st.st_nlink, 4);
    } else {
        CHECK(0);
    }
    /* First publication must handle a symlink below an ordinary component,
     * not just a destination whose first directory is a symlink. */
    if (symlink("d/d", "dst/jump") != 0)
        exit(2);
    write_file("src/nested", "nested-body");
    CHECK_EQ_I(l2s_rt_link("src/nested", "dst/jump/first-alias"), 0);
    read_file("src/nested", buf, sizeof(buf));
    CHECK(strcmp(buf, "nested-body") == 0);
    read_file("dst/d/d/first-alias", buf, sizeof(buf));
    CHECK(strcmp(buf, "nested-body") == 0);
    if (lstat("dst/jump/first-alias", &st) == 0) {
        l2s_rt_patch_stat(&st, "dst/jump/first-alias");
        CHECK_EQ_I(st.st_nlink, 2);
    } else {
        CHECK(0);
    }
    if (fchdir(saved) != 0)
        exit(2);
    close(saved);
    sandbox_drop();
}

static const char *fault_read_path;
enum mid_read_fault { READ_EMPTY, READ_NO_ERRNO, READ_FULL, READ_EMBEDDED_NUL };
static enum mid_read_fault mid_read_fault;

static ssize_t fault_mid_readlink(const char *path, char *target, size_t size)
{
    if (strcmp(path, fault_read_path) != 0)
        return readlink(path, target, size);
    if (mid_read_fault == READ_NO_ERRNO)
        return -1; /* Deliberately leave the incoming errno unchanged. */
    errno = 0;
    if (mid_read_fault == READ_FULL) {
        memset(target, 'a', size);
        return (ssize_t)size;
    }
    if (mid_read_fault == READ_EMBEDDED_NUL) {
        ssize_t len = readlink(path, target, size);
        if (len < 0)
            return len;
        if (size - (size_t)len < 2) {
            errno = ENOSPC;
            return -1;
        }
        target[len] = '\0';
        target[len + 1] = 'x';
        return len + 2;
    }
    return 0;
}

static void t_invalid_mid_target(void)
{
    l2s_config cfg = cfg_beside();
    l2s_rt_ops ops = REAL_OPS;
    char a[PATH_MAX], b[PATH_MAX], c[PATH_MAX], mid[PATH_MAX], final[PATH_MAX];
    struct stat st;

    CASE("A7c 异常的中间层读取结果报错，不发布新别名");
    sandbox_make("empty-mid");
    sp(a, sizeof(a), "a");
    sp(b, sizeof(b), "b");
    sp(c, sizeof(c), "c");
    write_file(a, "body");
    CHECK_EQ_I(l2s_rt_init(&REAL_OPS, &cfg), 0);
    CHECK_EQ_I(l2s_rt_link(a, b), 0);
    CHECK_EQ_I(l2s_make_paths_ex(&cfg, a, 1, 2, NULL, mid, final), L2S_OK);
    fault_read_path = mid;
    ops.readlink = fault_mid_readlink;
    CHECK_EQ_I(l2s_rt_init(&ops, &cfg), 0);
    const struct {
        enum mid_read_fault fault;
        int error;
    } cases[] = {
        { READ_EMPTY, -EINVAL },
        { READ_NO_ERRNO, -EIO },
        { READ_FULL, -ENAMETOOLONG },
        { READ_EMBEDDED_NUL, -EINVAL },
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        mid_read_fault = cases[i].fault;
        CHECK_EQ_I(l2s_rt_link(b, c), cases[i].error);
        CHECK(lstat(c, &st) == -1 && errno == ENOENT);
    }
    CHECK_EQ_I(l2s_rt_init(&REAL_OPS, &cfg), 0);
    fault_read_path = NULL;
    if (lstat(a, &st) == 0) {
        l2s_rt_patch_stat(&st, a);
        CHECK_EQ_I(st.st_nlink, 2);
    } else {
        CHECK(0);
    }
    sandbox_drop();
}

static const char *fault_lstat_path;
static unsigned fault_lstat_calls;
static unsigned fault_lstat_at;

static int fault_link_lstat(const char *path, struct stat *st)
{
    if (strcmp(path, fault_lstat_path) == 0 && ++fault_lstat_calls == fault_lstat_at)
        return -1; /* Do not set errno. */
    return lstat(path, st);
}

static void t_destination_probe_failure(void)
{
    l2s_config cfg = cfg_beside();
    l2s_rt_ops ops = REAL_OPS;
    char src[PATH_MAX], dst[PATH_MAX], contents[32];
    struct stat st;

    CASE("A7d 目标探测或源复核未给出错误码时拒绝建链");
    sandbox_make("destination-probe");
    sp(src, sizeof(src), "source");
    sp(dst, sizeof(dst), "destination");
    write_file(src, "ordinary payload");
    ops.lstat = fault_link_lstat;
    CHECK_EQ_I(l2s_rt_init(&ops, &cfg), 0);
    for (unsigned i = 0; i < 3; ++i) {
        fault_lstat_path = i == 0 ? dst : src;
        /* Source lstat is called once for input, once for classification,
         * and once more just before the first source rename. */
        fault_lstat_at = i == 2 ? 3 : 1;
        fault_lstat_calls = 0;
        errno = ENOENT;
        CHECK_EQ_I(l2s_rt_link(src, dst), -EIO);
        CHECK_EQ_I(fault_lstat_calls, fault_lstat_at);
        CHECK(lstat(src, &st) == 0 && S_ISREG(st.st_mode) && st.st_nlink == 1);
        CHECK(lstat(dst, &st) == -1 && errno == ENOENT);
        read_file(src, contents, sizeof(contents));
        CHECK(strcmp(contents, "ordinary payload") == 0);
    }
    CHECK_EQ_I(l2s_rt_init(&REAL_OPS, &cfg), 0);
    fault_lstat_path = NULL;
    sandbox_drop();
}

/* A8. 目录不能被链接。 */
static void t_dir_refused(void)
{
    l2s_config cfg = cfg_beside();
    char d[PATH_MAX], l[PATH_MAX];
    int rc;

    CASE("A8 目录链接被拒（EPERM），与真实 link(2) 一致");
    sandbox_make("dirref");
    require_l2s_init(&REAL_OPS, &cfg);

    sp(d, sizeof(d), "adir");
    sp(l, sizeof(l), "alink");
    CHECK(mkdir(d, 0700) == 0);

    rc = l2s_rt_link(d, l);
    CHECK_EQ_I(rc, -EPERM);
    sandbox_drop();
}

/* ================================================================== */
/* A9. 非伪造路径一律透传                                               */
/* ================================================================== */

static void t_passthru(void)
{
    l2s_config cfg = cfg_beside();
    char a[PATH_MAX];
    struct stat st;

    CASE("A9 非伪造路径的 unlink/rename 透传；link 则是模拟入口");
    sandbox_make("pass");
    require_l2s_init(&REAL_OPS, &cfg);
    l2s_rt_reset_stats();

    sp(a, sizeof(a), "ordinary");
    write_file(a, "z");

    /*
     * 先厘清语义，早先这里的断言写反了：
     *
     *   - unlink / rename 一个**普通**文件：与 l2s 无关，透传。
     *   - link 一个普通文件：这**正是** l2s 的入口 —— 要把它改造成
     *     伪造硬链接。所以它必须被接管，返回 0 而不是透传。
     *
     * 把 link 也断言成透传，等于要求整个模拟层不工作。
     */
    {
        char dst[PATH_MAX];
        sp(dst, sizeof(dst), "ordinary2");

        CHECK_EQ_I(l2s_rt_unlink(a), L2S_RT_PASSTHRU);   /* 还没建链，透传 */
        CHECK_EQ_I(l2s_rt_rename(a, dst), L2S_RT_PASSTHRU);

        /* 透传不该改动文件 */
        CHECK(lstat(a, &st) == 0 && S_ISREG(st.st_mode));
        CHECK_EQ_I((long)l2s_rt_get_stats()->link_first, 0);
        CHECK_EQ_I((long)l2s_rt_get_stats()->nlink_patched, 0);

        /* 现在正式建链：这一步必须被接管 */
        CHECK_EQ_I(l2s_rt_link(a, dst), 0);
        CHECK_EQ_I((long)l2s_rt_get_stats()->link_first, 1);

        /* 建完之后 a 变成伪造链接，此时 unlink 才该被接管 */
        CHECK_EQ_I(l2s_rt_unlink(a), 0);
    }
    sandbox_drop();
}

/* ================================================================== */
/* A10. 未初始化 / 未启用时全部透传                                     */
/* ================================================================== */

static void t_disabled(void)
{
    char a[PATH_MAX];

    CASE("A10 关闭后所有操作透传（安全默认值）");
    sandbox_make("disabled");

    /*
     * 前面的用例已经 init 过，g_enabled 是 1。要测「未启用」这条路，
     * 必须先显式 shutdown —— 否则这条断言测的是前一个用例的残留状态。
     */
    l2s_rt_shutdown();
    sp(a, sizeof(a), "whatever");
    write_file(a, "q");

    {
        char dst[PATH_MAX];
        sp(dst, sizeof(dst), "whatever2");
        CHECK_EQ_I(l2s_rt_enabled(), 0);
        CHECK_EQ_I(l2s_rt_link(a, dst), L2S_RT_PASSTHRU);
        CHECK_EQ_I(l2s_rt_unlink(a), L2S_RT_PASSTHRU);
    }
    {
        l2s_config back = cfg_beside();
        require_l2s_init(&REAL_OPS, &back);   /* 复位，免得影响后续用例 */
    }
    sandbox_drop();
}

/* ================================================================== */
/* B. 故障注入：内存 FS                                                */
/* ================================================================== */

/*
 * 一个极小的内存 FS，只够模拟符号链接与目录项。用途是精确制造错误，
 * 这些错误在真实 f2fs 上很难触发（例如 ENOSPC、rename 失败）。
 */
#define MFS_MAX 64

typedef struct {
    char name[128];      /* 仅 basename */
    ino_t ino;           /* 改名保留身份；同名重新创建则换 inode。 */
    int is_link;
    char target[256];    /* is_link 时为链接目标，否则为内容 */
} mfs_ent;

static mfs_ent g_mfs[MFS_MAX];
static int g_mfs_n;
static ino_t g_mfs_next_ino;
static int g_fail_on;       /* 让指定操作失败 */
static int g_fail_errno;
static const char *g_fail_unlink_path;
static const char *g_late_target;
static int g_fail_unlink_hits;
static int g_write_small_calls;

#define FAIL_RENAME 1
#define FAIL_SYMLINK 2
#define FAIL_LSTAT 3
#define FAIL_WRITE_SMALL 4

static mfs_ent *mfs_find(const char *path)
{
    const char *b = strrchr(path, '/');
    int i;
    b = b == NULL ? path : b + 1;
    for (i = 0; i < g_mfs_n; i++)
        if (strcmp(g_mfs[i].name, b) == 0)
            return &g_mfs[i];
    return NULL;
}

static mfs_ent *mfs_add(const char *path)
{
    mfs_ent *e;
    const char *b = strrchr(path, '/');
    if (g_mfs_n >= MFS_MAX)
        return NULL;
    e = &g_mfs[g_mfs_n++];
    b = b == NULL ? path : b + 1;
    snprintf(e->name, sizeof(e->name), "%s", b);
    e->ino = ++g_mfs_next_ino;
    e->is_link = 0;
    e->target[0] = '\0';
    return e;
}

static int mfs_has_small(const char *p);

static int mfs_lstat(const char *p, struct stat *st)
{
    mfs_ent *e;
    if (g_fail_on == FAIL_LSTAT) { errno = g_fail_errno; return -1; }
    e = mfs_find(p);
    if (e == NULL && !mfs_has_small(p)) { errno = ENOENT; return -1; }
    memset(st, 0, sizeof(*st));
    st->st_mode = e != NULL && e->is_link ? S_IFLNK : S_IFREG;
    st->st_ino = e != NULL ? e->ino : 0;
    st->st_nlink = 1;
    return 0;
}

static int mfs_symlink(const char *t, const char *l)
{
    mfs_ent *e;
    if (g_fail_on == FAIL_SYMLINK) { errno = g_fail_errno; return -1; }
    if (mfs_find(l) != NULL) { errno = EEXIST; return -1; }
    if (g_late_target != NULL && strcmp(l, g_late_target) == 0) {
        e = mfs_add(l);
        if (e == NULL) { errno = ENOSPC; return -1; }
        memcpy(e->target, "late target", sizeof("late target"));
        errno = EEXIST;
        return -1;
    }
    e = mfs_add(l);
    if (e == NULL) { errno = ENOSPC; return -1; }
    e->is_link = 1;
    snprintf(e->target, sizeof(e->target), "%s", t);
    return 0;
}

static void mfs_remove(mfs_ent *e)
{
    int i = (int)(e - g_mfs);

    memmove(&g_mfs[i], &g_mfs[i + 1],
            (size_t)(g_mfs_n - i - 1) * sizeof(g_mfs[0]));
    g_mfs_n--;
}

static int mfs_rename(const char *o, const char *n)
{
    const char *b = strrchr(n, '/');
    mfs_ent *e, *dst;

    if (g_fail_on == FAIL_RENAME) { errno = g_fail_errno; return -1; }
    e = mfs_find(o);
    if (e == NULL) { errno = ENOENT; return -1; }
    dst = mfs_find(n);
    if (dst == e)
        return 0;
    if (dst != NULL) {
        /* 在同一次回调内替换目标；数组压缩后重新定位源。 */
        mfs_remove(dst);
        e = mfs_find(o);
    }
    snprintf(e->name, sizeof(e->name), "%s", b == NULL ? n : b + 1);
    return 0;
}

static int mfs_unlink_small(const char *p);

static int mfs_unlink(const char *p)
{
    mfs_ent *e = mfs_find(p);
    if (g_fail_unlink_path != NULL && strcmp(p, g_fail_unlink_path) == 0) {
        g_fail_unlink_hits++;
        errno = g_fail_errno;
        return -1;
    }
    if (e == NULL)
        return mfs_unlink_small(p);
    mfs_remove(e);
    return 0;
}

static ssize_t mfs_readlink(const char *p, char *b, size_t s)
{
    mfs_ent *e = mfs_find(p);
    size_t n;
    if (e == NULL || !e->is_link) { errno = EINVAL; return -1; }
    n = strlen(e->target);
    if (n > s) n = s;
    memcpy(b, e->target, n);
    return (ssize_t)n;
}

/* 该 mock 只存 basename；跟随链接以检查客户名字能否读到数据。 */
static const mfs_ent *mfs_follow(const char *p)
{
    for (int i = 0; i < MFS_MAX; i++) {
        const mfs_ent *e = mfs_find(p);
        if (e == NULL || !e->is_link)
            return e;
        p = e->target;
    }
    return NULL;
}

static int mfs_access(const char *p, int m)
{
    (void)m;
    if (mfs_follow(p) == NULL) { errno = ENOENT; return -1; }
    return 0;
}

static int mfs_has_content(const char *p, const char *text)
{
    const mfs_ent *e = mfs_follow(p);
    return e != NULL && strcmp(e->target, text) == 0;
}

/* 内存 FS 的旁路小文件：单独一张表，避免与目录项混淆 */
#define MFS_SMALL_MAX 32
typedef struct { char name[128]; char data[32]; size_t len; } mfs_small;
static mfs_small g_small[MFS_SMALL_MAX];
static int g_small_n;

static mfs_small *small_find(const char *p)
{
    const char *b = strrchr(p, '/');
    int i;
    b = b == NULL ? p : b + 1;
    for (i = 0; i < g_small_n; i++)
        if (strcmp(g_small[i].name, b) == 0)
            return &g_small[i];
    return NULL;
}

static int mfs_has_small(const char *p)
{
    return small_find(p) != NULL;
}

static int mfs_unlink_small(const char *p)
{
    mfs_small *e = small_find(p);
    if (e != NULL) {
        *e = g_small[--g_small_n];
        return 0;
    }
    errno = ENOENT;
    return -1;
}

static int mfs_read_small(const char *p, char *buf, size_t bufsz, size_t *out_len)
{
    mfs_small *e = small_find(p);
    if (e == NULL)
        return -ENOENT;
    if (e->len + 1 > bufsz)
        return -ENAMETOOLONG;
    memcpy(buf, e->data, e->len);
    buf[e->len] = '\0';
    *out_len = e->len;
    return 0;
}

static int mfs_write_small(const char *p, const char *buf, size_t len)
{
    mfs_small *e = small_find(p);
    g_write_small_calls++;
    if (e == NULL) {
        const char *b = strrchr(p, '/');
        if (g_small_n >= MFS_SMALL_MAX)
            return -ENOSPC;
        e = &g_small[g_small_n++];
        b = b == NULL ? p : b + 1;
        snprintf(e->name, sizeof(e->name), "%s", b);
        e->len = 0;
    }
    /* 文件可能已创建，但写入失败；回调只返回错误，不设置 errno。 */
    if (g_fail_on == FAIL_WRITE_SMALL)
        return -ENOSPC;
    if (len >= sizeof(e->data))
        return -ENAMETOOLONG;
    memcpy(e->data, buf, len);
    e->len = len;
    return 0;
}

static const l2s_rt_ops MFS_OPS = {
    mfs_lstat, mfs_symlink, mfs_rename, mfs_unlink, mfs_readlink, mfs_access,
    mfs_read_small, mfs_write_small,
    NULL    /* update_small：保持既有断言（回退路径）不变 */
};

static void mfs_reset(void)
{
    memset(g_mfs, 0, sizeof(g_mfs));
    g_mfs_n = 0;
    g_mfs_next_ino = 0;
    memset(g_small, 0, sizeof(g_small));
    g_small_n = 0;
    g_fail_on = 0;
    g_fail_errno = 0;
    g_fail_unlink_path = NULL;
    g_late_target = NULL;
    g_fail_unlink_hits = 0;
    g_write_small_calls = 0;
}

/* ================================================================== */
/* B1. 首次链接时 rename 失败 -> 报错且不留残骸                          */
/* ================================================================== */

static void t_fail_rename(void)
{
    l2s_config cfg = L2S_CONFIG_DEFAULT;
    int rc;

    CASE("B1 首次链接中 rename 失败：如实上抛 errno，不当成功");
    mfs_reset();
    cfg.l2s_dir = NULL;
    require_l2s_init(&MFS_OPS, &cfg);

    mfs_add("/w/a");
    g_fail_on = FAIL_RENAME;
    g_fail_errno = ENOSPC;

    rc = l2s_rt_link("/w/a", "/w/b");
    CHECK_EQ_I(rc, -ENOSPC);
    CHECK_EQ_I(g_mfs_n, 1);   /* 没有留下中间层或数据文件 */

    g_fail_errno = 0;
    CHECK_EQ_I(l2s_rt_link("/w/a", "/w/b"), -EIO);
    CHECK_EQ_I(g_mfs_n, 1);
    CHECK(mfs_find("/w/a") != NULL && mfs_find("/w/b") == NULL);
}

/* ================================================================== */
/* B2. 中间层建链失败 -> 回滚，原文件回到原位                            */
/* ================================================================== */

static void t_rollback_symlink(void)
{
    l2s_config cfg = L2S_CONFIG_DEFAULT;
    mfs_ent *e;
    int rc;

    CASE("B2 中间层 symlink 失败：数据文件被搬回原位，客户文件不丢");
    mfs_reset();
    cfg.l2s_dir = NULL;
    require_l2s_init(&MFS_OPS, &cfg);

    mfs_add("/w/a");
    g_fail_on = FAIL_SYMLINK;
    g_fail_errno = EACCES;

    rc = l2s_rt_link("/w/a", "/w/b");
    CHECK_EQ_I(rc, -EACCES);
    g_fail_errno = 0;
    CHECK_EQ_I(l2s_rt_link("/w/a", "/w/b"), -EIO);
    CHECK_EQ_I(g_mfs_n, 1);

    /* 关键：原始数据必须回到 /w/a，不能因为中途失败而丢文件 */
    e = mfs_find("/w/a");
    CHECK(e != NULL);
    g_fail_on = 0;
    if (e != NULL) {
        struct stat st;
        CHECK_EQ_I(mfs_lstat("/w/a", &st), 0);
        CHECK(S_ISREG(st.st_mode));   /* 还是那个普通文件，不是悬空链接 */
    }
}

/* ================================================================== */
/* B3. 链已损坏时的 unlink 不报错（反正是要删的）                        */
/* ================================================================== */

static void t_broken_chain(void)
{
    l2s_config cfg = L2S_CONFIG_DEFAULT;
    int rc;

    CASE("B3 链损坏时 unlink 仍能删掉客户路径，不把错误甩给用户");
    mfs_reset();
    cfg.l2s_dir = NULL;
    require_l2s_init(&MFS_OPS, &cfg);

    /* 建一个指向不存在中间层的悬空链接 */
    CHECK_EQ_I(mfs_symlink("/w/.l2s.gone0001", "/w/broken"), 0);

    rc = l2s_rt_unlink("/w/broken");
    CHECK_EQ_I(rc, 0);
    CHECK(mfs_find("/w/broken") == NULL);
}

/* ================================================================== */
/* B4. 链接数上溢                                                      */
/* ================================================================== */

static void t_nlink_overflow(void)
{
    l2s_config cfg = L2S_CONFIG_DEFAULT;
    int rc;

    CASE("B4 链接数达到 9999 上限时拒绝再加，返回 EMLINK");
    mfs_reset();
    cfg.l2s_dir = NULL;
    require_l2s_init(&MFS_OPS, &cfg);

    /* 搭一条链：中间层 -> 数据文件，客户路径 -> 中间层 */
    CHECK_EQ_I(mfs_symlink("/w/.l2s.a0001.0002", "/w/.l2s.a0001"), 0);
    CHECK_EQ_I(mfs_symlink("/w/.l2s.a0001", "/w/a"), 0);
    /* 旁路计数已经写满 */
    CHECK_EQ_I(mfs_write_small("/w/.l2s.a0001.0002.cnt", "9999", 4), 0);

    rc = l2s_rt_link("/w/a", "/w/b");
    CHECK_EQ_I(rc, -EMLINK);
}

/* B5-B9 都使用运行时建立的链，以及可经客户名字读取的真实 mock 内容。 */
#define MFS_MID "/w/.l2s.a0001"
#define MFS_FINAL MFS_MID ".0002"
#define MFS_CNT MFS_FINAL ".cnt"
#define MFS_PAYLOAD "original payload"

static void mfs_link_fixture(void)
{
    l2s_config cfg = cfg_beside();
    mfs_ent *e;

    mfs_reset();
    require_l2s_init(&MFS_OPS, &cfg);
    l2s_rt_reset_stats();
    e = mfs_add("/w/a");
    CHECK(e != NULL);
    if (e != NULL)
        memcpy(e->target, MFS_PAYLOAD, sizeof(MFS_PAYLOAD));
}

static void mfs_check_count(const char *expected)
{
    char buf[32];
    size_t len;
    int rc = mfs_read_small(MFS_CNT, buf, sizeof(buf), &len);

    CHECK_EQ_I(rc, 0);
    if (rc == 0)
        CHECK(strcmp(buf, expected) == 0);
}

static void mfs_bind_pair(void)
{
    mfs_link_fixture();
    CHECK_EQ_I(l2s_rt_link("/w/a", "/w/b"), 0);
    CHECK(mfs_has_content("/w/a", MFS_PAYLOAD));
    CHECK(mfs_has_content("/w/b", MFS_PAYLOAD));
    mfs_check_count("2");
}

static void t_first_count_write_failed(void)
{
    struct stat st;

    CASE("B5 首次写 .cnt 返回 -ENOSPC：用返回值而非 errno，恢复原内容");
    mfs_link_fixture();
    g_fail_on = FAIL_WRITE_SMALL;
    errno = EBUSY;
    /* 代号探测还会产生 ENOENT；无论是哪一个都不是写入失败的错误。 */
    CHECK_EQ_I(l2s_rt_link("/w/a", "/w/b"), -ENOSPC);
    CHECK_EQ_I(g_write_small_calls, 1);
    CHECK(mfs_lstat("/w/a", &st) == 0 && S_ISREG(st.st_mode));
    CHECK(mfs_has_content("/w/a", MFS_PAYLOAD));
    CHECK(mfs_find("/w/b") == NULL);
    CHECK_EQ_I(g_mfs_n, 1);
    CHECK_EQ_I(g_small_n, 0);  /* 可能创建了空旁路，回滚一并清掉 */
}

static void t_unlink_guest_failed(void)
{
    int writes;

    CASE("B6 客户名字 unlink 失败：不更新 .cnt，两个名字都仍可读");
    mfs_bind_pair();
    writes = g_write_small_calls;
    g_fail_unlink_path = "/w/b";
    g_fail_errno = EACCES;
    CHECK_EQ_I(l2s_rt_unlink("/w/b"), -EACCES);
    CHECK_EQ_I(g_fail_unlink_hits, 1);
    g_fail_errno = 0;
    errno = ENOENT;
    CHECK_EQ_I(l2s_rt_unlink("/w/b"), -EIO);
    CHECK_EQ_I(g_fail_unlink_hits, 2);
    CHECK_EQ_I(g_write_small_calls, writes);
    g_fail_errno = EACCES;
    CHECK(mfs_has_content("/w/a", MFS_PAYLOAD));
    CHECK(mfs_has_content("/w/b", MFS_PAYLOAD));
    CHECK(mfs_find(MFS_MID) != NULL);
    CHECK(mfs_find(MFS_FINAL) != NULL);
    mfs_check_count("2");

    /* 删掉另一个名字后，剩余的 b 即使再次被拒也不能触发回收。 */
    CHECK_EQ_I(l2s_rt_unlink("/w/a"), 0);
    CHECK_EQ_I(l2s_rt_unlink("/w/b"), -EACCES);
    CHECK(mfs_has_content("/w/b", MFS_PAYLOAD));
    mfs_check_count("1");
}

static int g_update_small_calls;

static int mfs_failed_update_small(const char *path, int delta, unsigned int *out)
{
    g_update_small_calls++;
    CHECK(strcmp(path, MFS_CNT) == 0);
    CHECK_EQ_I(delta, -1);
    CHECK(mfs_find("/w/b") == NULL);
    *out = 0;  /* 失败时不能信任输出值，也不能据此回收。 */
    return -EIO;
}

static void t_unlink_count_update_failed(void)
{
    l2s_config cfg = cfg_beside();
    l2s_rt_ops ops = MFS_OPS;

    CASE("B7 客户名字删除后 .cnt 更新失败：unlink 成功，剩余名字仍可读");
    for (int use_update = 0; use_update <= 1; use_update++) {
        int writes;

        mfs_bind_pair();
        writes = g_write_small_calls;
        g_update_small_calls = 0;
        if (use_update) {
            ops.update_small = mfs_failed_update_small;
            require_l2s_init(&ops, &cfg);
        } else {
            g_fail_on = FAIL_WRITE_SMALL;
        }

        CHECK_EQ_I(l2s_rt_unlink("/w/b"), 0);
        CHECK_EQ_I(g_update_small_calls, use_update);
        CHECK_EQ_I(g_write_small_calls, writes + (use_update ? 0 : 1));
        CHECK(mfs_find("/w/b") == NULL);
        CHECK(mfs_has_content("/w/a", MFS_PAYLOAD));
        CHECK(mfs_find(MFS_MID) != NULL);
        CHECK(mfs_find(MFS_FINAL) != NULL);
        mfs_check_count("2");
        l2s_rt_shutdown();
    }
}

static void t_unlink_mid_cleanup_failed(void)
{
    CASE("B8 最后一条名字已删除：中间层回收失败时保留数据和 .cnt");
    mfs_bind_pair();
    CHECK_EQ_I(l2s_rt_unlink("/w/b"), 0);
    g_fail_unlink_path = MFS_MID;
    g_fail_errno = EACCES;
    CHECK_EQ_I(l2s_rt_unlink("/w/a"), 0);
    CHECK_EQ_I(g_fail_unlink_hits, 1);
    CHECK(mfs_find("/w/a") == NULL);
    CHECK(mfs_has_content(MFS_MID, MFS_PAYLOAD));
    mfs_check_count("0");
}

static void t_unlink_final_already_missing(void)
{
    CASE("B9 最后一条名字已删除：数据已不存在时仍回收 .cnt");
    mfs_bind_pair();
    CHECK_EQ_I(l2s_rt_unlink("/w/b"), 0);
    CHECK_EQ_I(mfs_unlink(MFS_FINAL), 0);
    CHECK_EQ_I(l2s_rt_unlink("/w/a"), 0);
    CHECK(mfs_find("/w/a") == NULL);
    CHECK(mfs_find(MFS_MID) == NULL);
    CHECK(small_find(MFS_CNT) == NULL);
}

static void t_first_link_skips_orphans(void)
{
    mfs_ent *orphan;

    CASE("B10 有孤儿数据或计数的代号不能被首次建链复用");
    mfs_link_fixture();
    orphan = mfs_add(MFS_FINAL);
    CHECK(orphan != NULL);
    if (orphan != NULL)
        memcpy(orphan->target, "keep", sizeof("keep"));
    CHECK_EQ_I(mfs_write_small("/w/.l2s.a0002.0002.cnt", "0", 1), 0);
    CHECK_EQ_I(l2s_rt_link("/w/a", "/w/b"), 0);
    CHECK(mfs_has_content(MFS_FINAL, "keep"));
    CHECK(mfs_find("/w/.l2s.a0003") != NULL);
    CHECK(mfs_find(MFS_MID) == NULL);
    CHECK(small_find("/w/.l2s.a0002.0002.cnt") != NULL);
    CHECK(mfs_has_content("/w/a", MFS_PAYLOAD));
    CHECK(mfs_has_content("/w/b", MFS_PAYLOAD));
}

static void t_first_link_existing_target(void)
{
    struct stat st;

    CASE("B11 目标已存在：不移动源文件，也不写 .cnt");
    mfs_link_fixture();
    CHECK(mfs_add("/w/b") != NULL);
    CHECK_EQ_I(l2s_rt_link("/w/a", "/w/b"), -EEXIST);
    CHECK(mfs_lstat("/w/a", &st) == 0 && S_ISREG(st.st_mode));
    CHECK(mfs_has_content("/w/a", MFS_PAYLOAD));
    CHECK_EQ_I(g_write_small_calls, 0);
    CHECK_EQ_I(g_mfs_n, 2);
}

static void t_first_link_late_target(void)
{
    CASE("B12 发布目标时发生 EEXIST：保留已公开的源链，只撤回新引用");
    mfs_link_fixture();
    g_late_target = "/w/b";
    CHECK_EQ_I(l2s_rt_link("/w/a", "/w/b"), -EEXIST);
    CHECK(mfs_has_content("/w/b", "late target"));
    CHECK(mfs_has_content("/w/a", MFS_PAYLOAD));
    CHECK(mfs_find(MFS_MID) != NULL);
    CHECK(mfs_find(MFS_FINAL) != NULL);
    mfs_check_count("1");
    CHECK_EQ_I(l2s_rt_unlink("/w/a"), 0);
    CHECK(mfs_has_content("/w/b", "late target"));
    CHECK(mfs_find(MFS_MID) == NULL && mfs_find(MFS_FINAL) == NULL);
    CHECK(small_find(MFS_CNT) == NULL);
}

/* B13-B15：只在私有内存 FS 中切换操作，不依赖线程调度或定时等待。 */
static ino_t mfs_inode(const char *path)
{
    const mfs_ent *e = mfs_find(path);

    return e != NULL ? e->ino : 0;
}

static void mfs_check_payload(const char *path, const char *text, ino_t ino)
{
    const mfs_ent *e = mfs_follow(path);

    CHECK(e != NULL && e->ino == ino);
    CHECK(e != NULL && strcmp(e->target, text) == 0);
}

static void mfs_check_new_count_two(const char *path)
{
    const mfs_small *e = small_find(path);

    CHECK(e != NULL && e->len == 1 && e->data[0] == '2');
}

static int g_publish_b_calls;
static ino_t g_publish_mid_ino, g_winner_b_ino;

static int mfs_compete_on_publish(const char *target, const char *path)
{
    if (strcmp(path, "/w/b") == 0 && ++g_publish_b_calls == 1) {
        /* 外层已发布 a，尚未发布 b。内层在同一代上完成真正的加链。 */
        CHECK(mfs_find("/w/b") == NULL);
        CHECK(mfs_has_content("/w/a", MFS_PAYLOAD));
        g_publish_mid_ino = mfs_inode(MFS_MID);
        mfs_check_count("2");      /* a + 外层预留 */
        CHECK_EQ_I(l2s_rt_link("/w/a", "/w/b"), 0);
        g_winner_b_ino = mfs_inode("/w/b");
        CHECK(g_winner_b_ino != 0);
        mfs_check_count("3");      /* a + 内层 b + 外层预留 */
    }
    /* 内层不会再次进入上述分支；外层在这里得到真实 mock EEXIST。 */
    return mfs_symlink(target, path);
}

static void t_same_name_link_publish(void)
{
    l2s_config cfg = cfg_beside();
    l2s_rt_ops ops = MFS_OPS;
    ino_t data_ino;

    CASE("B13 两次 link(a,b) 重叠：EEXIST 只撤回输家的一份预留");
    mfs_link_fixture();
    data_ino = mfs_inode("/w/a");
    g_publish_b_calls = 0;
    g_publish_mid_ino = 0;
    g_winner_b_ino = 0;
    ops.symlink = mfs_compete_on_publish;
    CHECK_EQ_I(l2s_rt_init(&ops, &cfg), 0);

    CHECK_EQ_I(l2s_rt_link("/w/a", "/w/b"), -EEXIST);
    CHECK_EQ_I(g_publish_b_calls, 2);
    CHECK_EQ_I(mfs_inode("/w/b"), g_winner_b_ino);
    CHECK_EQ_I(mfs_inode(MFS_MID), g_publish_mid_ino);
    mfs_check_payload("/w/a", MFS_PAYLOAD, data_ino);
    mfs_check_payload("/w/b", MFS_PAYLOAD, data_ino);
    mfs_check_payload(MFS_MID, MFS_PAYLOAD, data_ino);
    CHECK_EQ_I(mfs_inode(MFS_FINAL), data_ino);
    mfs_check_count("2");
    CHECK_EQ_I(g_mfs_n, 4);  /* a、b、mid、final：没有多余代 */
    CHECK_EQ_I(g_small_n, 1);

    CHECK_EQ_I(l2s_rt_unlink("/w/a"), 0);
    mfs_check_payload("/w/b", MFS_PAYLOAD, data_ino);
    mfs_check_count("1");
    CHECK_EQ_I(l2s_rt_unlink("/w/b"), 0);
    CHECK_EQ_I(g_mfs_n, 0);
    CHECK_EQ_I(g_small_n, 0);
    l2s_rt_shutdown();
}

static int g_relink_b_unlink_calls;
static ino_t g_relinked_b_ino;

static int mfs_relink_after_guest_unlink(const char *path)
{
    int rc = mfs_unlink(path);

    if (strcmp(path, "/w/b") == 0 && ++g_relink_b_unlink_calls == 1 && rc == 0) {
        /* b 已删但还未记账，先同名重建；不在计数锁内重入。 */
        CHECK(mfs_find("/w/b") == NULL);
        mfs_check_count("2");
        CHECK_EQ_I(l2s_rt_link("/w/a", "/w/b"), 0);
        g_relinked_b_ino = mfs_inode("/w/b");
        mfs_check_count("3");
        g_fail_on = FAIL_WRITE_SMALL;  /* 只让外层随后尝试的减计数失败。 */
    }
    return rc;
}

static void t_same_name_relink_at_unlink_failure(void)
{
    l2s_config cfg = cfg_beside();
    l2s_rt_ops ops = MFS_OPS;
    ino_t old_b, mid_ino, data_ino;
    int writes;

    CASE("B14 unlink(b) 记账失败时同名重建：不删除新 b 或共享数据");
    mfs_bind_pair();
    old_b = mfs_inode("/w/b");
    mid_ino = mfs_inode(MFS_MID);
    data_ino = mfs_inode(MFS_FINAL);
    writes = g_write_small_calls;
    g_relink_b_unlink_calls = 0;
    g_relinked_b_ino = 0;
    ops.unlink = mfs_relink_after_guest_unlink;
    CHECK_EQ_I(l2s_rt_init(&ops, &cfg), 0);

    CHECK_EQ_I(l2s_rt_unlink("/w/b"), 0);
    CHECK_EQ_I(g_relink_b_unlink_calls, 1);
    CHECK_EQ_I(g_write_small_calls, writes + 2);  /* 重建一次，失败的减计数一次。 */
    CHECK(g_relinked_b_ino != 0 && g_relinked_b_ino != old_b);
    CHECK_EQ_I(mfs_inode("/w/b"), g_relinked_b_ino);
    CHECK_EQ_I(mfs_inode(MFS_MID), mid_ino);
    CHECK_EQ_I(mfs_inode(MFS_FINAL), data_ino);
    mfs_check_payload("/w/a", MFS_PAYLOAD, data_ino);
    mfs_check_payload("/w/b", MFS_PAYLOAD, data_ino);
    mfs_check_count("3");  /* +1 已提交，-1 失败；保守留账，不声称账已修复。 */
    CHECK_EQ_I(l2s_rt_get_stats()->unlink_free, 0);
    l2s_rt_shutdown();
}

/* B16-B17 use fork + pipes to force real filesystem interleavings. A PASS here
 * means the current unprotected window was reproduced, not that it is a supported
 * concurrency contract. This witness is deliberately separate from mock B13-B15. */
static int mp_io_full(int fd, void *buf, size_t len, int writing)
{
    size_t used = 0;

    while (used < len) {
        ssize_t n = writing ? write(fd, (char *)buf + used, len - used)
                            : read(fd, (char *)buf + used, len - used);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return -1;
        used += (size_t)n;
    }
    return 0;
}

typedef struct {
    int prepare_rc;
    char mid[PATH_MAX];
    char final[PATH_MAX];
} mp_rename_prepare;

static int mp_make_pipes(int to_parent[2], int to_child[2])
{
    if (pipe(to_parent) != 0)
        return -1;
    if (pipe(to_child) != 0) {
        close(to_parent[0]);
        close(to_parent[1]);
        return -1;
    }
    return 0;
}

typedef struct {
    int rename_rc;
    int commit_rc;
} mp_rename_result;

static void t_mp_stale_rename_snapshot(void)
{
    l2s_config cfg = cfg_beside();
    char a[PATH_MAX], b[PATH_MAX], replacement[PATH_MAX], other[PATH_MAX];
    char old_mid[PATH_MAX], old_final[PATH_MAX], new_mid[PATH_MAX], new_final[PATH_MAX];
    char new_cnt[PATH_MAX];
    char buf[128];
    int to_parent[2], to_child[2], got_prepare, got_result, status;
    char go = 'G';
    pid_t pid;
    mp_rename_prepare prepared;
    mp_rename_result result;

    CASE("B16 real FS 多进程：prepare 后同名代换，旧代 commit 使原链接悬空（限制见证）");
    sandbox_make("mp-rn");
    require_l2s_init(&REAL_OPS, &cfg);
    sp(a, sizeof(a), "a");
    sp(b, sizeof(b), "b");
    sp(replacement, sizeof(replacement), "replacement");
    sp(other, sizeof(other), "other");
    write_file(a, "old-generation");
    write_file(replacement, "rename-payload");
    write_file(other, "new-generation");
    CHECK_EQ_I(l2s_rt_link(a, b), 0);
    CHECK_EQ_I(l2s_make_paths_ex(&cfg, a, 1, 2, NULL, old_mid, old_final), L2S_OK);

    if (mp_make_pipes(to_parent, to_child) != 0) {
        CHECK(0);
        l2s_rt_shutdown();
        sandbox_drop();
        return;
    }
    pid = fork();
    if (pid == 0) {
        mp_rename_prepare child_prepare;
        mp_rename_result child_result = { -1, -1 };
        char child_go;

        close(to_parent[0]);
        close(to_child[1]);
        memset(&child_prepare, 0, sizeof(child_prepare));
        child_prepare.prepare_rc = l2s_rt_rename_replace_prepare(
            replacement, b, child_prepare.mid, sizeof(child_prepare.mid),
            child_prepare.final, sizeof(child_prepare.final));
        if (mp_io_full(to_parent[1], &child_prepare, sizeof(child_prepare), 1) != 0)
            _exit(20);
        if (mp_io_full(to_child[0], &child_go, sizeof(child_go), 0) != 0 || child_go != 'G')
            _exit(21);
        if (child_prepare.prepare_rc == 1) {
            child_result.rename_rc = rename(replacement, b);
            if (child_result.rename_rc == 0)
                child_result.commit_rc = l2s_rt_rename_replace_commit(
                    child_prepare.mid, child_prepare.final);
        }
        if (mp_io_full(to_parent[1], &child_result, sizeof(child_result), 1) != 0)
            _exit(22);
        close(to_parent[1]);
        close(to_child[0]);
        _exit(0);
    }
    if (pid < 0) {
        CHECK(0);
        close(to_parent[0]); close(to_parent[1]);
        close(to_child[0]); close(to_child[1]);
        l2s_rt_shutdown();
        sandbox_drop();
        return;
    }
    close(to_parent[1]);
    close(to_child[0]);
    memset(&prepared, 0, sizeof(prepared));
    memset(&result, 0, sizeof(result));
    got_prepare = mp_io_full(to_parent[0], &prepared, sizeof(prepared), 0);
    CHECK_EQ_I(got_prepare, 0);
    if (got_prepare != 0) {
        close(to_child[1]);
        close(to_parent[0]);
        (void)waitpid(pid, &status, 0);
        l2s_rt_shutdown();
        sandbox_drop();
        return;
    }
    CHECK_EQ_I(prepared.prepare_rc, 1);
    if (prepared.prepare_rc == 1) {
        CHECK(strcmp(prepared.mid, old_mid) == 0);
        CHECK(strcmp(prepared.final, old_final) == 0);
        CHECK_EQ_I(l2s_rt_unlink(b), 0);             /* old b disappears */
        CHECK_EQ_I(l2s_rt_link(other, b), 0);        /* b is a different generation */
    }
    CHECK_EQ_I(mp_io_full(to_child[1], &go, sizeof(go), 1), 0);
    got_result = mp_io_full(to_parent[0], &result, sizeof(result), 0);
    CHECK_EQ_I(got_result, 0);
    close(to_parent[0]);
    close(to_child[1]);
    CHECK_EQ_I(waitpid(pid, &status, 0), pid);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    if (got_result == 0) {
        CHECK_EQ_I(result.rename_rc, 0);
        CHECK_EQ_I(result.commit_rc, 0);
    }

    if (prepared.prepare_rc == 1 && got_result == 0 &&
        result.rename_rc == 0 && result.commit_rc == 0) {
        CHECK_EQ_I(l2s_make_paths_ex(&cfg, other, 1, 2, NULL, new_mid, new_final), L2S_OK);
        read_file(a, buf, sizeof(buf));
        CHECK(buf[0] == '\0');                         /* stale commit reaped a's old data */
        CHECK(lstat(old_mid, &(struct stat){0}) != 0 && errno == ENOENT);
        CHECK(lstat(old_final, &(struct stat){0}) != 0 && errno == ENOENT);
        read_file(b, buf, sizeof(buf));
        CHECK(strcmp(buf, "rename-payload") == 0);
        read_file(other, buf, sizeof(buf));
        CHECK(strcmp(buf, "new-generation") == 0);
        CHECK_EQ_I(l2s_refcount_path(new_final, new_cnt, sizeof(new_cnt)), L2S_OK);
        read_file(new_cnt, buf, sizeof(buf));
        CHECK(strcmp(buf, "2") == 0);                 /* only 'other' remains: stale overcount */
    }
    l2s_rt_shutdown();
    sandbox_drop();
}

static int mp_gate_enabled;
static int mp_gate_notify_fd = -1;
static int mp_gate_resume_fd = -1;
static char mp_gate_path[PATH_MAX];

static int mp_gate_unlink(const char *path)
{
    if (mp_gate_enabled && strcmp(path, mp_gate_path) == 0) {
        char reached = 'P', resume;
        mp_gate_enabled = 0;
        if (mp_io_full(mp_gate_notify_fd, &reached, sizeof(reached), 1) != 0 ||
            mp_io_full(mp_gate_resume_fd, &resume, sizeof(resume), 0) != 0 ||
            resume != 'G') {
            errno = EIO;
            return -1;
        }
    }
    return unlink(path);
}

static void t_mp_stale_unlink_snapshot(void)
{
    l2s_config cfg = cfg_beside();
    l2s_rt_ops ops = REAL_OPS;
    char a[PATH_MAX], b[PATH_MAX], other[PATH_MAX];
    char old_mid[PATH_MAX], old_final[PATH_MAX], new_mid[PATH_MAX], new_final[PATH_MAX];
    char new_cnt[PATH_MAX];
    char buf[128];
    int to_parent[2], to_child[2], got_ready, got_result, status, child_rc = -1;
    char resume = 'G', ready = 0;
    pid_t pid;

    CASE("B17 real FS 多进程：unlink 探测后同名代换，旧快照删除新代名字（限制见证）");
    sandbox_make("mp-ul");
    sp(a, sizeof(a), "a");
    sp(b, sizeof(b), "b");
    sp(other, sizeof(other), "other");
    write_file(a, "old-generation");
    write_file(other, "new-generation");
    CHECK_EQ_I(l2s_rt_init(&REAL_OPS, &cfg), 0);
    CHECK_EQ_I(l2s_rt_link(a, b), 0);
    CHECK_EQ_I(l2s_make_paths_ex(&cfg, a, 1, 2, NULL, old_mid, old_final), L2S_OK);
    ops.unlink = mp_gate_unlink;
    mp_gate_enabled = 0;
    CHECK_EQ_I(l2s_rt_init(&ops, &cfg), 0);
    if (mp_make_pipes(to_parent, to_child) != 0) {
        CHECK(0);
        l2s_rt_shutdown();
        sandbox_drop();
        return;
    }
    pid = fork();
    if (pid == 0) {
        int child_rc;
        close(to_parent[0]);
        close(to_child[1]);
        mp_gate_enabled = 1;
        mp_gate_notify_fd = to_parent[1];
        mp_gate_resume_fd = to_child[0];
        snprintf(mp_gate_path, sizeof(mp_gate_path), "%s", b);
        child_rc = l2s_rt_unlink(b); /* pauses after probe_final, immediately before unlink(b) */
        if (mp_io_full(to_parent[1], &child_rc, sizeof(child_rc), 1) != 0)
            _exit(30);
        close(to_parent[1]);
        close(to_child[0]);
        _exit(0);
    }
    if (pid < 0) {
        CHECK(0);
        close(to_parent[0]); close(to_parent[1]);
        close(to_child[0]); close(to_child[1]);
        l2s_rt_shutdown();
        sandbox_drop();
        return;
    }
    close(to_parent[1]);
    close(to_child[0]);
    got_ready = mp_io_full(to_parent[0], &ready, sizeof(ready), 0);
    CHECK_EQ_I(got_ready, 0);
    if (got_ready != 0 || ready != 'P') {
        close(to_child[1]); close(to_parent[0]);
        (void)waitpid(pid, &status, 0);
        l2s_rt_shutdown();
        sandbox_drop();
        return;
    }

    CHECK_EQ_I(l2s_rt_unlink(b), 0);                 /* parent removes old b */
    CHECK_EQ_I(l2s_rt_link(other, b), 0);            /* then installs a new generation at b */
    CHECK_EQ_I(mp_io_full(to_child[1], &resume, sizeof(resume), 1), 0);
    got_result = mp_io_full(to_parent[0], &child_rc, sizeof(child_rc), 0);
    CHECK_EQ_I(got_result, 0);
    close(to_parent[0]);
    close(to_child[1]);
    CHECK_EQ_I(waitpid(pid, &status, 0), pid);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    if (got_result == 0)
        CHECK_EQ_I(child_rc, 0);

    if (got_result == 0 && child_rc == 0) {
        CHECK_EQ_I(l2s_make_paths_ex(&cfg, other, 1, 2, NULL, new_mid, new_final), L2S_OK);
        CHECK(lstat(b, &(struct stat){0}) != 0 && errno == ENOENT); /* stale unlink deleted new b */
        read_file(a, buf, sizeof(buf));
        CHECK(buf[0] == '\0');                         /* stale old-generation cleanup broke a */
        CHECK(lstat(old_mid, &(struct stat){0}) != 0 && errno == ENOENT);
        CHECK(lstat(old_final, &(struct stat){0}) != 0 && errno == ENOENT);
        read_file(other, buf, sizeof(buf));
        CHECK(strcmp(buf, "new-generation") == 0);
        CHECK_EQ_I(l2s_refcount_path(new_final, new_cnt, sizeof(new_cnt)), L2S_OK);
        read_file(new_cnt, buf, sizeof(buf));
        CHECK(strcmp(buf, "2") == 0);                 /* only 'other' remains: stale overcount */
    }
    l2s_rt_shutdown();
    sandbox_drop();
}

/* Existing known window: first link's final source probe/move pair is likewise
 * not a compare-and-rename. B16-B17 provide deterministic real-FS witnesses for
 * replacement and unlink; they do not establish support for external writers,
 * crash consistency, or multi-path atomicity. */
static void t_same_name_link_at_rename_replace(void)
{
    const char replacement[] = "replacement payload";
    const char new_mid[] = "/w/.l2s.b0001";
    const char new_final[] = "/w/.l2s.b0001.0002";
    const char new_cnt[] = "/w/.l2s.b0001.0002.cnt";
    char mid[PATH_MAX] = "", final[PATH_MAX] = "";
    ino_t old_b, mid_ino, data_ino, new_ino, new_mid_ino;
    mfs_ent *e;
    int rc;

    CASE("B15 rename 覆盖 b：同名 link 前后观察不同对象，commit 只减旧代");
    mfs_bind_pair();
    old_b = mfs_inode("/w/b");
    mid_ino = mfs_inode(MFS_MID);
    data_ino = mfs_inode(MFS_FINAL);
    e = mfs_add("/w/replacement");
    CHECK(e != NULL);
    if (e == NULL)
        return;
    new_ino = e->ino;
    memcpy(e->target, replacement, sizeof(replacement));

    rc = l2s_rt_rename_replace_prepare("/w/replacement", "/w/b",
                                       mid, sizeof(mid), final, sizeof(final));
    CHECK_EQ_I(rc, 1);
    if (rc != 1)
        return;
    CHECK(strcmp(mid, MFS_MID) == 0);
    CHECK(strcmp(final, MFS_FINAL) == 0);
    CHECK_EQ_I(l2s_rt_link("/w/a", "/w/b"), -EEXIST);
    CHECK_EQ_I(mfs_inode("/w/b"), old_b);
    mfs_check_payload("/w/b", MFS_PAYLOAD, data_ino);
    mfs_check_payload("/w/replacement", replacement, new_ino);
    mfs_check_count("2");

    rc = mfs_rename("/w/replacement", "/w/b");
    CHECK_EQ_I(rc, 0);
    if (rc != 0)
        return;  /* 调用方只在实际 rename 成功后 commit。 */
    CHECK(mfs_find("/w/replacement") == NULL);
    CHECK_EQ_I(mfs_inode("/w/b"), new_ino);
    mfs_check_payload("/w/b", replacement, new_ino);
    /* b 已是新对象而旧代还等着记账；从 b 再建链必须走新代。 */
    CHECK_EQ_I(l2s_rt_link("/w/b", "/w/c"), 0);
    new_mid_ino = mfs_inode(new_mid);
    CHECK(new_mid_ino != 0 && new_mid_ino != mid_ino);
    mfs_check_count("2");
    mfs_check_new_count_two(new_cnt);
    CHECK_EQ_I(mfs_inode(new_final), new_ino);

    CHECK_EQ_I(l2s_rt_rename_replace_commit(mid, final), 0);
    mfs_check_count("1");
    mfs_check_new_count_two(new_cnt);
    CHECK_EQ_I(mfs_inode(MFS_MID), mid_ino);
    CHECK_EQ_I(mfs_inode(MFS_FINAL), data_ino);
    CHECK_EQ_I(mfs_inode(new_mid), new_mid_ino);
    CHECK_EQ_I(mfs_inode(new_final), new_ino);
    mfs_check_payload("/w/a", MFS_PAYLOAD, data_ino);
    mfs_check_payload("/w/b", replacement, new_ino);
    mfs_check_payload("/w/c", replacement, new_ino);

    CHECK_EQ_I(l2s_rt_unlink("/w/a"), 0);
    CHECK(mfs_find(MFS_MID) == NULL && mfs_find(MFS_FINAL) == NULL);
    CHECK(small_find(MFS_CNT) == NULL);
    mfs_check_new_count_two(new_cnt);
    mfs_check_payload("/w/c", replacement, new_ino);
    CHECK_EQ_I(l2s_rt_unlink("/w/b"), 0);
    CHECK_EQ_I(l2s_rt_unlink("/w/c"), 0);
    CHECK_EQ_I(g_mfs_n, 0);
    CHECK_EQ_I(g_small_n, 0);
}

static void t_mock_entrypoint_contract(void)
{
    l2s_config cfg = L2S_CONFIG_DEFAULT;
    struct stat st;
    unsigned int nlink, mask;
    uint16_t mode;
    const l2s_scheme schemes[] = {L2S_SCHEME_PROOT, L2S_SCHEME_PROROOT};
    CASE("M1 mock FS：两种 scheme 的 link/stat 伪装契约");
    for (size_t i = 0; i < sizeof schemes / sizeof schemes[0]; i++) {
        char old[32], newp[32];
        mfs_reset();
        snprintf(old, sizeof old, "/w/m%u", (unsigned)i);
        snprintf(newp, sizeof newp, "/w/n%u", (unsigned)i);
        mfs_add(old);
        cfg.l2s_dir = NULL;
        cfg.scheme = schemes[i];
        CHECK_EQ_I(l2s_rt_init(&MFS_OPS, &cfg), 0);
        CHECK_EQ_I(l2s_rt_link(old, newp), 0);
        CHECK_EQ_I(mfs_lstat(old, &st), 0);
        l2s_rt_patch_stat(&st, old);
        CHECK_EQ_I(st.st_nlink, 2);
        CHECK(!S_ISLNK(st.st_mode));
        l2s_rt_shutdown();
    }
    mfs_reset();
    cfg.l2s_dir = NULL; cfg.scheme = L2S_SCHEME_PROOT;
    l2s_rt_ops invalid[] = { MFS_OPS, MFS_OPS, MFS_OPS, MFS_OPS, MFS_OPS, MFS_OPS, MFS_OPS };
    invalid[0].lstat = NULL;
    invalid[1].symlink = NULL;
    invalid[2].rename = NULL;
    invalid[3].unlink = NULL;
    invalid[4].readlink = NULL;
    invalid[5].read_small = NULL;
    invalid[6].write_small = NULL;
    for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        char old[32], newp[32];
        l2s_config other = cfg;
        other.l2s_dir = "/other";
        l2s_rt_shutdown();
        mfs_reset();
        CHECK_EQ_I(l2s_rt_init(&invalid[i], &other), -EINVAL);
        CHECK(!l2s_rt_enabled());
        require_l2s_init(&MFS_OPS, &cfg);
        CHECK_EQ_I(l2s_rt_init(&invalid[i], &other), -EINVAL);
        CHECK(l2s_rt_enabled());
        snprintf(old, sizeof(old), "/w/old%u", (unsigned)i);
        snprintf(newp, sizeof(newp), "/w/new%u", (unsigned)i);
        mfs_add(old);
        CHECK_EQ_I(l2s_rt_link(old, newp), 0);
        CHECK_EQ_I(mfs_lstat(newp, &st), 0);
        l2s_rt_patch_stat(&st, newp);
        CHECK_EQ_I(st.st_nlink, 2);
        CHECK(!S_ISLNK(st.st_mode));
        char target[PATH_MAX];
        ssize_t n = mfs_readlink(newp, target, sizeof(target));
        CHECK(n > 0 && (size_t)n < sizeof(target));
        if (n > 0 && (size_t)n < sizeof(target)) {
            target[n] = '\0';
            CHECK(strstr(target, "/other/") == NULL);
        }
    }
    l2s_rt_shutdown();
    mfs_reset();
    l2s_rt_ops incomplete = MFS_OPS;
    incomplete.access = NULL;
    incomplete.update_small = NULL;
    CHECK_EQ_I(l2s_rt_init(&incomplete, &cfg), 0);
    CHECK_EQ_I(l2s_rt_init(NULL, &cfg), -EINVAL);
    mfs_add("/w/statx");
    CHECK_EQ_I(l2s_rt_link("/w/statx", "/w/statx2"), 0);
    CHECK_EQ_I(mfs_lstat("/w/statx", &st), 0);
    nlink = 0; mask = 0x200; mode = (unsigned int)st.st_mode;
    l2s_rt_patch_statx_full(&nlink, &mask, &mode, 0x200, "/w/statx");
    CHECK_EQ_I(nlink, 2);
    CHECK((mode & S_IFMT) == S_IFREG);
    l2s_rt_shutdown();
}

/* ================================================================== */
/* main                                                                */
/* ================================================================== */

static void run_mock_failures(void)
{
    t_fail_rename();
    t_rollback_symlink();
    t_broken_chain();
    t_nlink_overflow();
    t_first_count_write_failed();
    t_unlink_guest_failed();
    t_unlink_count_update_failed();
    t_unlink_mid_cleanup_failed();
    t_unlink_final_already_missing();
    t_first_link_skips_orphans();
    t_first_link_existing_target();
    t_first_link_late_target();
    t_same_name_link_publish();
    t_same_name_relink_at_unlink_failure();
    t_same_name_link_at_rename_replace();
}

int main(void)
{
    if (getenv("L2S_MP_ONLY") != NULL) {
        printf("l2s real-filesystem multiprocess window witnesses\n");
        t_mp_stale_rename_snapshot();
        t_mp_stale_unlink_snapshot();
        printf("cases:  %d  (%d failed)\n", g_cases, g_failed);
        printf("checks: %d  (%d failed)\n", g_checks, g_failed);
        printf("RESULT: %s\n", g_failed == 0 ? "PASS" : "FAIL");
        return g_failed == 0 ? 0 : 1;
    }
    if (getenv("L2S_MOCK_ONLY") != NULL) {
        t_mock_entrypoint_contract();
        run_mock_failures();
        printf("cases:  %d  (%d failed)\n", g_cases, g_failed);
        printf("checks: %d  (%d failed)\n", g_checks, g_failed);
        printf("RESULT: %s\n", g_failed == 0 ? "PASS" : "FAIL");
        if (g_failed == 0)
            puts("L2S_MOCK_SUITE_PASS");
        return g_failed == 0 ? 0 : 1;
    }
    printf("l2s 运行时层测试\n");
    printf("沙箱根：/tmp/l2srt-*（真实 f2fs，符号链接可用）\n");
    printf("========================================\n");

    printf("\n[A] 真实文件系统端到端\n");
    t_first_link();
    t_more_links();
    t_unlink_decrement();
    t_no_rename_regression();
    t_readlink_rewrite();
    t_stat_patch();
    t_stat_size_is_real();
    t_dirent_type();
    t_dents64_buffer();
    t_central_dir();
    t_link_from_fake();
    t_relative_aliases();
    t_invalid_mid_target();
    t_destination_probe_failure();
    t_dir_refused();
    t_passthru();
    t_disabled();

    printf("\n[B] 故障注入\n");
    run_mock_failures();

    printf("\n----------------------------------------\n");
    printf("cases:  %d  (%d failed)\n", g_cases, g_failed);
    printf("checks: %d  (%d failed)\n", g_checks, g_failed);
    printf("RESULT: %s\n", g_failed == 0 ? "PASS" : "FAIL");
    if (g_failed == 0)
        puts("L2S_FULL_SUITE_PASS");
    return g_failed == 0 ? 0 : 1;
}
