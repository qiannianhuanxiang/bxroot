/*
 * test_static_unix_sock.c —— static_exec AF_UNIX bind(200) / connect(203) 单测
 *
 * 直接 #include static_exec.c，调用 px_static_dispatch() 验证：
 *   1. AF_UNIX bind(200) 将 guest 绝对路径翻译到真实目录，不在宿主根建节点；
 *   2. AF_UNIX connect(203) 支持带尾 NUL 与无尾 NUL 的精确 addrlen；
 *   3. 抽象命名空间（sun_path[0] == '\0'）不被翻译；
 *   4. 翻译后超出 sizeof(sun_path) 返回 -ENAMETOOLONG，绝不静默截断；
 *   5. 畸形短 addrlen（<= offsetof(sun_path)）安全透传不越界解引用。
 *
 * 构建：cd test && gcc -std=gnu11 -O1 -Wall -Wextra -Wformat=2 \
 *       -Wno-nonnull-compare -Wno-unused-parameter -o /tmp/tsunix \
 *       test_static_unix_sock.c -ldl
 */
#define _GNU_SOURCE
#include "../src/runtime/static_exec.c"

static int g_fails;
#define CHECK(cond, ...)                                  \
    do {                                                  \
        if (cond) printf("  ok:   ");                     \
        else { g_fails++; printf("  FAIL: "); }           \
        printf(__VA_ARGS__);                              \
        printf("\n");                                     \
    } while (0)

static char g_root[128];

int bxroot_translate_path(const char *path, char *out, size_t out_size)
{
    int n;

    if (strncmp(path, "/bxunix/", 8) != 0)
        return 0;
    n = snprintf(out, out_size, "%s/%s", g_root, path + 8);
    return (n > 0 && (size_t)n < out_size) ? n : 0;
}

int main(void)
{
    CHECK(sx_wants_site(200) && sx_wants_site(203),
          "sx_wants_site covers bind(200) and connect(203)");

#if !defined(__aarch64__)
    printf("SKIP kernel AF_UNIX dispatch checks on non-aarch64 host\n");
    return g_fails ? 1 : 0;
#else
    char tmpl[] = "/tmp/bx-sunix-XXXXXX";
    char *dir = mkdtemp(tmpl);
    char host_sock[160];
    struct sockaddr_un un;
    struct stat st;
    int srv = -1, cli1 = -1, cli2 = -1, abs_srv = -1, abs_cli = -1;
    long r;

    if (dir == NULL) {
        perror("mkdtemp");
        return 2;
    }
    snprintf(g_root, sizeof(g_root), "%s", dir);
    snprintf(host_sock, sizeof(host_sock), "%s/svc.sock", dir);

    /* 1. bind(200) translates /bxunix/svc.sock -> <dir>/svc.sock */
    srv = socket(AF_UNIX, SOCK_STREAM, 0);
    memset(&un, 0, sizeof(un));
    un.sun_family = AF_UNIX;
    snprintf(un.sun_path, sizeof(un.sun_path), "/bxunix/svc.sock");
    r = px_static_dispatch(srv, (long)(uintptr_t)&un,
                           (long)(offsetof(struct sockaddr_un, sun_path) +
                                  strlen(un.sun_path) + 1),
                           0, 0, 0, 200);
    CHECK(srv >= 0 && r == 0 && stat(host_sock, &st) == 0 && S_ISSOCK(st.st_mode),
          "bind(200) translates AF_UNIX path to %s (r=%ld)", host_sock, r);

    if (srv >= 0 && r == 0)
        (void)listen(srv, 4);

    /* 2. connect(203) with NUL-terminated addrlen */
    cli1 = socket(AF_UNIX, SOCK_STREAM, 0);
    r = px_static_dispatch(cli1, (long)(uintptr_t)&un,
                           (long)(offsetof(struct sockaddr_un, sun_path) +
                                  strlen(un.sun_path) + 1),
                           0, 0, 0, 203);
    CHECK(cli1 >= 0 && r == 0,
          "connect(203) with NUL-terminated addrlen succeeds (r=%ld)", r);

    /* 3. connect(203) with exact non-NUL addrlen (Go/Linux style) */
    cli2 = socket(AF_UNIX, SOCK_STREAM, 0);
    r = px_static_dispatch(cli2, (long)(uintptr_t)&un,
                           (long)(offsetof(struct sockaddr_un, sun_path) +
                                  strlen(un.sun_path)),
                           0, 0, 0, 203);
    CHECK(cli2 >= 0 && r == 0,
          "connect(203) with exact non-NUL addrlen succeeds (r=%ld)", r);

    /* 4. abstract namespace (sun_path[0] == '\0') is untouched */
    abs_srv = socket(AF_UNIX, SOCK_STREAM, 0);
    abs_cli = socket(AF_UNIX, SOCK_STREAM, 0);
    memset(&un, 0, sizeof(un));
    un.sun_family = AF_UNIX;
    un.sun_path[0] = '\0';
    snprintf(un.sun_path + 1, sizeof(un.sun_path) - 1,
             "/bxunix/abs-%d", (int)getpid());
    {
        long alen = (long)(offsetof(struct sockaddr_un, sun_path) + 1 +
                           strlen(un.sun_path + 1));
        long rb = px_static_dispatch(abs_srv, (long)(uintptr_t)&un, alen,
                                     0, 0, 0, 200);
        long rc = -1;
        if (rb == 0 && listen(abs_srv, 2) == 0)
            rc = px_static_dispatch(abs_cli, (long)(uintptr_t)&un, alen,
                                    0, 0, 0, 203);
        CHECK(rb == 0 && rc == 0,
              "abstract AF_UNIX socket bypasses translation (bind=%ld connect=%ld)",
              rb, rc);
    }

    /* 5. overlong translated path returns -ENAMETOOLONG (no silent truncation) */
    memset(&un, 0, sizeof(un));
    un.sun_family = AF_UNIX;
    memcpy(un.sun_path, "/bxunix/", 8);
    memset(un.sun_path + 8, 'x', 92);
    un.sun_path[100] = '\0';
    r = px_static_dispatch(cli1, (long)(uintptr_t)&un,
                           (long)(offsetof(struct sockaddr_un, sun_path) + 101),
                           0, 0, 0, 203);
    CHECK(r == -ENAMETOOLONG,
          "overlong translated AF_UNIX path returns -ENAMETOOLONG (r=%ld)", r);

    /* 6. short/malformed addrlen safely passed to kernel without OOB read */
    r = px_static_dispatch(cli1, (long)(uintptr_t)&un, 2, 0, 0, 0, 203);
    CHECK(r < 0, "short addrlen=2 fails cleanly in kernel (r=%ld)", r);

    if (cli1 >= 0) close(cli1);
    if (cli2 >= 0) close(cli2);
    if (srv >= 0) close(srv);
    if (abs_cli >= 0) close(abs_cli);
    if (abs_srv >= 0) close(abs_srv);
    unlink(host_sock);
    rmdir(dir);

    printf("%s (%d failures)\n", g_fails ? "FAILED" : "PASSED", g_fails);
    return g_fails ? 1 : 0;
#endif
}
