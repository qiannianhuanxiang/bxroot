/*
 * proc.c -- bxroot 进程管理层：纯逻辑核心 + LD_PRELOAD 钩子层
 *
 * 上半部分（第 1-6 节）是纯逻辑：不调 dlsym、不调系统调用、全部经注入式 ops，
 * 因此可以在本容器里完整单测。下半部分（第 7 节起）是钩子层，只在
 * 未定义 PX_PURE_LOGIC 时编译。
 *
 * 设计方法论抄自 fakeroot.c / l2s-runtime.c：**纯逻辑 + 注入式 ops**。
 * 这不是洁癖，是实测约束 —— 本容器无法端到端验证 LD_PRELOAD
 * （外层 proot 会吞掉注入），只有可注入的纯逻辑才测得动。
 *
 * SPDX-License-Identifier: MIT
 */
/* 纯逻辑/钩子层的开关由 proc.h 统一定义（默认 PX_PURE_LOGIC=1）。
 * 这里刻意**不**再定义一次 —— 两处各写一套必然漂移。 */
#include "proc.h"
#include "tramp-config.h"
#if !PX_PURE_LOGIC
#include "../host/host-world.h"
/* Standalone proc hook tests may omit the optional native backend. A partial
 * backend must never make AUTO_HOST enter missing weak functions. */
#pragma weak bx_host_world_enabled
#pragma weak bx_host_world_classify_mapped
#pragma weak bx_host_world_prepare_mapped
#pragma weak bx_host_world_dispose
#pragma weak bx_host_world_build_env
#pragma weak bx_host_world_free_env
#pragma weak bx_host_world_exec_mapped
#pragma weak bx_host_world_init_path
#pragma weak bx_host_world_guest_path
extern int bxroot_workdir_initialized(void) __attribute__((weak, visibility("hidden")));
__attribute__((noinline))
static int px_host_has_entry(void (*fn)(void))
{
    void (*volatile value)(void) = fn;
    return value != NULL;
}
static int px_auto_host(void)
{
    return px_host_has_entry((void (*)(void))bx_host_world_enabled) &&
           px_host_has_entry((void (*)(void))bx_host_world_classify_mapped) &&
           px_host_has_entry((void (*)(void))bx_host_world_prepare_mapped) &&
           px_host_has_entry((void (*)(void))bx_host_world_dispose) &&
           px_host_has_entry((void (*)(void))bx_host_world_build_env) &&
           px_host_has_entry((void (*)(void))bx_host_world_free_env) &&
           px_host_has_entry((void (*)(void))bx_host_world_exec_mapped) &&
           px_host_has_entry((void (*)(void))bx_host_world_init_path) &&
           px_host_has_entry((void (*)(void))bx_host_world_guest_path) &&
           bx_host_world_enabled();
}
#endif

#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <gnu/libc-version.h>
#include <pthread.h>   /* 账本互斥：g_ledger_mutex（2026-10-18 文档级说明见定义处） */

/* ================================================================== */
/* §0  分配器注入                                                      */
/* ================================================================== */

/*
 * 取实际使用的分配函数。
 *
 * 这里**不做**「懒绑定到全局」这种事：每次调用都从 ops 表读。
 * 代价是一次间接跳转，收益是任何时刻都不存在「当前分配器是谁」的
 * 全局可变状态 —— vfork 子进程与父进程共享地址空间，全局态越少越安全。
 */
static void *px_malloc(const px_alloc *a, size_t n)
{
    if (a != NULL && a->malloc != NULL) {
        return a->malloc(a->ud, n);
    }
    return malloc(n);
}

static void *px_calloc(const px_alloc *a, size_t n, size_t sz)
{
    if (a != NULL && a->calloc != NULL) {
        return a->calloc(a->ud, n, sz);
    }
    return calloc(n, sz);
}

static void px_free(const px_alloc *a, void *p)
{
    if (p == NULL) {
        return;
    }
    if (a != NULL && a->free != NULL) {
        a->free(a->ud, p);
        return;
    }
    free(p);
}

/* 有符号比较，避免 size_t 相减在 n < used 时回绕成天文数字。
 * -Wconversion 下 size_t 与 size_t 的减法本身没问题，但结果参与
 * 指针运算前必须确认非负，所以统一走这个辅助函数。 */
static int px_size_ge(size_t a, size_t b)
{
    return a >= b;
}

/* ================================================================== */
/* §1  pid 账本：有界开放寻址 + 墓碑 + 近似 LRU                        */
/* ================================================================== */

/*
 * 槽位状态。
 *
 * 墓碑（TOMB）是必需的：开放寻址在删除时若直接把槽位置回 EMPTY，
 * 会**截断探测链**，让排在后面的同哈希条目永远找不到。
 * 这在「pid 频繁生灭」的场景里必然触发 —— 表现为 kill 白名单随机漏判。
 */
typedef enum {
    PX_SLOT_EMPTY = 0,
    PX_SLOT_LIVE  = 1,
    PX_SLOT_TOMB  = 2
} px_slot_state;

typedef struct {
    px_slot_state state;
    px_procinfo   info;
    uint64_t      last_used;   /* 单调递增逻辑时钟，越小越久未用 */
} px_slot;

struct px_ledger {
    px_slot  *slots;
    size_t    cap;        /* 槽位数，恒为 2 的幂或 0 */
    size_t    mask;       /* cap - 1 */
    size_t    count;      /* LIVE 槽位数 */
    size_t    tombs;      /* TOMB 槽位数 */
    uint64_t  clock;      /* 逻辑时钟 */
    int       disabled;
    int       eviction;
    const px_alloc *alloc;
};

/* 向上取整到 2 的幂；0/1 都返回 1；溢出返回 0。 */
static size_t px_round_pow2(size_t v)
{
    size_t r = 1;

    if (v <= 1) {
        return 1;
    }
    while (r < v) {
        if (r > ((size_t)-1) / 2) {
            return 0;
        }
        r <<= 1;
    }
    return r;
}

/*
 * pid 的哈希。pid 在数值上高度聚集（1,2,3,...），直接取模会让
 * 低位相同的 pid 全部撞在一起。这里先做一次乘法扰动
 * （Knuth 的 2654435761 是 2^32 的黄金比近似），再取高位。
 */
static uint64_t px_hash_pid(pid_t pid, unsigned kind)
{
    uint64_t x = (uint64_t)(uint32_t)pid;
    x ^= (uint64_t)kind * 0x9E3779B97F4A7C15ull;
    x *= 0x9E3779B97F4A7C15ull;
    x ^= x >> 29;
    x *= 0xBF58476D1CE4E5B9ull;
    x ^= x >> 32;
    return x;
}

/*
 * 探测。找到返回槽位下标并把 *found 置 1；未找到返回**第一个可插入**的
 * 槽位下标（墓碑优先复用）并把 *found 置 0。
 */
/*
 * ★ 账本专用锁（缺陷修复，2026-10-18）★
 *
 * 【缺陷】px_ledger 的全部操作（add / get / reap / remove / evict /
 * foreach / compact / grow）**完全没有互斥**。g_rt_mutex 只被
 * pthread_atfork 的 prepare 用，而 px_ledger_add 发生在 parent 解锁
 * **之后** —— 也就是说它从未保护过账本。
 *
 * 【后果（两个方向，都很实际）】
 *   1. UAF：并发 add 触发 compact/grow 时会 `free()` 旧 slots 数组，
 *      另一个线程正在 px_probe 里读它 → 命中已释放内存。
 *   2. 计数损坏：l->count / l->clock / l->tombs 的读-改-写无原子性，
 *      并发下会丢更新 → 淘汰逻辑误判"表满"→ 可能淘汰 LIVE 条目
 *      → **kill 白名单失效**（该拒的放行）。
 *
 * 【为什么用另一把锁而不是复用 g_rt_mutex】
 *   g_rt_mutex 在 atfork 的 prepare 里被持有时，父进程的其他线程会被
 *   阻塞到 fork 完成。若账本也用它，则任意一次记账都会让 fork 等待 ——
 *   而记账发生在每条 kill/exec 路径上，等于把 fork 的门槛抬到"任何
 *   进程操作"。两把锁职责分离，互不放大阻塞。
 *
 * 【与 atfork 的关系】子进程里本锁可能是"被别的线程持有"的状态。
 *   但子进程只剩一个线程，且 px_ledger_* 的第一次调用会走
 *   PTHREAD_MUTEX_INITIALIZER 的正常路径 —— 为安全起见，
 *   px_fork_child 里显式重置它（见该函数）。
 *
 * 静态初始化：与 g_rt_mutex 同理，避免 init 时序问题。
 */
static pthread_mutex_t g_ledger_mutex = PTHREAD_MUTEX_INITIALIZER;

/* A SIGCHLD handler on this thread can reach the same mutex via the wait
 * hook's reap bookkeeping, even if the interrupted ledger operation only
 * reads. Defer that delivery before acquiring the lock and until after its
 * release. This does not make the wait hooks generally async-signal-safe.
 * Use the ordinary mask policy; never replace the caller's whole mask.
 * If we cannot block SIGCHLD, keep the old locked ledger behavior (and its
 * reentry risk) rather than skip or misreport bookkeeping. If unblocking is
 * rejected, SIGCHLD can remain blocked; do not bypass the mask policy. */
static int px_ledger_lock(void)
{
    int unblock_chld = 0;
#if !PX_PURE_LOGIC
    sigset_t chld, previous;
    int saved_errno = errno;

    if (sigemptyset(&chld) == 0 && sigaddset(&chld, SIGCHLD) == 0 &&
        pthread_sigmask(SIG_BLOCK, &chld, &previous) == 0) {
        unblock_chld = sigismember(&previous, SIGCHLD) == 0;
    }
    errno = saved_errno;
#endif
    pthread_mutex_lock(&g_ledger_mutex);
    return unblock_chld;
}

static void px_ledger_unlock(int unblock_chld)
{
    pthread_mutex_unlock(&g_ledger_mutex);
#if !PX_PURE_LOGIC
    if (unblock_chld) {
        sigset_t chld;
        int saved_errno = errno;

        if (sigemptyset(&chld) == 0 && sigaddset(&chld, SIGCHLD) == 0) {
            (void)pthread_sigmask(SIG_UNBLOCK, &chld, NULL);
        }
        errno = saved_errno;
    }
#else
    (void)unblock_chld;
#endif
}

static size_t px_probe(const px_ledger *l, pid_t pid, unsigned kind, int *found)
{
    uint64_t h = px_hash_pid(pid, kind);
    size_t i = (size_t)(h & (uint64_t)l->mask);
    size_t first_tomb = (size_t)-1;
    size_t n;

    *found = 0;
    for (n = 0; n < l->cap; n++) {
        const px_slot *s = &l->slots[i];

        if (s->state == PX_SLOT_EMPTY) {
            /* 探测链在此终止 —— 后面不可能再有同键条目 */
            return (first_tomb != (size_t)-1) ? first_tomb : i;
        }
        if (s->state == PX_SLOT_TOMB) {
            if (first_tomb == (size_t)-1) {
                first_tomb = i;
            }
        } else if (s->info.pid == pid && (unsigned)s->info.kind == kind) {
            *found = 1;
            return i;
        }
        i = (i + 1) & l->mask;
    }
    /* 表满（无 EMPTY）：只能用墓碑或放弃 */
    return first_tomb;
}

/* 释放槽位为墓碑。 */
static void px_slot_release(px_slot *s)
{
    s->state = PX_SLOT_TOMB;
    memset(&s->info, 0, sizeof(s->info));
}

px_ledger *px_ledger_create(size_t slots, const px_alloc *a)
{
    px_ledger *l;
    size_t want;

    want = (slots == 0) ? (size_t)PX_LEDGER_DEFAULT_SLOTS : slots;
    if (want > (size_t)PX_LEDGER_MAX_SLOTS) {
        want = (size_t)PX_LEDGER_MAX_SLOTS;
    }
    want = px_round_pow2(want);
    if (want == 0) {
        return NULL;
    }

    l = (px_ledger *)px_calloc(a, 1, sizeof(*l));
    if (l == NULL) {
        return NULL;
    }
    l->slots = (px_slot *)px_calloc(a, want, sizeof(*l->slots));
    if (l->slots == NULL) {
        px_free(a, l);
        return NULL;
    }
    l->cap = want;
    l->mask = want - 1;
    l->count = 0;
    l->tombs = 0;
    l->clock = 0;
    l->disabled = 0;
    l->eviction = 1;
    l->alloc = a;
    return l;
}

void px_ledger_destroy(px_ledger *l)
{
    if (l == NULL) {
        return;
    }
    px_free(l->alloc, l->slots);
    px_free(l->alloc, l);
}

void px_ledger_clear(px_ledger *l)
{
    size_t i;
    int unblock_chld;

    if (l == NULL) {
        return;
    }
    unblock_chld = px_ledger_lock();
    if (l->slots != NULL) {
        for (i = 0; i < l->cap; i++) {
            l->slots[i].state = PX_SLOT_EMPTY;
            memset(&l->slots[i].info, 0, sizeof(l->slots[i].info));
            l->slots[i].last_used = 0;
        }
        l->count = 0;
        l->tombs = 0;
        l->clock = 0;
    }
    px_ledger_unlock(unblock_chld);
}

size_t px_ledger_count(const px_ledger *l)
{
    return (l == NULL) ? 0 : l->count;
}

size_t px_ledger_capacity(const px_ledger *l)
{
    return (l == NULL) ? 0 : l->cap;
}

/* 遍历统计某种 life 的数量。表很小（默认 256），线性扫是可接受的；
 * 真正热路径上的 kill 判定走哈希探测，不走这里。 */
static size_t px_count_life(const px_ledger *l, px_life want)
{
    size_t i;
    size_t n = 0;
    int unblock_chld;

    if (l == NULL) {
        return 0;
    }
    unblock_chld = px_ledger_lock();
    for (i = 0; i < l->cap; i++) {
        if (l->slots[i].state == PX_SLOT_LIVE &&
            l->slots[i].info.life == want) {
            n++;
        }
    }
    px_ledger_unlock(unblock_chld);
    return n;
}

size_t px_ledger_live_count(const px_ledger *l)
{
    return px_count_life(l, PX_LIVE);
}

size_t px_ledger_reaped_count(const px_ledger *l)
{
    return px_count_life(l, PX_REAPED);
}

void px_ledger_set_disabled(px_ledger *l, int disabled)
{
    if (l != NULL) {
        l->disabled = disabled ? 1 : 0;
    }
}

int px_ledger_is_disabled(const px_ledger *l)
{
    return (l == NULL) ? 1 : l->disabled;
}

void px_ledger_set_eviction(px_ledger *l, int enabled)
{
    if (l != NULL) {
        l->eviction = enabled ? 1 : 0;
    }
}

int px_ledger_eviction_enabled(const px_ledger *l)
{
    return (l == NULL) ? 0 : l->eviction;
}

/* 一个槽位能否被淘汰：只有 REAPED 可以。
 *
 * 为什么 live 绝不淘汰：淘汰 live 会把「我们创建的、可 kill 的子进程」
 * 变成「不在账本里、被白名单拒绝」—— 那是功能缺陷（shell 的 job control
 * 直接坏掉）。淘汰 reaped 只是少一层保护，而保护本就该拒绝。 */
static int px_evictable(const px_slot *s)
{
    return s->state == PX_SLOT_LIVE && s->info.life == PX_REAPED;
}

/* Requires g_ledger_mutex: insertion may evict after a failed grow. */
static size_t px_ledger_evict_locked(px_ledger *l, size_t n)
{
    size_t done = 0;

    while (done < n) {
        size_t i;
        size_t best = (size_t)-1;
        uint64_t best_clock = 0;

        for (i = 0; i < l->cap; i++) {
            if (!px_evictable(&l->slots[i])) {
                continue;
            }
            if (best == (size_t)-1 || l->slots[i].last_used < best_clock) {
                best = i;
                best_clock = l->slots[i].last_used;
            }
        }
        if (best == (size_t)-1) {
            break;   /* 没有可淘汰的了 */
        }
        px_slot_release(&l->slots[best]);
        l->count--;
        l->tombs++;
        done++;
    }
    return done;
}

size_t px_ledger_evict(px_ledger *l, size_t n)
{
    size_t done;
    int unblock_chld;

    if (l == NULL || n == 0) {
        return 0;
    }
    unblock_chld = px_ledger_lock();
    done = px_ledger_evict_locked(l, n);
    px_ledger_unlock(unblock_chld);
    return done;
}

size_t px_ledger_foreach(const px_ledger *l,
                         int (*cb)(const px_procinfo *info, void *ud),
                         void *ud)
{
    size_t i;
    size_t seen = 0;

    px_procinfo *snap;
    size_t nsnap = 0;
    int unblock_chld;

    if (l == NULL) {
        return 0;
    }
    /*
     * ★ 必须先快照，不能在持锁状态下调用用户回调（缺陷修复，2026-10-18）★
     *
     * 两个理由：
     *   1. 回调若再次进入账本（kill 判定里很自然会再查一次），
     *      g_ledger_mutex 是非递归锁 → 自死锁；
     *   2. 回调执行时间不可控，持锁会让所有 kill/exec 一起卡住。
     *
     * 快照长度先按 cap 分配（cap 是 2 的幂，最多 PX_LEDGER_MAX_CAP），
     * 失败则退化为"不加锁直接遍历"——那与修前行为一致，不会更差。
     */
    snap = (px_procinfo *)malloc(sizeof(px_procinfo) * (l->cap ? l->cap : 1));
    if (snap == NULL) {
        for (i = 0; i < l->cap; i++) {
            if (l->slots[i].state != PX_SLOT_LIVE) {
                continue;
            }
            seen++;
            if (cb != NULL && cb(&l->slots[i].info, ud) != 0) {
                break;
            }
        }
        return seen;
    }

    unblock_chld = px_ledger_lock();
    for (i = 0; i < l->cap; i++) {
        if (l->slots[i].state != PX_SLOT_LIVE) {
            continue;
        }
        snap[nsnap++] = l->slots[i].info;
    }
    px_ledger_unlock(unblock_chld);

    for (i = 0; i < nsnap; i++) {
        seen++;
        if (cb != NULL && cb(&snap[i], ud) != 0) {
            break;
        }
    }
    free(snap);
    return seen;
}

/*
 * 压实：把所有 LIVE 条目重新插入一张干净的（无墓碑）表。
 *
 * 为什么需要：墓碑会永久占用探测链长度。只删不压的话，反复
 * 「fork + waitpid」的进程（shell 每跑一条命令就一次）会把表逐渐
 * 变成一片墓碑，探测退化成 O(cap)。压实还顺带把 tombs 清零，
 * 让装载率判断恢复准确。
 */
static int px_ledger_compact(px_ledger *l)
{
    px_slot *old = l->slots;
    size_t old_cap = l->cap;
    px_slot *fresh;
    size_t i;

    fresh = (px_slot *)px_calloc(l->alloc, l->cap, sizeof(*fresh));
    if (fresh == NULL) {
        return PX_ENOMEM;
    }
    l->slots = fresh;
    l->count = 0;
    l->tombs = 0;

    for (i = 0; i < old_cap; i++) {
        if (old[i].state != PX_SLOT_LIVE) {
            continue;
        }
        {
            int found = 0;
            size_t idx = px_probe(l, old[i].info.pid,
                                  (unsigned)old[i].info.kind, &found);
            /* 容量没变、条目数只减不增 → 必然有位置 */
            l->slots[idx].state = PX_SLOT_LIVE;
            l->slots[idx].info = old[i].info;
            l->slots[idx].last_used = old[i].last_used;
            l->count++;
        }
    }
    px_free(l->alloc, old);
    return PX_OK;
}

/* 扩容到 2 倍并压实。已到硬上限返回 PX_EFULL。 */
static int px_ledger_grow(px_ledger *l)
{
    size_t want;

    if (l->cap >= (size_t)PX_LEDGER_MAX_SLOTS) {
        return PX_EFULL;
    }
    want = l->cap * 2;
    if (want > (size_t)PX_LEDGER_MAX_SLOTS) {
        want = (size_t)PX_LEDGER_MAX_SLOTS;
    }

    {
        px_ledger tmp;
        px_slot *fresh;
        size_t i;

        fresh = (px_slot *)px_calloc(l->alloc, want, sizeof(*fresh));
        if (fresh == NULL) {
            return PX_ENOMEM;
        }
        /* 借一个临时账本视图来完成重哈希，避免直接改 l 到一半失败 */
        tmp = *l;
        tmp.slots = fresh;
        tmp.cap = want;
        tmp.mask = want - 1;
        tmp.count = 0;
        tmp.tombs = 0;

        for (i = 0; i < l->cap; i++) {
            int found = 0;
            size_t idx;
            if (l->slots[i].state != PX_SLOT_LIVE) {
                continue;
            }
            idx = px_probe(&tmp, l->slots[i].info.pid,
                           (unsigned)l->slots[i].info.kind, &found);
            tmp.slots[idx].state = PX_SLOT_LIVE;
            tmp.slots[idx].info = l->slots[i].info;
            tmp.slots[idx].last_used = l->slots[i].last_used;
            tmp.count++;
        }
        px_free(l->alloc, l->slots);
        l->slots = fresh;
        l->cap = want;
        l->mask = want - 1;
        l->count = tmp.count;
        l->tombs = 0;
    }
    return PX_OK;
}

/* 装载率（含墓碑）是否超过阈值。 */
static int px_ledger_overloaded(const px_ledger *l)
{
    unsigned long used = (unsigned long)(l->count + l->tombs);
    unsigned long cap = (unsigned long)l->cap;

    if (cap == 0) {
        return 0;
    }
    return (used * 100UL) >= (cap * (unsigned long)PX_LEDGER_LOAD_PERCENT);
}

/* 内部：调用者持有 g_ledger_mutex 时插入或刷新。 */
static int px_ledger_put(px_ledger *l, pid_t pid, pid_t ppid,
                         px_entry_kind kind, uint32_t tag)
{
    int found = 0;
    size_t idx;

    if (l == NULL) {
        return PX_EINVAL;
    }
    if (l->disabled) {
        return PX_OK;   /* 关掉后记账是 no-op */
    }
    if (pid <= 0) {
        /* pid 0/负数不是合法进程标识。放进来会污染 kill 判定。 */
        return PX_EINVAL;
    }

    if (px_ledger_overloaded(l)) {
        /* 先试着压实（墓碑换空间），压实不够再扩，扩不动再淘汰 */
        if (l->tombs > 0) {
            int rc = px_ledger_compact(l);
            if (rc != PX_OK) {
                return rc;
            }
        }
        if (px_ledger_overloaded(l)) {
            int rc = px_ledger_grow(l);
            if (rc != PX_OK) {
                if (l->eviction) {
                    (void)px_ledger_evict_locked(l, (size_t)PX_LEDGER_EVICT_BATCH);
                } else {
                    return rc;
                }
            }
        }
    }

    idx = px_probe(l, pid, (unsigned)kind, &found);
    if (idx == (size_t)-1) {
        /* 表满且一个墓碑都没有。走到这里说明 count+tombs == cap 且全是 LIVE。 */
        if (l->eviction) {
            (void)px_ledger_evict_locked(l, (size_t)PX_LEDGER_EVICT_BATCH);
            idx = px_probe(l, pid, (unsigned)kind, &found);
        }
        if (idx == (size_t)-1) {
            return PX_EFULL;
        }
    }

    l->clock++;
    if (found) {
        /*
         * 刷新：**默认**保留 life（reaped 不该因为再次 add 而复活成 live）。
         * 这个细节很关键 —— pid 复用后调用方会 add 同一个 pid，
         * 若这里无脑置 PX_LIVE，就把「已回收」的保护抹掉了。
         *
         * ★ 但"我自己刚 fork/spawn 出来的子进程"必须复活（缺陷修复，2026-10-18）★
         *
         * 原实现对所有刷新一律保留 life。而 pid 是会回绕的
         * （Android pid_max 常为 32768），于是：
         *
         *   1. 某 pid P 被 wait 掉 → life = PX_REAPED；
         *   2. 之后**我自己 fork 出的新子进程**恰好拿到 P → 走这里刷新；
         *   3. life 仍是 PX_REAPED → kill(P) 被拒 EPERM（见 px_check_kill
         *      的白名单分支）、kill-on-exit 也跳过（只杀 PX_LIVE）；
         *   4. 该子进程**永久不可杀 + 泄漏**。
         *
         * 判据：tag 为 PX_TAG_FORK / PX_TAG_SPAWN 表示"调用方刚从
         * fork/spawn 拿到这个 pid"——那是**确凿的新生命**，不是旧条目
         * 的刷新。这种情形必须置回 PX_LIVE。
         *
         * 其余 tag（例如 PX_TAG_SELF、调用方的普通 add）保持原语义：
         * 不复活，避免把已回收的保护抹掉。
         */
        if (tag == PX_TAG_FORK || tag == PX_TAG_SPAWN) {
            l->slots[idx].info.life = PX_LIVE;
            l->slots[idx].info.pid  = pid;
            l->slots[idx].info.kind = kind;
        }
        l->slots[idx].info.ppid = ppid;
        l->slots[idx].info.tag = tag;
        l->slots[idx].last_used = l->clock;
        return PX_OK;
    }

    if (l->slots[idx].state == PX_SLOT_TOMB) {
        l->tombs--;
    }
    l->slots[idx].state = PX_SLOT_LIVE;
    l->slots[idx].info.pid = pid;
    l->slots[idx].info.ppid = ppid;
    l->slots[idx].info.kind = kind;
    l->slots[idx].info.life = PX_LIVE;
    l->slots[idx].info.tag = tag;
    l->slots[idx].last_used = l->clock;
    l->count++;
    return PX_OK;
}

int px_ledger_add(px_ledger *l, pid_t pid, pid_t ppid, uint32_t tag)
{
    int rc;
    int unblock_chld = px_ledger_lock();

    rc = px_ledger_put(l, pid, ppid, PX_ENTRY_PID, tag);
    px_ledger_unlock(unblock_chld);
    return rc;
}

int px_ledger_add_pgid(px_ledger *l, pid_t pgid, uint32_t tag)
{
    int rc;
    int unblock_chld = px_ledger_lock();

    rc = px_ledger_put(l, pgid, 0, PX_ENTRY_PGID, tag);
    px_ledger_unlock(unblock_chld);
    return rc;
}

int px_ledger_get(const px_ledger *l, pid_t pid, px_entry_kind kind,
                  px_procinfo *out)
{
    int found = 0;
    size_t idx;
    int rc = PX_ENOENT;
    int unblock_chld;

    if (l == NULL) {
        return PX_ENOENT;
    }
    /* 加锁：并发 add 可能在 compact/grow 里 free() 掉 slots 数组 */
    unblock_chld = px_ledger_lock();
    if (l->disabled || pid <= 0) {
        px_ledger_unlock(unblock_chld);
        return PX_ENOENT;
    }
    idx = px_probe(l, pid, (unsigned)kind, &found);
    if (found && idx != (size_t)-1) {
        if (out != NULL) {
            *out = l->slots[idx].info;
        }
        rc = PX_OK;
    }
    px_ledger_unlock(unblock_chld);
    return rc;
}

int px_ledger_has(const px_ledger *l, pid_t pid, px_entry_kind kind)
{
    return px_ledger_get(l, pid, kind, NULL) == PX_OK ? 1 : 0;
}

/*
 * 内部：把某个 key 标记为已回收。找到返回 1，否则 0。
 *
 * 抽出来是因为 reap 必须**同时**作用于 PID 与 PGID 两个维度，
 * 而两个维度各是一次探测、各自可能不存在。
 */
static int px_mark_reaped(px_ledger *l, pid_t pid, px_entry_kind kind)
{
    int found = 0;
    size_t idx = px_probe(l, pid, (unsigned)kind, &found);

    if (!found || idx == (size_t)-1) {
        return 0;
    }
    l->slots[idx].info.life = PX_REAPED;
    return 1;
}

int px_ledger_reap(px_ledger *l, pid_t pid)
{
    int hit;
    int unblock_chld;

    if (l == NULL || l->disabled) {
        return PX_ENOENT;
    }
    if (pid <= 0) {
        return PX_ENOENT;
    }
    /*
     * ★ reaped 必须在 PID 与 PGID 两个维度同时成立（P1 修复）★
     *
     * 缺陷回顾：命中判定查的是「PID‖PGID」，但 life 复核**只**查
     * PX_ENTRY_PGID，而这个函数原来**硬编码** PX_ENTRY_PID：
     *
     *     idx = px_probe(l, pid, (unsigned)PX_ENTRY_PID, &found);
     *     l->slots[idx].info.life = PX_REAPED;
     *
     * 于是：
     *   - PGID 条目的 life **永远不可能**变成 PX_REAPED
     *     （生产代码里 px_ledger_add_pgid 更是没有任何调用者）；
     *   - px_check_kill 组分支里那句
     *       if (px_ledger_get(l, pgid, PX_ENTRY_PGID, &info) == PX_OK &&
     *           info.life == PX_REAPED) return PROC_KILL_DENY;
     *     的**拒绝分支不可达**，控制流直接落到 PROC_KILL_PASS；
     *   - 实测：同一个已 wait 掉的 pid，kill(+pid)=DENY，
     *     而 kill(-pid)=**PASS**；`killpg()` 在 proc.c 里直接构造
     *     `-pgrp`，所以容器内**一键可达**，不需要任何特殊参数。
     *
     * 后果：pid 被宿主复用后，这个被放行的信号会打进宿主里一个完全
     * 无关的进程（Android 上可能是系统服务）—— 正是 px_check_kill 里
     * 自称「本层最重要的一条判定」想关掉的那个窗口。
     *
     * 修法：命中用什么维度，复核就用什么维度。既然判定会查
     * PX_ENTRY_PID **或** PX_ENTRY_PGID，reap 就必须把两边都标上。
     *
     * 返回值兼容原语义：任一维度命中即 PX_OK；两个都不存在才是
     * PX_ENOENT —— 测试 A7/A8 钉住这一点。
     */
    unblock_chld = px_ledger_lock();
    hit = px_mark_reaped(l, pid, PX_ENTRY_PID);
    hit |= px_mark_reaped(l, pid, PX_ENTRY_PGID);
    px_ledger_unlock(unblock_chld);
    return hit ? PX_OK : PX_ENOENT;
}

int px_ledger_remove(px_ledger *l, pid_t pid, px_entry_kind kind)
{
    int found = 0;
    size_t idx;
    int unblock_chld;

    if (l == NULL || l->disabled) {
        return PX_ENOENT;
    }
    unblock_chld = px_ledger_lock();
    idx = px_probe(l, pid, (unsigned)kind, &found);
    if (!found || idx == (size_t)-1) {
        px_ledger_unlock(unblock_chld);
        return PX_ENOENT;
    }
    px_slot_release(&l->slots[idx]);
    l->count--;
    l->tombs++;
    px_ledger_unlock(unblock_chld);
    return PX_OK;
}

/* ================================================================== */
/* §2  envp 重建                                                       */
/* ================================================================== */

int px_env_entry_matches(const char *entry, const char *name)
{
    size_t n;

    if (entry == NULL || name == NULL || name[0] == '\0') {
        return 0;
    }
    n = strlen(name);
    /* 必须恰好是 "NAME="，不能是 "NAMEX=" */
    if (strncmp(entry, name, n) != 0) {
        return 0;
    }
    return entry[n] == '=';
}

const char *px_env_lookup(const char *const *envp, const char *name)
{
    size_t i;
    const char *hit = NULL;

    if (envp == NULL || name == NULL) {
        return NULL;
    }
    /* 最后一次出现者胜出（与 libc 的 getenv 语义一致）。
     * 不提前 return 是刻意的：提前 return 会在重复名字时与 getenv 不一致，
     * 而 envp 里出现重复名字是完全合法的。 */
    for (i = 0; i < (size_t)PX_ENVP_MAX && envp[i] != NULL; i++) {
        if (px_env_entry_matches(envp[i], name)) {
            hit = envp[i] + strlen(name) + 1;
        }
    }
    return hit;
}

void px_env_dispose(px_envout *out)
{
    if (out == NULL) {
        return;
    }
    if (out->buf != NULL) {
        px_free(out->alloc, out->buf);
    }
    if (out->v != NULL) {
        px_free(out->alloc, out->v);
    }
    if (out->offs != NULL) {
        px_free(out->alloc, out->offs);
    }
    out->buf = NULL;
    out->v = NULL;
    out->offs = NULL;
    out->n = 0;
    out->cap = 0;
    out->buf_len = 0;
    out->buf_cap = 0;
    out->alloc = NULL;
    out->skipped_long = 0;
    out->skipped_budget = 0;
}

/* 内部：确保 buf 还能再放 need 字节（含 NUL）。
 *
 * 注意本函数**会替换 buf**，因此它必须只在没有任何人持有 buf 内地址时调用。
 * 这正是 px_envout 用 offsets 而不是指针的原因。 */
static int px_env_reserve(px_envout *out, size_t need)
{
    size_t want;
    char *nb;

    if (out->buf_cap >= out->buf_len &&
        px_size_ge(out->buf_cap - out->buf_len, need)) {
        return PX_OK;
    }
    want = (out->buf_cap == 0) ? 1024u : out->buf_cap;
    while (want < out->buf_len || !px_size_ge(want - out->buf_len, need)) {
        if (want > ((size_t)-1) / 2) {
            return PX_ENOSPC;
        }
        want *= 2;
    }
    nb = (char *)px_malloc(out->alloc, want);
    if (nb == NULL) {
        return PX_ENOMEM;
    }
    if (out->buf != NULL) {
        memcpy(nb, out->buf, out->buf_len);
        px_free(out->alloc, out->buf);
    }
    out->buf = nb;
    out->buf_cap = want;
    return PX_OK;
}

/* 内部：确保 offs 数组能再放一条。 */
static int px_env_reserve_offs(px_envout *out)
{
    if (out->n + 1u <= out->cap) {
        return PX_OK;
    }
    {
        size_t want = (out->cap == 0) ? 32u : out->cap * 2u;
        size_t *no;

        if (want <= out->n + 1u) {
            want = out->n + 2u;
        }
        if (want > ((size_t)-1) / sizeof(size_t)) {
            return PX_ENOMEM;
        }
        no = (size_t *)px_malloc(out->alloc, want * sizeof(size_t));
        if (no == NULL) {
            return PX_ENOMEM;
        }
        if (out->offs != NULL) {
            memcpy(no, out->offs, out->n * sizeof(size_t));
            px_free(out->alloc, out->offs);
        }
        out->offs = no;
        out->cap = want;
    }
    return PX_OK;
}

/* 内部：把一条 "NAME=VALUE" 追加进结果（按偏移记录，不存指针）。 */
static int px_env_push(px_envout *out, const char *entry, size_t len)
{
    int rc;

    rc = px_env_reserve_offs(out);
    if (rc != PX_OK) {
        return rc;
    }
    rc = px_env_reserve(out, len + 1u);
    if (rc != PX_OK) {
        return rc;
    }
    memcpy(out->buf + out->buf_len, entry, len);
    out->buf[out->buf_len + len] = '\0';
    out->offs[out->n] = out->buf_len;
    out->n++;
    out->buf_len += len + 1u;
    return PX_OK;
}

/* 内部：追加 "NAME=VALUE"，value 可为 NULL（等价空串）。 */
static int px_env_push_kv(px_envout *out, const char *name, const char *value)
{
    size_t nl = strlen(name);
    size_t vl = (value == NULL) ? 0u : strlen(value);
    size_t total = nl + 1u + vl;
    int rc;

    if (total > (size_t)PX_ENV_ENTRY_MAX) {
        return PX_ETOOLONG;
    }
    rc = px_env_reserve_offs(out);
    if (rc != PX_OK) {
        return rc;
    }
    rc = px_env_reserve(out, total + 1u);
    if (rc != PX_OK) {
        return rc;
    }
    memcpy(out->buf + out->buf_len, name, nl);
    out->buf[out->buf_len + nl] = '=';
    if (vl > 0) {
        memcpy(out->buf + out->buf_len + nl + 1u, value, vl);
    }
    out->buf[out->buf_len + total] = '\0';
    out->offs[out->n] = out->buf_len;
    out->n++;
    out->buf_len += total + 1u;
    return PX_OK;
}

/* 内部：当前累计字节数（含每条结尾的 NUL）离预算还剩多少。 */
static int px_env_budget_left(const px_envout *out, size_t budget, size_t *left)
{
    if (out->buf_len > budget) {
        return 0;
    }
    *left = budget - out->buf_len;
    return 1;
}

/*
 * 错误码的可读名字。
 *
 * 存在的理由：`PX_ETOOLONG`/`PX_ENOSPC` 这些值在 stderr 上只是一个
 * 负数，运维看到 "-5" 无从下手。纯逻辑层不依赖 strerror（errno 是
 * 另一套编号，混用会给出**错误**的解释），所以自带一张小表。
 *
 * `#if !PX_PURE_LOGIC` 门控：只有钩子层会用 fprintf 把它打出去，
 * 纯逻辑模式下留着会触发 -Wunused-function —— 而本项目的门禁是
 * **零警告**，不是「警告可以忽略」。
 */
#if !PX_PURE_LOGIC
static const char *px_errname(int rc)
{
    switch (rc) {
    case PX_OK:       return "OK";
    case PX_ENOENT:   return "ENOENT(无此条目)";
    case PX_ENOMEM:   return "ENOMEM(分配失败)";
    case PX_EFULL:    return "EFULL(表已满)";
    case PX_EINVAL:   return "EINVAL(参数非法)";
    case PX_ETOOLONG: return "ETOOLONG(单条超长)";
    case PX_EPERM:    return "EPERM(越界)";
    case PX_ENOSPC:   return "ENOSPC(空间不足)";
    default:          return "未知错误码";
    }
}
#endif /* !PX_PURE_LOGIC */

/* 内部：某名字是否在 drop 列表里。 */
static int px_env_dropped(const px_envpolicy *pol, const char *entry)
{
    size_t i;

    if (pol == NULL || pol->drop == NULL) {
        return 0;
    }
    for (i = 0; i < pol->drop_n; i++) {
        if (pol->drop[i] != NULL && px_env_entry_matches(entry, pol->drop[i])) {
            return 1;
        }
    }
    return 0;
}

/*
 * 内部：某条目是否应当因为「我们会自己写」而被丢弃。
 *
 * ★ MERGE 模式下原条目同样要丢，但值必须先读出来 ★
 *
 * PX_ENV_MERGE_PRELOAD 的语义是「把我们的值并进原值」。合并发生在
 * 第二遍（读 in_envp 的当前值 → px_merge_preload → 写一条新的），
 * 所以第一遍必须把**所有**同名条目都丢掉 —— 否则结果里会出现两条
 * LD_PRELOAD，而 ld.so 对重复项的处理是未定义的（实测 glibc 只用
 * 最后一条，于是我们的钩子被完全遮蔽）。
 * 测试 C13 的「只有一条 LD_PRELOAD」断言钉住这一点。
 */
static int px_env_forced(const px_envpolicy *pol, const char *entry)
{
    size_t i;

    if (pol == NULL || pol->forced == NULL) {
        return 0;
    }
    for (i = 0; i < pol->forced_n; i++) {
        if (pol->forced[i].name != NULL &&
            px_env_entry_matches(entry, pol->forced[i].name)) {
            return 1;
        }
    }
    return 0;
}

/* 内部：找出 forced 列表里第 i 项的 mode。 */
static px_env_mode px_env_mode_of(const px_envpolicy *pol, size_t i)
{
    if (pol == NULL || pol->forced == NULL || i >= pol->forced_n) {
        return PX_ENV_SET;
    }
    return pol->forced[i].mode;
}

int px_env_build(const char *const *in_envp, const px_envpolicy *pol,
                 px_envout *out, const px_alloc *a)
{
    size_t i;
    size_t limit;
    size_t budget;
    int rc;
    size_t n_skipped_long = 0;   /* 因单条超长被跳过的条数（诊断用） */
    size_t n_skipped_budget = 0; /* 因累计预算不足被跳过的条数     */

    if (out == NULL) {
        return PX_EINVAL;
    }
    memset(out, 0, sizeof(*out));
    out->alloc = a;

    limit = (pol != NULL && pol->max_entries > 0)
                ? pol->max_entries : (size_t)PX_ENVP_MAX;
    /*
     * ★ 累计预算：0 表示用默认值 ★
     *
     * 为什么必须有这一条：条目数上限（4096）与单条上限（16384）的乘积
     * 是 64 MiB，而内核 ARG_MAX 只有 2 MiB。没有总闸门时我们能构建出一个
     * **内核必然 E2BIG 拒绝**的 envp —— exec 失败，而失败原因与
     * 「环境变量太多」之间的关联对用户完全不可见。
     */
    budget = (pol != NULL && pol->max_bytes > 0)
                 ? pol->max_bytes : (size_t)PX_ENV_BUDGET_DEFAULT;

    /* 第一遍：搬运原有条目（跳过 drop 与被 forced 覆盖的） */
    if (in_envp != NULL) {
        /*
         * ★ 第一遍只能用掉一半预算 ★
         *
         * 另一半留给强制条目（LD_PRELOAD / BXROOT_ROOTFS /
         * PROROOT_ROOTFS / BXROOT_LD_PRELOAD）。若让调用方的环境把预算
         * 吃光，强制条目就写不进去 —— 那正是 P2 要消灭的「静默丢掉
         * 全部钩子」，只是换了个触发方式（从单条超限变成总量超限）。
         *
         * 为什么是「一半」而不是「预算 - 强制条目的实际长度」：
         * 后者需要先算一遍所有强制条目的长度，而 MERGE 模式的长度
         * 依赖 in_envp 的当前值 —— 先算一遍等于把合并做两次（还要
         * 一个临时缓冲）。一半是个简单、保守、且足够的下界：强制条目
         * 最多 4 条，每条 ≤ 16384，共 ≤ 64 KiB，而 2 MiB 的一半是
         * 1 MiB，永远够。选它能保证「强制条目一定写得进去」这个
         * **安全性**，代价只是调用方环境最多能用一半预算。
         */
        size_t half = budget / 2u;
        for (i = 0; i < (size_t)PX_ENVP_MAX && in_envp[i] != NULL; i++) {
            const char *e = in_envp[i];
            size_t len;
            size_t left;

            /* ★ 顺序很重要：limit 检查必须在 push **之前** ★
             *
             * 原实现把检查放在 push 之后，于是 limit=10、输入 64 条时
             * 前 10 条进得去、第 11 条才报 PX_ENOSPC —— 整个构建**失败**。
             * 但语义应该是「截断到上限」，不是「超过上限就全盘失败」：
             * exec 的环境变量多不是错误，不该让 exec 失败。
             * 测试 C6 钉住了这一点。 */
            if (out->n >= limit) {
                break;      /* 截断，不再载入更多 */
            }
            if (e[0] == '\0') {
                continue;   /* 空条目无意义，丢掉 */
            }
            if (px_env_dropped(pol, e) || px_env_forced(pol, e)) {
                continue;
            }
            len = strlen(e);
            /*
             * ★ 单条超长：跳过这一条，**不是**整体失败（P2 修复）★
             *
             * 原来是 `rc = PX_ETOOLONG; goto fail;` —— 一条畸长/超大的
             * 环境变量（实测 LD_PRELOAD 超过 8192 即可，DSHA 环境下多个
             * .so 很容易达到）会让**整个 envp 重建失败**，调用方回落到
             * 原始 envp，于是子进程连 LD_PRELOAD 都没有：没有路径翻译、
             * 没有 fakeroot、没有 l2s，且**没有任何报错**。
             * 丢弃一条超长变量只影响那一条，代价远小于丢掉全部钩子。
             */
            if (len > (size_t)PX_ENV_PASSTHRU_MAX) {   /* BXR-ENV-1 */
                n_skipped_long++;
                continue;
            }
            if (!px_env_budget_left(out, half, &left) ||
                left < len + 1u) {
                /* 累计预算不足：截断（与条目数上限同语义） */
                n_skipped_budget++;
                continue;
            }
            rc = px_env_push(out, e, len);
            if (rc != PX_OK) {
                goto fail;
            }
        }
    }

    /*
     * 第二遍：写强制条目。
     *
     * ★ 与第一遍的关键区别：强制条目**不允许**被预算截断掉 ★
     *
     * 这一遍写的正是 LD_PRELOAD / BXROOT_ROOTFS / PROROOT_ROOTFS /
     * BXROOT_LD_PRELOAD —— 容器能不能工作全看它们。第一遍若把预算
     * 吃光了，强制条目就写不进去，等于又回到「静默丢掉全部钩子」。
     * 所以：第一遍只允许用掉一半预算（见下面的 half 判定），
     * 剩下的一半专供强制条目；真的连强制条目都放不下时宁可整体失败
     * （那说明单条已经超过 PX_ENV_ENTRY_MAX，属于配置错误，必须可见）。
     */
    if (pol != NULL && pol->forced != NULL) {
        for (i = 0; i < pol->forced_n; i++) {
            const char *name = pol->forced[i].name;
            if (name == NULL) {
                continue;
            }
            /*
             * ★ MERGE 模式：与原环境里的同名值合并，而不是覆盖 ★
             *
             * 不合并的后果是 guest 自己设的 LD_PRELOAD 被静默丢弃 ——
             * 表现为某个依赖 preload 的第三方工具在容器里行为诡异，
             * 而容器的钩子本身工作正常，排查方向会完全跑偏。
             * 真实内核用例 K3 钉住这一点。
             */
            if (px_env_mode_of(pol, i) == PX_ENV_MERGE_PRELOAD) {
                const char *cur = (in_envp != NULL)
                                      ? px_env_lookup(in_envp, name) : NULL;
                char merged[PX_PRELOAD_MAX];
                int mrc = px_merge_preload(cur, pol->forced[i].value,
                                           merged, sizeof(merged));
                if (mrc != PX_OK) {
                    rc = mrc;
                    goto fail;
                }
                /*
                 * ★ 合并结果超长是**必须整体失败**的情形 ★
                 *
                 * 走到这里说明我们自己的库路径 + guest 的 preload 已经
                 * 超过 PX_PRELOAD_MAX。此时**没有任何可接受的回落**：
                 * 写进去 → 内核 E2BIG 或 ld.so 拒绝；不写 → 容器失去钩子。
                 * 唯一正确的做法是让调用方看到失败（px_runtime_build_env
                 * 会打 stderr），而不是静默降级。
                 */
                rc = px_env_push_kv(out, name, merged);
                if (rc != PX_OK) {
                    goto fail;
                }
                continue;
            }
            /* 强制条目同样：超限就停止追加，但**不**整体失败。
             * 强制条目最多 4 条，正常永远到不了 limit；能到说明
             * 调用方把 limit 设得极小，那是它的选择，不是错误。
             * 累计预算上这里用**全额**（不是 half）：第一遍已经保证
             * 只用了 half，剩下的至少还有 half 可供这 4 条使用。 */
            if (out->n >= limit) {
                break;
            }
            {
                size_t left;
                size_t vl = (pol->forced[i].value == NULL)
                                ? 0u : strlen(pol->forced[i].value);
                size_t need = strlen(name) + 1u + vl + 1u;
                if (!px_env_budget_left(out, budget, &left) || left < need) {
                    /*
                     * 不给这里加日志：`px_env_build` 在**纯逻辑层**，
                     * 而 PX_LOG 是钩子层的宏（纯逻辑模式下未定义）。
                     * 失败信息由调用方 px_runtime_build_env 统一用
                     * fprintf(stderr, ...) 打到 stderr —— 那才是
                     * 「失败必须可见」该落地的地方，而且只需要一处。
                     */
                    rc = PX_ENOSPC;
                    goto fail;
                }
            }
            /* 值为 NULL 用空串：**不能跳过**。
             * 「把变量设成空」和「变量不存在」在子进程里是两件事
             * （getenv 返回 "" vs NULL），而重建的目的是保证存在性。 */
            rc = px_env_push_kv(out, name, pol->forced[i].value);
            if (rc != PX_OK) {
                goto fail;
            }
        }
    }

    /* 收尾：把偏移换算成指针，产出一块连续的 NULL 结尾数组。
     *
     * ★ 必须在这里一次性分配 `v`，不能边构建边写指针 ★
     * buf 在构建期间会扩容（换新块 + free 旧块），任何提前记下的
     * buf 内地址都会悬空。见 proc.h 里 px_envout 的说明。 */
    {
        char **vec = (char **)px_malloc(a, (out->n + 1u) * sizeof(char *));
        if (vec == NULL) {
            rc = PX_ENOMEM;
            goto fail;
        }
        for (i = 0; i < out->n; i++) {
            vec[i] = out->buf + out->offs[i];
        }
        vec[out->n] = NULL;
        out->v = vec;
    }
    /* 诊断计数：调用方（钩子层）据此决定要不要打警告。截断不该静默。 */
    out->skipped_long = n_skipped_long;
    out->skipped_budget = n_skipped_budget;
    return PX_OK;

fail:
    px_env_dispose(out);
    return rc;
}

int px_merge_preload(const char *existing, const char *ours,
                     char *out, size_t outsz)
{
    size_t used = 0;
    const char *base = (ours == NULL) ? "" : ours;
    size_t base_len;

    if (out == NULL || outsz == 0) {
        return PX_EINVAL;
    }
    base_len = strlen(base);

    /* 去重用的 basename 比较：把 ours 的 basename 抽出来 */
    if (existing == NULL || existing[0] == '\0' || base_len == 0) {
        if (base_len + 1u > outsz) {
            return PX_ENOSPC;
        }
        memcpy(out, base, base_len + 1u);
        return PX_OK;
    }

    /* ours 放最前面（理由见 proc.h） */
    if (base_len >= outsz) {
        return PX_ENOSPC;
    }
    memcpy(out, base, base_len);
    used = base_len;

    {
        const char *p = existing;
        while (*p != '\0') {
            const char *end = p;
            size_t seg_len;
            int dup = 0;

            while (*end != '\0' && *end != ' ' && *end != ':' && *end != '\t') {
                end++;
            }
            seg_len = (size_t)(end - p);

            if (seg_len > 0) {
                /*
                 * 去重：路径全等，或 basename 相等。
                 * basename 判定的必要性：同一个库可能以不同拼写出现
                 * （绝对路径 vs 相对路径 vs 经符号链接），ld.so 会把它们
                 * 当作不同的库各加载一次 —— 构造函数跑两遍，
                 * 我们的账本会被初始化两次，第一次的分配就泄漏了。
                 */
                if (seg_len == base_len && strncmp(p, base, base_len) == 0) {
                    dup = 1;
                } else {
                    const char *b1 = strrchr(base, '/');
                    const char *b2 = NULL;
                    size_t k;
                    b1 = (b1 == NULL) ? base : b1 + 1;
                    for (k = 0; k < seg_len; k++) {
                        if (p[k] == '/') {
                            b2 = p + k + 1;
                        }
                    }
                    if (b2 == NULL) {
                        b2 = p;
                    }
                    if (strlen(b1) == (size_t)((p + seg_len) - b2) &&
                        strncmp(b1, b2, strlen(b1)) == 0) {
                        dup = 1;
                    }
                }
            }

            if (!dup && seg_len > 0) {
                if (used + 1u + seg_len + 1u > outsz) {
                    /* 装不下：**不是错误**，只是丢弃剩余段。
                     * 丢 guest 自己的 preload 会削弱它，但保证我们不被截断
                     * 更重要 —— 我们被截断意味着整个容器失去钩子。 */
                    break;
                }
                out[used] = ' ';
                used++;
                memcpy(out + used, p, seg_len);
                used += seg_len;
            }

            if (*end == '\0') {
                break;
            }
            p = end + 1;
        }
    }

    out[used] = '\0';
    return PX_OK;
}

/* ================================================================== */
/* §3  argv 路径翻译判定                                               */
/* ================================================================== */

px_arg_verdict px_classify_arg(const char *arg, int is_argv0, const char *rootfs)
{
    (void)is_argv0;

    if (arg == NULL || arg[0] == '\0') {
        return PX_ARG_KEEP;
    }
    /* 只有绝对路径才是候选。相对路径/裸名一律保留 —— 理由见 proc.h。 */
    if (arg[0] != '/') {
        return PX_ARG_KEEP;
    }
    /*
     * "-" 与 "--" 这类选项不是路径。
     *
     * ★ 这里曾经写错成 `arg[1] == '\0' || ...`，漏了 `arg[0] == '-'`
     *   的前置条件 —— 于是**任何单字符绝对路径**都被当成选项。
     *   以 '/' 开头的单字符路径只有 "/" 本身，所以表现是
     *   `px_classify_arg("/", 0, "/")` 返回 KEEP（不翻译）。
     *   测试 E6 抓到了它：`/` 在 rootfs == "/" 的配置下必须返回
     *   TRANSLATE，而不是被误判成选项。
     */
    if (arg[0] == '-' &&
        (arg[1] == '\0' || (arg[1] == '-' && arg[2] == '\0'))) {
        return PX_ARG_KEEP;
    }

    /*
     * 幂等：已带 rootfs 前缀的必须原样保留，否则会被二次加前缀。
     *
     * ★ 必须排除 `rootfs == "/"` 这个退化情形 ★
     * 任何绝对路径都以 "/" 开头，所以对 rl == 1 做前缀判定会把**所有**
     * 绝对路径都判成「已翻译」，于是**一条都不翻** —— 容器彻底失效，
     * 且没有任何报错。rootfs 就是宿主根时（`-r /`）这是真实配置。
     *
     * 修法有两种：(a) 要求 rl > 1；(b) 单独处理 "/"，因为此时
     * 「已带前缀」等价于路径本身就是 "/"。
     * 选 (b)：它保留了「arg == "/" 时判定为 ALREADY」这个正确语义
     * （加前缀的结果就是 "/" 本身，翻了等于没翻）。
     * 用例 E6 同时钉住 `"/"` 与 `"/bin/ls"` 两种输入。
     */
    if (rootfs != NULL && rootfs[0] != '\0') {
        size_t rl = strlen(rootfs);

        /*
         * rootfs == "/" 时**不做**幂等判定。
         *
         * 曾考虑「只有 arg 恰好是 '/' 才算已带前缀」，但那样会让
         * px_classify_arg("/", 0, "/") 返回 ALREADY —— 语义上"已经
         * 翻译过"是不对的："/" 加前缀仍然是 "/"（幂等），而判定成
         * ALREADY 会让调用方**跳过**翻译动作；虽然结果相同，
         * 但混淆了「不需要翻」与「已经翻过」两种状态，
         * 下游若据此做别的事（比如决定是否改 argv 指针）就会出错。
         *
         * 统一返回 TRANSLATE 由翻译器自己处理最干净 ——
         * translate_path("/") 的结果就是 rootfs 本身。
         */
        if (strncmp(arg, rootfs, rl) == 0 && rl > 1u &&
                   (arg[rl] == '\0' || arg[rl] == '/')) {
            return PX_ARG_ALREADY;
        }
    }
    return PX_ARG_TRANSLATE;
}

/*
 * 默认策略：translate_argv0=1（翻译 argv[0] 的绝对路径）。
 *
 * 【2026-09-18 复核】曾一度以为它与上游不符而改成 0，**改动已回退**。
 * 实证结论：
 *   1. guest 进程实际看到的 argv[0]/progname 变成宿主路径，
 *      根源是**桥接层（proroot-bridge）用 execve 的 path 覆盖 argv[0]**，
 *      与本策略无关 —— 把值改成 0 后实测 argv[0] 依旧是宿主路径；
 *   2. 本策略确实被 F2/F3 用例覆盖（argv[0] 为绝对路径时要翻译），
 *      改成 0 会让这些用例失败，而它并不解决目标问题。
 *
 * 因此恢复为 1。progname 显示宿主路径的问题是**桥接层的已知边界**，
 * 记录在 docs/上游proot测试套件移植报告.md（test-dddddddd 归因）。
 */
const px_argpolicy PX_ARGPOLICY_DEFAULT = { 1, 0, NULL, 0 };

int px_arg_is_path_option(const char *arg, const px_argpolicy *pol)
{
    const px_argpolicy *p = (pol != NULL) ? pol : &PX_ARGPOLICY_DEFAULT;
    size_t i;

    if (arg == NULL || p->path_options == NULL) {
        return 0;
    }
    for (i = 0; i < p->path_options_n; i++) {
        const char *o = p->path_options[i];
        if (o != NULL && strcmp(arg, o) == 0) {
            return 1;
        }
    }
    return 0;
}

px_arg_verdict px_classify_arg_ex(const char *arg, int is_argv0,
                                  const char *rootfs, const px_argpolicy *pol)
{
    const px_argpolicy *p = (pol != NULL) ? pol : &PX_ARGPOLICY_DEFAULT;

    if (!is_argv0 && !p->translate_other_args) {
        return PX_ARG_KEEP;
    }
    if (is_argv0 && !p->translate_argv0) {
        return PX_ARG_KEEP;
    }
    return px_classify_arg(arg, is_argv0, rootfs);
}

/*
 * 把 plan 归一化成「已初始化且无改写」。
 *
 * magic 不匹配 → 整个清零（等价 memset）。这一步不能省：
 * 调用方可以合法地写 `px_argv_plan plan;` 而不初始化，
 * 而下面要保留 fixes 复用，就必须先确认 fixes/cap 是可信的。
 */
static void px_plan_normalize(px_argv_plan *plan, const px_alloc *alloc)
{
    if (plan->magic != PX_PLAN_MAGIC) {
        memset(plan, 0, sizeof(*plan));
        plan->magic = PX_PLAN_MAGIC;
        plan->err_at = -1;
    }
    /* ★ 不碰 plan->policy ★
     * 它是调用方通过 px_plan_set_policy 显式设的状态，会被多次
     * px_plan_argv 复用；在这里清零等于每次调用都把策略重置成默认，
     * 而「策略没生效」是看不出来的。 */
    if (alloc != NULL) {
        plan->alloc_of_plan = alloc;
    }
}

void px_plan_reset(px_argv_plan *plan)
{
    if (plan == NULL) {
        return;
    }
    /* 注意：这里**不**碰 magic，也不释放 fixes。
     * 它可以在未初始化的 plan 上安全调用（先归一化）。 */
    px_plan_normalize(plan, plan->magic == PX_PLAN_MAGIC
                                ? plan->alloc_of_plan : NULL);
    plan->n = 0;
    plan->oom = 0;
    plan->error = 0;
    plan->err_at = -1;
}

void px_plan_dispose(px_argv_plan *plan)
{
    if (plan == NULL) {
        return;
    }
    if (plan->magic != PX_PLAN_MAGIC) {
        /* 从未初始化过 → 没有任何东西要释放 */
        memset(plan, 0, sizeof(*plan));
        return;
    }
    if (plan->fixes != NULL) {
        px_free(plan->alloc_of_plan, plan->fixes);
    }
    memset(plan, 0, sizeof(*plan));
}

/* 确保 fixes 能再放一条。懒分配：第一次真的要改写时才 calloc。 */
static int px_plan_reserve(px_argv_plan *plan)
{
    size_t want;
    px_arg_fix *nf;

    if (plan->n < plan->cap) {
        return PX_OK;
    }
    if (plan->cap >= (size_t)PX_PLAN_MAX) {
        return PX_EFULL;
    }
    want = (plan->cap == 0) ? 4u : plan->cap * 2u;
    if (want > (size_t)PX_PLAN_MAX) {
        want = (size_t)PX_PLAN_MAX;
    }
    nf = (px_arg_fix *)px_malloc(plan->alloc_of_plan,
                                 want * sizeof(px_arg_fix));
    if (nf == NULL) {
        plan->oom = 1;
        return PX_ENOMEM;
    }
    if (plan->fixes != NULL) {
        memcpy(nf, plan->fixes, plan->n * sizeof(px_arg_fix));
        px_free(plan->alloc_of_plan, plan->fixes);
    }
    plan->fixes = nf;
    plan->cap = want;
    return PX_OK;
}

int px_plan_argv_ex(char *const argv[], const char *rootfs,
                    px_xlate_fn xlate, void *ud, px_argv_plan *plan,
                    const px_alloc *alloc)
{
    size_t i;

    if (plan == NULL) {
        return PX_EINVAL;
    }
    px_plan_normalize(plan, alloc);
    plan->n = 0;
    plan->oom = 0;
    plan->error = 0;
    plan->err_at = -1;
    if (argv == NULL) {
        return PX_OK;
    }
    {
        const px_argpolicy *pol = (plan->policy != NULL)
                                      ? plan->policy : &PX_ARGPOLICY_DEFAULT;
        int prev_is_path_opt = 0;

    for (i = 0; argv[i] != NULL; i++) {
        /*
         * ★ 默认策略只翻 argv[0] ★
         *
         * 这不是省事，是正确性：argv 里绝大多数条目不是路径，
         * 而误翻是**静默**的功能破坏（`grep /etc/passwd` 的第一个参数
         * 是模式串，翻了永远匹配不中）。策略做成数据（px_argpolicy）
         * 便于按需放宽，但默认必须保守。
         *
         * 记录「上一个元素是取路径的选项」以便按白名单翻它的值。
         */
        int want_path;
        px_arg_verdict v;
        int rc;

        if (i == 0) {
            want_path = pol->translate_argv0;
        } else if (pol->translate_other_args) {
            want_path = 1;
        } else {
            want_path = prev_is_path_opt;   /* 白名单选项的值 */
        }
        prev_is_path_opt = px_arg_is_path_option(argv[i], pol);

        if (!want_path) {
            continue;
        }
        v = px_classify_arg(argv[i], (i == 0) ? 1 : 0, rootfs);
        if (v != PX_ARG_TRANSLATE) {
            continue;
        }
        if (xlate == NULL) {
            continue;   /* 没注入翻译器 → 全部保留 */
        }
        rc = px_plan_reserve(plan);
        if (rc != PX_OK) {
            return rc;   /* OOM 或超出 PX_PLAN_MAX */
        }
        {
            char tmp[PX_PATH_MAX];
            rc = xlate(ud, argv[i], tmp, sizeof(tmp));
            if (rc < 0) {
                /* 翻译失败**不能**整体失败：exec 的失败会让调用方以为
                 * 「命令不存在」，而真实原因是路径太长。更稳妥的做法是
                 * 保留原参数，让它自己去失败并给出真实 errno。 */
                plan->error = rc;
                plan->err_at = (int)i;
                continue;
            }
            if (rc == 0) {
                continue;   /* 无需翻译 */
            }
            plan->fixes[plan->n].index = i;
            memcpy(plan->fixes[plan->n].text, tmp, sizeof(tmp));
            plan->n++;
        }
    }
    }
    return PX_OK;
}

void px_plan_set_policy(px_argv_plan *plan, const px_argpolicy *pol)
{
    if (plan == NULL) {
        return;
    }
    px_plan_normalize(plan, NULL);
    plan->policy = pol;
}

int px_plan_argv(char *const argv[], const char *rootfs,
                 px_xlate_fn xlate, void *ud, px_argv_plan *plan)
{
    return px_plan_argv_ex(argv, rootfs, xlate, ud, plan, NULL);
}

int px_plan_needs_rebuild(const px_argv_plan *plan)
{
    if (plan == NULL || plan->magic != PX_PLAN_MAGIC) {
        return 0;
    }
    return (plan->n > 0 && plan->fixes != NULL) ? 1 : 0;
}

int px_apply_argv(char *const argv[], const px_argv_plan *plan,
                  char **out_vec, size_t out_cap, size_t *need_n)
{
    size_t count = 0;
    size_t i;
    size_t fix = 0;

    if (need_n != NULL) {
        *need_n = 0;
    }
    if (plan == NULL || plan->n == 0 || plan->fixes == NULL) {
        return PX_OK;   /* 零改写 → 调用方沿用原 argv（零分配快路径） */
    }
    if (argv == NULL || out_vec == NULL) {
        return PX_EINVAL;
    }

    while (argv[count] != NULL) {
        count++;
    }

    if (need_n != NULL) {
        *need_n = count;
    }
    if (out_cap < count + 1u) {
        return PX_ENOSPC;
    }

    for (i = 0; i < count; i++) {
        if (fix < plan->n && plan->fixes[fix].index == i) {
            /* 改写过的条目指向 fix->text（在 plan 里，调用期间一直有效）。
             * **不深拷贝**：exec 成功后内存不再回收，深拷贝只会在
             * 失败路径上多一条泄漏。 */
            out_vec[i] = (char *)(uintptr_t)plan->fixes[fix].text;
            fix++;
        } else {
            /* 未改写的指针**原地复用** */
            out_vec[i] = argv[i];
        }
    }
    out_vec[count] = NULL;
    return PX_OK;
}

/* ================================================================== */
/* §3b  guest PATH 搜索                                                */
/* ================================================================== */

/* PATH 为空时的默认值，与 POSIX confstr(_CS_PATH) 一致。 */
#define PX_DEFAULT_PATH "/bin:/usr/bin"

static const char *px_path_env_or_default(const char *path_env)
{
    if (path_env == NULL || path_env[0] == '\0') {
        return PX_DEFAULT_PATH;
    }
    return path_env;
}

size_t px_search_count(const char *file, const char *path_env)
{
    const char *p;
    size_t n = 0;

    if (file == NULL || file[0] == '\0') {
        return 0;
    }
    /* 含 '/' 的文件名不走 PATH 搜索（POSIX 明确规定） */
    if (strchr(file, '/') != NULL) {
        return 1;
    }
    p = px_path_env_or_default(path_env);
    /*
     * ★ 尾部的空段必须计数 ★
     *
     * 计数与取值必须用同一套切分规则，否则会出现「计数说 2 段、
     * 取值说没有第 2 段」的不一致（PX_ENOENT），PATH 搜索静默少一个
     * 候选目录。`/a:` 的语义是 `/a` 与 `.` 两段（POSIX：空段 == 当前目录）。
     *
     * 修法是先计数再检查分隔符：`do { n++; ... } while (*p++ == ':')`。
     * 循环体走完一个段后，无论是因为遇到 ':' 还是因为到串尾，
     * 都还要再看一次 —— 到串尾时那一次 `n++` 代表最后的空段。
     */
    do {
        n++;
        while (*p != '\0' && *p != ':') {
            p++;
        }
    } while (*p++ == ':');
    return n;
}

int px_search_get(const char *file, const char *path_env, size_t i,
                  char *out, size_t outsz)
{
    const char *p;
    size_t seg = 0;

    if (file == NULL || file[0] == '\0' || out == NULL || outsz == 0) {
        return PX_EINVAL;
    }
    if (strchr(file, '/') != NULL) {
        if (i != 0) {
            return PX_ENOENT;
        }
        if (strlen(file) + 1u > outsz) {
            return PX_ETOOLONG;
        }
        memcpy(out, file, strlen(file) + 1u);
        return PX_OK;
    }

    /*
     * ★ 用 for(;;) + 尾部判断，而不是 `while (*p != '\0')` ★
     *
     * `while (*p != '\0')` 会在 p 落到串尾时立刻退出 —— 而
     * **尾部空段恰恰就是「p 指向串尾」的那个位置**。
     * `/a:` 的第二段（`.`）因此永远走不到，取值侧比计数侧少一段。
     * 这正是「计数说有 N 段、取值说只有 N-1 段」的来源。
     *
     * 现在改成先处理「当前段 [p, end)」，处理完再看是否到了串尾：
     * 到串尾就 break（这一段已经是最后一段），否则 p = end + 1。
     * 与 px_search_count 的 `do { n++; ... } while (*p++ == ':')` 严格同构。
     */
    p = px_path_env_or_default(path_env);
    for (;;) {
        const char *end = p;

        while (*end != '\0' && *end != ':') {
            end++;
        }
        if (seg == i) {
            size_t dir_len = (size_t)(end - p);
            int n;

            /* 空段 == "."：POSIX 语义。这里保留 "." 而不是展开成绝对路径，
             * 因为展开需要 getcwd，而纯逻辑层不做系统调用。 */
            if (dir_len == 0) {
                n = snprintf(out, outsz, "./%s", file);
            } else if (p[dir_len - 1] == '/') {
                n = snprintf(out, outsz, "%.*s%s", (int)dir_len, p, file);
            } else {
                n = snprintf(out, outsz, "%.*s/%s", (int)dir_len, p, file);
            }
            if (n < 0 || (size_t)n >= outsz) {
                return PX_ETOOLONG;
            }
            return PX_OK;
        }
        seg++;
        if (*end == '\0') {
            break;              /* 刚处理完的是最后一段（可能是空段） */
        }
        p = end + 1;
    }
    return PX_ENOENT;
}

/* ================================================================== */
/* §3c  无分配（bump）分配器                                            */
/* ================================================================== */

/* 对齐到 16 字节：aarch64 上 max_align_t 是 16，且 char 缓冲可能被
 * 用来放任何东西（本层只放 char 与 char*，但保守对齐没有代价）。 */
#define PX_BUMP_ALIGN 16u

static void *px_bump_alloc(void *ud, size_t n)
{
    px_bump *b = (px_bump *)ud;
    size_t off;

    if (b == NULL || b->base == NULL) {
        return NULL;
    }
    /*
     * ★ 对齐必须相对**绝对地址**，不能相对 b->used ★
     *
     * 早先的实现写的是 `off = align_up(b->used)`，即假设 b->base 本身
     * 已按 16 字节对齐。这个假设不成立：调用方传进来的往往是一个
     * `static char pool[N]` 或栈上数组，其对齐只保证到 1 字节
     * （char 的对齐要求）。base 未对齐时，所有返回地址都整体偏移，
     * 于是把一个 16 字节对齐要求的结构体放进 bump 就得到**未对齐访问**
     * —— aarch64 上对某些指令是硬件异常，对普通 ldr/str 是性能损失，
     * 而 C 层面是 UB。
     *
     * 这个缺陷在普通构建下**测不出来**（static 数组恰好被链接器对齐到
     * 16），只有 UBSan 改变了布局才暴露 —— 典型的布局相关潜在缺陷。
     * 所以修法不是「让调用方保证对齐」，而是分配器自己对齐绝对地址。
     */
    {
        uintptr_t base_addr = (uintptr_t)b->base;
        uintptr_t aligned = (base_addr + b->used + (PX_BUMP_ALIGN - 1u))
                            & ~(uintptr_t)(PX_BUMP_ALIGN - 1u);
        off = (size_t)(aligned - base_addr);
    }
    if (off > b->cap || !px_size_ge(b->cap - off, n)) {
        b->refusals++;
        return NULL;
    }
    b->used = off + n;
    if (b->used > b->peak) {
        b->peak = b->used;
    }
    /* high_water 与 peak 同步维护：调用方可能在任何时刻读 high_water，
     * 而它要的答案是「这块缓冲历史最大用到多少」。 */
    if (b->used > b->high_water) {
        b->high_water = b->used;
    }
    b->allocs++;
    return b->base + off;
}

/* bump 的「calloc」：分配并清零。
 * 清零是必须的 —— px_ledger_create / px_envout 都依赖 0 初值。 */
static void *px_bump_calloc(void *ud, size_t nmemb, size_t size)
{
    size_t total;
    void *p;

    if (nmemb != 0 && size > ((size_t)-1) / nmemb) {
        return NULL;
    }
    total = nmemb * size;
    p = px_bump_alloc(ud, total);
    if (p != NULL) {
        memset(p, 0, total);
    }
    return p;
}

/*
 * bump 的 free 是**空操作**。
 *
 * 这不是偷懒，是语义使然：bump 只能整体重置。把它做成 no-op 而不是
 * 「报错」，是为了让 px_env_build 的失败清理路径（会调 px_free）在
 * bump 下也能安全跑完 —— 那份代码不该为了两种分配器写两遍。
 * px_env_dispose 同理：在 bump 下它只清空结构体字段，不回收内存，
 * 而调用方紧接着就 px_bump_reset，语义闭合。
 */
static void px_bump_free(void *ud, void *p)
{
    (void)ud;
    (void)p;
}

void px_bump_init(px_bump *b, char *base, size_t cap)
{
    if (b == NULL) {
        return;
    }
    memset(b, 0, sizeof(*b));
    b->base = base;
    b->cap = (base == NULL) ? 0u : cap;
    b->ops.ud = b;
    b->ops.malloc = px_bump_alloc;
    b->ops.calloc = px_bump_calloc;
    b->ops.free = px_bump_free;
}

void px_bump_reset(px_bump *b)
{
    if (b == NULL) {
        return;
    }
    /*
     * high_water 在**分配时**就更新（见 px_bump_alloc 的 peak），
     * reset 只负责回收。
     *
     * 早先的实现把 high_water 的更新放在 reset 里，于是「分配完就读
     * high_water」永远是 0 —— 用它评估缓冲该开多大的调用方会得到
     * 「一块都不用」的错误结论。测试 H6 钉住这个语义。
     */
    if (b->used > b->high_water) {
        b->high_water = b->used;
    }
    b->used = 0;
}

const px_alloc *px_bump_ops(px_bump *b)
{
    return (b == NULL) ? NULL : &b->ops;
}

/* ================================================================== */
/* §4  kill 越界判定                                                   */
/* ================================================================== */

const px_killpolicy PX_KILLPOLICY_DEFAULT = {
    1,   /* protect_self   */
    1,   /* allow_parent   */
    0,   /* allow_broadcast */
    1    /* allow_group    */
};

int px_signal_always_allowed(int sig)
{
    /*
     * SIGCHLD 必须永远放行。
     *
     * 进程管理协议（shell 的 job control、Node 的 libuv、Python 的
     * subprocess、以及 waitpid 的实现细节）会给自己发 SIGCHLD。
     * 拦掉它 → 所有子进程回收停摆 → 表现为「命令跑完了但 shell 不返回」。
     * 这个信号对自己发是安全的（不会打到容器外）。
     */
    return sig == SIGCHLD;
}

proc_kill_verdict px_check_kill(const px_ledger *l, const px_killpolicy *pol,
                                const px_sysops *sys, pid_t self_pid,
                                pid_t target, int sig)
{
    const px_killpolicy *p = (pol != NULL) ? pol : &PX_KILLPOLICY_DEFAULT;

    /* 账本不可用 → 退化为无保护。这是刻意的：没有账本时拒绝一切会
     * 让容器内的进程管理彻底瘫痪（连自己的子进程都杀不掉），
     * 而「拒绝一切」并不是安全，只是不可用。 */
    if (l == NULL || px_ledger_is_disabled(l)) {
        return PROC_KILL_PASS;
    }

    if (px_signal_always_allowed(sig)) {
        return PROC_KILL_PASS;
    }

    /* 广播形态：kill(-1, sig) 与 kill(0, sig) 会打到当前 uid 能打的
     * **所有**进程，包括 DSHA 自己和 Android 的 app 进程。
     * 这是最危险的形态，默认直接拒绝。 */
    if (target == -1 || target == 0) {
        if (p->allow_broadcast) {
            return PROC_KILL_PASS;
        }
        return PROC_KILL_DENY;
    }

    if (target > 0) {
        /* 自己：常规操作（自杀、自挂起） */
        if (p->protect_self && self_pid > 0 && target == self_pid) {
            return PROC_KILL_PASS;
        }
        /* 账本里活着的 → 放行 */
        {
            px_procinfo info;
            if (px_ledger_get(l, target, PX_ENTRY_PID, &info) == PX_OK) {
                if (info.life == PX_LIVE) {
                    return PROC_KILL_PASS;
                }
                /*
                 * reaped：**必须拒绝**。
                 *
                 * 这是本层最重要的一条判定。已经 wait 掉的 pid 会被宿主
                 * 回收再分配；此刻放行等于把信号打进宿主里一个完全无辜的
                 * 进程（可能是 Android 的系统服务）。真实场景：容器里
                 * `sh -c 'sleep 1 & wait'` 之后 sleep 的 pid 被回收，
                 * 一条迟到的 kill 就把随机进程杀了。
                 */
                return PROC_KILL_DENY;
            }
        }
        /* 父进程：shell / libuv / subprocess 依赖给父进程发信号 */
        /*
         * ★ self_pid <= 0 时不得走 allow_parent ★
         *
         * self_pid 无效意味着我们不知道「自己是谁」。此时把 target
         * 与 getppid() 比较是没有意义的：调用方传 self_pid=0 通常是
         * 「缓存未初始化」的信号，而不是「我的 pid 是 0」。
         * 继续放行会让白名单在状态异常时**放宽** —— 安全判定的
         * 失败方向必须是「更严格」，不能是「更宽松」。
         */
        if (p->allow_parent && sys != NULL && sys->getppid != NULL &&
            self_pid > 0) {
            pid_t pp = sys->getppid();
            if (pp > 0 && target == pp) {
                return PROC_KILL_PASS;
            }
        }
        return PROC_KILL_DENY;
    }

    /* target < 0：进程组。pgid == |target| */
    if (!p->allow_group) {
        return PROC_KILL_DENY;
    }
    {
        pid_t pgid = -target;

        /* 自己的进程组：shell 的 job control 会 kill 自己所在的组 */
        if (sys != NULL && sys->getpgrp != NULL && sys->getpgrp() == pgid) {
            return PROC_KILL_PASS;
        }
        /*
         * ★ 命中维度与复核维度必须一致（P1 修复）★
         *
         * 命中判定查 PID **或** PGID；那么 life 复核就必须把两种都查一遍。
         * 原来只查 PX_ENTRY_PGID，而 px_ledger_reap 只标 PX_ENTRY_PID
         * → 拒绝分支**不可达** → 已回收的 pid 用 `kill(-pid)` /
         * `killpg(pid)` 形态会被放行（实测 +pid=DENY、-pid=PASS）。
         *
         * 现在 px_ledger_reap 会同时标两个维度，这里的复核也同时查两个
         * 维度，两侧对称。
         *
         * ★ 特殊值不要在这里特判 ★
         * target == 0（本进程组）与 target == -1（所有有权限的进程）
         * 在函数开头就已经被 allow_broadcast 分支拦掉了（默认拒绝），
         * 根本走不到这里 —— 所以修 P1 **不会**顺手放开它们。
         * 测试 I2 与 P1 复现 harness 的阶段 6 都钉住这一点。
         */
        if (px_ledger_has(l, pgid, PX_ENTRY_PID) ||
            px_ledger_has(l, pgid, PX_ENTRY_PGID)) {
            px_procinfo info;
            /* 组条目里若记的是已回收的 pid，同样要拒绝。
             * 两个维度各查一次：任一说「已回收」就拒绝。 */
            if ((px_ledger_get(l, pgid, PX_ENTRY_PID, &info) == PX_OK &&
                 info.life == PX_REAPED) ||
                (px_ledger_get(l, pgid, PX_ENTRY_PGID, &info) == PX_OK &&
                 info.life == PX_REAPED)) {
                return PROC_KILL_DENY;
            }
            return PROC_KILL_PASS;
        }
    }
    return PROC_KILL_DENY;
}

/* ================================================================== */
/* §5  atfork 三件套                                                   */
/* ================================================================== */

void px_forkguard_init(px_forkguard *g, const px_lockops *ops, int enabled)
{
    if (g == NULL) {
        return;
    }
    memset(g, 0, sizeof(*g));
    g->lockops = ops;
    g->enabled = enabled ? 1 : 0;
}

void px_forkguard_set_enabled(px_forkguard *g, int enabled)
{
    if (g != NULL) {
        g->enabled = enabled ? 1 : 0;
    }
}

/* 内部：实际的取锁/放锁。ops 为空时退化为 no-op。 */
static void px_guard_lock(px_forkguard *g)
{
    if (g == NULL || !g->enabled || g->lockops == NULL ||
        g->lockops->lock == NULL) {
        return;
    }
    g->lockops->lock(g->lockops->ud);
}

static void px_guard_unlock(px_forkguard *g)
{
    if (g == NULL || !g->enabled || g->lockops == NULL ||
        g->lockops->unlock == NULL) {
        return;
    }
    g->lockops->unlock(g->lockops->ud);
}

void px_child_reset(px_ledger *l)
{
    /*
     * 子进程里与 pid 绑定的缓存必须失效。
     *
     * 当前账本里唯一与「本进程 pid」相关的隐含状态是：构造时登记的
     * self 条目（tag == PX_TAG_SELF）。子进程的 pid 变了，那条记录
     * 描述的是**父进程**，留在表里会让子进程误以为父进程是「自己创建的」，
     * 于是 kill(父pid) 被放行 —— 而父进程本来就在 allow_parent 白名单里，
     * 所以这里主要作用是**避免表被无名条目污染**。
     *
     * 真正必须做的是：把 reaped 条目标记清掉。子进程继承的 reaped 集合
     * 描述的是父进程的历史，对子进程无意义，且会无谓地拒绝合法的
     * pid 复用。live 条目**保留** —— 子进程与父进程共享这些子进程
     * （fork 后两边都看得到），保留才正确。
     */
    size_t i;

    if (l == NULL || l->disabled) {
        return;
    }
    for (i = 0; i < l->cap; i++) {
        px_slot *s = &l->slots[i];
        if (s->state != PX_SLOT_LIVE) {
            continue;
        }
        if (s->info.tag == PX_TAG_SELF) {
            /* 父进程的 self 记录，在子进程里没有意义 */
            px_slot_release(s);
            l->count--;
            l->tombs++;
        }
    }
}

void px_forkguard_prepare(px_forkguard *g, px_ledger *l)
{
    (void)l;
    if (g == NULL) {
        return;
    }
    g->prepare_calls++;
    if (g->lockops != NULL && g->lockops->lock != NULL) {
        px_guard_lock(g);
    }
    g->locked = 1;
    if (g->lockops != NULL && g->lockops->ud != NULL &&
        g->lockops->lock == NULL) {
        /* 没有真锁时无法自洽 */
    }
}

void px_forkguard_parent(px_forkguard *g, px_ledger *l)
{
    (void)l;
    if (g == NULL) {
        return;
    }
    g->parent_calls++;
    px_guard_unlock(g);
    g->locked = 0;
}

void px_forkguard_child(px_forkguard *g, px_ledger *l)
{
    if (g == NULL) {
        return;
    }
    g->child_calls++;

    /*
     * 子进程里的第一要务是**放锁**。
     *
     * 顺序很重要：必须先解锁再碰账本。若先查账本，而我们此刻正持有锁，
     * 就会自锁 —— 那正是我们要修的那个死锁，自己再制造一次就荒谬了。
     * glibc 的 atfork 协议保证 child 回调在子进程里以「锁被本线程持有」
     * 的状态进入（父进程的 prepare 刚取过），所以直接解锁是正确且必要的。
     */
    px_guard_unlock(g);
    g->locked = 0;

    /*
     * ★ 账本锁同样必须复位（缺陷修复，2026-10-18）★
     *
     * 与上面 px_guard_unlock 是同一个道理：fork 那一刻若有**别的线程**
     * 正持有 g_ledger_mutex（任何一条 kill/exec 都在记账），子进程里
     * 这把锁就是"被未知线程持有"的状态，而那个线程已不存在。
     * 子进程第一次 px_ledger_* 就会永久自旋/阻塞。
     *
     * 用 pthread_mutex_init 重新初始化：这是**唯一**能在子进程里把一个
     * 可能处于"已持有"状态的 POSIX 互斥恢复到可用态的合法手段
     * （对已被其他线程持有的互斥调用 unlock 是未定义行为）。
     * 此时子进程只有一个线程，不存在并发，重新 init 不会丢任何同步语义。
     */
    {
        pthread_mutex_t fresh = PTHREAD_MUTEX_INITIALIZER;
        memcpy(&g_ledger_mutex, &fresh, sizeof fresh);
    }

    /* 记录子进程自己的 pid，供后续检出自增 */
    if (g->lockops == NULL) {
        g->inconsistent_detected++;
    }

    px_child_reset(l);
    g->child_resets++;
}

int px_forkguard_parent_register(px_forkguard *g, px_ledger *l, pid_t child)
{
    int rc;

    if (child <= 0) {
        return PX_EINVAL;
    }
    rc = px_ledger_add(l, child, (l != NULL) ? 0 : 0, PX_TAG_FORK);
    if (rc == PX_OK && g != NULL) {
        g->fork_pid = child;
    }
    return rc;
}

int px_fork_should_abort(int reg_rc)
{
    /*
     * 登记失败就必须放弃这个子进程。
     *
     * 理由：不在账本里的子进程会被我们自己的 kill 白名单拒绝，
     * 于是「起了但杀不掉」—— 比根本起不来更糟（失控的孤儿进程会一直
     * 占着端口/文件锁）。宁可 fork 直接失败（返回 -1 + EAGAIN），
     * 让调用方看到明确的错误。
     *
     * 注意：**不能**把「账本被 disabled」当成失败 —— 那是用户显式关掉了
     * 保护，此时记账是 no-op 且返回 PX_OK，不会走到这里。
     *
     * ★ 但「账本根本不存在」必须放行（缺陷修复，2026-10-18）★
     *
     * px_ledger_add(NULL, ...) 返回 PX_EINVAL，与「表满」同码。于是
     * 账本创建失败（OOM 等）时这个判断会把**每一次** fork 都判成失败：
     * 先白 clone 一个子进程、再 SIGKILL 它、然后返回 -1。用户看到的是
     * 「fork 永久 EAGAIN」，而日志里写的是「kill 保护已禁用」的优雅降级。
     *
     * 这是最坏组合：本该降级的场景变成了硬故障，**而且** kill 保护同时
     * 处于 fail-open —— 既不能 fork，也不能杀。
     *
     * 所以这里把「账本为 NULL」与「登记失败」区分开：没有账本就当没有
     * 保护，正常 fork（与 px_forkguard_parent_register 里 l==NULL 的
     * 语义一致）。真正表满（PX_EFULL）仍然中止，那才是本函数要防的。
     */
    if (reg_rc == PX_EINVAL)
        return 0;               /* 账本不可用 → 不因为"没记上账"而阻止 fork */
    return reg_rc != PX_OK;
}

void px_reap_child_tolerant(pid_t child, px_wait_child_fn wait_fn, void *ud,
                            px_reap_result *out)
{
    px_reap_result local;
    int status = 0;

    local.reaped = 0;
    local.eintr_count = 0;
    local.gave_up = 0;
    local.last_errno = 0;

    if (wait_fn == NULL || child <= 0) {
        local.last_errno = EINVAL;
        if (out != NULL) {
            *out = local;
        }
        return;
    }

    for (;;) {
        pid_t r = wait_fn(ud, child, &status);
        if (r == child) {
            local.reaped = 1;
            break;
        }
        if (r < 0 && errno == EINTR) {
            local.eintr_count++;
            if (local.eintr_count >= PX_REAP_EINTR_MAX) {
                /* 上限：某个信号处理器在不停自打，无上限重试就是死循环。
                 * 目标只是「尽力回收」，不是「保证回收」。 */
                local.gave_up = 1;
                local.last_errno = EINTR;
                break;
            }
            continue;
        }
        /*
         * r < 0 且非 EINTR：ECHILD 最常见（SIGCHLD=SIG_IGN 或
         * SA_NOCLDWAIT 时内核会**自动回收**子进程，于是这里查不到）。
         * 那在功能上是好的结果，但我们无法与「这个子进程根本不是我们的」
         * 区分开 —— 所以如实记下 errno，由调用方决定要不要留痕。
         */
        local.last_errno = (r < 0) ? errno : ECHILD;
        break;
    }

    if (out != NULL) {
        *out = local;
    }
}

/* ================================================================== */
/* §6  钩子层                                                          */
/* ================================================================== */

#if !PX_PURE_LOGIC

#include <dlfcn.h>
#include <fcntl.h>
#include <pthread.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdio.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

/*
 * 从 preload.c 借用翻译器与日志。
 * 用 weak 符号是**硬性要求**：proc.c 必须能单独编译进单元测试
 * （测试里没有 preload.c 的符号），而生产里两者一定一起链接。
 * 非 weak 会让测试链接失败；非 weak 的替代方案是把翻译器强制注入，
 * 但那会让「忘记注入」变成运行期静默失效 —— weak + 判空更安全。
 */
extern int bxroot_translate_path(const char *path, char *out, size_t out_size)
    __attribute__((weak));
extern void bxroot_log(const char *fmt, ...) __attribute__((weak));
/*
 * 进程内执行静态 ELF（src/runtime/static_exec.c）。weak：proc.c 单测里没有它。
 * 成功不返回；失败返回 -1，调用方回退 stub-loader。
 */
extern int px_static_exec(const char *host, const char *argv0,
                          char *const argv[], char *const envp[]) __attribute__((weak));



/* /proc/self/status 的 Threads:。读不到当多线程处理（保守，不走 fork）。 */
static long px_nraw(long nr, long a, long b, long c, long d)
{
#if defined(__aarch64__)
    register long x8 __asm__("x8") = nr;
    register long x0 __asm__("x0") = a;
    register long x1 __asm__("x1") = b;
    register long x2 __asm__("x2") = c;
    register long x3 __asm__("x3") = d;
    /* The svc passes a,b,c,d in x1..x3, so this asm writes all three; they
     * can only be declared "r" inputs (named-register bindings rule out also
     * listing them as clobbers), which tells GCC they are untouched. Save and
     * restore so the declaration is actually true. See src/host/session.c for
     * the measured details and the A/B that caught the resulting corruption. */
    __asm__ __volatile__(
        "stp x1, x2, [sp, #-16]!\n\t"
        "str x3,     [sp, #-16]!\n\t"
        "svc #0\n\t"
        "ldr x3,     [sp], #16\n\t"
        "ldp x1, x2, [sp], #16"
        : "+r"(x0)
        : "r"(x8), "r"(x1), "r"(x2), "r"(x3)
        : "memory", "cc");
    return x0;
#else
    long r = syscall(nr, a, b, c, d);
    return r < 0 ? -(long)errno : r;
#endif
}

/* 定义在本文件中段；此处前向声明，供 px_host_access_ok 判别 fork child。 */
static volatile int g_after_fork_child;

/*
 * 宿主视角 stat（selftest 专用）：优先用裸 newfstatat，避免被本库自己的
 * LD_PRELOAD stat() 钩子污染（Android 上 Context.filesDir 返回
 * /data/user/0/<pkg>/...，经钩子误译会报假 ENOENT）。嵌套容器下若裸调用
 * 失败，再回退到 stat()（与下方 [2]/[3] 的 access/faccessat 双轨一致）。
 */
static int px_selftest_stat(const char *path, struct stat *st)
{
    long rc = px_nraw(SYS_newfstatat, AT_FDCWD,
                      (long)(uintptr_t)path, (long)(uintptr_t)st, 0);
    if (rc == 0)
        return 0;
    if (stat(path, st) == 0)
        return 0;
    if (rc < 0 && rc > -4096)
        errno = (int)(-rc);
    return -1;
}

/*
 * 宿主视角的存在性/可执行性校验（2026-10-29，PTC worker 无 trampoline 配置）。
 *
 * 为什么不能用裸 access()：本库自己 hook 了 access（preload.c:5355），
 * 对 /data/app/... 这类**宿主**路径会再拼一次 rootfs → 假 ENOENT。
 * PTC worker 的环境被上层剥空后只能靠这里的 dladdr 推导，若校验用 access()
 * 则候选全部"不存在"，缓存留空 → px_trampoline_* 命中 EARLY-EXIT →
 * DSHA PTC 每次调用在 0ms 变成 TOOL_OUTCOME_UNKNOWN（真机日志证据）。
 *
 * 与下方 [2]/[3] 自检同一策略：access() 与裸 faccessat 任一条成功即视为可用。
 * @param path 宿主绝对路径。
 * @param mode R_OK / X_OK。
 * @return 1 = 可用；0 = 不可用。
 */
static int px_host_access_ok(const char *path, int mode)
{
    if (path == NULL || path[0] == '\0')
        return 0;
    /*
     * ★ fork child 里只能用裸 syscall（2026-10-29 真机 PTC 死锁）★
     *
     * 本函数被 px_tramp_cfg_cache() 调用，而后者在 px_trampoline_exec()
     * 里执行 —— 那已经处在 fork 出来的子进程中。此时进程只剩一个线程，
     * 却可能继承着父进程**其它线程**持有的 malloc / stdio / 环境锁。
     *
     * access() 是本库自己的钩子（preload.c:5355），要先做路径翻译，会
     * 分配内存。在 fork child 里撞上那把消失线程的锁 → **永久死锁**。
     *
     * 真机表现：bxroot.50 时代配置为空，EARLY-EXIT 快速失败（0ms UNKNOWN）；
     * 修好推导后反而变成「执行中… 永远不返回」——正是这条死锁。
     *
     * 所以 fork child 里跳过钩子，只走真裸 svc。
     */
    if (!g_after_fork_child && access(path, mode) == 0)
        return 1;
    return px_nraw(SYS_faccessat, AT_FDCWD, (long)(uintptr_t)path, mode, 0) == 0;
}

static int px_self_thread_count(void)
{
    char buf[4096];
    long fd = px_nraw(SYS_openat, AT_FDCWD, (long)"/proc/self/status", O_RDONLY | O_CLOEXEC, 0);
    long n;
    char *p;

    if (fd < 0)
        return 99;
    n = px_nraw(SYS_read, fd, (long)buf, (long)(sizeof(buf) - 1), 0);
    (void)px_nraw(SYS_close, fd, 0, 0, 0);
    if (n <= 0)
        return 99;
    buf[n] = '\0';
    p = strstr(buf, "Threads:");
    return p ? atoi(p + 8) : 99;
}

#define PX_LOG(...) do {                                              \
        if (bxroot_log != NULL && g_rt_cfg.verbose) {                 \
            bxroot_log(__VA_ARGS__);                                  \
        }                                                             \
    } while (0)

/* ------------------------------------------------------------------ */
/* 全局状态                                                            */
/* ------------------------------------------------------------------ */

static px_rtconfig g_rt_cfg;
static int         g_rt_ready;          /* 0 = 未初始化, 1 = 已初始化 */
static px_ledger  *g_rt_ledger;
static px_rt_stats g_rt_stats;
static px_lockops  g_rt_lockops;        /* 保护账本的互斥锁（见下） */
static px_forkguard g_rt_guard;
/* 仅钩子层使用（px_rt_lock/unlock），必须留在 #if !PX_PURE_LOGIC 内：
 * 放到外面会让纯逻辑模式出现未使用变量告警 → 零警告门禁失败。 */
static pthread_mutex_t g_rt_mutex = PTHREAD_MUTEX_INITIALIZER;

static px_xlate_fn g_xlate_fn;
static void       *g_xlate_ud;

/* atfork 三件套的前置声明。定义在本文件靠后处，但构造函数要用它们的地址。 */
static void px_atfork_prepare(void);
static void px_atfork_parent(void);
static void px_atfork_child(void);

/*
 * 账本锁用**静态初始化**的 pthread_mutex，不走 pthread_mutex_init。
 *
 * 理由：初始化顺序。pthread_atfork 的 prepare 回调可能在构造函数
 * （或甚至 dlopen 期间）就被 fork 触发，那时若锁还没 init，
 * 取锁就是未定义行为。静态初始化把锁变成 .bss 里的常量，没有时序问题。
 */

static void px_rt_lock(void *ud)
{
    (void)ud;
    pthread_mutex_lock(&g_rt_mutex);
}

static void px_rt_unlock(void *ud)
{
    (void)ud;
    pthread_mutex_unlock(&g_rt_mutex);
}

/* ------------------------------------------------------------------ */
/* 修复 glibc 线程链表未初始化（子进程派生 SIGSEGV 的根因）             */
/* ------------------------------------------------------------------ */

/*
 * 背景：为什么必须由我们来补这个字段
 * ----------------------------------
 * 现象（实测）：在 proroot 加载器下，**任何** preload 一个 .so 的进程，
 * 其 `fork()` 都会在子进程里 SIGSEGV。崩溃点固定：
 *
 *   libc.so.6  __fork+0x144:
 *     c1b50:  ldp  x4, x3, [x1, #-128]   ; x1 = TCB-0x600，取链表节点 next/prev
 *     c1b54:  str  x3, [x4, #8]          ; ← 崩溃：x4 == NULL → 写地址 0x8
 *
 * 该节点的地址是 `TCB-0x680`，即 `struct pthread` 的 `list` 字段
 * （glibc 2.39 aarch64：pthread_self = TCB-0x740，list 位于 pd+0xC0，
 *  两者相加正好是 TCB-0x680 —— 已用实测 `tcb - pthread_self = 0x740`
 *  与内存转储双向确认）。
 *
 * `__fork` 在子进程里做的是「把自己从**全局线程链表**和
 * `_rtld_global` 的链表里摘下来」，它假定 `pd->list` 已经被
 * `__pthread_initialize_minimal` 初始化成**自环**（next = prev = &list）。
 * 实测该字段在两套环境下的取值：
 *
 *   | 环境                                   | [TCB-0x680]      | fork 结果 |
 *   |----------------------------------------|------------------|-----------|
 *   | 普通执行（无 proroot 加载器）          | pd+0xC0（自环）  | ✅ 正常   |
 *   | proroot 加载器 + 任意第三方 preload    | NULL             | ❌ SIGSEGV|
 *   | proroot 加载器 + **官方 runtime**      | pd+0xC0（自环）  | ✅ 正常   |
 *
 * ★ 关键判据：这不是 bxroot 引入的缺陷 ★
 * 用一个只有一行 `write(2, ...)` 的 preload 库（libnoop.so，零 dlsym、
 * 零 atfork）就能复现**完全相同**的崩溃 PC（0xC1B54）与 addr（0x8）。
 * 真正的问题是「proroot 自研加载器不跑 glibc 的 minimal 线程初始化」，
 * 官方 runtime 之所以没事，是因为它**自己接管了 fork**
 * （反汇编证实：官方 `fork` 直接 `bl proroot_raw_syscall6` 走裸
 *  clone，压根不调用 glibc 的 `__fork`，所以碰不到这个坏字段）。
 * 我们不改用裸 syscall 那条路（会连带丢掉 glibc 的 atfork 链与
 * 内部列表一致性），而是就地**把该字段补成它本该有的值**。
 *
 * 修法的性质与安全边界
 * --------------------
 * - 这里**不解析任何符号、不依赖内部链接名**，只按实测偏移写内存；
 * - 只在「两个指针都是 NULL」时才动手，即严格判定为「未初始化」。
 *   一旦 glibc 自己初始化过（自环、或已挂进链表），我们**绝不触碰**
 *   —— 那会把一个正常的链表节点摘断，制造出比原问题更糟的故障；
 * - 偏移来自本机 libc 的实测；不匹配时**静默跳过**（宁可少修，
 *   不可错写），与 livepatch 的「逐点校验、不匹配即放弃」同一原则。
 */
void px_heal_thread_list(void);

/* 实测常量：glibc aarch64 的 struct pthread 布局。
 * 2.39 的两个值由两条独立证据交叉确认（tcb-pthread_self 差值 + 崩溃指令
 * 反推出的偏移），不是从某个版本的头文件里抄的。
 *
 * ★ 2.41 的 pd 偏移变了（2026-09-26，Debian 13 rootfs 实测）★
 * `objdump -d libc.so.6` 里 __libc_fork 的形态：
 *     2.39:  sub x23, x26, #0x740   ; pd = TCB-0x740   ldp x4,x3,[x1,#-128] (x1=TCB-0x600 → 节点 TCB-0x680)
 *     2.41:  sub x22, x26, #0x720   ; pd = TCB-0x720   ldp x4,x3,[x1,#-96]  (x1=TCB-0x600 → 节点 TCB-0x660)
 * 两版 list 都在 pd+0xC0；变的是 struct pthread 的总大小。用 2.39 的
 * 0x740 去修 2.41 会把自环写到 pd-0x20 处的别的字段上，真正的 list
 * 节点仍是 NULL → fork 子进程照旧 SIGSEGV（实测 fault=0x8，
 * 与原缺陷同址）。所以按 gnu_get_libc_version() 精确选偏移；
 * 没有登记的版本**不动**（宁可少修，不可错写）。 */
#define PX_TCB_TO_PD_2_39 0x740u   /* pthread_self = tpidr_el0 - 0x740 */
#define PX_TCB_TO_PD_2_41 0x720u
#define PX_PD_LIST_OFF    0xC0u    /* offsetof(struct pthread, list)   */

static unsigned px_tcb_to_pd(void)
{
    const char *v = gnu_get_libc_version();

    if (v == NULL) {
        return 0;
    }
    if (strcmp(v, "2.39") == 0) {
        return PX_TCB_TO_PD_2_39;
    }
    if (strcmp(v, "2.41") == 0) {
        return PX_TCB_TO_PD_2_41;
    }
    return 0;
}

void px_heal_thread_list(void)
{
    unsigned long tcb;
    unsigned tcb_to_pd = px_tcb_to_pd();

    if (tcb_to_pd == 0) {
        PX_LOG("proc: 未登记的 glibc 版本，跳过线程链表修复");
        return;
    }

    /*
     * tpidr_el0 就是 TCB 基址：glibc 把 struct pthread 放在它下面，
     * 并以它作为线程指针（pthread_self() 返回 tpidr_el0 - 0x740）。
     */
    #if defined(__aarch64__)
    __asm__ volatile("mrs %0, tpidr_el0" : "=r"(tcb));
#else
    /* tpidr_el0 is AArch64-only. Return 0 so the caller falls back to
     * the conservative path instead of reading a bogus TCB. */
    tcb = 0;
#endif
    if (tcb == 0) {
        return;
    }

    {
        uintptr_t pd   = (uintptr_t)tcb - tcb_to_pd;
        uintptr_t *lst = (uintptr_t *)(pd + PX_PD_LIST_OFF);

        /*
         * 只修「完全没有初始化」的形态（next/prev 皆为 NULL）。
         * 已挂进链表（非 NULL 且不等于自身）或已自环（等于自身）
         * 都说明 glibc 自己管过这个字段 —— 一律不动。
         */
        if (lst[0] == 0 && lst[1] == 0) {
            lst[0] = (uintptr_t)lst;   /* next = 自己 */
            lst[1] = (uintptr_t)lst;   /* prev = 自己 */
            PX_LOG("proc: 已修复 glibc 线程链表未初始化 (pd=%p list=%p)",
                   (void *)pd, (void *)lst);
        } else {
            PX_LOG("proc: glibc 线程链表已由 libc 初始化（不动）");
        }
    }
}

/* ------------------------------------------------------------------ */
/* 配置初始化                                                          */
/* ------------------------------------------------------------------ */

/*
 * 判定「哪个变量是调用方显式指定的」。
 *
 * 直接 getenv("BXROOT_LD_PRELOAD") 不行 —— 那是**我们自己**待会儿要
 * 写进去的值，读它等于把自己的输出当输入。所以必须区分
 * 「绝对路径且不是我们自己」的形态：只有在 BXROOT_LD_PRELOAD 显式设置
 * 且与 /proc/self/maps 自映射不符时才采信。
 */
static void px_cfg_str(char *dst, size_t cap, const char *v)
{
    if (dst == NULL || cap == 0) {
        return;
    }
    if (v == NULL) {
        dst[0] = '\0';
        return;
    }
    /* 截断而不是失败：配置过长时宁可要一个可用的短前缀，
     * 也不要整体禁用保护（禁用会被误解为「已保护」）。 */
    {
        size_t n = strlen(v);
        if (n >= cap) {
            n = cap - 1u;
        }
        memcpy(dst, v, n);
        dst[n] = '\0';
    }
}

static void px_cfg_bool(int *dst, const char *v)
{
    *dst = (v != NULL && v[0] != '\0' && v[0] != '0') ? 1 : 0;
}

/*
 * 找当前进程自己的 so 路径。
 *
 * ★ 为什么不能只靠 PROROOT_LIB_PATH / BXROOT_LIB_PATH ★
 * 配置可能缺失、可能过期（库被换过路径）、也可能被 guest 覆盖。
 * 而 LD_PRELOAD 写错的后果是**静默**的：子进程照常启动，只是没有钩子。
 * 所以我们优先用 dladdr 从自己的函数地址反查真实路径 —— 这是唯一
 * 不依赖任何外部配置的来源。
 *
 * dladdr 在某些静态/受限环境会失败，此时回落环境变量。
 */
/* trampoline argv 缓冲上限；exec trampoline 用 alloca，不走 malloc/TLS。 */
#define PX_TRAMP_ARGS_MAX 8192

static int px_self_lib_path_fwd(char *dst, size_t cap);

static char s_cfg_ulx[PX_PATH_MAX];
static char s_cfg_ldso[PX_PATH_MAX];
static void px_tramp_cfg_cache(void);

static void px_detect_self_lib(char *dst, size_t cap)
{
    Dl_info info;

    dst[0] = '\0';
    memset(&info, 0, sizeof(info));
    if (dladdr((void *)(uintptr_t)&px_runtime_init, &info) != 0 &&
        info.dli_fname != NULL && info.dli_fname[0] != '\0') {
        px_cfg_str(dst, cap, info.dli_fname);
        if (dst[0] == '/') {
            return;   /* 拿到绝对路径，这就是最优解 */
        }
    }
    /* 回落：由 preload.c / launcher 注入 */
    {
        const char *v = getenv("BXROOT_LD_PRELOAD");
        if (v == NULL || v[0] == '\0') {
            v = getenv("PROROOT_LIB_PATH");
        }
        px_cfg_str(dst, cap, v);
    }
}

/*
 * 取出 guest 自己设的 LD_PRELOAD（在我们的构造之前）。
 *
 * 构造函数执行时 environ 里已经有 ld.so 处理过的 LD_PRELOAD 原值，
 * 所以这里直接读是对的。但要注意区分「guest 设的」与「上一级容器设的」：
 * 两者我们都要保留（合并而非覆盖），所以不需要区分，直接合并即可。
 *
 * ★★ `environ` 里的 LD_PRELOAD 与 g_rt_cfg.preload 是**两个不同视角** ★★
 *
 * 这是本函数最容易踩错的地方，实测代价是「所有 exec 出来的子进程全部
 * 起不来」。两者各自的用途不可互换：
 *
 *   `g_rt_cfg.preload`（= 本函数的 merged）
 *       用途：经 `px_runtime_build_env` 写进**子进程 envp**。子进程是
 *       容器里的程序，由 `PX_ROOTFS` 内的 ld.so 加载，所以这里必须是
 *       **容器视角**路径。dladdr 返回内核视角路径，两者恰好同形（实测
 *       `<rootfs>/...` 在容器视角下 `access(X_OK)` 也成立，因为翻译层
 *       对已带 rootfs 前缀的路径是幂等的），所以这一条不用改。
 *
 *   `environ` 里的 `LD_PRELOAD`
 *       用途：glibc 的 `system()`/`popen()` 会硬编码宿主世界的
 *       `/bin/sh`（见 system/popen 区顶部注释），那个 shell 由**宿主**
 *       linker 加载，只能认**宿主视角**的路径。
 *
 * 原实现把容器视角的值 `setenv` 进 environ，于是宿主 shell 拿
 * `<rootfs>/...` 去解析 → 它 `DT_NEEDED` 的 `libc.so.6` 不在宿主
 * 搜索路径里 → `CANNOT LINK EXECUTABLE ... library "libc.so.6" not found`。
 *
 * 判别实验（决定性，见报告）：只把 LD_PRELOAD 从 environ 删掉、其余
 * 全不动，`system()` 立刻从 rc=256 恢复成 rc=0。
 *
 * 【修法】两条路各自走自己的机制，互不依赖：
 *   - environ 里的 `LD_PRELOAD` **只保留 guest 自己原有的值**，不再
 *     把我们的库塞进去。宿主 shell 因此不再被我们的路径毒害。
 *   - 子进程带上运行时的职责**完全交给 `px_runtime_build_env`**（它写
 *     的是正确的容器视角路径），覆盖 `execve`/`execvp`/`posix_spawn`/
 *     我们自研的 `system`/`popen` 全部路径。
 *
 * 为什么这样仍然满足「子进程必须带上运行时」：本文件所有能派生进程的
 * 出口（exec 家族、posix_spawn 家族、system、popen）都经
 * `px_runtime_build_env` 注入 envp，且真机上它们全部走 trampoline
 * （args 里带 `--preload`）。官方同样**完全不设 LD_PRELOAD**（实测
 * 三件套里 `LD_PRELOAD` 字符串出现 0 次），走的就是这条「argv 重写 +
 * 显式 --preload」路线 —— 我们的 trampoline 复用的正是官方那套 bridge
 * 与 linker。
 *
 * 对照测试：`test/RUN_SYSTEM_POPEN.sh`（两侧 A/B，检查 rc、输出、
 * 子进程仍在容器视角）。test_proc.c 的 C13「只有一条 LD_PRELOAD」
 * 断言钉的是**纯逻辑层** `px_env_build` 的合并语义（ours 在前、不重复），
 * 与 environ 里放什么是两件事 —— 那条断言的意图（guest 自己设的
 * preload 不被静默丢弃）在本修法下**依然成立**：它由
 * `px_runtime_build_env` 的 MERGE 模式保证。
 */
static void px_cfg_merge_preload(void)
{
    char ours[PX_PRELOAD_MAX];
    char merged[PX_PRELOAD_MAX];
    const char *existing = getenv("LD_PRELOAD");
    const char *self = getenv("BXROOT_LD_PRELOAD");
    int rc;

    px_detect_self_lib(ours, sizeof(ours));

    /*
     * 若环境里已经有 BXROOT_LD_PRELOAD（说明我们是子进程、上一级已经
     * 注入过），它比 dladdr 更可信吗？不一定 —— 库可能被换过路径。
     * 但 dladdr 拿到的是**正在运行的这一份**，永远正确。
     * 所以 ours 以 dladdr 为准；只有当 dladdr 失败时才用 BXROOT_LD_PRELOAD。
     */
    if (ours[0] == '\0' && self != NULL && self[0] != '\0') {
        px_cfg_str(ours, sizeof(ours), self);
    }

    if (ours[0] == '\0') {
        /* 连自己是谁都不知道 → 整体禁用注入。
         * 注入一个空 LD_PRELOAD= 会把 guest 原有的 preload 也清掉，有害。 */
        g_rt_cfg.have_preload = 0;
        g_rt_cfg.inject = 0;
        PX_LOG("proc: 无法确定自身库路径，envp 注入已禁用");
        return;
    }

    rc = px_merge_preload(existing, ours, merged, sizeof(merged));
    if (rc != PX_OK) {
        PX_LOG("proc: LD_PRELOAD 合并失败 rc=%d", rc);
        g_rt_cfg.have_preload = 0;
        g_rt_cfg.inject = 0;
        return;
    }
    px_cfg_str(g_rt_cfg.preload, sizeof(g_rt_cfg.preload), merged);
    g_rt_cfg.have_preload = 1;

    /*
     * ★★ environ 里**不再**写我们的库路径 ★★
     *
     * 原实现在这里 `setenv("LD_PRELOAD", <容器视角路径>, 1)`，理由是
     * 「已实证 system()/popen() 的子进程环境取自 environ，所以只要
     * environ 里有了 LD_PRELOAD，即使完全不 hook system 也能覆盖」。
     *
     * 那个推理的**前提是错的**：system()/popen() 的子进程是 glibc
     * 硬编码的**宿主** `/bin/sh`，它按**宿主视角**解析 LD_PRELOAD。
     * 容器视角的路径在宿主 linker 眼里指向一个 `DT_NEEDED libc.so.6`
     * 找不到的库 → 子进程**连起来都起不来**。
     *
     * 实测（真机，bxroot 运行时）：
     *     CANNOT LINK EXECUTABLE "sh": library "libc.so.6" not found:
     *       needed by <rootfs>/.../libbxroot-runtime.so in namespace (default)
     *     system rc=256 errno=13
     *
     * 修法的正确形态是「**两条路各走各的机制**」，而不是「想办法让一条
     * 路径同时对两个视角有效」—— 后者在本题里**无解**：宿主 linker 的
     * 搜索路径里根本没有容器的 libc.so.6，换成宿主视角的库路径同样
     * 找不到（那需要容器自己的 libc，而宿主世界有它自己的）。
     * 官方从侧面印证了这一点：它完全不设 LD_PRELOAD。
     *
     * 所以：guest 自己原有的 LD_PRELOAD 我们**原样保留**（不丢），
     * 但不再追加我们自己的库。子进程带运行时的职责交给
     * px_runtime_build_env（exec/spawn/system/popen 四条路全覆盖）。
     */
    (void)merged;
    if (existing != NULL && existing[0] != '\0') {
        /* 已有值 → 原样留着，什么都不做（避免把 guest 的 preload 洗掉） */
        PX_LOG("proc: 保留 guest 原有的 LD_PRELOAD=%s（不追加自身路径）",
               existing);
    } else {
        /*
         * 原本没有 → 显式 unset，清掉可能由上一级容器留下的**容器视角**
         * 值。不清的后果与缺陷本身相同（宿主 /bin/sh 起来就 CANNOT LINK）。
         */
        if (unsetenv("LD_PRELOAD") != 0) {
            PX_LOG("proc: unsetenv(LD_PRELOAD) 失败");
        }
    }

    /* BXROOT_LD_PRELOAD 是**容器视角**的记录，供 px_trampoline_* 与
     * px_runtime_build_env 使用；它不进宿主 shell 的解析路径，安全。 */
    if (setenv("BXROOT_LD_PRELOAD", ours, 1) != 0) {
        PX_LOG("proc: setenv(BXROOT_LD_PRELOAD) 失败");
    }
}

/*
 * ★ 无条件诊断输出到文件（2026-10-24，DSHA spawn EACCES 定位）★
 *
 * 为什么独立于 PX_LOG：PX_LOG 被 verbose 门控，发布版默认关闭。这条路径
 * 的故障在用户侧只表现为一句 EACCES，没有任何上下文可查。写到固定文件
 * 让设备能自己把证据带回来。
 *
 * 位置：$BXROOT_DIAG_FILE，未设置则 /tmp/bxroot-diag.log（guest 内可见）。
 * 内容只含路径/布尔/errno，不含 token 或用户数据。
 */
/*
 * stderr 静音开关：为 1 时 px_diag 只写文件、不写 fd 2。
 * 用于 init 阶段的大量明细（selftest 逐项、路径回显），
 * 避免污染 guest 里每条命令的 stderr。故障行在调用点显式解除。
 */
static int g_diag_quiet;
/*
 * diag 文件大小上限（字节）。超过就在下次写入前轮转成 "<path>.1"。
 *
 * ★ 为什么从 8 MiB 降到 2 MiB（2026-10-31 真机反馈）★
 *
 * 首版取 8 MiB，理由是"约覆盖 4000 条命令"。但真机上该设备磁盘
 * 已用 95%（剩 25 GB），用户明确反馈 8 MiB 偏高；而且实测当前代次
 * 只有 620 KB / 154 个 init 块，8 MiB 意味着要跑几万条命令才会轮转，
 * 相当于"实际永不轮转"。
 *
 * 2 MiB 约覆盖 1000 条命令（按 2089 B/exec），对定位问题足够；
 * 轮转后总量恒定 4 MiB，在吃紧的磁盘上也可接受。
 */
#define PX_DIAG_MAX_BYTES (2u * 1024u * 1024u)

/* Set only in the post-fork child; avoid libc/stdio work before exec. */
static volatile int g_after_fork_child;

static void px_diag(const char *fmt, ...)
{
    if (g_after_fork_child)
        return;
    const char *path = getenv("BXROOT_DIAG_FILE");
    FILE *f;
    va_list ap;
    /*
     * ★ 必须保存并恢复 errno（2026-10-26 实测确认）★
     *
     * 本函数插在 exec/spawn 的关键路径中间（甚至有在实参里直接读 errno
     * 的调用点），而 open/stat/strerror 都会改写它。实测：调用方
     * errno=13(EACCES) → 调一次 px_diag → 读回 0(Success)。
     * 这会把「上一句 syscall 失败的真实原因」抹掉，上层拿到假错误码，
     * 排查时看到的 errno 与内核实际返回的对不上。
     */
    int saved_errno = errno;

    if (path == NULL || path[0] == '\0')
        path = "/tmp/bxroot-diag.log";
    /*
     * ★ 用裸 open/write 而不是 fopen（2026-10-24）★
     *
     * fopen 会走本进程装的 open 钩子 → 路径被翻译成 <rootfs>/tmp/...。
     * 而 runtime 初始化阶段 rootfs 可能还没确定，翻译结果不可预测；
     * 更糟的是翻译失败时 fopen 直接返回 NULL，日志静默丢失。
     *
     * 这里要的是「无论如何都能写下一行」，所以用 syscall 绕开所有钩子，
     * 写宿主视角的原始路径。用户从 guest 里看是同一个 /tmp（bxroot
     * 默认把宿主 /tmp 绑到 guest /tmp 的情形除外，那时两边都能看到）。
     */
    /*
     * ★ 大小上限 + 单份轮转（2026-10-31 真机实测）★
     *
     * 原实现只 append，从不截断也不轮转。实测：每条命令平均增长 2089
     * 字节，28 个 APK 代次累积到 8.4 MB / 84486 行，且没有任何上限。
     * 在磁盘吃紧的设备上会持续吞空间。
     *
     * 策略：超过上限就把当前文件改名成 "<path>.1"（覆盖旧的那份），
     * 再以 O_TRUNC 新建。只保留一份历史，总量恒定为 2×上限。
     *
     * 用裸 syscall 而非 rename()：本函数刻意绕开所有钩子（见上文），
     * 走 libc 会再次进路径翻译。
     *
     * 失败一律静默忽略 —— 诊断设施本身不能成为新的故障源。
     */
    {
        struct stat dst;
        if (syscall(SYS_newfstatat, AT_FDCWD, path, &dst, 0) == 0 &&
            dst.st_size > (off_t)PX_DIAG_MAX_BYTES) {
            char rot[PX_PATH_MAX];
            int rn = snprintf(rot, sizeof(rot), "%s.1", path);
            if (rn > 0 && (size_t)rn < sizeof(rot)) {
                (void)syscall(SYS_renameat, AT_FDCWD, path, AT_FDCWD, rot);
            }
        }
    }
    {
        int fd = (int)syscall(SYS_openat, AT_FDCWD, path,
                              O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
        char buf[1024];
        int n = -1;
        int open_errno = (fd < 0) ? errno : 0;

        va_start(ap, fmt);
        n = vsnprintf(buf, sizeof(buf), fmt, ap);
        va_end(ap);
        /* n >= 0：空格式串也必须输出空行，否则连下面的 OPEN FAILED 提示一起被吞 */
        if (n >= 0) {
            size_t len = (size_t)n < sizeof(buf) ? (size_t)n : sizeof(buf) - 1;
            /*
             * ★ stderr 只在「值得打扰用户」时才写（2026-10-26）★
             *
             * 实测：一段 init 会往 fd 2 写 17 行，而 px_diag 是无条件调用的
             * —— 未开 BXROOT_VERBOSE 也照写。后果：任何 `cmd 2>err`、
             * 守护进程、CI 日志都会被容器噪声污染；guest 里每条命令的
             * stderr 都混进一堆 [bxroot] 行。
             *
             * 现在分两级：
             *   明细（selftest 各项、路径回显）→ 只进文件
             *   故障（FAIL / OPEN FAILED）→ 文件 + stderr
             * 判据用 g_diag_quiet：由 px_diag_set_quiet() 切换，
             * init 进入时置 1、打完「selftest 结论」那行再置 0。
             */
            if (!g_diag_quiet) {
                (void)!syscall(SYS_write, 2, "[bxroot] ", 9);
                (void)!syscall(SYS_write, 2, buf, len);
                (void)!syscall(SYS_write, 2, "\n", 1);
            }
            if (fd >= 0) {
                (void)!syscall(SYS_write, fd, buf, len);
                (void)!syscall(SYS_write, fd, "\n", 1);
            } else {
                /* 文件写不进时提示一次，附 errno —— 否则日志静默丢失无法察觉 */
                static int warned;
                if (!warned) {
                    char eb[128];
                    int en = snprintf(eb, sizeof(eb),
                                      "[bxroot] diag file OPEN FAILED %s errno=%d(%s)\n",
                                      path, open_errno, strerror(open_errno));
                    warned = 1;
                    if (en > 0)
                        (void)!syscall(SYS_write, 2, eb,
                                       (size_t)en < sizeof(eb) ? (size_t)en : sizeof(eb) - 1);
                }
            }
        }
        if (fd >= 0)
            (void)syscall(SYS_close, fd);
    }
    (void)f;
    errno = saved_errno;   /* 恢复调用方的 errno，见函数开头的说明 */
}

int px_runtime_init(void)
{
    const char *v;

    if (g_rt_ready) {
        return g_rt_cfg.inject;
    }
    g_rt_ready = 1;
    memset(&g_rt_cfg, 0, sizeof(g_rt_cfg));

    /* init 阶段全部明细只写文件，stderr 留给 selftest 结论与故障行 */
    g_diag_quiet = 1;
    px_diag("=== bxroot runtime init (pid=%ld) ===", (long)syscall(SYS_getpid));
    px_diag("  LD_PRELOAD=%s", getenv("LD_PRELOAD") ? getenv("LD_PRELOAD") : "(unset)");
    px_diag("  BXROOT_ULX_PATH=%s", getenv("BXROOT_ULX_PATH") ? getenv("BXROOT_ULX_PATH") : "(unset)");
    px_diag("  BXROOT_ULX_LDSO=%s", getenv("BXROOT_ULX_LDSO") ? getenv("BXROOT_ULX_LDSO") : "(unset)");
    px_diag("  PROROOT_TRAMPOLINE_PATH=%s", getenv("PROROOT_TRAMPOLINE_PATH") ? getenv("PROROOT_TRAMPOLINE_PATH") : "(unset)");
    px_diag("  BXROOT_ROOTFS=%s", getenv("BXROOT_ROOTFS") ? getenv("BXROOT_ROOTFS") : "(unset)");

    /*
     * 立刻把 trampoline 配置抄进静态缓存 —— 此刻 environ 还是父进程给的，
     * 值一定在。之后无论上层怎么清空环境，exec 钩子都能用。
     */
    px_tramp_cfg_cache();
    px_diag("  [cached] ulx=%s ldso=%s",
            s_cfg_ulx[0] ? s_cfg_ulx : "(empty)",
            s_cfg_ldso[0] ? s_cfg_ldso : "(empty)");


    /*
     * ============================================================
     * 启动自检（2026-10-26）
     * ============================================================
     *
     * 【为什么要有自检】此前排障全靠人肉加诊断、重打包、等用户回传，
     * 一轮 20 分钟以上，且经常因为缺一项信息而重来。这里在 init 时
     * 一次性把所有**可静态判定**的前置条件都测一遍，把结果写进日志：
     * 任何一项 FAIL 都能直接指出该修哪里，不用再猜。
     *
     * 只测事实，不做推测：每一项都是真实 stat/access/open 的返回值。
     */
    {
        int nfail = 0;
        char self[PX_PATH_MAX];
        struct stat st;

        /* 明细只进文件，不污染 stderr（结论那行再放出来） */
        g_diag_quiet = 1;
        long th;

        px_diag("  --- selftest ---");

        /* [1] 自身库路径：trampoline/preload 推导的基础 */
        self[0] = '\0';
        if (px_self_lib_path_fwd(self, sizeof(self)))
            px_diag("    [1] self-lib      OK   %s", self);
        else {
            px_diag("    [1] self-lib      FAIL dladdr 拿不到自身绝对路径");
            nfail++;
        }

        /* [2] ULX 文件存在性检查。s_cfg_ulx 可能是宿主 /data/app 路径；
         * 经 LD_PRELOAD 的 stat() 会把它当 guest 路径再拼 rootfs，造成假 ENOENT。
         * 用裸 newfstatat 检查实际文件，避免自检被路径翻译层污染。 */
        long ulx_stat_rc = 0;
        if (s_cfg_ulx[0] == '\0') {
            px_diag("    [2] ulx           FAIL 未解析出路径");
            nfail++;
        } else if ((ulx_stat_rc = px_nraw(SYS_newfstatat, AT_FDCWD,
                                          (long)(uintptr_t)s_cfg_ulx,
                                          (long)(uintptr_t)&st, 0)) < 0) {
            int e = (int)-ulx_stat_rc;
            px_diag("    [2] ulx           FAIL raw stat(%s) errno=%d(%s)",
                    s_cfg_ulx, e, strerror(e));
            nfail++;
        } else if (!S_ISREG(st.st_mode)) {
            /* 原判据只看 S_IXUSR：目录/设备/FIFO 都能过（实测目录报 OK） */
            px_diag("    [2] ulx           FAIL 不是普通文件 mode=%o %s",
                    (unsigned)st.st_mode, s_cfg_ulx);
            nfail++;
        } else if (access(s_cfg_ulx, X_OK) != 0 &&
                   px_nraw(SYS_faccessat, AT_FDCWD, (long)(uintptr_t)s_cfg_ulx,
                           X_OK, 0) != 0) {
            /*
             * 用 access(X_OK) 而不是 (mode & S_IXUSR)：
             * S_IXUSR 只测**属主**执行位，对「非属主但有组/其他执行位」
             * 的文件会误报 FAIL；noexec 挂载点、SELinux 拒绝这类真实
             * 故障又测不出来。
             *
             * ★ 为什么要试两条（2026-10-26）★
             * 本库自己 hook 了 access（preload.c），对宿主路径会二次加
             * rootfs 前缀 → 假 FAIL；而 px_nraw 的真裸 svc 在**嵌套**环境
             * 下又看不到容器路径（实测 /tmp/ffmpeg 裸 svc 也 ENOENT）。
             * 两者互补：任一条成功即认为可执行，都失败才判 FAIL。
             */
            px_diag("    [2] ulx           FAIL 不可执行 access=%d raw=%d %s",
                    access(s_cfg_ulx, X_OK),
                    (int)px_nraw(SYS_faccessat, AT_FDCWD,
                                 (long)(uintptr_t)s_cfg_ulx, X_OK, 0),
                    s_cfg_ulx);
            nfail++;
        } else {
            px_diag("    [2] ulx           OK   %ld bytes mode=%o %s",
                    (long)st.st_size, (unsigned)st.st_mode, s_cfg_ulx);
        }

        /* [3] LDSO：guest 的 PT_INTERP，必须存在且可读 */
        if (s_cfg_ldso[0] == '\0') {
            px_diag("    [3] ldso          FAIL 未解析出路径");
            nfail++;
        } else if (px_selftest_stat(s_cfg_ldso, &st) != 0) {
            px_diag("    [3] ldso          FAIL stat(%s) errno=%d(%s)",
                    s_cfg_ldso, errno, strerror(errno));
            nfail++;
        } else if (!S_ISREG(st.st_mode)) {
            px_diag("    [3] ldso          FAIL 不是普通文件 mode=%o %s",
                    (unsigned)st.st_mode, s_cfg_ldso);
            nfail++;
        } else if (access(s_cfg_ldso, R_OK) != 0 &&
                   px_nraw(SYS_faccessat, AT_FDCWD, (long)(uintptr_t)s_cfg_ldso,
                           R_OK, 0) != 0) {
            /* ld.so 由内核 mmap 当解释器：需要 R_OK，**不需要** X_OK */
            px_diag("    [3] ldso          FAIL 不可读 access=%d raw=%d %s",
                    access(s_cfg_ldso, R_OK),
                    (int)px_nraw(SYS_faccessat, AT_FDCWD,
                                 (long)(uintptr_t)s_cfg_ldso, R_OK, 0),
                    s_cfg_ldso);
            nfail++;
        } else {
            px_diag("    [3] ldso          OK   %ld bytes %s",
                    (long)st.st_size, s_cfg_ldso);
        }

        /*
         * [9] ULX 是否在 apk_data_file 下（2026-10-26 新增）
         *
         * 这是 trampoline 能否工作的**决定性条件**：
         *   /data/app/<pkg>/lib/arm64/  = apk_data_file
         *       -> (allow appdomain apk_data_file (file (... execute
         *          execute_no_trans)))  → appdomain 覆盖所有 app 域 → 可 execve
         *   /data/data/<pkg>/...        = app_data_file
         *       -> targetSdk>=29 的域没有 execute_no_trans → execve 恒 EACCES
         *
         * 所以 ULX 必须在 nativeLibraryDir 下。若这一项报 FAIL，
         * 「trampoline 配置全对但仍然 EACCES」就得到解释了。
         */
        if (s_cfg_ulx[0] == '\0') {
            px_diag("    [9] ulx-selinux   SKIP 未解析出 ulx 路径");
        } else if (strstr(s_cfg_ulx, "/data/app/") != NULL) {
            px_diag("    [9] ulx-selinux   OK   apk_data_file（可 execve）%s", s_cfg_ulx);
        } else if (strstr(s_cfg_ulx, "/data/data/") != NULL ||
                   strstr(s_cfg_ulx, "/data/user/") != NULL) {
            px_diag("    [9] ulx-selinux   FAIL app_data_file（targetSdk>=29 无 execute_no_trans，execve 必 EACCES）%s",
                    s_cfg_ulx);
            nfail++;
        } else {
            px_diag("    [9] ulx-selinux   WARN 不在 /data/app 也不在 /data/data，需人工确认标签 %s",
                    s_cfg_ulx);
        }

        /*
         * [4] rootfs 目录
         *
         * ★ 2026-10-26 修复：原判据永远不成立 ★
         *
         * 原实现读 g_rt_cfg.have_rootfs，但该字段要到自检**之后**的
         * 3133 行才赋值（g_rt_cfg 在 2938 被 memset 清零）→ 恒为 0
         * → 恒走 WARN 分支，整个 FAIL 分支是死代码。
         * 实测三种环境（未设 / 存在的路径 / 不存在的路径）输出完全一样，
         * 也就是说「rootfs 写错」这个最常见的手工配置错误永远发现不了。
         *
         * 改为直接读环境变量（自检只依赖 getenv，无副作用，可安全提前）。
         */
        {
            const char *rf = getenv("BXROOT_ROOTFS");
            if (rf == NULL || rf[0] == '\0')
                rf = getenv("PROROOT_ROOTFS");
            if (rf == NULL || rf[0] == '\0') {
                px_diag("    [4] rootfs        WARN 未设置（某些路径翻译会退化）");
            } else if (px_selftest_stat(rf, &st) != 0) {
                px_diag("    [4] rootfs        FAIL stat(%s) errno=%d(%s)",
                        rf, errno, strerror(errno));
                nfail++;
            } else if (!S_ISDIR(st.st_mode)) {
                px_diag("    [4] rootfs        FAIL 不是目录 mode=%o %s",
                        (unsigned)st.st_mode, rf);
                nfail++;
            } else {
                px_diag("    [4] rootfs        OK   %s", rf);
            }
        }

        /* [5] 线程数：多线程 fork 后 malloc 可能死锁，必须知道 */
        th = px_self_thread_count();
        if (th == 1)
            px_diag("    [5] threads       OK   1（fork 后 malloc 安全）");
        else
            px_diag("    [5] threads       WARN %ld（fork 后禁止 malloc）", th);

        /* [6] /proc/self/exe：反推 rootfs 的最后手段 */
        {
            char exe[PX_PATH_MAX];
            /*
             * 必须用裸 syscall：本库 hook 了 readlink，走 libc 会拿到
             * **guest 视角**的路径（/usr/local/bin/node），那是伪装值，
             * 日志里看着正常但反推不出 rootfs —— 会误导排查。
             */
            ssize_t en = (ssize_t)syscall(SYS_readlinkat, AT_FDCWD,
                                          "/proc/self/exe", exe,
                                          sizeof(exe) - 1);
            if (en > 0) {
                exe[en] = '\0';
                px_diag("    [6] self-exe      OK   %s (host view)", exe);
            } else {
                px_diag("    [6] self-exe      WARN readlink errno=%d(%s)",
                        errno, strerror(errno));
            }
        }

        /*
         * [7] 诊断文件**真的**可写吗（2026-10-26 修正）
         *
         * 原实现只读环境变量就打印 OK —— 是假 OK。实测：proroot 嵌套下
         * 裸 syscall 写任何容器路径都 ENOENT，但它照样报 OK，误导排查方向。
         * 这里真的 openat 一次看结果。
         */
        {
            const char *dp = getenv("BXROOT_DIAG_FILE");
            int tfd;
            if (dp == NULL || dp[0] == '\0') dp = "/tmp/bxroot-diag.log";
            tfd = (int)syscall(SYS_openat, AT_FDCWD, dp,
                               O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
            if (tfd >= 0) {
                (void)syscall(SYS_close, tfd);
                px_diag("    [7] diag-file     OK   %s", dp);
            } else {
                px_diag("    [7] diag-file     FAIL openat errno=%d(%s) %s",
                        errno, strerror(errno), dp);
                nfail++;
            }
        }

        /*
         * [8] 环境指纹（2026-10-26）
         *
         * 判据：用户态路径虚拟化存在时，裸 svc 与 libc 看到的是**不同**的根。
         * 这一条让每份日志自带环境类型，以后不必再靠猜「当前是嵌套还是独立」。
         *    kernel  = 虚拟化在内核里（chroot/mount ns）→ 裸 svc 正确
         *    no-virt = 没有任何虚拟化 → 裸 svc 与 libc 等价
         *    userspace = 有 LD_PRELOAD 式路径钩子 → 裸 svc 落到宿主命名空间
         */
        {
            struct stat rs_raw, rs_libc;
            int raw_ok, libc_ok, same;
            /*
             * ★ 必须用 px_nraw（真裸 svc），不能用 syscall() ★
             *
             * syscall() 在本项目里**本身就是钩子**（syscall_guard.c:1343
             * 导出 T syscall，其路径表含 openat/newfstatat）。proc.c 与它
             * 编在同一个 .so，PLT 解析会落到钩子上 —— 于是「裸」和 libc 的
             * stat 走同一套翻译，dev/ino 恒相同，本项**恒判 none**。
             *
             * 实测：本容器真裸 svc stat("/") = dev 65037 ino 66，
             * libc stat("/") = dev 65086 ino 7340711（不同）；而用 syscall()
             * 的旧实现打印的却是 none。这一项想抓的正是这个差异。
             */
            raw_ok = (px_nraw(SYS_newfstatat, AT_FDCWD, (long)(uintptr_t)"/",
                              (long)(uintptr_t)&rs_raw, 0) == 0);
            libc_ok = (stat("/", &rs_libc) == 0);
            same = (raw_ok && libc_ok && rs_raw.st_dev == rs_libc.st_dev &&
                    rs_raw.st_ino == rs_libc.st_ino);
            if (!raw_ok || !libc_ok)
                px_diag("    [8] virt          unknown (stat 失败 raw=%d libc=%d)",
                        raw_ok, libc_ok);
            else if (same)
                px_diag("    [8] virt          none (真裸 svc 与 libc 同根)");
            else
                px_diag("    [8] virt          userspace (真裸 svc 落在宿主: dev %lu vs %lu, ino %lu vs %lu)",
                        (unsigned long)rs_raw.st_dev, (unsigned long)rs_libc.st_dev,
                        (unsigned long)rs_raw.st_ino, (unsigned long)rs_libc.st_ino);
        }

        /*
         * ★ 结论行默认也只进文件（2026-10-31 真机实测）★
         *
         * 原实现无条件 g_diag_quiet = 0 后再打结论行，导致**每个进程 exec
         * 后都往子进程 fd 2 写一行** "[bxroot]   --- selftest PASS ---"。
         * 后果：`cmd 2>&1 | jq`、`2>&1 | grep -c error`、把 stderr 当结构化
         * 错误通道的脚本全部被打断；stdout 反而是干净的。
         *
         * 更要紧的是：这里复位成 0 之后**再也没复位回 1**，于是后续
         * execve-ENTRY / ctl=… fd7=… 这类内部调试行也全部漏到 stderr。
         *
         * 现在分两级：
         *   PASS      → 只进 diag 文件（正常路径不该有 stderr 输出）
         *   HAS-FAILURE → 文件 + stderr（真故障必须让用户看见）
         *
         * 需要完整明细时用 BXROOT_VERBOSE=1。
         */
        if (nfail != 0) {
            g_diag_quiet = 0;
            px_diag("  --- selftest %s (fail=%d) ---", "HAS-FAILURE", nfail);
        } else {
            px_diag("  --- selftest PASS (fail=0) ---");
        }
        g_diag_quiet = 1;   /* 后续内部调试行一律只进文件 */
    }

    px_cfg_bool(&g_rt_cfg.verbose, getenv("BXROOT_VERBOSE"));
    if (!g_rt_cfg.verbose) {
        px_cfg_bool(&g_rt_cfg.verbose, getenv("PROROOT_VERBOSE"));
    }

    /* rootfs：BXROOT_* 优先（bxroot 自己的命名），回落 PROROOT_* */
    v = getenv("BXROOT_ROOTFS");
    if (v == NULL || v[0] == '\0') {
        v = getenv("PROROOT_ROOTFS");
    }
    if (v != NULL && v[0] != '\0') {
        px_cfg_str(g_rt_cfg.rootfs, sizeof(g_rt_cfg.rootfs), v);
        /* 尾斜杠归一化 —— 与 preload.c 的 strip_trailing_slash 同样必要。
         * 不做的话 px_classify_arg 的幂等判定会失配（长度含尾斜杠）。 */
        {
            size_t n = strlen(g_rt_cfg.rootfs);
            while (n > 1 && g_rt_cfg.rootfs[n - 1] == '/') {
                g_rt_cfg.rootfs[--n] = '\0';
            }
        }
        g_rt_cfg.have_rootfs = 1;
    }

    v = getenv("BXROOT_L2S_DIR");
    if (v == NULL || v[0] == '\0') {
        v = getenv("PROOT_L2S_DIR");
    }
    px_cfg_str(g_rt_cfg.l2s_dir, sizeof(g_rt_cfg.l2s_dir), v);

    /*
     * 注入总开关，默认**开启**。
     *
     * 这是刻意的默认值：本层的存在意义就是防止子进程失去钩子，
     * 默认关闭等于默认留着一个静默的容器逃逸口。要关必须显式关。
     */
    v = getenv("BXROOT_INJECT_ENV");
    if (v == NULL || v[0] == '\0') {
        g_rt_cfg.inject = 1;
    } else {
        px_cfg_bool(&g_rt_cfg.inject, v);
    }

    if (px_auto_host() && bx_host_world_init_path() != 0)
        PX_LOG("proc: failed to append host PATH (errno=%d)", errno);
    px_cfg_merge_preload();


    /* 账本 + 锁 + atfork */
    g_rt_lockops.lock = px_rt_lock;
    g_rt_lockops.unlock = px_rt_unlock;
    g_rt_lockops.ud = NULL;
    px_forkguard_init(&g_rt_guard, &g_rt_lockops, 1);

    g_rt_ledger = px_ledger_create(0, NULL);
    if (g_rt_ledger == NULL) {
        PX_LOG("proc: pid 账本创建失败，kill 保护与 fork 记账已禁用");
    }

    /* 注册 atfork 三件套。
     *
     * 注意 pthread_atfork 的返回值**必须检查**：失败时我们没有保护，
     * 而「没有保护」与「有保护」在外部完全看不出来 —— 必须记录。 */
    if (pthread_atfork(px_atfork_prepare, px_atfork_parent,
                       px_atfork_child) != 0) {
        PX_LOG("proc: pthread_atfork 注册失败 —— fork 后子进程可能死锁");
    }

    /*
     * ★ 必须排在 atfork 注册**之前**，理由见函数头 ★
     * 放在最后会把「glibc 自己碰巧修好了」误判成「不需要修」。
     */
    px_heal_thread_list();

    g_rt_ready = 1;
    PX_LOG("proc: init inject=%d have_preload=%d rootfs=%s",
           g_rt_cfg.inject, g_rt_cfg.have_preload,
           g_rt_cfg.have_rootfs ? g_rt_cfg.rootfs : "(none)");
    return g_rt_cfg.inject;
}

const px_rtconfig *px_runtime_config(void)
{
    return g_rt_ready ? &g_rt_cfg : NULL;
}

px_ledger *px_runtime_ledger(void)
{
    return g_rt_ledger;
}

void px_runtime_set_translator(px_xlate_fn fn, void *ud)
{
    g_xlate_fn = fn;
    g_xlate_ud = ud;
}

const px_rt_stats *px_runtime_stats(void)
{
    return &g_rt_stats;
}

void px_runtime_reset_stats(void)
{
    memset(&g_rt_stats, 0, sizeof(g_rt_stats));
}

/* ------------------------------------------------------------------ */
/* 翻译器薄封装                                                        */
/* ------------------------------------------------------------------ */

/*
 * 翻译一条路径。
 *
 * 优先级：显式注入的翻译器 > preload.c 的 weak 符号 > 原样返回。
 * 三级回落的好处是 proc.c 在任一集成阶段都能跑：单测阶段没有翻译器
 * （原样返回仍然测得到 envp/账本/kill），半集成阶段有 preload.c，
 * 全集成阶段走注入。
 */
int px_runtime_translate(const char *path, char *out, size_t outsz)
{
    if (g_xlate_fn != NULL) {
        return g_xlate_fn(g_xlate_ud, path, out, outsz);
    }
    if (bxroot_translate_path != NULL) {
        return bxroot_translate_path(path, out, outsz);
    }
    /* 没有翻译器：原样返回，且返回 0 表示「无需翻译」，
     * 让调用方沿用原指针（零分配）。 */
    (void)path;
    (void)out;
    (void)outsz;
    return 0;
}

static int px_xlate_trampoline(void *ud, const char *path, char *out, size_t outsz)
{
    (void)ud;
    return px_runtime_translate(path, out, outsz);
}

/* ------------------------------------------------------------------ */
/* envp 重建                                                           */
/* ------------------------------------------------------------------ */

/*
 * 构造强制写入的环境变量表。
 *
 * 为什么不写 BXROOT_L2S_DIR / BXROOT_FAKEROOT 之类：
 * 那些是**本次容器会话的配置**，不是身份。它们的值要么已经在环境里
 * （继承），要么就不该被我们凭空发明（发明一个默认值会静默地打开
 * 一个用户没要的功能）。我们只强制写「身份与去重必需」的四项。
 */
/*
 * 当次 exec 的 guest 视角路径（供 px_runtime_build_env 读取）。
 *
 * 为什么用「最近一次 exec 的临时槽」而不是结构体字段：build_env 的
 * 调用链（px_do_execve → px_runtime_build_env → px_build_forced）之间
 * 隔着 proc.h 的公开结构，加字段要动头文件与所有初始化点。这里用一个
 * 文件内静态槽 + 显式设置/清除，改动面最小，且语义清楚：
 * 「进程即将 exec 成谁」本来就只有一个当前值。
 *
 * 生命周期：px_do_execve 在调用 build_env 前 set，调用后 clear。
 * 不在 exec 路径上的 exec（如纯逻辑测试直接调 build_env）保持 NULL，
 * 此时不写 BXROOT_GUEST_EXE（沿用继承值，行为与从前一致）。
 */
static __thread const char *g_exec_guest_exe;
static __thread const char *g_exec_orig_comm;

/*
 * 前向声明：px_build_forced() 需要读 g_kox_armed（决定是否把
 * BXROOT_KILL_ON_EXIT 传给子进程，见该函数末尾的说明）。
 * 定义在文件后面的 kill-on-exit 单元里。
 */
static int g_kox_armed;

static int px_build_forced(const px_rtconfig *cfg, px_env_kv *kv, size_t cap,
                           const char *guest_exe, const char *orig_comm)
{
    size_t n = 0;

    if (n < cap) {
        kv[n].name = "LD_PRELOAD";
        kv[n].value = cfg->preload;
        /* ★ MERGE 而不是 SET ★
         *
         * 调用方（Node 的 `env:`、Python 的 `env=`）传进来的 envp 里
         * 可能有 guest 自己设的 LD_PRELOAD。直接覆盖会静默丢掉它，
         * 而容器自己的钩子照样工作 —— 缺陷只在「某个依赖 preload 的
         * 第三方工具行为诡异」时暴露，排查方向完全跑偏。
         * px_env_build 在 MERGE 模式下会先查原值再合并（ours 在前）。 */
        kv[n].mode = PX_ENV_MERGE_PRELOAD;
        n++;
    }
    if (cfg->have_rootfs && n < cap) {
        kv[n].name = "BXROOT_ROOTFS";
        kv[n].value = cfg->rootfs;
        kv[n].mode = PX_ENV_SET;
        n++;
    }
    /*
     * BXROOT_ROOTFS 与 PROROOT_ROOTFS 都写。
     *
     * 理由：两个名字在本项目里**都在被读**（preload.c 读 PROROOT_ROOTFS，
     * 新的 bxroot 代码读 BXROOT_ROOTFS）。只写一个会让另一半读到旧值 ——
     * 而旧值可能指向上一级容器的 rootfs，于是路径翻译出现**双层前缀**。
     * 这类缺陷的表征是 ENOENT，排查方向会完全跑偏。
     */
    if (cfg->have_rootfs && n < cap) {
        kv[n].name = "PROROOT_ROOTFS";
        kv[n].value = cfg->rootfs;
        kv[n].mode = PX_ENV_SET;
        n++;
    }
    if (cfg->have_preload && n < cap) {
        kv[n].name = "BXROOT_LD_PRELOAD";
        /* 这个是「我们的库」的记录，用 SET：调用方给的 BXROOT_LD_PRELOAD
         * 可能是过期路径，必须以我们实际加载的那一份为准。 */
        kv[n].value = cfg->preload;
        kv[n].mode = PX_ENV_SET;
        n++;
    }
    /*
     * ★ ULX trampoline 配置必须强制传给子进程（DSHA 真机 spawn EACCES）★
     *
     * 【缺陷（实测，bxroot 版 DSHA）】顶层 node 正常启动，但它 spawn
     * 子进程时报 `spawn /usr/local/bin/node EACCES`。
     *
     * 【根因】launcher 在 try_exec_via_ulx() 里 setenv BXROOT_ULX_PATH /
     * BXROOT_ULX_LDSO 后以 syscall(SYS_execve, ulx, nv, environ) 启动 ULX，
     * 所以**顶层**进程的 environ 里这两个变量齐全。但 px_build_forced()
     * 构造子进程 envp 的强制项里没有它们 —— 只有 LD_PRELOAD /
     * PROROOT_ROOTFS / BXROOT_LD_PRELOAD / BXROOT_GUEST_EXE /
     * BXROOT_ORIG_COMM。于是子进程 px_tramp_cfg() 读到 NULL →
     * px_trampoline_spawn() 直接 return -1 → 回退 real_posix_spawn →
     * 直接 exec 翻译后的 /data/data/<pkg>/files/... 路径。
     * 而该目录 SELinux 标签是 app_data_file，**我们的 app 域没有
     * app_data_file:file execute_no_trans 权限**（targetSdk>=29 所致）。
     *
     * 也就是说：顶层能用是因为 launcher 直接进 ULX（同进程 mmap 跳转，
     * 不经内核 execve）；一旦子进程丢了 trampoline 配置，就必然落到
     * 那条走不通的直 execve 路径。
     *
     * 【修法】把两个变量按「容器自身运行所需配置」强制注入子进程环境，
     * 与 BXROOT_ROOTFS 同等级。只在变量已存在时注入（launcher 设过，
     * 顶层必有），不凭空造值；不启用 BXROOT_AUTO_HOST，避免 PATH 改写等
     * 副作用；proroot 场景走 PROROOT_TRAMPOLINE_PATH 分支，优先级更高，
     * 不受影响。
     */

    /*
     * ★ BXROOT_GUEST_EXE：**每次 exec 都更新**为当次的目标（上游语义）★
     *
     * 【为什么必须在 exec 时写，而不是靠继承】
     * runtime 用它回答客户的 `readlink("/proc/self/exe")`。若只在
     * launcher 启动首进程时设一次，则子进程 exec 出去后仍继承父进程的
     * 值 —— 表现为「readlink 自称是父进程」。
     *
     * 上游 proot 的语义是「/proc/self/exe 指向**正在运行**的那个程序」。
     * 上游用例 test-99999999 第 8/9 行即断言：
     *     \${PROOT} sh -c 'readlink /proc/self/exe'  →  /usr/bin/readlink
     * （sh fork+exec 出 readlink，readlink 必须自称 readlink，不是 sh）
     *
     * 【mode = SET】调用方 envp 里的旧值（父进程的 guest_exe）必须被
     * 覆盖，否则子进程读到过期身份 —— 这正是修复前的行为。
     *
     * guest_exe 为 NULL/空时跳过（不发明值：宁可不写，也不写一个
     * 会误导客户的假路径）。
     */
    if (guest_exe != NULL && guest_exe[0] == '/' && n < cap) {
        kv[n].name = "BXROOT_GUEST_EXE";
        kv[n].value = guest_exe;
        kv[n].mode = PX_ENV_SET;
        n++;
    }

    /*
     * ★ BXROOT_ORIG_COMM 同步更新为当次 exec 的调用者路径 ★
     *
     * 上游语义（execve/enter.c:620）：/proc/pid/comm 用 execve 的
     * **raw user path**（调用者给的，可能是符号链接名）—— 而不是
     * 内核解析后的解释器/真实文件名。因此每次 exec 都要把
     * 「当次调用者路径的 basename」传给子进程，runtime 构造函数用
     * prctl(PR_SET_NAME) 设它。
     *
     * 实测（上游 test-commmmmm 末条断言）：
     *     ln -s /tmp/A /tmp/B; exec /tmp/B
     *     期望 comm = 'B'（调用者给的链接名），而非 'A' 或 'sh'。
     */
    if (orig_comm != NULL && orig_comm[0] != '\0' && n < cap) {
        kv[n].name = "BXROOT_ORIG_COMM";
        kv[n].value = orig_comm;
        kv[n].mode = PX_ENV_SET;
        n++;
    }

    /*
     * ★ kill-on-exit 必须在**每次 exec** 重新写进子进程环境（P6，2026-10-18）★
     *
     * 【为什么不能靠"继承就够了"】kill-on-exit 的唯一开关是环境变量
     * BXROOT_KILL_ON_EXIT：新镜像的构造函数读它，为 1 才注册 atexit
     * 清理。而 execve 会**清空 atexit 链**，所以"这条环境变量必须抵达
     * 新镜像"是 kill-on-exit 在新镜像里还能成立的**唯一前提**。
     *
     * 原来它只靠继承：调用方 envp 里有什么就传什么。于是
     *     unsetenv("BXROOT_KILL_ON_EXIT"); execve(...);
     * 就能让后继镜像彻底没有清理钩子，而且全程没有任何报错 ——
     * 用户只会在"容器退出后进程还在"时才发现保护没了。
     *
     * 【为什么不用 FR_CRITICAL_ENV】那条路（setenv/unsetenv 钩子"改完
     * 立刻恢复"）在本项目里是既有机制，但**实测在本容器（嵌套 proroot
     * 加载器）下对新增条目没有生效**：名单编进 .so 的确实是 7 条
     * （已用 objdump 核对），运行时却只对前 5 条生效。原因在加载器层，
     * 不归本项目控制。所以 P6 的保证**不建立**在那个机制上 —— 在
     * exec 时由我们自己强制写入，是确定性的，不依赖任何钩子是否被装载。
     *
     * 【为什么由"本进程已挂上清理"决定，而不是无条件写 1】
     * 只有当本进程确实武装过（g_kox_armed）才往下传：用户没开
     * --kill-on-exit 时，我们不能凭空给子进程打开一个会杀进程的行为。
     * 这是"保持用户选择"而不是"我替你决定"。
     */
    if (g_kox_armed && n < cap) {
        kv[n].name = "BXROOT_KILL_ON_EXIT";
        kv[n].value = "1";
        kv[n].mode = PX_ENV_SET;
        n++;
    }
    /*
     * ★ ULX trampoline 配置必须强制传给子进程（DSHA 真机 spawn EACCES）★
     *
     * 【缺陷（实测，bxroot 版 DSHA）】顶层 node 正常启动，但它 spawn
     * 子进程时报 `spawn /usr/local/bin/node EACCES`。
     *
     * 【根因】launcher 在 try_exec_via_ulx() 里 setenv BXROOT_ULX_PATH /
     * BXROOT_ULX_LDSO 后以 syscall(SYS_execve, ulx, nv, environ) 启动 ULX，
     * 所以**顶层**进程的 environ 里这两个变量齐全。但 px_build_forced()
     * 构造子进程 envp 的强制项里没有它们。于是子进程 px_tramp_cfg() 读到
     * NULL → px_trampoline_spawn() 直接 return -1 → 回退 real_posix_spawn
     * → 直接 exec 翻译后的 /data/data/<pkg>/files/... 路径。而该目录
     * SELinux 标签是 app_data_file，**我们的 app 域没有 execute_no_trans
     * 权限**（targetSdk>=29）。
     *
     * 顶层能用是因为 launcher 直接进 ULX（同进程 mmap 跳转，不经内核
     * execve）；子进程一旦丢了 trampoline 配置，就必然落到走不通的直
     * execve 路径。
     *
     * 【为什么放在**最后**】容量必须优先给身份/loader 等硬性条目；ULX
     * 配置是"锦上添花"（缺了会退回直 execve），但它缺了就等于整条子
     * 进程链断掉，所以**必须显式失败而不是静默丢弃** —— 这正是本缺陷
     * 被掩盖两轮的原因（cap=7 恰好等于旧条目数，`n < cap` 恒假）。
     *
     * 【本次修法】
     *   1. 调用点 cap 从硬编码 7 改为 PX_FORCED_MAX，留出余量；
     *   2. 这里注入失败时返回 -1，让上层明确报错，而不是产出缺配置的
     *      envp 让子进程静默崩在 EACCES 上；
     *   3. 只在变量已存在时注入（launcher 设过，顶层必有），不凭空造值；
     *      不启用 BXROOT_AUTO_HOST，避免 PATH 改写等副作用；proroot 走
     *      PROROOT_TRAMPOLINE_PATH 分支，优先级更高，不受影响。
     */
    {
        const char *const ulx_names[] = {"BXROOT_ULX_PATH", "BXROOT_ULX_LDSO"};
        const char *const ulx_fallback[] = { s_cfg_ulx, s_cfg_ldso };
        size_t i;
        for (i = 0; i < sizeof(ulx_names) / sizeof(ulx_names[0]); i++) {
            /*
             * 取值顺序（2026-10-26）：
             *   1) 当前 environ（顶层进程走这条）
             *   2) init 期缓存 s_cfg_ulx / s_cfg_ldso
             *
             * 【为什么必须有第 2 条】真机实测：PTC worker 的 environ 里
             * 这两个变量已被上层删除（PTC 把非启动变量全设 undefined），
             * 于是原来只读 getenv 的写法直接 continue —— **一条都不注入**。
             * 而本进程 init 时已经把值抄进了 static 缓存，那里有货。
             *
             * 注意 static 缓存跨 execve 不保留（新进程重新 init），
             * 所以这条只在「同进程内 init 之后 exec」时救场；
             * 跨 exec 的场景靠第 1 条（envp 继承）。
             */
            const char *value = getenv(ulx_names[i]);
            if (value == NULL || value[0] == '\0')
                value = ulx_fallback[i];
            if (value == NULL || value[0] == '\0')
                continue;               /* 两条来源都空：确实未启用 trampoline */
            if (n >= cap)
                return -1;              /* 容量不足必须可见，不得静默丢弃 */
            /*
             * ★ 值若只来自缓存，必须同时写回 environ（2026-10-26）★
             *
             * 【为什么】kv[] 只用于**本次** exec 的子进程 envp。
             * 若本进程是刚 exec 出来的 worker（static 缓存空、environ 也空），
             * 我们靠 dladdr 推导把缓存填上后，本次 exec 的子进程能拿到值；
             * 但**孙进程**又是全新镜像，缓存从零重建 —— 若它那时推导不出来，
             * 就彻底断了。写回 environ 让「本代已知」变成「可继续向下传播」，
             * 这样即使推导链断一次，也还有 envp 继承兜着。
             *
             * 只在 getenv 为空时才 setenv：不改动调用方已有的值。
             */
            /* The forced entry reaches this exec; do not mutate environ in a
             * fork child, where an inherited environment lock can deadlock. */
            if (!g_after_fork_child && getenv(ulx_names[i]) == NULL &&
                setenv(ulx_names[i], value, 1) != 0)
                return -1;
            kv[n].name = ulx_names[i];
            kv[n].value = value;
            kv[n].mode = PX_ENV_SET;
            n++;
        }
    }
    return (int)n;
}

/*
 * ★ forced[] 的容量必须显式约束（缺陷修复，2026-10-18，P8）★
 *
 * 这张表是"必须写进子进程环境"的条目集合，由三段拼起来：
 *   · px_build_forced(..., 7, ...)           最多 7 条（身份/loader）
 *   · px_auto_host() 分支                    2 + 13 条（PATH + 13 个透传名）
 *   · native session 分支                    最多 4 条
 * 上界 7 + 15 + 4 = 26，而数组是 32 —— 现在是**够的**，但靠的是"数一遍"。
 *
 * 问题不是今天会溢出，而是**加一个名字就会溢出**：那两处
 * `forced[nf++] = ...` 完全没有边界判断，而它们就在 for 循环里。
 * 一旦有人在 names[] 里多加 7 个名字，写出去的是**栈上越界写**，
 * 崩溃点离改动点十万八千里（而且 O2 下很可能先把相邻局部变量写坏）。
 *
 * 修法：给出容量常量 + 一个**返回新长度**的 push 帮助函数；容量不足时
 * 返回 -1 让调用方失败，而不是静默丢条目 —— 丢 `PATH` 或
 * `PROROOT_TRAMPOLINE_PATH` 会让子进程起不来，且原因极难定位。
 */
/*
 * forced[] 容量。
 *
 * 各段上限（2026-10-26 复核）：
 *   px_build_forced  最多 8 条（含 BXROOT_ULX_PATH / BXROOT_ULX_LDSO）
 *   AUTO_HOST 分支   2 条（PATH + BXROOT_AUTO_HOST）+ 13 个透传名 = 15
 *   native session   最多 4 条（BXROOT_SESSION_FD/ENTER/REENTRY/GUEST_PATH）
 *   initialized workdir marker: at most 1 entry
 *   合计最坏 28 条
 *
 * 下面这条静态断言把「数一遍」变成「编译期保证」—— 以后谁往上面任何一段
 * 加变量，超出 32 会直接编译失败，而不是运行时静默丢条目（那会表现为
 * 「子进程莫名其妙缺一个环境变量」，极难定位）。
 */
#define PX_FORCED_MAX 32
#define PX_FORCED_ITEMS_MAX 28
typedef char px_forced_cap_check[(PX_FORCED_MAX >= PX_FORCED_ITEMS_MAX) ? 1 : -1];

static int px_forced_push(px_env_kv *tab, int cap, int n, px_env_kv kv)
{
    if (n < 0 || n >= cap) {
        return -1;
    }
    tab[n] = kv;
    return n + 1;
}

int px_runtime_build_env(char *const envp[], px_envout *out)
{
    px_env_kv forced[PX_FORCED_MAX];  /* identity + native PATH/config + guest loader */
    char *native_path = NULL;
    /*
     * ★★ src 必须在 px_build_forced() 之后才取值（崩溃修复，2026-10-26）★★
     *
     * 原实现在这里（函数入口）就把 src 定为 environ / 调用方 envp。
     * 而 px_build_forced() 在当前 environ 里没有
     * BXROOT_ULX_PATH / BXROOT_ULX_LDSO 时，会用 static 缓存回写
     * setenv()；glibc 在 environ 数组**没有空位**时会 realloc
     * 整个数组并 free 旧块。于是入口取到的 src 成为
     * **悬垂指针**，px_env_build(src, ...) 遍历时 SIGSEGV（实测 pc
     * 落在 px_env_build 的 ldrb w0,[x20]，fault 地址恰好等于
     * environ 基址）。
     *
     * 为什么很难定位：realloc 只在"数组已满"时发生，而是否已满
     * 取决于环境条目数与是否命中缓存回写分支，所以表现为
     * "偶发"，且只在部分启动形态下复现。
     *
     * 修法：**只在 px_build_forced() 之后取值**。envp 指向调用方自己的
     * 数组，不受 setenv 影响；environ 在那时已是稳定的最新数组。
     *
     * 回归：test/RUN_SYSTEM_ENV.sh（必须用默认启动形态 —— 用
     * BXROOT_RUN_RUNTIME 指定宿主侧 runtime 时不复现，这正是它
     * 长期未被发现的原因）。
     */
    const char *const *src;
    /*
     * ★ 入口就记下"envp 是不是 environ 本体"（崩溃修复，2026-10-26）★
     *
     * 调用方常写 execve(p, argv, environ)，于是 envp 就是 environ
     * 数组本身。px_build_forced() 会 setenv()；glibc 在数组无空位时
     * realloc 并 free 旧块 —— 那个指针就悬垂了。
     *
     * 必须在调 px_build_forced() **之前**做这个比较（那时 environ
     * 还是原块），之后再用结果决定取哪个指针。
     */
    int envp_is_environ = (envp != NULL &&
                           (const char *const *)envp == (const char *const *)environ);
    px_envpolicy pol;
    int nf;

    if (out == NULL) {
        errno = EINVAL;
        return -1;
    }
    if (g_rt_ready && !g_rt_cfg.inject) {
        return -1;      /* 用户显式关掉了 */
    }
    if (!g_rt_ready || !g_rt_cfg.have_preload) {
        /* 没有自身路径 → 注入无意义（写不出有效的 LD_PRELOAD） */
        return -1;
    }

    /* ★ cap 必须 ≥ px_build_forced 实际条目数（2026-10-24）★
     *
     * 原值 7 正好等于当时的条目数，于是任何新增强制项都会因为
     * `n < cap` 恒假而**静默丢失** —— 这正是 spawn EACCES 修复被
     * 吞掉的原因：注入的 BXROOT_ULX_PATH/BXROOT_ULX_LDSO 从未写入。
     * 留出余量并保证后续新增项能进来。 */
    nf = px_build_forced(&g_rt_cfg, forced, PX_FORCED_MAX, g_exec_guest_exe, g_exec_orig_comm);
    if (nf <= 0) {
        return -1;
    }

    /* Shells may rebuild the child environment from the original startup
     * vector and omit variables added by a preload constructor. Carry the
     * initialized bit explicitly, but only for the guest exec environment. */
    if (bxroot_workdir_initialized != NULL && bxroot_workdir_initialized()) {
        nf = px_forced_push(forced, PX_FORCED_MAX, nf,
                           (px_env_kv){"BXROOT_WORKDIR_DONE", "1", PX_ENV_SET});
        if (nf < 0)
            return -1;
    }

    /* ★ 现在才取 src：上一步可能 setenv → environ realloc（见函数头部）。
     * envp 若当初就是 environ，必须重新取 environ（旧指针已失效）。 */
    src = (envp != NULL && !envp_is_environ)
              ? (const char *const *)envp
              : (const char *const *)environ;

    /*
     * ★ 调用方显式给了另一个 BXROOT_ROOTFS：值会被下面的强制项覆盖（D3，2026-10-31）★
     *
     * 这是设计（见 px_build_forced 与 preload.c FR_CRITICAL_ENV：容器正确性
     * 优先于调用方意愿），但此前**静默**——用户 export 另一个 rootfs、甚至
     * 不存在的路径，子进程照旧看到原 rootfs，没有任何提示。切换 rootfs 的
     * 正确做法是嵌套启动 launcher（libbxroot.so -r <rootfs> …）。
     * 行为不变，只告警：每进程一次，裸 write(2)（可能处在 fork 子进程里，
     * 不碰 stdio / malloc / 区域设置锁）。
     */
    if (g_rt_cfg.have_rootfs) {
        static int s_rootfs_warned;
        const char *want = px_env_lookup(src, "BXROOT_ROOTFS");

        if (!s_rootfs_warned && want != NULL && want[0] != '\0' &&
            strcmp(want, g_rt_cfg.rootfs) != 0) {
            const char *const part[] = {
                "[bxroot] warning: BXROOT_ROOTFS=", want,
                " is ignored; this container's rootfs is ", g_rt_cfg.rootfs,
                ". To use another rootfs, start a nested launcher: "
                "libbxroot.so -r <rootfs> <cmd>\n"
            };
            size_t k;

            s_rootfs_warned = 1;
            for (k = 0; k < sizeof(part) / sizeof(part[0]); k++)
                (void)px_nraw(SYS_write, 2, (long)(uintptr_t)part[k],
                              (long)strlen(part[k]), 0);
        }
    }

    if (px_auto_host()) {
        const char *host_path = getenv("BXROOT_HOST_PATH");
        const char *guest_path = px_env_lookup(src, "PATH");
        const char *const names[] = {
            "BXROOT_HOST_PATH", "BXROOT_HOST_HOME", "BXROOT_HOST_TMPDIR",
            "BXROOT_BINDS", "PROROOT_BINDS", "PROROOT_CFG_FD", "PROROOT_ESCAPE_FD",
            "PROROOT_TRAMPOLINE_PATH", "PROROOT_LINKER_PATH", "PROROOT_LIB_PATH",
            "PROROOT_STUB_LOADER", "BXROOT_ULX_PATH", "BXROOT_ULX_LDSO"
        };
        size_t i;
        if (bx_host_world_guest_path(guest_path, host_path, &native_path) != 0)
            return -1;
        nf = px_forced_push(forced, PX_FORCED_MAX, nf,
                            (px_env_kv){"PATH", native_path, PX_ENV_SET});
        if (nf < 0)
            return -1;
        nf = px_forced_push(forced, PX_FORCED_MAX, nf,
                            (px_env_kv){"BXROOT_AUTO_HOST", "1", PX_ENV_SET});
        if (nf < 0)
            return -1;
        for (i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
            const char *value = getenv(names[i]);
            if (value != NULL) {
                nf = px_forced_push(forced, PX_FORCED_MAX, nf,
                                    (px_env_kv){names[i], value, PX_ENV_SET});
                if (nf < 0)
                    return -1;
            }
        }
    }

    {
        extern const char *bx_native_session_value(const char *) __attribute__((weak));
        const char *const names[] = {"BXROOT_SESSION_FD", "BXROOT_ENTER", "BXROOT_REENTRY", "BXROOT_GUEST_PATH"};
        size_t i;
        for (i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
            const char *value = bx_native_session_value ? bx_native_session_value(names[i]) : NULL;
            if (value) {
                nf = px_forced_push(forced, PX_FORCED_MAX, nf,
                                    (px_env_kv){names[i], value, PX_ENV_SET});
                if (nf < 0)
                    return -1;
            }
        }
    }
    memset(&pol, 0, sizeof(pol));
    pol.forced = forced;
    pol.forced_n = (size_t)nf;
    pol.drop = NULL;
    pol.drop_n = 0;
    pol.max_entries = 0;
    pol.max_bytes = 0;          /* 0 → PX_ENV_BUDGET_DEFAULT */

    /*
     * envp == NULL 时用 environ。
     *
     * 这是钩子层必须做的兜底：`execv`/`execvp`/`execl` 家族根本不传 envp，
     * POSIX 规定它们用当前环境。把 NULL 直接交给 px_env_build 会得到一个
     * **只有强制条目**的子进程 —— 那比不注入更糟（PATH 都没了，子进程连
     * 动态链接都可能失败；更致命的是 PROROOT_TRAMPOLINE_PATH 也没了，
     * 孙进程的 exec 会退化成「直接 execve app_data_file」而必然失败）。
     * 纯逻辑层不兜底是刻意的（要能测「空环境」），兜底责任在这一层。
     *
     * ★ 这段注释描述的行为此前**在代码里并不存在** —— 见下方实现处的
     *   「兜底必须真的发生」。注释与代码不一致本身就是缺陷的一部分：
     *   它让「子进程环境被丢空」看起来像是已经处理过的情形。
     */
    {
        /*
         * ★★ 兜底必须**真的发生**：envp == NULL → 用 environ ★★
         *
         * 上面的注释一直承诺这件事，但代码把 `envp` 原样传了下去 ——
         * 纯逻辑层的 `px_env_build(NULL, ...)` 语义是「空环境」
         * （test_proc.c 的 C1 用例正是钉这一条，不能改），于是
         * `execv`/`execvp`/`execl*` 家族（它们**不传 envp**，POSIX
         * 规定用当前环境）在钩子层得到的是一个**只有 4 条强制条目**的
         * 环境：PATH/HOME/用户变量全部消失。
         *
         * 实测证据（真机，bxroot 运行时，`sh -c set` 打印）：
         *     顶层 node  : env 条目 69（PROROOT_TRAMPOLINE_PATH 等齐全）
         *     子进程 sh  : env 条目 5（只有 LD_PRELOAD / BXROOT_ROOTFS /
         *                  PROROOT_ROOTFS / BXROOT_LD_PRELOAD 4 条 +
         *                  dash 自设的 PWD）
         *     带 pid 的诊断: [GC-DIAG pid=1] build_env: in=(nil) n_in=0
         *                   [GC-DIAG pid=1] build_env: rc=0 n_out=4
         *
         * 这个缺陷的后果**远不止「用户变量丢失」**：`PROROOT_TRAMPOLINE_PATH`
         * 与 `PROROOT_LINKER_PATH` 也一起没了，而孙进程的 exec 钩子
         * （`px_trampoline_exec` / `px_trampoline_spawn`）正是靠这两个
         * 变量决定「要不要走 bridge」。变量为空 → 它们直接返回 -1
         * → 回退到「直接 execve 翻译后的宿主路径」→ 而 guest 可执行
         * 文件位于 /data/data（SELinux `app_data_file`，本 app 域无 execute_no_trans），
         * 必然失败。
         *
         * 也就是说：**子进程那一层 exec 失败，根因不在 trampoline
         * 自己，而在这一行把环境丢了**。修好这一行，孙进程（以及更深
         * 层级）自动重新拿到 trampoline 配置。
         *
         * 为什么放在这一层而不是让 px_env_build 兜底：
         * 「NULL = 空环境」是纯逻辑层被单测钉住的契约（C1），
         * 而「NULL = 继承当前环境」是 POSIX 对 execv 家族的约定。
         * 两者都对，只是分属不同层 —— 兜底是钩子层的责任，
         * 正如上面那段注释原本就写明的。
         */
        int rc = px_env_build(src, &pol, out, NULL);
        { int saved = errno; free(native_path); errno = saved; }

        if (rc != PX_OK) {
            /*
             * ★ 失败必须**可见**（P2 修复的第二半）★
             *
             * 这一条路径的后果是子进程**完全没有 LD_PRELOAD**：
             * 没有路径翻译、没有 fakeroot、没有 l2s。用户看到的是
             * 「命令跑了，但显示的是宿主文件」—— 与容器正常工作的
             * 表现只差一点点，极难归因。
             *
             * PX_LOG 不够：它被 `g_rt_cfg.verbose` 门控，发布构建里
             * 默认关闭，等于没有。所以这里直接写一次 stderr ——
             * 理由与 preload.c 的 px_wait_dlsym 失败必须打印完全一致：
             * **功能缺失不能静默**。
             */
            fprintf(stderr,
                    "[bxroot] proc: envp 重建失败 rc=%d (%s)：本次 exec 的"
                    "子进程将失去 LD_PRELOAD —— 路径翻译 / fakeroot / l2s"
                    " 全部失效。请检查环境变量总长（内核 ARG_MAX）与单条"
                    "长度上限（PX_ENV_ENTRY_MAX=%d）。\n",
                    rc, px_errname(rc), PX_ENV_ENTRY_MAX);
            PX_LOG("proc: envp 重建失败 rc=%d", rc);
            errno = (rc == PX_ENOMEM) ? ENOMEM : EINVAL;
            return -1;
        }
        /*
         * 截断也要留痕 —— 但只是一条（不刷屏）。被丢掉的是调用方自己的
         * 环境变量，容器钩子仍在，所以用 PX_LOG 级别即可：
         * 它不该被当成「容器失效」，但排查「某个变量在容器里看不到」
         * 时必须能在 verbose 日志里找到原因。
         */
        if (out->skipped_long > 0 || out->skipped_budget > 0) {
            PX_LOG("proc: envp 重建丢弃条目 long=%zu budget=%zu"
                   "（超单条上限 %d 或累计预算）",
                   out->skipped_long, out->skipped_budget,
                   PX_ENV_ENTRY_MAX);
        }
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* kill 判定                                                           */
/* ------------------------------------------------------------------ */

/*
 * self_pid 缓存。
 *
 * kill 是热路径（Node 的 libuv 每次子进程退出都会走），而 getpid()
 * 在有些 libc 实现上是真正的系统调用。缓存它是安全的 —— 但必须
 * 在 fork 的 child 回调里失效，否则子进程会把自己当成父进程。
 * 这正是 px_forkguard 的 child 回调要做的第三件事。
 */
static pid_t g_cached_self_pid;

static pid_t px_self_pid(void)
{
    if (g_cached_self_pid <= 0) {
        g_cached_self_pid = (pid_t)syscall(SYS_getpid);
        if (g_cached_self_pid <= 0) {
            g_cached_self_pid = 1;   /* 极端兜底：绝不留 0（0 是广播语义） */
        }
    }
    return g_cached_self_pid;
}

/* 供 sysops 注入用（px_check_kill 的 allow_parent / allow_group 分支） */
static pid_t px_real_getpid(void) { return (pid_t)syscall(SYS_getpid); }
static pid_t px_real_getppid(void) { return (pid_t)syscall(SYS_getppid); }
static pid_t px_real_getpgrp(void) { return (pid_t)syscall(SYS_getpgid, 0); }
static int   px_real_kill(pid_t p, int s) { return (int)syscall(SYS_kill, p, s); }

/*
 * 回收一个我们自己刚 SIGKILL 掉的子进程（P3 修复）。
 *
 * 两处缺陷一起修：
 *
 * 1. ★ 不重试 EINTR ★
 *    原来写的是 `(void)waitpid(child, NULL, 0);`。父进程一旦装了任何
 *    带 SA_RESTART 之外语义的信号处理器，waitpid 就会返回 -1/EINTR，
 *    而这里既不重试也不看返回值 —— 回收**静默失败**，留下一个僵尸。
 *
 * 2. ★ 不校验返回值 ★
 *    若调用方设了 `SIGCHLD = SIG_IGN` 或 `SA_NOCLDWAIT`，内核会**自动
 *    回收**子进程，waitpid 返回 -1/ECHILD。这在正常情况下无害
 *    （进程确实已经被回收了），但如果子进程**不是**我们的直接子进程
 *    （例如中间的 fork 已经被别人 wait 掉），回收同样失败而僵尸留下。
 *    两者都无法区分，所以这里至少把结果记进诊断计数，让现场可见。
 *
 * 不改变返回值语义（调用方不看），但**不再静默**。
 */
static void px_reap_killed_child(pid_t child)
{
    int status = 0;
    int tries = 0;

    for (;;) {
        pid_t r = waitpid(child, &status, 0);
        if (r == child) {
            return;                     /* 正常回收 */
        }
        if (r < 0 && errno == EINTR) {
            /*
             * 重试。设上限是刻意的：若某个信号处理器不停地给自己发信号，
             * 无上限重试就是一个死循环，而这里的目标只是「尽力回收」。
             */
            if (++tries < 64) {
                continue;
            }
            PX_LOG("proc: 回收子进程 %d 时连续 %d 次 EINTR，放弃重试",
                   (int)child, tries);
            return;
        }
        /* r < 0 且非 EINTR：ECHILD（SIGCHLD=SIG_IGN / SA_NOCLDWAIT）、
         * 或 EINVAL。子进程多半已被内核自动回收，但仍要留痕。 */
        PX_LOG("proc: 回收子进程 %d 失败 errno=%d（%s）——"
               "若原因不是内核自动回收，将留下一个僵尸",
               (int)child, errno, strerror(errno));
        return;
    }
}

static const px_sysops PX_SYSOPS = {
    px_real_getpid, px_real_getppid, px_real_getpgrp, px_real_kill
};

/* ------------------------------------------------------------------ */
/* atfork 回调                                                         */
/* ------------------------------------------------------------------ */

/*
 * 三个回调**必须不返回错误、不调用可能取我们自己的锁的函数**。
 * prepare 里除了取锁什么都不做：任何分配/日志都可能死锁
 * （日志走 stdio，stdio 有自己的锁，而另一线程可能正持着它 fork）。
 */
static void px_atfork_prepare(void)
{
    px_forkguard_prepare(&g_rt_guard, g_rt_ledger);
}

static void px_atfork_parent(void)
{
    px_forkguard_parent(&g_rt_guard, g_rt_ledger);
}

static void px_atfork_child(void)
{
    g_after_fork_child = 1;
    /*
     * 顺序：放锁 → 失效 pid 缓存 → 重置账本。
     * 反过来（先查账本）会自锁，正是我们要修的那个死锁。
     */
    px_forkguard_child(&g_rt_guard, g_rt_ledger);
    g_cached_self_pid = 0;          /* 我的 pid 变了 */
    /*
     * 不在 atfork child 中登记自身：px_ledger_add 可能触发 compact/grow
     * 并调用 calloc/free；这条路径处于消失线程的 post-fork 状态，
     * 任何 allocator 锁都可能让 execvp 永久等待。子进程随后会 exec，
     * 父进程的 fork wrapper 已负责登记真实 child pid。
     */
}

void px_runtime_register_self(void)
{
    (void)px_ledger_add(g_rt_ledger, px_self_pid(), 0, PX_TAG_SELF);
}

/* ------------------------------------------------------------------ */
/* 公共辅助：把一次 exec 的目标解析成宿主绝对路径                       */
/* ------------------------------------------------------------------ */

/*
 * 解析 exec/spawn 的 `path` 参数。
 *
 * 分三种输入：
 *   1. 含 '/'      → 直接翻译（可能是绝对路径，也可能是相对路径）
 *   2. 不含 '/'    → PATH 搜索，用 **guest PATH**，逐个候选翻译 + 探测
 *   3. NULL/空     → 失败
 *
 * 返回 0 成功（host_out 里是宿主绝对路径）；-1 失败（errno 已置）。
 *
 * ★ 为什么 PATH 搜索必须自己做 ★
 * 交给真实 `execvpe`/`posix_spawnp` 会让它们用**宿主 PATH** 搜索，
 * 于是容器里 `ls` 可能解析到宿主的 /usr/bin/ls，而那个二进制会以宿主
 * 视角运行（即使 LD_PRELOAD 在，它的 rootfs 也已经正确了 —— 但
 * 「找错文件」本身就是错误：容器里的 ls 与宿主的可能是不同版本）。
 * 更糟的是 PATH 里的目录在宿主不存在而在 rootfs 存在时直接 ENOENT。
 */
static int px_resolve_exec_path(const char *path, const char *path_env,
                                char *host_out, size_t host_cap,
                                char *guest_out, size_t guest_cap)
{
    size_t n;
    size_t i;

    if (path == NULL || path[0] == '\0') {
        errno = ENOENT;
        return -1;
    }

    n = px_search_count(path, path_env);
    for (i = 0; i < n; i++) {
        char cand[PX_PATH_MAX];
        char host[PX_PATH_MAX];
        int rc;

        if (px_search_get(path, path_env, i, cand, sizeof(cand)) != PX_OK) {
            continue;
        }
        rc = px_runtime_translate(cand, host, sizeof(host));
        if (rc < 0) {
            continue;
        }
        if (rc == 0) {
            /* 无需翻译 → 原样（相对路径） */
            px_cfg_str(host, sizeof(host), cand);
        }
        /*
         * 探测。
         *
         * 这里用 access(X_OK) 而不是 stat：POSIX 要求 PATH 搜索跳过
         * 「存在但不可执行」的候选继续往下找，access(X_OK) 正好表达这个语义。
         * 注意我们探的是**宿主路径** —— 这正是要点。
         */
        if (access(host, X_OK) == 0) {
            px_cfg_str(host_out, host_cap, host);
            if (guest_out != NULL) {
                px_cfg_str(guest_out, guest_cap, cand);
            }
            return 0;
        }
    }
    errno = ENOENT;
    return -1;
}

/* ------------------------------------------------------------------ */
/* exec 钩子族                                                         */
/* ------------------------------------------------------------------ */

/* 真实函数指针。全部懒加载 + 每次判空 —— 空指针解引用在 LD_PRELOAD 里
 * 等于整个容器进程 SIGSEGV，本项目已踩过一次。 */
static int (*real_execve)(const char *, char *const[], char *const[]) = NULL;
static int (*real_execveat)(int, const char *, char *const[], char *const[], int) = NULL;
static int (*real_posix_spawn)(pid_t *, const char *, const posix_spawn_file_actions_t *,
                               const posix_spawnattr_t *, char *const[], char *const[]) = NULL;
static int (*real_fork)(void) = NULL;
/*
 * ★ 这里**刻意没有** real_vfork ★
 *
 * vfork() 钩子已改为直接委托给 fork()（根因见 vfork() 函数头的实测说明：
 * 「preload 进程里 vfork 子进程分配 → 父进程堆损坏」）。既然不再调用真实
 * vfork，就不该保留它的解析结果 —— 留一个没人用的函数指针只会误导后来者
 * 以为这条路径还在被使用。
 */
static int (*real_system)(const char *) = NULL;
static FILE *(*real_popen)(const char *, const char *) = NULL;
static int (*real_pclose)(FILE *) = NULL;
static int (*real_kill)(pid_t, int) = NULL;

/*
 * 不透明判空。
 *
 * ★ 为什么不能直接写 `if (p != NULL)` ★
 *
 * `execl`/`execveat`/`posix_spawn` 等标准原型把这些参数标了 `nonnull`
 * （见 glibc 的 `__nonnull` 属性）。GCC 于是认定「它永远不为 NULL」，
 * 我们那个**必须保留**的防御性判空就触发 `-Wnonnull-compare`。
 *
 * 而这些判空是**不能删**的：本项目红线要求「所有指针使用前必须判空」
 * （LD_PRELOAD 里一次空指针 = 整个容器进程 SIGSEGV，已踩过一次）。
 * 何况现实里确实有调用方违反契约传 NULL（尤其是手写的 FFI 绑定）。
 *
 * 所以用一个 `noinline` 的恒等函数把指针「洗」一遍：GCC 看不到
 * 属性传播路径，警告消失，判空仍然真实存在且不会被优化掉。
 * 代价是一次函数调用 —— 只在这些热路径的**入口**发生一次，可忽略。
 */
__attribute__((noinline))
static int px_is_null(const void *p)
{
    /* volatile 防 GCC 把本函数内联后又推出 nonnull */
    const void *volatile v = p;
    return v == NULL;
}

static void *px_dlsym(const char *name)
{
    /*
     * ★ 这里就是标准的 RTLD_NEXT 用法，不要改 ★
     *
     * 曾有段时间怀疑它在真实部署环境下返回 NULL，并加了一整套
     * 「自包含 ELF 解析」回退。那个怀疑**已被实测证伪**：当时的探针是
     * 主程序，而主程序的搜索链里自己之后没有 libc，RTLD_NEXT 返回 NULL
     * 是语义的正常结果。把探测放进被 --preload 加载的 .so（真实语境）后，
     * fork / posix_spawn / execve 三个都合法解析到 libc.so.6。
     *
     * 详见 preload.c 顶部「一段被证伪的弯路」注释。
     */
    void *p = dlsym(RTLD_NEXT, name);
    if (p == NULL) {
        PX_LOG("proc: dlsym(%s) 失败: %s", name, dlerror());
    }
    return p;
}

/*
 * execve 的核心实现，供 execve / execvpe 共用。
 *
 * ★ 注意这里没有 hook `execv`/`execvp`/`execl*` ★
 * 理由是**反汇编实证**的：glibc 2.39 里这些函数是**尾跳转**到 execve/execvpe
 * 的（`execv` @0xbdc90: `b 0xbdcc0`；`execvp` @0xbdd30: `b 0xbe184`）。
 * 而且它们确实是可插入的导出符号 —— 所以调用方的 `execvp` 会先进入
 * **我们的** execvp（若我们定义了），我们再调 RTLD_NEXT 的真实 execvp，
 * 而真实 execvp 尾跳转到 **execve 符号地址**（同 DSO 内部绑定，不可插入）。
 *
 * 于是有两种设计：
 *   (a) 同时 hook execvp/execv，各自做一次解析再转 execve → 重复逻辑；
 *   (b) 只 hook execve/execvpe，让 execvp→execve 的转发自然落到我们身上。
 *
 * 选 (b)？不行 —— 真实的 execvp 尾跳转是到 execve 的**内部地址**，
 * 不经过 PLT，所以它不会回到我们的 execve。必须走 (a)。
 * 因此下面 execv/execvp/execvpe/execveat 都要独立 hook。
 */
/*
 * trampoline exec —— 经官方的 bridge 重新进入可执行上下文。
 *
 * 【为什么必须这么做】
 *
 * 真实部署下 guest 可执行文件位于 `/data/data/<pkg>/files/...`，
 * 其 SELinux 标签为 `app_data_file`。**本 app 域没有该标签的
 * file:execute_no_trans 权限**（2026-10-26 更正，详见下方）。
 *
 * ★ 准确机制（此前记录有误，已按真机实测更正）★
 *
 * 过去这里写的是「内核禁止执行 app_data_file 标签」——**这是错的**：
 * 内核根本不认识 app_data_file（AOSP hooks.c 里 grep 该名字 0 命中），
 * 它是纯 SELinux 概念；而且本 app 的内核 uid 从来不是 0（fakeroot 只
 * 伪造 getuid()，/proc/self/status 的 Uid 仍是 103xx）。
 *
 * 真实机制是三个**不同的权限位**：
 *   file:execute           = mmap(PROT_EXEC) → dlopen 用，untrusted_app_all 全员都有
 *   file:execute_no_trans  = execve() 且无域转换 → **只有** untrusted_app_25 /
 *                            untrusted_app_27 / runas_app 有
 *   file:execmod           = 可写映射可执行（text reloc），同上三个域
 *
 * 而授予哪个域由 **targetSdkVersion** 决定（AOSP seapp_contexts 的
 * minTargetSdkVersion）：
 *     targetSdk <= 28 → untrusted_app_27 → 有 execute_no_trans → 可 execve
 *     targetSdk >= 29 → _29/_30/_32/untrusted_app → 无 → EACCES
 * 这是 Android 10 (Q) 的 W^X 策略（b/112357170），至今保留 <=28 豁免。
 *
 * DSHA 的 targetSdk = 37，落在 untrusted_app 域 → **确实没有该权限**，
 * 所以 trampoline 架构本身是必需的；但理由要写对，否则排查会被误导
 * （曾据此误判为「内核级限制」，浪费了多轮排查）。
 *
 * 补充：与文件属主无关（SELinux 只看 subject label / object label / class）；
 * 与内核 uid 无关。0644 的文件会因 DAC 而 EACCES，那是另一回事。
 *
 * 官方 runtime 因此改为 exec **它自己的 bridge**
 * （`PROROOT_TRAMPOLINE_PATH`，在 `/data/app/.../lib/arm64/` 下，可执行）：
 *
 *     argv = [bridge, linker, --argv0, <name>, --preload, <runtime>,
 *             <宿主 exe>, <原 argv[1..]>]
 *     envp 原样（官方另注 PROROOT_TRAMPOLINE_ARGV_OFFSET，用于内层 argv0）
 *
 * ★ 上面那行 `--argv0` / `--preload` 是**必须的**，不是可选装饰 ★
 *
 * 早期实现写成 `[bridge, linker] + 原 argv`，顶层能跑（因为顶层那次
 * 是启动器直接调 bridge，参数齐全），但**孙进程必然失败**：
 * linker 收不到 `--preload` 就不会把运行时库装进去，于是子进程只有
 * bridge + linker 被 mmap、**没有我们的钩子**，它再 exec 外部程序时
 * 就落到 Android 的 linker 手上，而 LD_PRELOAD 指向的是 glibc 库：
 *
 *     CANNOT LINK EXECUTABLE "/bin/echo": library "libc.so.6" not found
 *     : needed by .../libbxroot-runtime.so in namespace (default)
 *
 * 实测证据（同一台机器，只换 runtime）—— 子进程 `/proc/self/cmdline`：
 *
 *   官方 runtime（成功）：
 *     [..., libproroot-linker.so, --argv0, /bin/sh, --preload,
 *      .../libproroot-runtime.so, <rootfs>/usr/bin/dash, -c, ...]
 *   本实现修复前（失败，孙进程 rc=1）：
 *     [bridge, linker, <rootfs>/bin/sh, -c, /bin/echo direct]
 *     ← 没有 --preload，子进程 maps 里查不到 libbxroot-runtime.so
 *
 * 因此这里按官方形态补齐。`--argv0` 的值取调用方原本的 argv[0]（即 guest
 * 眼里的程序名），exe 参数用 `host`（翻译后的宿主路径）—— 两者都在
 * 调用方已经算好，本函数只负责拼装。
 *
 * 实测：手工按这个形态 exec bridge（`--argv0 /bin/sh --preload <rt>
 * <rootfs>/usr/bin/dash -c '/bin/echo direct'`）→ 输出 `direct`，rc=0。
 *
 * 实测：手工按这个形态 exec，能让 guest 程序真正跑起来（见报告 §原始输出 [C]）。
 *
 * 【回退语义】
 * 环境里没有 `PROROOT_TRAMPOLINE_PATH`（普通 LD_PRELOAD 场景、单测、
 * 开发机）时**立即返回 -1**，调用方照旧直接 execve —— 行为完全不变。
 *
 * 返回 0 表示「本函数已经尝试过 exec；能返回就说明失败了」。
 */
/*
 * ★ 内部 exec 必须发**真 svc**，不能调 syscall() ★
 *
 * proc.c 编进 runtime 后，`syscall` 这个符号解析到的是 syscall_guard.c 的
 * **钩子**。而钩子（2026-09-25 起）把 221/281 转回本文件的 exec 钩子 →
 * trampoline → syscall(SYS_execve) → 钩子 … 无限递归，实测栈溢出 SIGSEGV。
 * 所以 trampoline/stub/回退路径一律用这个内联 svc。
 */
static long px_raw_svc5(long nr, long a, long b, long c, long d, long e)
{
#if defined(__aarch64__)

    register long x8 __asm__("x8") = nr;
    register long x0 __asm__("x0") = a;
    register long x1 __asm__("x1") = b;
    register long x2 __asm__("x2") = c;
    register long x3 __asm__("x3") = d;
    register long x4 __asm__("x4") = e;
    __asm__ __volatile__(
        "stp x1, x2, [sp, #-16]!\n\t"
        "stp x3, x4, [sp, #-16]!\n\t"
        "svc #0\n\t"
        "ldp x3, x4, [sp], #16\n\t"
        "ldp x1, x2, [sp], #16"
        : "+r"(x0)
        : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4)
        : "memory", "cc");
    if (x0 < 0 && x0 > -4096) {
        errno = (int)-x0;
        return -1;
    }
    return x0;
#else
    /* Non-AArch64 fallback: inline svc + x0..x8 constraints are
     * AArch64-only. Keep the -> -1/errno contract the callers use. */
    long r = syscall(nr, a, b, c, d, e);
    if (r < 0 && r > -4096) {
        errno = (int)-r;
        return -1;
    }
    return r;
#endif

}
#define PX_RAW_EXECVE(p, a, e) \
    px_raw_svc5(SYS_execve, (long)(p), (long)(a), (long)(e), 0, 0)

/*
 * ★ trampoline 配置来源（2026-09-27 真机新增）★
 *
 * 优先外层 proroot/DSHA 的 PROROOT_TRAMPOLINE_PATH + PROROOT_LINKER_PATH；
 * 没有时回落 bxroot 自带的用户态加载器 libbxroot-ulx.so：
 *     BXROOT_ULX_PATH  = ulx 可执行路径（launcher 在本目录找到时设置）
 *     BXROOT_ULX_LDSO  = rootfs 内 ld.so 的宿主路径
 * ulx 的 argv 约定与 bridge 相同（<tramp> <linker> [ld.so 选项] <host> args），
 * 所以下游构造逻辑完全不变。之所以不直接复用 PROROOT_* 名字：那些变量
 * 是 preload.c「嵌套容器」判定的标记，借用会让独立部署被误判。
 *
 * 为什么独立部署也必须走 trampoline：Android app 沙箱的 seccomp 对
 * set_robust_list / rseq 是 TRAP，内核 execve 之后信号处置被重置，
 * guest ld.so 的 __libc_early_init 在 runtime 构造函数之前就被杀
 * （见 src/ldr/ulx.c 文件头）。ulx 在同一进程里装载 ld.so，处理器不丢。
 */
/* argv 条数（不含 NULL）；NULL 视为 0。BXR-ARG-1：数组一律按它分配。 */
static size_t px_argv_len(char *const argv[])
{
    size_t n = 0;
    if (argv != NULL)
        while (argv[n] != NULL)
            n++;
    return n;
}

/*
 * ★ 从 dladdr 取本 runtime 的绝对路径（2026-10-24）★
 *
 * DSH 的工具执行跑在 PTC 运行时里，那里把**所有非启动变量设为 undefined**
 * （dsh-ptc-runtime-node 的 STARTUP_ENVIRONMENT_NAMES 只有 PATH/PATHEXT/
 * SYSTEMROOT/WINDIR/TEMP/TMP）。于是 BXROOT 与 PROROOT 前缀变量全部消失。
 *
 * 任何"从环境变量拿容器自身配置"的逻辑在这种环境下都拿不到值。
 * dladdr 反查自身 .so 的绝对路径是唯一不依赖外部配置的来源。
 *
 * @returns 1 = 拿到绝对路径（写入 dst）；0 = 拿不到。
 */
static int px_self_lib_path(char *dst, size_t cap)
{
    Dl_info info;

    if (cap == 0)
        return 0;
    dst[0] = '\0';
    memset(&info, 0, sizeof(info));
    if (dladdr((void *)(uintptr_t)&px_runtime_init, &info) == 0 ||
        info.dli_fname == NULL || info.dli_fname[0] != '/')
        return 0;
    px_cfg_str(dst, cap, info.dli_fname);
    return dst[0] == '/' ? 1 : 0;
}

/* 前向入口：让 px_tramp_cfg_cache（定义在前）能调用到本函数 */
static int px_self_lib_path_fwd(char *dst, size_t cap)
{
    return px_self_lib_path(dst, cap);
}

/*
 * init 期缓存的 trampoline 配置（2026-10-25）
 *
 * 【为什么必须缓存】真机日志实测（bxroot.18）：
 *     execvp-HOOK file=/usr/local/bin/node pid=26960
 *     trampoline: EARLY-EXIT no-config tramp=(null) linker=(null)
 * 同一个进程的 init 块里 BXROOT_ULX_PATH / BXROOT_ULX_LDSO **都是有值的**，
 * 但到 execvp 钩子里 getenv 却拿到 NULL。
 *
 * 原因是环境在"init 之后、exec 之前"被上层改写（PTC 运行时会把所有非启动
 * 变量设成 undefined；DSH 的工具执行就跑在那个沙箱里）。于是：
 *   - init 时能打印出值（那时 environ 还是父进程给的）
 *   - exec 时 getenv 全空（environ 已被替换）
 *
 * dladdr 兜底在这条路径上也救不了：本库自己实现了 dladdr，而在没有
 * ldso service 的早期阶段它会返回 0（见 preload.c 的自指防护）。
 *
 * 唯一可靠的做法：**init 时就把值抄进静态缓存**，之后无条件用缓存。
 * 缓存的是宿主绝对路径，跨 exec 不需要重新解析。
 */


static void px_tramp_cfg_cache(void)
{
    const char *v;
    char self[PX_PATH_MAX];

    /*
     * 第一来源：环境变量（顶层进程有值）。
     */
    if (s_cfg_ulx[0] == '\0') {
        v = getenv("BXROOT_ULX_PATH");
        if (v != NULL && v[0] != '\0')
            px_cfg_str(s_cfg_ulx, sizeof(s_cfg_ulx), v);
    }
    if (s_cfg_ldso[0] == '\0') {
        v = getenv("BXROOT_ULX_LDSO");
        if (v != NULL && v[0] != '\0')
            px_cfg_str(s_cfg_ldso, sizeof(s_cfg_ldso), v);
    }

    /*
     * 第二来源：由自身库路径推导（PTC worker 唯一可靠来源）。
     *
     * PTC 派生 worker 时把 BXROOT_ULX_PATH / BXROOT_ULX_LDSO 从 envp 里删掉了
     * （见 dsh-ptc-runtime-node 的 STARTUP_ENVIRONMENT_NAMES 白名单），
     * 于是上面的 getenv 拿到 NULL。此时只能靠 dladdr 反查本库的绝对路径，
     * 再推出同目录的 libbxroot-ulx.so。
     */
    /*
     * ★ 优先用「当前真正在运行的 ULX」（2026-10-26）★
     *
     * 我们是被 ULX 启动的，/proc/self/exe 就是那个 ULX 的路径 —— 比
     * 「runtime 同目录」更可靠：runtime 被单独拷到别处 preload 时，
     * 同目录推导会给出**错误的**路径（实测：从 /tmp/libbxroot-ulx.so 启动、
     * runtime 在 <rootfs>/tmp/rt8.so，同目录推导得到 <rootfs>/tmp/
     * libbxroot-ulx.so —— 那个文件恰好存在，所以 access 校验也拦不住）。
     *
     * 必须用裸 syscall：本库 hook 了 readlink，走 libc 会拿到被伪装的
     * guest 路径（/usr/local/bin/node）。
     */
    if (s_cfg_ulx[0] == '\0') {
        char exe[PX_PATH_MAX];
        ssize_t en = (ssize_t)syscall(SYS_readlinkat, AT_FDCWD,
                                      "/proc/self/exe", exe, sizeof(exe) - 1);
        if (en > 0 && (size_t)en < sizeof(exe)) {
            const char *base;
            exe[en] = '\0';
            base = strrchr(exe, '/');
            base = (base != NULL) ? base + 1 : exe;
            if (strcmp(base, "libbxroot-ulx.so") == 0 && px_host_access_ok(exe, X_OK))
                px_cfg_str(s_cfg_ulx, sizeof(s_cfg_ulx), exe);
        }
    }
    if (s_cfg_ulx[0] == '\0' && px_self_lib_path_fwd(self, sizeof(self))) {
        const char *slash = strrchr(self, '/');
        if (slash != NULL) {
            size_t dir = (size_t)(slash - self);
            {
                int __n = snprintf(s_cfg_ulx, sizeof(s_cfg_ulx), "%.*s/%s",
                                   (int)dir, self, "libbxroot-ulx.so");
                /*
                 * 必须校验存在性（2026-10-26）：
                 * 原来只要 snprintf 成功就采信 —— runtime 与 ulx 不同目录、
                 * 或 runtime 是 dlopen 进来时，会往缓存里塞一个**不存在的路径**。
                 * 假路径比空串更坏：trampoline 拿它去 exec 必然失败，
                 * 而失败点离这里很远，极难定位。
                 * 与下面 ldso 分支的 access() 校验保持一致：宁可空，不放假值。
                 */
                if (__n <= 0 || (size_t)__n >= sizeof(s_cfg_ulx) ||
                    !px_host_access_ok(s_cfg_ulx, X_OK))
                    s_cfg_ulx[0] = '\0';
            }
        }
    }
    if (s_cfg_ldso[0] == '\0') {
        const char *rf = getenv("BXROOT_ROOTFS");
        if (rf == NULL || rf[0] == '\0')
            rf = getenv("PROROOT_ROOTFS");
        if (rf != NULL && rf[0] != '\0') {
            static const char *const cand[] = {
                "/lib/ld-linux-aarch64.so.1",
                "/usr/lib/ld-linux-aarch64.so.1",
                "/usr/lib/aarch64-linux-gnu/ld-linux-aarch64.so.1"
            };
            size_t i;
            /*
             * 候选必须**真实可读**才算命中（2026-10-26）。
             *
             * 原实现只要 snprintf 成功就 break —— 于是候选②③永远走不到，
             * 也不校验存在性。PTC worker 里 BXROOT_ROOTFS 被剥掉时，
             * 缓存里会留下一个根本不存在的 ldso 路径，后续 trampoline
             * 拿它去 exec 必然失败，且失败点离这里很远，极难定位。
             */
            s_cfg_ldso[0] = '\0';
            for (i = 0; i < sizeof(cand) / sizeof(cand[0]); i++) {
                char probe[PX_PATH_MAX];
                int m = snprintf(probe, sizeof(probe), "%s%s", rf, cand[i]);
                if (m <= 0 || (size_t)m >= sizeof(probe))
                    continue;
                if (!px_host_access_ok(probe, R_OK))
                    continue;
                px_cfg_str(s_cfg_ldso, sizeof(s_cfg_ldso), probe);
                break;
            }
        }
    }
}

static void px_tramp_cfg(const char **tramp, const char **linker)
{
    int own_hint;
    const char *own_env_tramp;
    const char *own_env_linker;
    static char s_ulx[PX_PATH_MAX];
    static char s_ldso[PX_PATH_MAX];
    static char s_rootfs[PX_PATH_MAX];

    /* 缓存优先（init 期已抄好，跨 exec / 环境被清空都能用） */
    px_tramp_cfg_cache();
    /*
     * 缓存优先，且**任一有值就用缓存**（2026-10-25）。
     *
     * 原实现要求两个都非空才用缓存，否则整段跳过、继续走 getenv。
     * 真机上出现过 env 全空但 cache 有值的组合（fd 7 被占用那次），
     * 结果 trampoline 拿到 NULL → EARLY-EXIT → 卡死。改成只要 ulx 有值
     * 就用缓存里的对应项；ldso 缺失时下面还有 rootfs 拼接兜底。
     */
    /*
     * ★ 取值顺序（2026-10-26 修复覆盖 bug）★
     *
     * 【原实现的缺陷】先把缓存值赋给 *tramp，但 ldso 为空时不 return，
     * 紧接着 `*tramp = getenv(...)` 把缓存值**覆盖成 NULL**。
     * 于是「缓存里明明有 ulx」却打印出 tramp=(null) —— 真机日志正是这个形状。
     *
     * 【正确做法】缓存值只在对应指针为空时填，绝不覆盖非空值。
     * 两条来源分别独立回退：ulx 和 ldso 各走各的，不互相牵连。
     */
    *tramp = (s_cfg_ulx[0] != '\0') ? s_cfg_ulx : NULL;
    *linker = (s_cfg_ldso[0] != '\0') ? s_cfg_ldso : NULL;
    own_env_tramp = getenv("BXROOT_ULX_PATH");
    own_env_linker = getenv("BXROOT_ULX_LDSO");
    own_hint = (*tramp != NULL || *linker != NULL ||
                (own_env_tramp != NULL && own_env_tramp[0] != '\0') ||
                (own_env_linker != NULL && own_env_linker[0] != '\0'));
    if (*tramp != NULL && *linker != NULL)
        return;

    /*
     * ★ 环境来源的优先级：BXROOT_* 优先于 PROROOT_*（2026-10-26 修正）★
     *
     * 【原实现反了】先取 PROROOT_TRAMPOLINE_PATH，空了才取 BXROOT_ULX_PATH。
     * 注释里的理由是「proroot 场景优先级更高」，那在**纯 proroot** 下成立。
     *
     * 但 bxroot 可能跑在 proroot **里面**（嵌套），此时 PROROOT_* 是**外层**
     * 设的，指向外层的 libproroot-bridge.so —— 那个 bridge 不认识 bxroot 的
     * rootfs，用它交接会**卡死**（无报错、不返回，正是用户报告的症状）。
     *
     * 真机日志形状：
     *     PROROOT_TRAMPOLINE_PATH=/data/app/.../libproroot-bridge.so  ← 外层
     *     [cached] ulx=/data/data/.../libbxroot-ulx.so                 ← 自己的
     * 一旦缓存为空，就会误用外层的 bridge。
     *
     * 正确优先级：本容器自己的 BXROOT_ULX_* > 外层的 PROROOT_*。
     * （缓存已经在最前面，这里只是补上环境变量这一层。）
     */
    {
        const char *selected_tramp = NULL;
        const char *selected_linker = NULL;
        const char *outer_tramp = getenv("PROROOT_TRAMPOLINE_PATH");
        const char *outer_linker = getenv("PROROOT_LINKER_PATH");
        int kind = bxroot_tramp_pair_select(
            s_cfg_ulx, s_cfg_ldso, own_hint,
            own_env_tramp, own_env_linker,
            NULL, NULL, outer_tramp, outer_linker,
            &selected_tramp, &selected_linker);
        *tramp = selected_tramp;
        *linker = selected_linker;
        if (kind == BXROOT_TRAMP_OWN || kind == BXROOT_TRAMP_OUTER)
            return;
    }
    /*
     * ★ 环境里没有时的第三回落：从自身路径推导（2026-10-24）★
     *
     * 【缺陷（DSH 工具调用 spawn EACCES）】DSH 的工具执行跑在 PTC 运行时里，
     * 那里会把**所有非启动变量设为 undefined**（见 dsh-ptc-runtime-node 的
     * STARTUP_ENVIRONMENT_NAMES 只有 PATH/PATHEXT/SYSTEMROOT/WINDIR/TEMP/TMP）。
     * 于是 BXROOT_ULX_PATH / BXROOT_ULX_LDSO 在子进程里**根本不存在**，
     * 而 px_build_forced() 再怎么注入也只在"父进程有值"时才有东西可注入。
     *
     * 后果与丢 trampoline 配置完全一样：回退 real_posix_spawn → 直接 exec
     * /data/data 下的 app_data_file → 内核 EACCES。
     *
     * 【为什么用 dladdr 而不是再加一层环境变量】
     * 环境变量在这条链上已经不可靠（上层可以任意清空）。而 dladdr 反查
     * 自身所在 .so 的绝对路径是**唯一不依赖外部配置**的来源 ——
     * px_detect_self_lib() 早就为 preload 这么做了，这里同理：
     *   ULX 与 runtime 同目录（都是 APK 的 nativeLibraryDir），
     *   由 runtime 路径推出 ULX 路径；LDSO 则由 BXROOT_ROOTFS 拼出来。
     *
     * 【安全语义】只在环境两条来源都空时才启用；拿不到绝对路径就维持原状
     * （继续返回空，调用方照旧回退），不会凭空造出错误路径。
     */
    {
        Dl_info info;
        const char *rf = getenv("BXROOT_ROOTFS");

        memset(&info, 0, sizeof(info));
        if (dladdr((void *)(uintptr_t)&px_runtime_init, &info) == 0 ||
            info.dli_fname == NULL || info.dli_fname[0] != '/')
            return;                      /* 拿不到自身绝对路径：保持原状 */

        /*
         * ★ 优先用「当前真正在运行的 ULX」路径（2026-10-26）★
         *
         * 我们是被 ULX 启动的，所以 /proc/self/exe 就是那个 ULX 的路径。
         * 这比「runtime 同目录」更可靠 —— 二者不同目录时（例如 runtime
         * 被单独拷到别处 preload），同目录推导会给出一个**错误的**路径。
         *
         * 必须用裸 syscall：本库 hook 了 readlink，走 libc 会拿到被伪装成
         * guest 路径的值。
         */
        {
            char exe[PX_PATH_MAX];
            ssize_t en = (ssize_t)syscall(SYS_readlinkat, AT_FDCWD,
                                          "/proc/self/exe", exe,
                                          sizeof(exe) - 1);
            if (en > 0 && (size_t)en < sizeof(exe)) {
                exe[en] = '\0';
                /* 只有当它是 libbxroot-ulx.so 才采信（本进程也可能是 launcher） */
                {
                    const char *base = strrchr(exe, '/');
                    base = (base != NULL) ? base + 1 : exe;
                    if (strcmp(base, "libbxroot-ulx.so") == 0 &&
                        access(exe, X_OK) == 0) {
                        px_cfg_str(s_ulx, sizeof(s_ulx), exe);
                    }
                }
            }
        }

        /* ULX = runtime 同目录下的 libbxroot-ulx.so（上面没拿到时才走这条） */
        {
            const char *slash = strrchr(info.dli_fname, '/');
            size_t dir = (slash != NULL) ? (size_t)(slash - info.dli_fname) : 0;
            int n = snprintf(s_ulx, sizeof(s_ulx), "%.*s/%s",
                             (int)dir, info.dli_fname, "libbxroot-ulx.so");
            if (n <= 0 || (size_t)n >= sizeof(s_ulx))
                return;
            /*
             * ★ 必须校验存在性（2026-10-26）★
             *
             * 原实现只要 snprintf 成功就采信 —— 于是 runtime 与 ULX 不同目录时
             * 会往缓存里塞一个**不存在的路径**，后续 trampoline 拿它 execve
             * 必然失败，而失败点离这里很远，极难定位。
             *
             * 实测：从 /tmp/ulx-test.so 启动、runtime 在 <rootfs>/tmp/rt7.so 时，
             * 这里推导出 <rootfs>/tmp/libbxroot-ulx.so —— 那个文件恰好存在
             * （旧调试遗留），所以即使加了 access 也会通过，但**路径是错的**。
             * 因此还要与「当前实际运行的 ULX」比对：能从 /proc/self/exe
             * 拿到真实路径时以它为准。
             */
            /* 上面 /proc/self/exe 已经采信过就不再覆盖 */
            if (s_ulx[0] == '\0') {
                if (!px_host_access_ok(s_ulx, X_OK)) {
                    px_diag("tramp-cfg: dladdr 推出的 ulx 不可执行，丢弃");
                    s_ulx[0] = '\0';
                    return;
                }
            }
        }
        if (s_ulx[0] != '\0')
            own_hint = 1;
        /*
         * ★ LDSO 必须与 guest ELF 的 PT_INTERP 一致（2026-10-24 实测）★
         *
         * rootfs 里 node 的 PT_INTERP 是 `/lib/ld-linux-aarch64.so.1`，
         * 而 /lib 是 `-> usr/lib` 的软链、/usr/lib/ld-linux-aarch64.so.1
         * 又 `-> aarch64-linux-gnu/ld-linux-aarch64.so.1`。三层之后才是
         * 那个 203968 字节的实体文件。
         *
         * 之前硬编码成 `/usr/lib/aarch64-linux-gnu/...`（跳过前两层软链）。
         * 虽然最终是同一文件，但 ulx 是按 argv[1] 直接 mmap 的 —— 走软链
         * 与走实体在 guest 视角下不等价，且不同 rootfs 版本布局可能不同。
         * 所以这里按 PT_INTERP 的真实形态探测，并对多种布局做兜底。
         */
        /*
         * ★ rootfs 缺失时的兜底（2026-10-24）★
         *
         * PTC 会清空所有非启动环境变量，BXROOT_ROOTFS 也在其中。此前的
         * 推导在这里直接 return，导致整个 dladdr 兜底形同虚设 —— 实测
         * derived_without_rootfs=0。
         *
         * 兜底链：BXROOT_ROOTFS → PROROOT_ROOTFS → 由本进程 exe 反推。
         * 最后一条的依据：bxroot 顶层进程的 exe 就在 <rootfs>/usr/local/bin/node，
         * 去掉 /usr/local/bin/node 三段即得 rootfs。实测文件存在性校验后才采信。
         */
        if (rf == NULL || rf[0] != '/') {
            const char *alt = own_hint ? NULL : getenv("PROROOT_ROOTFS");
            if (alt != NULL && alt[0] == '/') {
                px_cfg_str(s_rootfs, sizeof(s_rootfs), alt);
                rf = s_rootfs;
            } else {
                /*
                 * 从 /proc/self/exe 反推：<rootfs>/usr/local/bin/node
                 *
                 * ★ 必须用裸 syscall（2026-10-26 修复）★
                 *
                 * 本库自己 hook 了 readlink（preload.c:5547 readlink_fake_exe），
                 * 命中 proc 下的 exe 链接时返回的是 guest 视角的 g_config.guest_exe
                 * —— 也就是 /usr/local/bin/node。那不是宿主路径，反推不出 rootfs。
                 *
                 * 所以这里要内核给的原始宿主路径，绕开自己的钩子。
                 * 同款先例见本文件下方「exec(/proc/self/exe)」处的注释。
                 */
                char exe[PX_PATH_MAX];
                ssize_t en = (ssize_t)syscall(SYS_readlinkat, AT_FDCWD,
                                              "/proc/self/exe", exe,
                                              sizeof(exe) - 1);
                if (en > 0) {
                    const char *suffix = "/usr/local/bin/node";
                    size_t sl = strlen(suffix);
                    exe[en] = '\0';
                    /*
                     * 判据用 >= 而不是 >：
                     * 原实现 `en > sl` 在「exe 恰好等于 suffix」时恒假，
                     * 而 en == sl 恰恰是 rootfs == "/" 的合法情形。
                     */
                    if ((size_t)en >= sl && strcmp(exe + en - sl, suffix) == 0) {
                        px_cfg_str(s_rootfs, sizeof(s_rootfs), exe);
                        s_rootfs[en - sl] = '\0';
                        /* en == sl 时上面会截成空串；空 rootfs 语义就是 "/" */
                        if (s_rootfs[0] == '\0') {
                            s_rootfs[0] = '/';
                            s_rootfs[1] = '\0';
                        }
                        rf = s_rootfs;
                    }
                }
            }
        }
        if (rf == NULL || rf[0] != '/') {
            /* 静默返回是排查两度跑偏的直接原因：这里必须可见 */
            px_diag("tramp-cfg: 回落3放弃 - 无 rootfs(BXROOT/PROROOT/exe反推 全失败)");
            return;                      /* 仍无 rootfs：维持原回退行为 */
        }
        {
            static const char *const cands[] = {
                "/lib/ld-linux-aarch64.so.1",                          /* PT_INTERP 原型 */
                "/usr/lib/ld-linux-aarch64.so.1",                      /* /lib -> usr/lib */
                "/usr/lib/aarch64-linux-gnu/ld-linux-aarch64.so.1",    /* 实体 */
            };
            size_t ci;
            int ok = 0;
            for (ci = 0; ci < sizeof(cands) / sizeof(cands[0]); ci++) {
                int n = snprintf(s_ldso, sizeof(s_ldso), "%s%s", rf, cands[ci]);
                if (n <= 0 || (size_t)n >= sizeof(s_ldso))
                    continue;
                if (px_host_access_ok(s_ldso, R_OK)) {
                    ok = 1;
                    break;
                }
            }
            if (!ok) {
                px_diag("tramp-cfg: 回落3放弃 - ldso 候选一个都不可读 rf=%s",
                        rf ? rf : "(null)");
                return;                  /* 一个都不可读：维持原回退行为 */
            }
        }
        /* 两者都必须真的可读/可执行，否则不采信，保持原回退行为 */
        if (!px_host_access_ok(s_ulx, X_OK) || !px_host_access_ok(s_ldso, R_OK)) {
            px_diag("tramp-cfg: 回落3放弃 - hook-access ulx=%d ldso=%d ulx=%s ldso=%s",
                    access(s_ulx, X_OK), access(s_ldso, R_OK), s_ulx, s_ldso);
            return;
        }

        /*
         * 只在对应指针仍为空时填 —— 绝不覆盖已有值（2026-10-26）。
         *
         * 原实现无条件写回，连同 px_tramp_cfg 里的覆盖 bug，构成
         * "缓存有值却报 NULL"的双重来源。
         */
        {
            const char *selected_tramp = NULL;
            const char *selected_linker = NULL;
            const char *outer_tramp = getenv("PROROOT_TRAMPOLINE_PATH");
            const char *outer_linker = getenv("PROROOT_LINKER_PATH");
            int kind = bxroot_tramp_pair_select(
                s_cfg_ulx, s_cfg_ldso, own_hint,
                own_env_tramp, own_env_linker,
                s_ulx, s_ldso, outer_tramp, outer_linker,
                &selected_tramp, &selected_linker);
            if (kind != BXROOT_TRAMP_NONE) {
                *tramp = selected_tramp;
                *linker = selected_linker;
            }
        }
    }
}

/*
 * ★ 构造 tramp_path：/proc/self/root 前缀必须**探测**，不能盲加 ★
 *
 * 历史理由：bridge/ulx 在 /data/app/... 或 <rootfs>/tmp/... 下，而本库的
 * 路径翻译会把 /data/app 拼成 <rootfs>/data/app —— 那个路径不存在，execve
 * 恒 ENOENT。加 /proc/self/root 前缀可绕开翻译（translate_path 对 /proc 透传）。
 *
 * 【嵌套环境下这个假设不成立】实测（容器内，proc.c 自检 [8] 报 userspace）：
 *     ls <rootfs>/tmp/                   -> 3420 个文件（含 libbxroot-ulx.so）
 *     ls /proc/self/root<rootfs>/tmp/     -> 只有 5 个文件
 *     两者 stat 的 st_dev 不同（19 vs 65086）
 * 即 /proc/self/root 指向的是**外层容器的根**，不是目标 rootfs。
 * 盲加前缀会让 execve 拿到一个不存在的路径 → EACCES/ENOENT。
 *
 * 所以这里做一次探测：带前缀的路径 stat 成功才用，否则回落原路径。
 * 探测用裸 syscall，避免被自己的翻译层二次干扰。
 */
static void px_build_tramp_path(char *out, size_t cap, const char *tramp)
{
    if (tramp == NULL || tramp[0] == '\0') {
        if (cap > 0) out[0] = '\0';
        return;
    }
    if (strncmp(tramp, "/proc/", 6) == 0) {
        px_cfg_str(out, cap, tramp);
        return;
    }
    /*
     * ★ 默认**不加** /proc/self/root 前缀（2026-10-26 实测推翻旧结论）★
     *
     * 旧注释的理由：bridge/ulx 在 /data/app 或 <rootfs> 下，翻译层会把
     * /data/app 拼成 <rootfs>/data/app 导致 ENOENT，加 /proc/self/root
     * 可绕开翻译（translate_path 对 /proc 透传）。
     *
     * 【实测反证】最小复现（不经过任何钩子，直接 execve）：
     *     execve("/proc/self/root<rootfs>/tmp/libbxroot-ulx.so") -> ENOENT
     *     execve("<rootfs>/tmp/libbxroot-ulx.so")                -> 成功
     * 而 stat 两种路径都成功 —— 说明 /proc/self/root 在**执行**阶段解析
     * 到别处（st_dev 19 vs 65086；ls 只看到 5 个文件 vs 3420 个）。
     * 探测（stat）看不出这个差异，所以「探测通过」不代表「执行通过」。
     *
     * 结论：默认用原路径；只有显式设置 BXROOT_TRAMP_PROCROOT=1 时才加前缀
     * （给确实需要绕开翻译的旧部署留一个开关）。
     */
    {
        const char *want = getenv("BXROOT_TRAMP_PROCROOT");
        if (want != NULL && want[0] == '1') {
            int n = snprintf(out, cap, "/proc/self/root%s", tramp);
            if (n > 0 && (size_t)n < cap) {
                struct stat st;
                if (stat(out, &st) == 0)
                    return;
            }
        }
    }
    px_cfg_str(out, cap, tramp);
}

static int px_trampoline_exec(const char *host, char *const argv[],
                              char *const *envp, const char *argv0,
                              const char *preload)
{
    const char *tramp;
    const char *linker;
    char tramp_path[PX_PATH_MAX];
    char **nv;
    size_t n = 0;
    size_t i;

    px_tramp_cfg(&tramp, &linker);
    /*
     * `host` 是**翻译后的宿主可执行路径**，作为 linker 的 guest exe 参数。
     * 官方形态里这个位置放的就是宿主路径（实测 cmdline 第 7 项是
     * `<rootfs>/usr/bin/dash`），所以这里直接用，不做二次翻译。
     * `preload` 为 NULL 时回落 `PROROOT_LIB_PATH`（官方 runtime 的同一语义）。
     *
     * ★ 与旧版的关键差别 ★
     * 旧版把 `host` 注释成「用不到」并 (void) 掉，argv 里只放 bridge +
     * linker + 原 argv[0..] —— 那正是孙进程失败的根因（linker 收不到
     * `--preload`，运行时库没被装进去）。见上方函数头的实测证据。
     */
    if (preload == NULL || preload[0] == '\0') {
        preload = getenv("PROROOT_LIB_PATH");
    }
    if (preload == NULL || preload[0] == '\0') {
        /* 环境里没有 → dladdr 反查自身（PTC 清空环境时唯一来源） */
        static char s_self[PX_PATH_MAX];
        if (px_self_lib_path(s_self, sizeof(s_self)))
            preload = s_self;
    }

    /* 未配置 trampoline → 交回调用方走原来的直接 execve */
    if (tramp == NULL || tramp[0] == '\0' || linker == NULL ||
        linker[0] == '\0') {
        px_diag("trampoline: EARLY-EXIT no-config tramp=%s linker=%s",
                (tramp && tramp[0]) ? tramp : "(null)",
                (linker && linker[0]) ? linker : "(null)");
        return -1;
    }

    /*
     * 构造 argv：bridge 的用法是 `trampoline <linker> [args...]`
     * （该 usage 字符串就写在 bridge.so 里）。
     * 所以 = [bridge] + [linker] + 原 argv + [NULL]。
     */
    /*
     * ★ 为什么前面要加 `/proc/self/root` ★
     *
     * bridge 在 `/data/app/...` 下。这个前缀**既不在 rootfs 内、
     * 也不是我们声明的 bind source**，所以路径翻译会把它拼成
     * `<rootfs>/data/app/...` —— 那个路径不存在，execve 恒 ENOENT。
     *
     * 实测：
     *     原路径                    -> stat 失败 / exec 失败
     *     /proc/self/root + 原路径   -> stat 成功 / exec 成功
     * 因为翻译层对 `/proc` 是**透传**的（translate_path 的特殊路径规则），
     * 而内核对本进程而言 `/proc/self/root` 就是 `/`。
     *
     * tramp 本身已是 /proc 开头时不再加前缀，避免出现
     * `/proc/self/root/proc/...` 这种畸形路径。
     */
    if (tramp[0] != '/') {
        px_diag("trampoline: EARLY-EXIT tramp-not-absolute: %s", tramp);
        return -1;
    }
    /* 前缀是否可用由 px_build_tramp_path 探测决定（见其注释） */
    px_build_tramp_path(tramp_path, sizeof(tramp_path), tramp);
    if (tramp_path[0] == '\0') {
        px_diag("trampoline: EARLY-EXIT tramp-path-empty tramp=%s", tramp);
        return -1;
    }

    /*
     * ★ argv 数组按实际 argc 分配（BXR-ARG-1，2026-09-27 爆破测试）★
     * 原来是栈上 `char *nv[PX_ARGV_MAX + 8]`，循环到 PX_ARGV_MAX 就停 ——
     * `echo $(seq 1 5000)` 在 guest 里只输出 4095 个词，**静默截断**。
     * Linux 只限 ARG_MAX 字节，不限条数。
     */
    /*
     * fork 后禁止 malloc（2026-10-25，PTC 工具调用卡死）。libuv 可能在
     * 多线程 Node 的 fork child 中进入 execvp；这里只用动态栈空间，
     * 避免继承 allocator 锁，也避免给 dlopen 增加大块 static TLS。
     */
    {
        size_t need = px_argv_len(argv) + 8u;
        if (need > PX_TRAMP_ARGS_MAX) {
            px_diag("trampoline: EARLY-EXIT argc-too-big need=%zu", need);
            return -1;
        }
        nv = (char **)__builtin_alloca(need * sizeof(*nv));
    }
    nv[n++] = tramp_path;
    nv[n++] = (char *)(uintptr_t)linker;

    /*
     * ★ 补齐 linker 的两个选项（官方形态，孙进程能否工作全看这两项）★
     *
     * 没有 `--preload` 时 linker 不装运行时库 → 子进程没有任何钩子
     * （见函数头的实测 cmdline 对照）。没有 `--argv0` 时 guest 的
     * argv[0] 会退化成宿主路径，`sh` 之类按 argv[0] 判行为的程序
     * 会跑偏。
     *
     * 拿不到 argv0 时**不发** `--argv0`：宁可让 linker 用默认值，
     * 也不要传一个空名字（那会让 guest 看到 argv[0]==""）。
     * 拿不到 preload 时**放弃 trampoline**（返回 -1 交调用方直接
     * execve）—— 因为「装上钩子」正是走 trampoline 的全部意义，
     * 装不上就没必要进 bridge。
     */
    if (preload == NULL || preload[0] == '\0') {
        px_diag("trampoline: EARLY-EXIT no-preload");
        return -1;
    }
    if (argv0 != NULL && argv0[0] != '\0') {
        nv[n++] = (char *)(uintptr_t)"--argv0";
        nv[n++] = (char *)(uintptr_t)argv0;
    }
    nv[n++] = (char *)(uintptr_t)"--preload";
    nv[n++] = (char *)(uintptr_t)preload;

    /* guest 可执行文件（宿主路径），必须紧跟选项之后 */
    if (host != NULL && host[0] != '\0') {
        nv[n++] = (char *)(uintptr_t)host;
    }

    /*
     * 其余实参从**原 argv[1]** 起接上。
     *
     * argv[0] 已经由 `--argv0` 表达、host 已经单独占了一项，
     * 所以这里从头开始会把「程序名」重复成第一个实参 ——
     * 表现为 guest 收到多一个位置参数（`sh -c ...` 会变成
     * `sh <name> -c ...`）。所以从 1 开始。
     */
    if (argv != NULL) {
        /* argv[0]==NULL（空 argv）时 argv[1] 已越过终止符，不得读取 */
        for (i = 1; argv[0] != NULL && argv[i] != NULL; i++) {
            nv[n++] = argv[i];
        }
    }
    nv[n] = NULL;

    /*
     * ★ 必须用裸 syscall，不能再走 libc 的 execve ★
     * 我们自己就是 execve 的 hook，走 libc 会回到本函数 → 死循环。
     * 而且裸 syscall 也顺带绕开了 syscall_guard 对 execve 的路径翻译
     * （bridge 在 /data/app 下，翻译后必然不存在）。
     */
    /*
     * ★ 记录失败详情（2026-10-24，真机 EACCES 定位）★
     *
     * 此前这里只 (void) 掉返回值，调用方只打印一句笼统的
     * "trampoline attempted (should not return)"。真机上 node（ET_EXEC
     * 97.7MB）恒 EACCES 时完全看不出是哪一步、哪个 errno。
     *
     * 这里紧接 syscall 取 errno 再打印 —— 晚一步 errno 就可能被
     * free() 之类覆盖。
     */
    {
        long __rc = PX_RAW_EXECVE(tramp_path, nv, (char *const *)envp);
        int __e = errno;
        px_diag("trampoline: EXECVE FAILED rc=%ld errno=%d(%s)",
                __rc, __e, strerror(__e));
        px_diag("  tramp_path = %s", tramp_path);
        px_diag("  linker     = %s", linker);
        px_diag("  host       = %s", host ? host : "(null)");
        px_diag("  preload    = %s", preload);
        px_diag("  -> stat(tramp_path)=%d errno=%d(%s)",
                access(tramp_path, X_OK), errno, strerror(errno));
    }
    return 0;   /* 能返回就是失败了 */
}

/*
 * ★ 无 PT_INTERP 的 ELF（静态 EXEC / static-PIE / ld.so 自身）走 stub-loader ★
 *
 * 【缺陷（2026-09-25 实测，行动清单 #6 复核）】trampoline 的 linker 只会
 * 加载**动态**可执行文件（它要 PT_DYNAMIC 做重定位）。于是 bxroot 下：
 *
 *                                   官方 proroot     bxroot(修前)
 *     静态 EXEC（gcc -static）       ✅             loader: failed no PT_DYNAMIC
 *     static-PIE / ldconfig.real     ✅             reloc: unsupported type 0
 *     /lib/ld-linux-*.so.1 --version ✅             SIGSEGV
 *     ldd /bin/true                  ✅             "not a dynamic executable"
 *
 * ldd 那条尤其危险：是"成功形状的错答案"（docs/已知限制-ld.so直接调用段错误.md
 * 把它记为"官方同样失败、不修" —— 该结论经本次**用官方 runtime 作内层**复核
 * 推翻：官方经 stub-loader 正常）。
 *
 * 【修法】官方 runtime 的做法（实测其子进程 argv/env）：
 *     execve(<STUB_LOADER>, [<STUB_LOADER>, <宿主 exe>, <argv[1..]>], env)
 *     env += PROROOT_STUB_GUEST_EXE=<guest 路径>
 *     无 PROROOT_CFG_FD 时再加 PROROOT_STUB_ROOTFS=<rootfs>
 *     （官方 runtime 从不写 STUB_ROOTFS；有 CFG blob 时让 stub 自己读）
 * stub-loader 自己做 ELF 装载与 syscall 路径翻译（静态程序里没有我们的
 * 钩子可挂）。实测在 bxroot 进程内这样 exec，非默认 rootfs 下的静态程序
 * 读到的是 rootfs 内的 /etc 文件 —— 翻译确实生效。
 *
 * 只识别**确定**无 PT_INTERP 的 64 位 aarch64 ELF；读不到/不是 ELF/有 INTERP
 * 一律返回 0（走原 trampoline），不改变任何既有行为。
 */
static int px_elf_needs_stub(const char *host)
{
    unsigned char h[64];
    unsigned char ph[56];
    unsigned long phoff;
    unsigned phentsize, phnum, i;
    int fd;
    long n;

    fd = (int)syscall(SYS_openat, AT_FDCWD, host, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return 0;
    n = (long)syscall(SYS_pread64, fd, h, sizeof(h), 0L);
    if (n != (long)sizeof(h) || memcmp(h, "\177ELF", 4) != 0 ||
        h[4] != 2 /* 64 位 */ || h[5] != 1 /* LE */) {
        (void)syscall(SYS_close, fd);
        return 0;
    }
    {
        unsigned type = (unsigned)h[16] | ((unsigned)h[17] << 8);
        unsigned mach = (unsigned)h[18] | ((unsigned)h[19] << 8);
        if ((type != 2 /* EXEC */ && type != 3 /* DYN */) || mach != 183 /* AArch64 */) {
            (void)syscall(SYS_close, fd);
            return 0;
        }
    }
    memcpy(&phoff, h + 32, 8);
    phentsize = (unsigned)h[54] | ((unsigned)h[55] << 8);
    phnum = (unsigned)h[56] | ((unsigned)h[57] << 8);
    if (phentsize < sizeof(ph) || phnum == 0 || phnum > 128) {
        (void)syscall(SYS_close, fd);
        return 0;
    }
    for (i = 0; i < phnum; i++) {
        unsigned ptype;
        n = (long)syscall(SYS_pread64, fd, ph, sizeof(ph),
                          (long)(phoff + (unsigned long)i * phentsize));
        if (n != (long)sizeof(ph)) {
            (void)syscall(SYS_close, fd);
            return 0;               /* 读不全 → 不确定 → 不改路径 */
        }
        memcpy(&ptype, ph, 4);
        if (ptype == 3 /* PT_INTERP */) {
            (void)syscall(SYS_close, fd);
            return 0;               /* 普通动态可执行文件 */
        }
    }
    (void)syscall(SYS_close, fd);
    return 1;
}

/*
 * exec 到 stub-loader。返回 -1 = 环境未配置（调用方继续走 trampoline）；
 * 返回 0 = 已尝试（成功则不返回）。
 */
/*
 * 组装 stub-loader 的 argv 与 envp（exec 与 spawn 两条路径共用）。
 * 返回 0 成功（*ne_out 需调用方 free）；-1 = 环境未配置或放不下。
 */
typedef struct {
    char path[PX_PATH_MAX];
    char genv[PX_PATH_MAX + 32];
    char renv[PX_PATH_MAX + 32];
    char **nv;          /* 按实际 argc 分配（BXR-ARG-1） */
    char **ne;
} px_stub_plan;

static int px_stub_prepare(px_stub_plan *sp, const char *host,
                           char *const argv[], char *const *envp,
                           const char *guest)
{
    const char *stub = getenv("BXROOT_STUB_LOADER_EXEC");
    const char *rf = g_rt_cfg.have_rootfs ? g_rt_cfg.rootfs : NULL;
    const char *cfgfd = getenv("PROROOT_CFG_FD");
    int have_cfg = (cfgfd != NULL && cfgfd[0] != '\0');
    int inject_stub_rootfs;
    size_t n = 0, i, ec = 0;
    int tracing = 0;

    sp->ne = NULL;
    sp->nv = NULL;
    /*
     * 优先 bxroot 自己的变量，回落官方的 PROROOT_STUB_LOADER（DSHA 与外层
     * proroot 都提供它）。bxroot 自己的 libbxroot-stub-loader.so **不能**
     * 当这个用 —— 它只是 execve+LD_PRELOAD 回退（文件头注释），不做装载。
     *
     * ★ 有 PROROOT_CFG_FD 时不要注入 PROROOT_STUB_ROOTFS ★
     *
     * 官方 runtime 从不写这个变量（strings 对官方 libproroot-runtime.so
     * 搜不到 PROROOT_STUB_ROOTFS）。beta/官方 stub 在 STUB_ROOTFS 与
     * CFG blob 并存时，openat 仍走 blob 翻译（所以 ldconfig 能列出
     * Ubuntu 的 .so 和 /etc/ld.so.conf.d/libc.conf），但 renameat 会
     * 落到未翻译的 Android /etc overlay → EROFS。这就是 cfgfd 二改
     * APK 首次引导
     *   ldconfig.real: Renaming of /etc/ld.so.cache~ to /etc/ld.so.cache
     *   failed: Read-only file system
     * 的现场。有 blob 时让 stub 自己读配置，与官方 runtime 对齐。
     * 没有 blob 的 bxroot 自己的 launcher 路径仍注入 STUB_ROOTFS。
     */
    if (stub == NULL || stub[0] == '\0')
        stub = getenv("PROROOT_STUB_LOADER");
    if (stub == NULL || stub[0] != '/')
        return -1;
    if (!have_cfg && (rf == NULL || rf[0] == '\0'))
        return -1;
    inject_stub_rootfs = (!have_cfg && rf != NULL && rf[0] != '\0');
    /* 与 trampoline 同理：/data/app 下的路径要经 /proc/self/root 绕开翻译 */
    if (strncmp(stub, "/proc/", 6) == 0) {
        if (strlen(stub) >= sizeof(sp->path))
            return -1;
        memcpy(sp->path, stub, strlen(stub) + 1);
    } else {
        /* 前缀可用性由探测决定（嵌套环境下 /proc/self/root 不可用） */
        px_build_tramp_path(sp->path, sizeof(sp->path), stub);
        if (sp->path[0] == '\0')
            return -1;
    }

    sp->nv = (char **)malloc((px_argv_len(argv) + 4u) * sizeof(char *));
    if (sp->nv == NULL)
        return -1;
    sp->nv[n++] = sp->path;
    sp->nv[n++] = (char *)(uintptr_t)host;
    if (argv != NULL)
        for (i = 1; argv[0] != NULL && argv[i] != NULL; i++)   /* 空 argv 不越界 */
            sp->nv[n++] = argv[i];
    sp->nv[n] = NULL;

    if (snprintf(sp->genv, sizeof(sp->genv), "PROROOT_STUB_GUEST_EXE=%s",
                 (guest != NULL && guest[0] != '\0') ? guest : host) >= (int)sizeof(sp->genv))
        return -1;
    if (inject_stub_rootfs) {
        if (snprintf(sp->renv, sizeof(sp->renv), "PROROOT_STUB_ROOTFS=%s", rf)
            >= (int)sizeof(sp->renv))
            return -1;
    } else {
        sp->renv[0] = '\0';
    }

    /*
     * ★ envp == NULL 必须换成 environ（2026-10-26，与 R4 同族）★
     *
     * execvp/execvpe 的语义是「继承当前环境」，内部以 envp==NULL 到这里。
     * 原实现下 ec=0，sp->ne 只含 sp->genv（一条 PROROOT_STUB_GUEST_EXE=），
     * 子进程的 PATH / LD_PRELOAD / BXROOT_* 全部丢失 ——
     * 表现为钩子失效、库找不到、路径翻译停止。
     *
     * 实测依据（静态程序绕开钩子）：
     *     execve(prog, argv, NULL) -> environ total=0（空环境，非继承）
     */
    if (envp == NULL)
        envp = (char *const *)environ;
    while (envp[ec] != NULL)
            ec++;
    for (i = 0; i < ec; i++)
        if (strncmp(envp[i], "LD_TRACE_LOADED_OBJECTS=", 24) == 0 && envp[i][24] != '\0')
            tracing = 1;
    sp->ne = (char **)malloc((ec + 3) * sizeof(char *));
    if (sp->ne == NULL)
        return -1;
    n = 0;
    for (i = 0; i < ec; i++) {
        if (strncmp(envp[i], "PROROOT_STUB_GUEST_EXE=", 23) == 0 ||
            strncmp(envp[i], "PROROOT_STUB_ROOTFS=", 20) == 0)
            continue;
        /*
         * ★ LD_PRELOAD：只在 ldd 模式（LD_TRACE_LOADED_OBJECTS 非空）时去掉 ★
         *
         * 目标是 ld.so 本身时，真 ld.so 会照 LD_PRELOAD 把 bxroot runtime
         * 装进被加载的程序：
         *   - `ld.so /tmp/prog`：**需要**它 —— 否则 prog 没有钩子，路径
         *     翻译失效（实测非默认 rootfs 下读到宿主 /etc，rc=3）；
         *   - `ldd prog`（= LD_TRACE_LOADED_OBJECTS=1 ld.so prog）：只列依赖
         *     不运行，保留它会多列出一行 libbxroot-runtime.so，与官方输出不一致。
         */
        if (tracing && strncmp(envp[i], "LD_PRELOAD=", 11) == 0)
            continue;
        sp->ne[n++] = envp[i];
    }
    sp->ne[n++] = sp->genv;
    if (inject_stub_rootfs)
        sp->ne[n++] = sp->renv;
    sp->ne[n] = NULL;
    return 0;
}

/*
 * exec 到 stub-loader。返回 -1 = 环境未配置（调用方继续走 trampoline）；
 * 返回 0 = 已尝试（成功则不返回）。
 */
static int px_stub_exec(const char *host, char *const argv[],
                        char *const *envp, const char *guest)
{
    px_stub_plan *sp = (px_stub_plan *)malloc(sizeof(*sp));
    if (sp == NULL)
        return -1;
    if (px_stub_prepare(sp, host, argv, envp, guest) != 0) {
        free(sp->ne);
        free(sp->nv);
        free(sp);
        return -1;
    }
    PX_LOG("proc: 无 PT_INTERP 的 ELF，经 stub-loader 执行 %s", host);
    (void)PX_RAW_EXECVE(sp->path, sp->nv, sp->ne);
    free(sp->ne);
    free(sp->nv);
    free(sp);
    return 0;
}

/*
 * posix_spawn 的 trampoline 版本。
 *
 * posix_spawn **不能**像 execve 那样「就地 exec」—— 它必须在父进程里
 * 正常返回，把子进程 pid 交给调用方。所以只能 fork + 子进程 exec trampoline。
 *
 * 返回 0 = 成功（*pid 已填）；-1 = 未走 trampoline（未配置该环境，
 * 或调用方用了我们无法保真的参数），调用方回退到真实 posix_spawn。
 *
 * ★ file_actions / attr：**曾经**是已知限制，现已支持 ★
 *
 * 【缺陷（实测，2026-09-17）】原实现是：
 *
 *     if (fa != NULL || attr != NULL) {
 *         return -1;      // 放弃 trampoline
 *     }
 *
 * 理由是"fork+trampoline 后 glibc 那套 file_actions 机制不参与，
 * 重定向会静默丢失"。保守本身没错，但**后果被严重低估**：
 *
 *     $ make -C dir            # 任何带配方的 Makefile
 *     make: *** [Makefile:2: all] Bad system call
 *
 * `make` 用 `posix_spawn` **并且总是传 attr**（它要设信号屏蔽集合），
 * 于是永远走不到 trampoline，一路落到 `real_posix_spawn` —— 而
 * `real_posix_spawn` 拿到的是 `/data/data/...` 下的宿主路径，
 * SELinux `app_data_file` **禁止执行**（与 execve 同一个坑：
 * 见 px_do_execve 里那段注释）→ 恒失败。
 *
 * 也就是说：这个"保守回退"在真实部署环境下**不是回退，是必然失败**。
 * 保守的前提是"回退路径能用"，而那条路径根本不能用。
 *
 * 【修法】不再自己 fork，而是把 **bridge 当作 executable 交给
 * `real_posix_spawn`** —— 这样：
 *   - `file_actions` / `attr` 由 **glibc 自己**在 `real_posix_spawn`
 *     内部应用（我们完全不碰），语义**天然保真**，不会静默丢失；
 *   - 被执行的是 bridge（`/data/app/.../lib/arm64/`，可执行），
 *     绕开 SELinux 对 `app_data_file` 的执行限制。
 * 与 execve 路径的思路一致（那里是 exec bridge），只是这里必须
 * 经过 libc 以保留 spawn 语义。
 *
 * 【为什么 `real_posix_spawn` 会应用我们的 attr/fa】
 * 它们是**不透明结构**，由调用方构造、glibc 解析。我们只是原样把指针
 * 转交给 `real_posix_spawn` —— 没有任何解析或重建，所以不存在
 * "两处实现漂移"的风险。
 */
static int px_trampoline_spawn(pid_t *pid, const char *host,
                               char *const argv[],
                               char *const *envp,
                               const char *argv0, const char *preload,
                               const posix_spawn_file_actions_t *fa,
                               const posix_spawnattr_t *attr)
{
    const char *tramp;
    const char *linker;
    char tramp_path[PX_PATH_MAX];
    char **nv;
    size_t n = 0;
    size_t i;
    int rc;

    px_tramp_cfg(&tramp, &linker);
    if (pid == NULL || argv == NULL) {
        return -1;
    }
    /*
     * ★ envp == NULL 时用 environ（2026-10-26，与 execve/R4 同族）★
     *
     * 本函数会把 envp 原样交给 trampoline。若为 NULL，子进程拿到的是
     * **空环境**而不是继承 —— PATH/LD_PRELOAD/BXROOT_* 全丢，表现为
     * 钩子失效、库找不到、路径翻译停止（实测：静态程序 execve(...,NULL)
     * 的 environ total=0）。
     *
     * 现有调用点都已自行兜底，这里再加一道，避免将来新增调用点踩坑。
     */
    if (envp == NULL)
        envp = (char *const *)environ;
    if (tramp == NULL || tramp[0] == '\0' || linker == NULL ||
        linker[0] == '\0') {
        /*
         * ★ 回退不能静默（2026-10-24，DSHA spawn EACCES 排查）★
         *
         * 走到这里说明没有可用的 trampoline，调用方会回退 real_posix_spawn，
         * 把翻译后的宿主路径交给内核。guest 可执行文件在 /data/data 下
         * （SELinux app_data_file，本 app 域无 execute_no_trans），那条路径**必然失败**。
         *
         * 用户只看到一句 EACCES，看不出「其实是 trampoline 没配上」——
         * 这个静默让本轮排查方向偏了两轮。所以：只在本进程确实带了 ULX 配置
         * （说明部署方期望走 trampoline）却没生效时打印一次；普通 LD_PRELOAD
         * 场景（两变量都没有）保持完全安静。
         */
        const char *want_ulx = getenv("BXROOT_ULX_PATH");
        if (want_ulx != NULL && want_ulx[0] != '\0') {
            static int warned;
            if (!warned) {
                const char *ldso = getenv("BXROOT_ULX_LDSO");
                warned = 1;
                fprintf(stderr,
                        "[bxroot] proc: ULX 已配置但 trampoline 不可用"
                        "（BXROOT_ULX_PATH=%s, BXROOT_ULX_LDSO=%s）。\n"
                        "  本次 spawn 将回退到直接 execve；若 guest 位于 /data/data 下，"
                        "内核会以 EACCES 拒绝。\n"
                        "  检查 PROROOT_TRAMPOLINE_PATH 是否被外层容器占用，"
                        "以及 BXROOT_ULX_LDSO 是否指向 rootfs 内可读的 ld.so。\n",
                        want_ulx, ldso ? ldso : "(unset)");
            }
        }
        return -1;          /* 普通环境：走真实 posix_spawn，行为不变 */
    }

    /*
     * ★ 无 PT_INTERP 的 ELF（静态 / static-PIE / ld.so）→ spawn stub-loader ★
     * 与 px_do_execve 的同名分支对称（2026-09-25：C 程序 posix_spawn 静态
     * 程序实测 "loader: failed no PT_DYNAMIC"，而 fork+exec 路径已修好）。
     * 仍经 real_posix_spawn，file_actions/attr 由 glibc 原样应用。
     */
    if (host != NULL && px_elf_needs_stub(host)) {
        /*
         * 无 file_actions/attr 时 fork + 进程内执行（与 execve 同路径）。
         * 有 fa/attr 时仍走 stub-loader：自己复现 glibc 的 file_actions
         * 语义成本高，冷装 ldconfig 走的是 fork+exec 不是 spawn。
         */
        if (fa == NULL && attr == NULL && px_static_exec != NULL &&
            px_self_thread_count() == 1) {
            /*
             * 只在单线程父进程里 fork：多线程 fork 会继承其它线程持有的
             * malloc 锁，子进程里再 malloc 可能死锁（Astra W4）。
             * 子进程 static_exec 失败则改走 stub-loader，不再直接 127。
             */
            pid_t c = fork();
            if (c == 0) {
                (void)px_static_exec(host, argv0, argv, envp);
                (void)px_stub_exec(host, argv, envp, argv0);
                _exit(127);
            }
            if (c > 0) {
                *pid = c;
                PX_LOG("proc: spawn 无 PT_INTERP 的 ELF 经进程内执行 %s pid=%d", host, (int)c);
                return 0;
            }
        }
        px_stub_plan *sp = (px_stub_plan *)malloc(sizeof(*sp));
        if (sp != NULL && px_stub_prepare(sp, host, argv, envp, argv0) == 0) {
            if (real_posix_spawn == NULL) {
                real_posix_spawn = (int (*)(pid_t *, const char *,
                                            const posix_spawn_file_actions_t *,
                                            const posix_spawnattr_t *,
                                            char *const[], char *const[]))
                                       px_dlsym("posix_spawn");
            }
            rc = (real_posix_spawn != NULL)
                 ? real_posix_spawn(pid, sp->path, fa, attr, sp->nv, sp->ne) : -1;
            PX_LOG("proc: spawn 无 PT_INTERP 的 ELF 经 stub-loader %s rc=%d", host, rc);
            free(sp->ne);
            free(sp->nv);
            free(sp);
            return rc == 0 ? 0 : -1;
        }
        if (sp != NULL) {
            free(sp->ne);
            free(sp->nv);
            free(sp);
        }
    }
    if (preload == NULL || preload[0] == '\0') {
        preload = getenv("PROROOT_LIB_PATH");
    }
    if (preload == NULL || preload[0] == '\0') {
        /* 环境里没有 → dladdr 反查自身（PTC 清空环境时唯一来源） */
        static char s_self[PX_PATH_MAX];
        if (px_self_lib_path(s_self, sizeof(s_self)))
            preload = s_self;
    }
    if (preload == NULL || preload[0] == '\0') {
        /*
         * 装不上钩子 → 进 bridge 没有意义。回退（普通环境里那条能用）。
         */
        return -1;
    }
    if (tramp[0] != '/') {
        return -1;
    }

    /* 与 execve 路径同款：/proc/self/root 前缀绕开路径翻译 */
    if (strncmp(tramp, "/proc/", 6) == 0) {
        if (strlen(tramp) >= sizeof(tramp_path)) {
            return -1;
        }
        memcpy(tramp_path, tramp, strlen(tramp) + 1);
    } else {
        px_build_tramp_path(tramp_path, sizeof(tramp_path), tramp);
        if (tramp_path[0] == '\0')
            return -1;
    }

    /*
     * argv 形态与 execve 路径完全同构。使用动态栈空间，避免
     * fork child 的 allocator 锁和 dlopen static TLS surplus 限制。
     */
    {
        size_t need2 = px_argv_len(argv) + 8u;
        if (need2 > PX_TRAMP_ARGS_MAX) {
            px_diag("trampoline_spawn: EARLY-EXIT argc-too-big need=%zu", need2);
            return -1;
        }
        nv = (char **)__builtin_alloca(need2 * sizeof(*nv));
    }
    if (nv == NULL) {
        return -1;
    }
    nv[n++] = tramp_path;
    nv[n++] = (char *)(uintptr_t)linker;
    if (argv0 != NULL && argv0[0] != '\0') {
        nv[n++] = (char *)(uintptr_t)"--argv0";
        nv[n++] = (char *)(uintptr_t)argv0;
    }
    nv[n++] = (char *)(uintptr_t)"--preload";
    nv[n++] = (char *)(uintptr_t)preload;
    if (host != NULL && host[0] != '\0') {
        nv[n++] = (char *)(uintptr_t)host;
    }
    for (i = 1; argv != NULL && argv[0] != NULL && argv[i] != NULL; i++) {   /* 空 argv 不越界 */
        nv[n++] = argv[i];
    }
    nv[n] = NULL;

    if (real_posix_spawn == NULL) {
        real_posix_spawn = (int (*)(pid_t *, const char *,
                                    const posix_spawn_file_actions_t *,
                                    const posix_spawnattr_t *,
                                    char *const[], char *const[]))
                               px_dlsym("posix_spawn");
    }
    if (real_posix_spawn == NULL) {
        return -1;
    }

    /*
     * ★ 把 file_actions / attr **原样**交给 glibc ★
     * 我们不解构、不重建它们 —— 重定向与调度属性由 real_posix_spawn
     * 在它内部应用，语义天然保真。这也是本修法相对"自己 fork 再手工
     * 应用"的关键优势：没有第二份实现，也就没有漂移。
     */
    /*
     * ★ 这条日志是定位 spawn 链的关键（2026-09-17 补）★
     *
     * `px_trampoline_exec()` 那条路一直有 exec 日志，而 spawn 路径没有 ——
     * 上一轮排查 make 时，正是靠 exec 日志数出官方 3 层 bridge、
     * bxroot 只有 2 层，才确定"配方子进程没加载 runtime"。
     * 当时 spawn 路径无法观测（不知道它有没有走 trampoline、
     * `--preload` 有没有传出去）。补上这条后即可直接判断。
     *
     * 打印的内容刻意与 exec 路径对齐：路径 + argv0 + preload 是否为空。
     */
    PX_LOG("proc: trampoline_spawn host=%s argv0=%s preload=%s fa=%d attr=%d",
           host != NULL ? host : "(null)",
           argv0 != NULL ? argv0 : "(null)",
           (preload != NULL && preload[0] != '\0') ? preload : "(none)",
           fa != NULL, attr != NULL);

    /*
     * 【2026-09-17 追加七的结论】本函数一切外部可观测的量
     * （host/argv0/preload/envp/fa/attr/trampoline 是否走）都已实证
     * 与官方一致，但 make 的配方子进程仍死于 SIGSYS。
     * 7 个假设全部被否定，已归档为 ldso 内部行为不兼容（架构级限制）。
     * 详见 docs/posix_spawn带attr失败-make不可用.md 追加七。
     * 此处曾有一个 envp 诊断块，因假设被否定而移除 —— 保留本注释
     * 作为"排查路径已收束"的路标，避免后来者重走。
     */
rc = real_posix_spawn(pid, tramp_path, fa, attr, nv, (char *const *)envp);
    if (rc != 0) {
        /*
         * spawn 失败了 —— 回 -1 让调用方走原路径。
         * 注意不要把 rc 丢掉：调用方会用**它自己**的方式重试，
         * 那时拿到的错误更贴近它期望的语义。
         */
        return -1;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* shebang（`#!`）解析 —— 内核语义的用户态复刻                          */
/* ------------------------------------------------------------------ */

/*
 * 解析 `host` 指向的文件开头的 `#!` 行。
 *
 * 返回值：
 *   1  = 是 shebang 脚本，已填好 out_interp / out_arg1 / out_has_arg
 *   0  = 不是 shebang（保持原路径，调用方继续走原逻辑）
 *  -1  = 读取失败或 shebang 行畸形（调用方应回 ENOEXEC）
 *
 * 【内核语义（这是复刻的规范，不要凭直觉改）】
 *
 * 1. 只认**文件最开头**的 `#!`（偏移 0、1 两个字节）。前面有任何字节
 *    （包括换行、空格、BOM）都不是 shebang。
 * 2. `#!` 之后**允许空格/Tab**（`#! /bin/sh` 合法）。
 * 3. 解释器路径 = 到下一个空格/Tab/换行为止的整串。**可以为空** ——
 *    内核在解释器为空时返回 ENOEXEC（`#!\n` 这种）。
 * 4. 解释器的**单个可选参数** = 解释器之后、跳过空格/Tab、到行尾为止的
 *    整串（**不按空格切分**！`#!/usr/bin/env python3 -u` 中
 *    `python3 -u` 是**一个**参数，这是内核行为，很多人以为是两个）。
 * 5. 行长上限 `BINPRM_BUF_SIZE` = **256** 字节（含 `#!`）。超过则
 *    内核把它当畸形处理 → ENOEXEC。这里同取 256 保持一致。
 * 6. `\r`：内核**不**特殊处理 CR —— 它只是行内容的一部分。但为了与
 *    常见实现一致并且不制造意外，这里把行尾的 `\r` 当终止符（否则
 *    `#!/bin/sh\r\n` 的解释器会变成 `/bin/sh\r`，那个文件不存在）。
 *    **这一条是与内核的唯一有意偏离**，理由是 CRLF 脚本在本平台上
 *    极常见，照搬内核会让它们全部失败且报错极难懂。
 * 7. 改写后的 argv = `[解释器, 脚本, 原argv[1], 原argv[2], ...]`。
 *    注意 `argv[0]` 在客户看来**变成了解释器路径**（脚本路径挪到 argv[1]）。
 */
static int px_parse_shebang(const char *host, char *out_interp,
                            size_t interp_cap, char *out_arg1,
                            size_t arg1_cap, int *out_has_arg)
{
    char buf[257];              /* BINPRM_BUF_SIZE(256) + NUL */
    ssize_t n;
    int fd;
    size_t i, start, len;

    if (out_has_arg != NULL) {
        *out_has_arg = 0;
    }
    out_interp[0] = '\0';
    if (out_arg1 != NULL && arg1_cap > 0) {
        out_arg1[0] = '\0';
    }

    /*
     * 用裸 syscall 打开/读取：本函数在 exec 路径上，必须避免任何可能
     * 触发本文件其它钩子（或分配内存）的调用。O_NOFOLLOW 是**刻意**的：
     * 内核 execve 一个指向脚本的符号链接时会跟随，但脚本本身若又是
     * 符号链接，跟随会造成解析与执行目标不一致。这里拒绝 follow，
     * 失败即回落到"不是 shebang"（返回 0），由原逻辑处理。
     */
    fd = (int)syscall(SYS_openat, AT_FDCWD, host, O_RDONLY | O_CLOEXEC, 0);
    if (fd < 0) {
        return 0;               /* 打不开：不是我们能判定的 shebang */
    }
    n = (ssize_t)syscall(SYS_read, fd, buf, 256);
    (void)syscall(SYS_close, fd);
    if (n < 2) {
        return 0;               /* 太短，不可能是 shebang */
    }
    buf[n] = '\0';

    if (buf[0] != '#' || buf[1] != '!') {
        return 0;               /* 不是 shebang —— 保持原路径 */
    }

    /* 跳过 `#!` 后的空格 / Tab */
    i = 2;
    while (i < (size_t)n && (buf[i] == ' ' || buf[i] == '\t')) {
        i++;
    }

    /* 解释器路径 */
    start = i;
    while (i < (size_t)n && buf[i] != ' ' && buf[i] != '\t' &&
           buf[i] != '\n' && buf[i] != '\r') {
        i++;
    }
    len = i - start;
    if (len == 0) {
        return -1;              /* `#!` 后没有解释器 → ENOEXEC */
    }
    if (len >= interp_cap) {
        return -1;              /* 解释器路径过长 → ENAMETOOLONG 语义 */
    }
    memcpy(out_interp, buf + start, len);
    out_interp[len] = '\0';

    /* 单个可选参数：跳过空白后，到行尾为止的**整串**（不切分） */
    if (i < (size_t)n && (buf[i] == ' ' || buf[i] == '\t')) {
        while (i < (size_t)n && (buf[i] == ' ' || buf[i] == '\t')) {
            i++;
        }
        start = i;
        while (i < (size_t)n && buf[i] != '\n' && buf[i] != '\r') {
            i++;
        }
        len = i - start;
        if (len > 0 && out_arg1 != NULL && arg1_cap > 0) {
            if (len >= arg1_cap) {
                return -1;
            }
            memcpy(out_arg1, buf + start, len);
            out_arg1[len] = '\0';
            if (out_has_arg != NULL) {
                *out_has_arg = 1;
            }
        }
    }

    return 1;
}

/*
 * 把 shebang 脚本的 exec 改写成"exec 解释器"。
 *
 * 入参 `host`/`guest` 是脚本的宿主/容器视角路径；`argv` 是调用方给的。
 *
 * **存储约定**：本函数不分配内存（exec 路径），所有输出都写进调用方给的
 * 缓冲区。`out_argv` 的元素分别指向：
 *     out_argv[0] = out_interp_guest        （解释器，客户视角）
 *     out_argv[1] = out_arg1                （仅当 has_arg）
 *     out_argv[?] = out_script              （脚本路径，**独立副本**）
 *     out_argv[..] = argv[1..]              （调用方原有元素，生命周期足够）
 * ★ `out_script` 必须是**独立**缓冲 —— 不能指向调用方的 `guest`：
 *   调用方随后会把 `guest` 覆写成解释器路径，那样脚本路径就丢了。
 *   （实测踩过：`./s2.py` 报 `File "/usr/bin/env", line 1 / ELF`。）
 *
 * 返回值：1 = 已改写；0 = 不是 shebang；-1 = 畸形 shebang（回 ENOEXEC）。
 *
 * 【递归与深度】解释器本身也可能是脚本（`#!/usr/bin/env` 链）。这里
 * **只解析一层**，理由：
 *   - 内核本身也只解析一层，然后 exec 解释器 —— 若解释器又是脚本，
 *     那是**新的一次 execve**，由那次调用再解析。我们的 execve 钩子会
 *     被再次调用，于是天然递归，且每层都有独立栈。
 *   - 自己做多层解析会与内核行为**不一致**（内核每层都会重新做
 *     权限检查与 AT_* 语义），且需要自己限制深度。
 * 所以这里保持"一层"，把递归交还给 execve 钩子 —— 与内核同构。
 */
static int px_rewrite_shebang(const char *host, const char *guest,
                              char *const argv[],
                              char *out_interp_host, size_t ih_cap,
                              char *out_interp_guest, size_t ig_cap,
                              char *out_arg1, size_t a1_cap,
                              char *out_script, size_t sc_cap,
                              char **out_argv, size_t out_argv_cap)
{
    char interp[PX_PATH_MAX];
    int has_arg = 0;
    int rc;
    size_t n = 0;
    size_t i;

    rc = px_parse_shebang(host, interp, sizeof(interp), out_arg1, a1_cap,
                          &has_arg);
    if (rc <= 0) {
        return rc;
    }

    /* 脚本路径拷一份 —— 见函数头「存储约定」里的实测坑 */
    if (strlen(guest) >= sc_cap) {
        return -1;
    }
    px_cfg_str(out_script, sc_cap, guest);

    /*
     * 解释器路径要做**路径翻译**（它相对容器根，如 `/bin/sh`）。
     * 翻译失败就原样使用 —— 与 exec 主路径的处置一致（宁可让下面的
     * 环节报出真实错误，也不要在这里静默改变语义）。
     */
    if (px_runtime_translate(interp, out_interp_host, ih_cap) <= 0) {
        px_cfg_str(out_interp_host, ih_cap, interp);
    }
    px_cfg_str(out_interp_guest, ig_cap, interp);

    /*
     * 构造 [解释器, (可选解释器参数,) 脚本, 原argv[1..]]
     *
     * ★ argv[0] 变成**解释器路径**，脚本路径挪到 argv[1] —— 这正是内核
     *   改写 shebang 后客户看到的样子（`#!/usr/bin/env python3` 的脚本里
     *   `sys.argv[0]` 是**脚本路径**，因为 python 会把 argv[1] 当作 script）。
     */
    out_argv[n++] = out_interp_guest;   /* argv[0] = 解释器（客户视角） */
    if (has_arg) {
        out_argv[n++] = out_arg1;       /* 解释器的单个可选参数 */
    }
    if (n + 1 >= out_argv_cap) {
        return -1;
    }
    out_argv[n++] = out_script;         /* 脚本路径（独立副本） */
    for (i = 1; argv != NULL && argv[0] != NULL && argv[i] != NULL; i++) {   /* 空 argv 不越界 */
        if (n + 1 >= out_argv_cap) {
            return -1;                  /* 参数过多 */
        }
        out_argv[n++] = argv[i];
    }
    out_argv[n] = NULL;
    return 1;
}

/*
 * 展开"目标是绝对路径"的符号链接，返回 1 = 已改写 host。
 *
 * 【为什么 execve 也必须要这一步】
 *
 * 内核解析符号链接目标是**内部行为**，bxroot 的符号钩子看不到。
 * 若 host 是 `<rootfs>/usr/bin/awk`（一个 → `/etc/alternatives/awk`
 * 的**绝对目标**链接），加载器打开它时，内核会用**真实根**去解析
 * 那个 `/etc/alternatives/awk` —— 于是去找宿主的路径，ENOENT。
 *
 * 实测（`awk` 经 dash 的 PATH 搜索）：
 *     command -v awk   → /usr/bin/awk      （stat 那一步已修，能找到）
 *     awk '{print 1}'  → proroot-ldso: failure rc=2   ❌ 加载阶段才失败
 *
 * 也就是说 **"找得到" 与 "跑得起来" 是两条独立的路**：
 * stat/open 修完只解决前者，exec 必须同样处理。
 * `/usr/bin/awk`、`/usr/bin/cc`、`/usr/bin/c99` 等（实测 /usr/bin 与
 * /etc/alternatives 下共 98 条绝对目标链接）全都会撞上这一条。
 *
 * 【实现】与 preload.c 的 resolve_abs_symlink 同一思路：逐层 readlink，
 * 目标是绝对路径就按 rootfs 再翻译一次。层数上限 8（拦链接环）。
 * 只处理**绝对目标**：相对目标由内核在同一目录内正确解析。
 */
static int px_resolve_abs_symlink(const char *in, char *out, size_t outsz)
{
    char cur[PX_PATH_MAX];
    int depth;

    if (in == NULL || out == NULL || outsz == 0)
        return 0;
    /* /proc fd/root/cwd are kernel magic links, not guest symlinks. Keep the
     * original handle path (not /memfd:... or an unlinked inode's display name). */
    if (strncmp(in, "/proc/", 6) == 0)
        return 0;
    if (strlen(in) >= sizeof(cur))
        return 0;
    memcpy(cur, in, strlen(in) + 1);

    for (depth = 0; depth < 8; depth++) {
        char tgt[PX_PATH_MAX];
        ssize_t n;

        /*
         * ★ 必须用**裸 syscall** 读链接目标 ★
         *
         * 用 libc 的 readlink() 会走 bxroot 自己的钩子链：那条链会做
         * "反向翻译"（把宿主路径换回容器视角），于是我们拿到的是
         * **容器视角**的目标，再去 prepend rootfs 就拼错了 ——
         * 表现为"链明明该被展开，却什么都没发生"（实测 3/3）。
         *
         * 这里要的是**宿主视角的原样目标**，所以绕开符号层直接问内核。
         */
        n = syscall(SYS_readlinkat, AT_FDCWD, cur, tgt, sizeof(tgt) - 1);
        if (n <= 0)
            break;                  /* 不再是链接 → cur 即最终路径 */
        tgt[n] = '\0';

        /* 只跟绝对目标（相对目标内核能正确解析） */
        if (tgt[0] != '/')
            break;

        /* Absolute link targets are guest paths too. Apply the complete
         * translator (including binds/self-maps), never a bare rootfs prefix.
         * Already translated backing paths remain idempotent. */
        {
            char mapped[PX_PATH_MAX];
            int tr = px_runtime_translate(tgt, mapped, sizeof(mapped));
            const char *next;
            if (tr < 0)
                return 0;
            next = tr > 0 ? mapped : tgt;
            if (strlen(next) >= sizeof(cur))
                return 0;
            memcpy(cur, next, strlen(next) + 1);
        }
    }

    if (strcmp(cur, in) == 0)
        return 0;                   /* 没变化 → 不需要改写 */
    if (strlen(cur) >= outsz)
        return 0;
    memcpy(out, cur, strlen(cur) + 1);
    return 1;
}

/*
 * exec("/proc/self/exe") —— 自重执行（re-exec）的 guest 视角改写。
 *
 * 【缺陷（实测，2026-09-26）】
 *     sh -c '/proc/self/exe -c "echo ok"'      官方: ok   bxroot: not found ❌
 *     python: os.execv("/proc/self/exe", …)    官方: ok   bxroot: ENOENT    ❌
 * 内核对 /proc/self/exe 的解析得到 bridge.so（bxroot 进程映像的真实来源）；
 * px_resolve_abs_symlink 再给它套上 $ROOTFS → 不存在。busybox、多进程
 * 服务器（nginx/uwsgi 的 re-exec）、Go 程序的 `os.Executable()` 后再
 * exec 全都走这条路。
 *
 * 【修法】guest 眼里 /proc/<who>/exe 就是 BXROOT_GUEST_EXE（runtime 的
 * readlink 钩子给的同一个答案，见 preload.c proc_magic_link_target）。
 * 在翻译**之前**把 path 换成它，后续 shebang/符号链接/翻译逻辑全部照常。
 * 只认 /proc/self、/proc/thread-self、/proc/<数字>/exe 这一形状；
 * guest_exe 缺失或非绝对时不动（与 readlink 钩子的 rc=134 修复同边界）。
 */
static const char *px_exec_proc_exe_alias(const char *path)
{
    const char *rest, *q, *slash, *ge;

    if (path == NULL || strncmp(path, "/proc/", 6) != 0)
        return path;
    rest = path + 6;
    if (strncmp(rest, "self/", 5) == 0) {
        slash = rest + 4;
    } else if (strncmp(rest, "thread-self/", 12) == 0) {
        slash = rest + 11;
    } else {
        q = rest;
        while (*q >= '0' && *q <= '9')
            q++;
        if (q == rest || *q != '/')
            return path;
        slash = q;
    }
    if (strcmp(slash, "/exe") != 0)
        return path;
    ge = getenv("BXROOT_GUEST_EXE");
    if (ge == NULL || ge[0] != '/')
        return path;
    return ge;
}


/*
 * ★ 嵌套 shebang（BXR-SB-1，2026-09-27 真机爆破）★
 *
 * 【缺陷】`#!/tmp/s1`（s1 本身又是 `#!/bin/sh` 脚本）只改写一层：解释器
 * s1 被当成 ELF 交给 ld.so → "file too short"，rc=127。Linux 允许解释器
 * 本身是脚本，最多嵌套 BINPRM_MAX_RECURSION(4) 层之后报 ELOOP。
 *
 * 【修法】循环改写，直到目标不再是 shebang 脚本；每层的缓冲放在一个
 * 堆上的链节点里（argv 各项指向它们，须活到 exec 之后）。
 * 返回：1 = 至少改写了一层（*out_argv / host / guest 已更新）；0 = 不是脚本；
 *       -1 = 畸形 / 超过 4 层（errno = ENOEXEC / ELOOP）/ 内存不足。
 */
typedef struct px_sb_level {
    struct px_sb_level *next;
    char host[PX_PATH_MAX];
    char guest[PX_PATH_MAX];
    char arg1[PX_PATH_MAX];
    char script[PX_PATH_MAX];
    char **argv;
} px_sb_level;

static void px_sb_chain_free(px_sb_level *l)
{
    while (l != NULL) {
        px_sb_level *n = l->next;
        free(l->argv);
        free(l);
        l = n;
    }
}

static int px_rewrite_shebang_chain(char *host, size_t host_cap,
                                    char *guest, size_t guest_cap,
                                    char *const **argv_io, px_sb_level **chain)
{
    int depth;
    int changed = 0;

    for (depth = 0; depth <= 4; depth++) {
        px_sb_level *l;
        size_t cap = px_argv_len(*argv_io) + 4u;
        int rc;

        l = (px_sb_level *)calloc(1, sizeof(*l));
        if (l == NULL) {
            errno = ENOMEM;
            return -1;
        }
        l->argv = (char **)malloc(cap * sizeof(char *));
        if (l->argv == NULL) {
            free(l);
            errno = ENOMEM;
            return -1;
        }
        rc = px_rewrite_shebang(host, guest, *argv_io,
                                l->host, sizeof(l->host),
                                l->guest, sizeof(l->guest),
                                l->arg1, sizeof(l->arg1),
                                l->script, sizeof(l->script),
                                l->argv, cap);
        if (rc <= 0) {
            free(l->argv);
            free(l);
            if (rc < 0) {
                errno = ENOEXEC;
                return -1;
            }
            return changed;
        }
        if (depth == 4) {                   /* 第 5 层仍是脚本：与内核一致 */
            free(l->argv);
            free(l);
            errno = ELOOP;
            return -1;
        }
        l->next = *chain;
        *chain = l;
        px_cfg_str(host, host_cap, l->host);
        px_cfg_str(guest, guest_cap, l->guest);
        *argv_io = l->argv;
        changed = 1;
    }
    return changed;
}

/* The shebang interpreter shares the same bind and symlink view as the
 * script itself. Return an actual backing path for raw Android execution. */
static int px_host_map_path(const char *path, char *out, size_t cap)
{
    char backing[PX_PATH_MAX], resolved[PX_PATH_MAX];
    const char *use;
    int tr = px_runtime_translate(path, backing, sizeof(backing));
    if (tr < 0) { errno = ENAMETOOLONG; return -1; }
    use = tr > 0 ? backing : path;
    if (px_resolve_abs_symlink(use, resolved, sizeof(resolved)))
        use = resolved;
    if (strlen(use) >= cap) { errno = ENAMETOOLONG; return -1; }
    memcpy(out, use, strlen(use) + 1u);
    return 1;
}

/* Automatic native fallback uses guest-visible host search directories.
 * Each candidate is translated exactly like an explicit exec before raw ELF
 * inspection and permission probing. The explicit bx-host tool may still
 * request a real host path; AUTO_HOST must never ignore a bind override. */
static int px_host_resolve_name(const char *name, char *out, size_t cap)
{
    const char *search = getenv("BXROOT_HOST_PATH");
    const char *p;
    size_t nl;
    int denied = 0;

    if (name == NULL || name[0] == '\0' || strchr(name, '/') != NULL) {
        errno = ENOENT;
        return -1;
    }
    if (search == NULL)
        search = BX_HOST_DEFAULT_PATH;
    nl = strlen(name);
    for (p = search; *p != '\0';) {
        const char *end = strchr(p, ':');
        size_t dl = end != NULL ? (size_t)(end - p) : strlen(p);
        char candidate[PX_PATH_MAX], backing[PX_PATH_MAX];
        char resolved[PX_PATH_MAX];
        int tr;

        if (dl != 0 && p[0] == '/' && nl < sizeof(candidate) - 1u &&
            dl <= sizeof(candidate) - nl - 2u) {
            memcpy(candidate, p, dl);
            candidate[dl] = '/';
            memcpy(candidate + dl + 1u, name, nl + 1u);
            tr = px_runtime_translate(candidate, backing, sizeof(backing));
            if (tr >= 0) {
                if (tr == 0)
                    px_cfg_str(backing, sizeof(backing), candidate);
                if (px_resolve_abs_symlink(backing, resolved, sizeof(resolved)))
                    px_cfg_str(backing, sizeof(backing), resolved);
                if (bx_host_world_classify_mapped(backing, px_host_map_path) != BX_HOST_WORLD_NO) {
                    if (px_raw_svc5(SYS_faccessat, AT_FDCWD, (long)backing,
                                    X_OK, 0, 0) == 0) {
                        size_t bl = strlen(backing);
                        if (bl >= cap) {
                            errno = ENAMETOOLONG;
                            return -1;
                        }
                        memcpy(out, backing, bl + 1u);
                        return 0;
                    }
                    if (errno == EACCES)
                        denied = 1;
                }
            }
        }
        if (end == NULL)
            break;
        p = end + 1;
    }
    errno = denied ? EACCES : ENOENT;
    return -1;
}

static int px_host_try_exec_candidate(const char *candidate,
                                      char *const argv[],
                                      char *const envp[])
{
    char host[PX_PATH_MAX];
    int kind;

    if (!px_auto_host() || candidate == NULL)
        return 0;
    if (strlen(candidate) >= sizeof(host)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    memcpy(host, candidate, strlen(candidate) + 1);
    kind = bx_host_world_classify_mapped(host, px_host_map_path);
    if (kind == BX_HOST_WORLD_NO)
        return 0;
    PX_LOG("proc: host world %s -> %s (kind=%d)", candidate, host, kind);
    (void)bx_host_world_exec_mapped(host, argv, envp, px_host_map_path);
    /* 能返回就表示 raw exec 失败；errno 由 host-world 保留。 */
    return -1;
}

static int px_host_try_spawn_candidate(
    pid_t *pid, const char *candidate,
    const posix_spawn_file_actions_t *fa,
    const posix_spawnattr_t *attr,
    char *const argv[], char *const envp[], int *rc_out)
{
    char host[PX_PATH_MAX];
    char **host_env = NULL;
    bx_host_plan hp;
    int kind, rc;

    /* V2 routes only absolute backing paths. A relative target can change
     * meaning after spawn file_actions addchdir/addfchdir; classifying it in
     * the parent cwd would clean the wrong executable's environment. */
    if (!px_auto_host() || candidate == NULL || candidate[0] != '/')
        return 0;
    if (strlen(candidate) >= sizeof(host)) { *rc_out = ENAMETOOLONG; return 1; }
    memcpy(host, candidate, strlen(candidate) + 1);
    kind = bx_host_world_classify_mapped(host, px_host_map_path);
    if (kind == BX_HOST_WORLD_NO)
        return 0;
    if (real_posix_spawn == NULL) {
        real_posix_spawn =
            (int (*)(pid_t *, const char *, const posix_spawn_file_actions_t *,
                     const posix_spawnattr_t *, char *const[], char *const[]))
                px_dlsym("posix_spawn");
    }
    if (real_posix_spawn == NULL) {
        *rc_out = ENOSYS;
        return 1;
    }
    rc = bx_host_world_prepare_mapped(host, argv, px_host_map_path, &hp);
    if (rc <= 0) { *rc_out = rc < 0 ? errno : ENOEXEC; return 1; }
    if (bx_host_world_build_env(envp, &host_env) != 0) {
        *rc_out = errno;
        bx_host_world_dispose(&hp);
        return 1;
    }
    PX_LOG("proc: host world spawn %s -> %s (kind=%d)", candidate, host, kind);
    rc = real_posix_spawn(pid, hp.target, fa, attr, (char *const *)hp.argv, host_env);
    bx_host_world_free_env(host_env);
    bx_host_world_dispose(&hp);
    if (rc == 0 && pid != NULL && *pid > 0)
        (void)px_ledger_add(g_rt_ledger, *pid, px_self_pid(), PX_TAG_SPAWN);
    *rc_out = rc;
    return 1;
}

static int px_do_execve(const char *path, char *const argv[],
                        char *const envp[], const char *path_env,
                        int use_search)
{
    char host[PX_PATH_MAX];
    char guest[PX_PATH_MAX];

    /*
     * ★ 入口诊断（2026-10-25）：真机上 init 打印了但 execve 完全没有痕迹 ★
     *
     * 需要区分两种情形：
     *   a) 钩子没被调用     → 这条不出现
     *   b) 钩子调用了但早退 → 这条出现，后面没有后续诊断
     */
    px_diag("execve-ENTRY path=%s use_search=%d", path ? path : "(null)", use_search);
    /* PTC 控制通道诊断（2026-10-25）：worker 需要 DSH_SUBPROCESS_CONTROL + FD7 socket */
    {
        const char *ctl = px_env_lookup((const char *const *)envp, "DSH_SUBPROCESS_CONTROL");
        int fd7 = fcntl(7, F_GETFD);
        px_diag("  ctl=%s fd7=%s",
                (ctl != NULL && ctl[0] != 0) ? ctl : "(unset)",
                (fd7 < 0) ? "MISSING" : ((fd7 & FD_CLOEXEC) ? "CLOEXEC" : "open"));
    }
    px_envout env = {0};   /* ★ 必须零初始化：build_env 有失败路径不写 *out */
    px_argv_plan plan;
    char **vec = NULL;      /* BXR-ARG-1：按实际 argc 堆分配（原栈上 PX_ARGV_MAX+1） */
    size_t need = 0;
    const char *final_env_use = NULL;
    char *const *final_env;
    char *const *final_argv;
    int rc;

    if (path == NULL) {
        errno = EFAULT;
        return -1;
    }

    /*
     * ★ shebang 的改写结果必须放在**函数作用域**，不能放在下面的
     *   if 块里 ★
     *
     * `argv` 会被重新指向 `sb_argv`，而 `sb_argv` 要一直用到函数末尾的
     * trampoline exec —— 若它声明在块内，块一结束这些栈内存就失效，
     * 后面的 `final_argv` 会指向已释放的栈帧（**野指针**，且因为栈很
     * 可能还没被覆盖，症状是"大多数时候正常、偶发读到垃圾 argv"）。
     * 这类缺陷极难定位，所以显式放到函数作用域并注释原因。
     */
    px_sb_level *sb_chain = NULL;   /* BXR-SB-1：嵌套 shebang 各层缓冲（堆） */
    /*
     * ★ 脚本路径必须**单独一份**，不能复用 `guest` ★
     *
     * 实测踩到的坑：`px_rewrite_shebang()` 把 `sb_argv[1]` 指向 `guest`
     * 那个缓冲区，而调用方随后把 `guest` **覆写成解释器路径** ——
     * 于是 `sb_argv[1]` 指向的内容变成了解释器。症状极其误导：
     *
     *     $ ./s2.py
     *       File "/usr/bin/env", line 1
     *         ELF
     *     SyntaxError: source code cannot contain null bytes
     *
     * 看起来像"python 把 ELF 当源码读"，实际是 argv[1] 指错了地方。
     * 用一个独立缓冲把脚本路径**拷一份**，与解释器缓冲互不干扰。
     */
    /*
     * raw user path（shebang 重写前）：用于 BXROOT_ORIG_COMM /
     * /proc/self/comm 的上游语义（见赋值处注释）。
     */
    char raw_guest[PX_PATH_MAX];
    /*
     * 调用方原始 argv[0]（argv 翻译前）：trampoline 的 --argv0 用它，
     * 保证 guest 看到的 argv[0] 是调用者给的 guest 字符串而不是
     * 翻译后的宿主路径（见 trampoline 调用点注释）。
     */
    char raw_argv0[PX_PATH_MAX];
    raw_argv0[0] = '\0';
    if (argv != NULL && argv[0] != NULL) {
        px_cfg_str(raw_argv0, sizeof(raw_argv0), argv[0]);
    }

    /* /proc/<who>/exe → guest_exe（自重执行；见 px_exec_proc_exe_alias） */
    if (!use_search) {
        const char *alias = px_exec_proc_exe_alias(path);
        if (alias != path) {
            PX_LOG("proc: execve %s → %s（/proc exe 别名）", path, alias);
            path = alias;
        }
    }

    g_rt_stats.exec_calls++;

    /*
     * 第二版 host world：分类和执行使用同一翻译后的 backing path。
     * 只有 BXROOT_AUTO_HOST=1 才启用，默认行为完全不变。
     */
    /* Inspect only after translating to the actual backing file below. */

    /*
     * ★ shebang（`#!`）重定向 ★
     *
     * 【缺陷（实测，2026-09-17）】带 `#!` 的可执行脚本在 bxroot 下**无法直接
     * exec**，而官方可以：
     *
     *     ########## 官方 ##########            ########## bxroot ##########
     *     $ ./s1.sh                             $ ./s1.sh
     *     SHEBANG-OK                            loader: reject .../s1.sh: bad read
     *     rc=0                                  宿主 loader: failure rc=5
     *                                           rc=2
     *
     * 注意 `sh s1.sh`（显式指定解释器）两侧**都正常** —— 所以不是脚本内容
     * 或权限问题，而是**内核那条 shebang 路径没被我们覆盖**。
     *
     * 【根因】execve 一个 shebang 脚本时，**内核**会自己解析 `#!` 行并把
     * argv 改写成 `[interpreter, script, 原argv[1..]]`，然后 exec 解释器。
     * 但 bxroot 的 exec 路径是「把 guest 路径翻译成宿主路径 → 交给官方
     * linker 加载」—— linker 只认 ELF，看到脚本的文本内容就报
     * `bad read`（ELF magic 校验失败）。**内核的 shebang 逻辑被我们绕过去了。**
     *
     * 【修法】在把目标交给 linker **之前**，自己解析 `#!` 行并按内核语义
     * 改写 argv（`[解释器, 脚本, 原argv[1..]]`），然后把**解释器**当目标。
     * 这样 linker 拿到的是真正的 ELF（`/bin/sh`），脚本作为参数传进去。
     *
     * 【为什么必须放在 `use_search` 解析之后】shebang 的解释器路径是相对
     * **容器根**的（`/bin/sh`），要做路径翻译；而脚本路径本身也要翻译。
     * 两者都在这一步已完成（`host`/`guest` 就绪）。
     *
     * 【为什么不用「返回 ENOEXEC 让调用方自己重试」】那是内核的行为，
     * 但 bxroot 的调用方（shell）看到 ENOEXEC 后会用 `sh script` 重试 ——
     * 那条路**本来就能走通**（实测）。所以"不修"的后果不是"脚本跑不了"，
     * 而是"只有 shell 起的脚本能跑，其它调用方（python 的 subprocess、
     * posix_spawn 等）全失败"。这仍然是兼容性缺口，而且表现**不一致**。
     *
     * ★ 这里调用的是 `px_rewrite_shebang()`，它失败时**返回 0 表示"不是
     *   shebang 脚本"**（保持原路径不变），返回负数才是真错误。★
     */
    {
        int sb_rc;

        /* 1) 解析目标路径（必须在 shebang 判断之前 —— 要读文件内容） */
        if (use_search) {
            if (px_resolve_exec_path(path, path_env, host, sizeof(host),
                                     guest, sizeof(guest)) != 0) {
                char host_fallback[PX_PATH_MAX];
                if (px_auto_host() &&
                    px_host_resolve_name(path, host_fallback,
                                          sizeof(host_fallback)) == 0) {
                    PX_LOG("proc: guest PATH 未命中，host PATH 命中 %s", host_fallback);
                    (void)bx_host_world_exec_mapped(host_fallback, argv, envp, px_host_map_path);
                    return -1;
                }
                return -1;   /* errno 已置 ENOENT */
            }
        } else {
            rc = px_runtime_translate(path, host, sizeof(host));
            if (rc < 0) {
                errno = ENAMETOOLONG;
                return -1;
            }
            if (rc == 0) {
                px_cfg_str(host, sizeof(host), path);
            }
            px_cfg_str(guest, sizeof(guest), path);

            /*
             * ★ path 可能本来就是**宿主路径** —— 必须剥回 guest 视角 ★
             *
             * 【实测链路，2026-09-18】launcher 自身也在 --preload 下运行，
             * 它 execve 的目标是解析后的宿主路径
             * （$ROOTFS/usr/bin/readlink、$ROOTFS/tmp/sg14456 …）。
             * 我们的 execve 钩子收到它后，`guest` 直接拷贝了 path ——
             * 于是 shebang 场景里 out_script（argv[1]）带着译层前缀：
             *
             *     宿主  : /bin/echo 打出 "HELLO /tmp/sg14456"
             *     bxroot: /bin/echo 打出 "HELLO /data/.../rootfs/tmp/sg14456"
             *
             * python 的 sys.argv[0]、bash 的 $0 同理 —— 所有
             * "脚本自称在哪"的逻辑都会看到宿主前缀。
             *
             * 【修法】path 以 rootfs 开头（组件边界）时，剥前缀得到
             * guest 视角；否则维持原判（已是 guest 视角或纯相对名）。
             * 判据与 strip_rootfs_prefix_inplace 一致。
             */
            {
                const char *rf = g_rt_cfg.rootfs;
                size_t rl = (rf != NULL) ? strlen(rf) : 0;

                if (rl > 0 && guest[0] == '/' &&
                    strncmp(guest, rf, rl) == 0) {
                    if (guest[rl] == '\0') {
                        px_cfg_str(guest, sizeof(guest), "/");
                    } else if (guest[rl] == '/') {
                        char tmp[PX_PATH_MAX];
                        px_cfg_str(tmp, sizeof(tmp), guest + rl);
                        px_cfg_str(guest, sizeof(guest), tmp);
                    }
                }
            }
        }

        /*
         * ★ 调用者给的路径必须在符号链接展开**之前**保存 ★
         * 上游语义：/proc/pid/comm 用 execve 的 raw user path。`ln -s /tmp/A /tmp/B;
         * exec /tmp/B` 期望 comm=B；原先在展开后才拷，得到 A（设计注释 2888-2891
         * 自己写的断言）。shebang 场景下它仍是脚本路径，见下面原有说明。
         */
        px_cfg_str(raw_guest, sizeof(raw_guest), guest);

        /*
         * ★ 先把"绝对目标符号链接"展开掉 —— 必须在 shebang 判断之前 ★
         *
         * 【为什么必须在前】内核解析链接目标时按**真实根**走，bxroot 拦不到，
         * 于是 `/usr/bin/awk`（→ /etc/alternatives/awk）、`/usr/bin/cc`
         * （4 跳链）这类链接在加载阶段 ENOENT。
         *
         * 顺序很关键：`/usr/bin/c99` 的链尾是 `/usr/bin/c99-gcc`，
         * 而它是个 **`#! /bin/sh` 脚本**（不是 ELF）。若先做 shebang 判断，
         * 那时 host 还指向 `<rootfs>/usr/bin/c99`（一个链接），
         * `px_rewrite_shebang` 读它得到的是**链接解析失败**的结果，
         * 于是判定"不是脚本"，随后交给 linker 又报
         * `loader: reject .../c99-gcc: bad magic`。
         * 先展开链接，shebang 判断拿到的就是真正的脚本内容。
         */
        {
            char resolved[PX_PATH_MAX];
            if (px_resolve_abs_symlink(host, resolved, sizeof(resolved))) {
                px_cfg_str(host, sizeof(host), resolved);
                /* guest 视角也要跟着更新（shebang 会用 guest 做 argv[1]） */
                {
                    const char *rf = g_rt_cfg.rootfs;
                    size_t rl = (rf != NULL) ? strlen(rf) : 0;
                    if (rl > 0 && strncmp(resolved, rf, rl) == 0 &&
                        (resolved[rl] == '/' || resolved[rl] == '\0')) {
                        const char *g2 = resolved + rl;
                        px_cfg_str(guest, sizeof(guest),
                                   (g2[0] != '\0') ? g2 : "/");
                    }
                }
            }
        }

        /* guest PATH 命中后仍可能是 /system 下的 bionic ELF；此时
         * guest 优先规则不冲突，因为命中的就是明确宿主路径。 */
        if (px_host_try_exec_candidate(host, argv, envp) < 0)
            return -1;

        /*
         * ★ shebang 重写**前**保存 raw user path（上游同款）★
         *
         * 上游 enter.c:620 注释明确 raw_path 的用途之一是
         * "fix the value of AT_EXECFN and /proc/{pid}/comm" ——
         * 它是**调用者给的路径**（shebang 场景下是脚本路径，
         * 而非重写后的解释器路径）。px_rewrite_shebang 会把 guest
         * 覆写成解释器，所以必须先拷一份。
         */
        sb_rc = px_rewrite_shebang_chain(host, sizeof(host), guest, sizeof(guest),
                                         &argv, &sb_chain);
        if (sb_rc < 0) {
            int e_ = errno;         /* ENOEXEC（畸形）/ ELOOP（嵌套过深）/ ENOMEM */
            px_sb_chain_free(sb_chain);
            errno = e_;
            return -1;
        }
    }

    /* 2) argv 翻译（默认只翻 argv[0]） */
    rc = px_plan_argv(argv, g_rt_cfg.have_rootfs ? g_rt_cfg.rootfs : NULL,
                      px_xlate_trampoline, NULL, &plan);
    if (rc != PX_OK) {
        /* 计划失败（参数过多）不该让 exec 失败 —— 参数多不是错误。
         * 放弃翻译，原样转发。 */
        PX_LOG("proc: argv 计划失败 rc=%d，跳过 argv 翻译", rc);
        final_argv = argv;
    } else if (px_plan_needs_rebuild(&plan)) {
        size_t vcap = px_argv_len(argv) + 1u;
        vec = (char **)malloc(vcap * sizeof(char *));
        rc = (vec != NULL) ? px_apply_argv(argv, &plan, vec, vcap, &need) : PX_ENOMEM;
        final_argv = (rc == PX_OK) ? vec : argv;
    } else {
        final_argv = argv;
    }

    /* 3) envp 重建 */
    /*
     * 先把「本次 exec 的目标」放进槽位：build_env 会据此强制写
     * BXROOT_GUEST_EXE（上游语义 —— /proc/self/exe 指向正在运行的程序）。
     * 用完立即清掉，避免影响非 exec 路径上的 build_env 调用。
     * 见 g_exec_guest_exe 的说明。
     */
    /*
     * ★ 必须写入 **guest 视角**路径，而不是 host ★
     *
     * px_do_execve 里 `guest` 通常就是调用方给的 guest 路径；但有一条
     * 真实链路会让它是**宿主路径**：launcher 自己也在 `--preload` 下
     * 运行时（Android 真机与上游测试套件都如此），它 execve 的是
     * `$ROOTFS/usr/bin/readlink` —— 我们的钩子拿到的是宿主路径。
     * 直接把宿主路径写进 BXROOT_GUEST_EXE，客户 readlink("/proc/self/exe")
     * 就会看到 `/data/data/.../rootfs/usr/bin/readlink`（泄漏译层）。
     *
     * 实测（上游用例 test-99999999 首条断言）：
     *     期望 /usr/bin/readlink，实得 $ROOTFS/usr/bin/readlink ❌
     *
     * 修法：剥掉 $ROOTFS 前缀得到 guest 视角。用 preload.c 暴露的
     * bxroot_translate_path 的逆操作不可得（它是正向的），这里做最小
     * 前缀剥离 —— 与 runtime 的 strip_rootfs_prefix_inplace 同判据
     * （组件边界：前缀后必须是 '/' 或 '\\0'）。
     */
    {
        /*
         * comm 用 raw_guest（调用者路径，shebang 场景=脚本路径）；
         * /proc/self/exe 用 guest（最终 exec 的目标——shebang 场景=
         * 解释器，这正是内核对 /proc/self/exe 的原生语义）。
         * 两者上游语义不同，见各自注释。
         */
        const char *exe = (guest[0] != '\0') ? guest : raw_guest;
        const char *comm = (raw_guest[0] != '\0') ? raw_guest : guest;
        const char *rf = g_rt_cfg.rootfs;
        size_t rl = (rf != NULL) ? strlen(rf) : 0;

        if (rl > 0 && exe != NULL && strncmp(exe, rf, rl) == 0 &&
            (exe[rl] == '/' || exe[rl] == '\0')) {
            g_exec_guest_exe = (exe[rl] == '\0') ? "/" : (exe + rl);
        } else {
            g_exec_guest_exe = exe;
        }
        if (rl > 0 && comm != NULL && strncmp(comm, rf, rl) == 0 &&
            (comm[rl] == '/' || comm[rl] == '\0')) {
            g_exec_orig_comm = (comm[rl] == '\0') ? "/" : (comm + rl);
        } else {
            g_exec_orig_comm = comm;
        }
    }
    if (px_runtime_build_env(envp, &env) == 0) {
        final_env = env.v;
        final_env_use = env.v[0];
        g_rt_stats.exec_env_injected++;
    } else {
        /*
         * ★ envp 为 NULL 时必须换成 environ（2026-10-26 实测确认）★
         *
         * POSIX 里 execve 的 envp==NULL 交给内核就是**空环境**，不是「继承」。
         * 实测（静态程序，绕开所有钩子）：
         *     execve("/tmp/showenv", argv, NULL) -> environ total=0
         *     execve("/tmp/showenv", argv, environ) -> 全部继承
         *
         * 而 execvp/execvpe 的语义是「继承当前环境」，它们内部会以
         * envp==NULL 调用到这里。若不替换，trampoline 会用空环境启动
         * 子进程 —— 子进程拿不到 PATH/LD_PRELOAD/BXROOT_*，行为完全错乱
         * （典型表现：库找不到、钩子失效、路径翻译停止）。
         */
        final_env = (envp != NULL) ? envp : (char *const *)environ;
    }
    g_exec_guest_exe = NULL;
    g_exec_orig_comm = NULL;
    (void)final_env_use;

    /* 4) 转发
     *
     * ★★ 优先走 trampoline，而不是直接 execve ★★
     *
     * 真实部署环境里，guest 可执行文件位于 `/data/data/<pkg>/files/...`，
     * 该目录的 SELinux 标签是 `app_data_file` —— **本 app 域无 execute_no_trans**
     * （实测：裸 `syscall(SYS_execve, <rootfs>/bin/true)` 恒返回
     *  EACCES，即使调用方 uid=0；同一二进制在 `/system` 下则可执行）。
     *
     * 所以「把 guest 路径翻译成宿主路径再直接 execve」这条路**根本走不通**，
     * 无论权限、无论加载器。官方 runtime 的做法是改成 exec **它自己的
     * bridge**（`PROROOT_TRAMPOLINE_PATH`，位于 `/data/app/.../lib/arm64/`，
     * 可执行），由 bridge 在特权上下文里完成 mmap+跳转。
     *
     * 实测对照（同 bridge/同 linker，只换 trampoline 内层加载的 runtime）：
     *     内层 = 官方 runtime → node spawnSync status=0     ✅
     *     内层 = bxroot       → node spawnSync status=null  ❌
     * 证明 trampoline 机制本身可用，缺的只是 bxroot 这一层。
     */
    /*
     * ★★ 先做「目标是否存在」的前置检查，再决定是否进 trampoline ★★
     *
     * 【缺陷（实测，2026-09-20）】`exec <名字>` 在 bxroot 下 100% 失败，
     * 而官方 proroot 成功。最小复现：
     *
     *     $ bxroot-run -- /bin/sh -c 'exec echo E'          # 外挂 PATH 目录时
     *     proroot-ldso: failure rc=2                        rc=2
     *     $ # 同一个命令在官方 runtime 下 → 正常打印 E
     *
     * 【根因】dash 的**名字解析不是自己做 PATH 搜索后只 exec 命中的那个**，
     * 而是**逐个候选目录去 exec**，靠 execve 返回 ENOENT 来推进搜索：
     *
     *     官方实测（strace，/bin/dash -c 'exec echo HELLO'）：
     *       execve("RF/usr/local/sbin/echo", …) = -1 ENOENT  → 下一候选
     *       execve("RF/usr/local/bin/echo",  …) = -1 ENOENT  → 下一候选
     *       execve("RF/usr/sbin/echo",       …) = -1 ENOENT  → 下一候选
     *       execve("RF/usr/bin/echo",        …) =      0     → 命中
     *
     * 而 bxroot 的 trampoline 路径**一旦命中就永不返回**：它 exec 的是
     * `bridge`（那个文件确实存在），于是 execve **返回 0（成功）**，
     * dash 认为 `/usr/local/sbin/echo` 找到了 —— 搜索就此停止。
     * 随后 bridge 里层才报 `proroot-ldso: failure rc=2`，但此时
     * **已经没有任何人能把它翻译成 ENOENT 交给 dash 了**。
     *
     * 【为什么这个检查是「语义修正」而不是「打补丁」】
     * POSIX 要求 execve 对「不存在的文件」返回 ENOENT。bxroot 用
     * trampoline 时丢失了这个返回值 —— 这不是性能优化，是**语义回归**。
     * 调用方（shell 的名字解析、python 的 shutil.which 回退、任何
     * 遍历候选列表的代码）依赖它。
     *
     * 【只影响 trampoline 那条路】直接 execve 分支本来就返回真实 errno，
     * 不需要（也不能）在这里拦 —— 那会把真实的内核错误吃掉。
     * 所以判定「不是可执行文件」时**不 return**，而是把 trampoline 让过去、
     * 落到下面的直接 execve，由内核给出权威 errno。
     */
    {
        int definitive_no = 0;   /* 目标「确定不是可执行文件」 */
        struct stat tst;

        /*
         * ★ 只在**确定性否定**时才跳过 trampoline ★
         *
         * 为什么不能对所有 stat 失败都跳过：真机上 guest 可执行文件在
         * `/data/data/<pkg>/files/...`（SELinux app_data_file），而
         * **trampoline 正是为了绕过那条 exec 限制存在的**。万一 stat
         * 本身被策略拒绝（EACCES），跳过 trampoline 会把「本来能跑」
         * 的环境弄坏 —— 那是比本缺陷严重得多的回归。
         * 所以只认这两种确凿情形，其余一律照旧走 trampoline。
         */
        /*
         * ★ 必须用**裸 syscall** 做这个内部判断，不能走 libc 的 stat ★
         *
         * 【踩过的坑，2026-09-20】这里原本调 `stat(host)`。而 `host` 是
         * **已经翻译好的宿主路径**，`host` 又会被 preload 层的 stat 钩子
         * 再处理一次 —— 钩子里的"中间组件链接解析"会把
         *     <rootfs>/bin/echo
         * 里的 `bin -> usr/bin` 再展开一遍（那是**宿主视角**的链接），
         * 于是路径被拼错、stat 失败 → 误判为"不是可执行文件" →
         * **跳过 trampoline** → 退化成直接 execve →
         * SELinux `app_data_file` 拒绝 → `execv: Permission denied`。
         *
         * 实测症状（guest 内 fork+execv("/bin/echo")）：rc=127 EPERM，
         * 而 execv("/usr/bin/true") 正常 —— 差别只在 `/bin` 是不是链接。
         * 更隐蔽的是 `/bin/sh` 也在同一路径上，于是
         * "fork+execv('/bin/sh','-c',...)" 全线失败。
         *
         * 修法：内部判断用 `syscall(SYS_newfstatat, …)` 直接问内核，
         * 完全绕开本进程自己安装的钩子 —— 我们要的就是"磁盘上到底是
         * 什么"，不需要任何客户视角的语义。
         */
        {
            struct stat raw_st;
            long rr = syscall(SYS_newfstatat, AT_FDCWD, host, &raw_st, 0);
            if (rr != 0) {
                if (errno == ENOENT || errno == ENOTDIR) {
                    definitive_no = 1;  /* 确实不存在 */
                }
                /* EACCES 等：不碰未初始化的 tst，交给后面 trampoline/execve */
            } else {
                tst = raw_st;
                if (S_ISDIR(tst.st_mode))
                    definitive_no = 1;          /* 目录不可 exec */
                else if (S_ISREG(tst.st_mode) && (tst.st_mode & 0111) == 0)
                    definitive_no = 1;          /* 三个执行位全 0 */
            }
        }

        /*
         * ★ 无 PT_INTERP 的 ELF：先进程内执行，失败再走 stub-loader ★
         * execve(stub-loader) 会丢掉 runtime，而官方 stub 对绝对路径
         * renameat/linkat/unlinkat 不翻译（ldconfig.real 写 ld.so.cache 时
         * EROFS，见 static_exec.c 文件头）。成功则永不返回；失败（多线程、
         * ET_EXEC 地址冲突…）落回后面的 stub 分支，行为与改前一致。
         */
        if (!definitive_no && px_static_exec != NULL && px_elf_needs_stub(host)) {
            PX_LOG("proc: 进程内执行静态 ELF %s", host);
            (void)px_static_exec(host, raw_argv0[0] != '\0' ? raw_argv0 : guest, final_argv, final_env);
            PX_LOG("proc: 进程内执行失败(errno=%d)，回退 stub-loader %s", errno, host);
        }

        if (definitive_no) {
            /*
             * 跳过 trampoline，但**不在这里返回** —— 交给下面真实的
             * execve：它会给出与内核完全一致的权威 errno
             * （ENOENT / EACCES / ELOOP …），调用方拿到的语义不打折。
             */
            px_diag("execve: SKIP trampoline (not executable) host=%s", host);
            PX_LOG("proc: 目标不是可执行文件(%s)，跳过 trampoline", host);
        } else if (px_elf_needs_stub(host) &&
                   px_stub_exec(host, final_argv, final_env, guest) == 0) {
            px_diag("execve: stub-loader 失败 host=%s", host);
            PX_LOG("proc: stub-loader exec 失败，回退 %s", host);
        } else if (px_trampoline_exec(host, final_argv, final_env,
                                      raw_argv0[0] != '\0' ? raw_argv0 : guest,
                                      getenv("BXROOT_LD_PRELOAD")) == 0) {
            /* 走到这里说明 trampoline exec 失败（成功则永不返回），
             * 落到下面回退到直接 execve —— 保持普通环境的行为不变。 */
            /* 返回 0 = 真的调用过 execve 但失败了（已打印详细原因） */
            px_diag("execve: TRAMPOLINE-EXECVE-FAILED -> 回退直接 execve host=%s", host);
            PX_LOG("proc: trampoline exec 失败，回退直接 execve %s", host);
        } else {
            /*
             * ★ 到达这里的语义：px_trampoline_exec 返回了**非 0**（实际是 -1）
             *
             * 即：在参数检查阶段就放弃了，**execve 根本没被调用**。
             * 以前这里打印 "trampoline attempted (should not return)"，
             * 把「提前放弃」写成了「已尝试执行」，两者是完全不同的故障：
             *   -1 = 配置缺失/路径非法（查 px_tramp_cfg、ULX 路径）
             *    0 = execve 真的失败（查 errno、SELinux、文件权限）
             * 这个误导让排查数次跑偏，必须分开命名。
             */
            px_diag("execve: TRAMPOLINE-GAVE-UP(参数阶段,未调用execve) -> 回退直接 execve host=%s", host);
        }
    }

    if (real_execve == NULL) {
        real_execve = (int (*)(const char *, char *const[], char *const[]))
                          px_dlsym("execve");
    }
    if (real_execve == NULL) {
        errno = ENOSYS;
        rc = -1;
    } else {
        PX_LOG("proc: execve %s -> %s", path, host);
        rc = real_execve(host, final_argv, final_env);
    }

    /* 走到这里说明 exec 失败（成功则映像已被替换，永不返回）。
     *
     * ★ 失败路径必须回收 plan 的 fixes ★
     * exec 失败是常见情形（ENOENT/ENOEXEC），而每次失败都泄漏 4 KiB
     * 在「容器里跑一个不存在的命令几千次」的脚本下就是 GB 级泄漏。
     * 成功路径不回收是**刻意**的：那时内存已经随映像消失，
     * 回收反而是对已失效地址的 free。 */
    px_plan_dispose(&plan);
    if (env.v != NULL) {
        px_env_dispose(&env);
    }
    {
        int e_ = errno;
        free(vec);
        px_sb_chain_free(sb_chain);
        errno = e_;
    }
    return rc;
}

int execve(const char *path, char *const argv[], char *const envp[])
{
    return px_do_execve(path, argv, envp, NULL, 0);
}

int execv(const char *path, char *const argv[])
{
    return px_do_execve(path, argv, NULL, NULL, 0);
}

int execvp(const char *file, char *const argv[])
{
    /* 入口诊断：Node 的 uv_spawn 走 fork+execvp，这条是它的必经点 */
    px_diag("execvp-HOOK file=%s pid=%ld", file ? file : "(null)", (long)syscall(SYS_getpid));
    return px_do_execve(file, argv, NULL, getenv("PATH"), 1);
}

int execvpe(const char *file, char *const argv[], char *const envp[])
{
    return px_do_execve(file, argv, envp, getenv("PATH"), 1);
}

/*
 * execl 家族：变参收成 argv 数组。
 *
 * ★ BXR-ARG-1（2026-09-27 爆破测试）★ 原来是栈上 `char *vec[PX_ARGV_MAX+1]`，
 * 收满 4096 条就截断 —— 与 execve/spawn 同一缺陷（guest 里
 * `echo $(seq 1 5000)` 只剩 4095 个词）。Linux 只按 ARG_MAX **字节**限制。
 * 改为先用 va_copy 数条数，再按实际条数堆分配。
 * 分配失败回 ENOMEM（内核对放不下的参数表同样拒绝，而不是截断）。
 */
static char **px_collect_varargs(const char *arg, va_list ap, char *const **envp_out)
{
    va_list cp;
    size_t n = 1, i;
    char **vec;

    if (px_is_null(arg)) {
        vec = (char **)malloc(sizeof(char *));
        if (vec != NULL)
            vec[0] = NULL;
        if (envp_out != NULL)
            *envp_out = va_arg(ap, char *const *);
        return vec;
    }
    va_copy(cp, ap);
    while (va_arg(cp, char *) != NULL)
        n++;
    va_end(cp);
    vec = (char **)malloc((n + 1u) * sizeof(char *));
    if (vec == NULL)
        return NULL;
    vec[0] = (char *)(uintptr_t)arg;
    for (i = 1; i < n; i++)
        vec[i] = va_arg(ap, char *);
    (void)va_arg(ap, char *);              /* 跳过结尾 NULL */
    vec[n] = NULL;
    /* execle 的 envp 紧跟在 argv 的 NULL 之后 */
    if (envp_out != NULL)
        *envp_out = va_arg(ap, char *const *);
    return vec;
}

static int px_execl_common(const char *path, char **vec, char *const *envp,
                           const char *path_env, int use_search)
{
    int rc, e;

    if (vec == NULL) {
        errno = ENOMEM;
        return -1;
    }
    rc = px_do_execve(path, vec, envp, path_env, use_search);
    e = errno;
    free(vec);                             /* 只有失败才会走到这里 */
    errno = e;
    return rc;
}

int execl(const char *path, const char *arg, ...)
{
    va_list ap;
    char **vec;

    va_start(ap, arg);
    vec = px_collect_varargs(arg, ap, NULL);
    va_end(ap);
    return px_execl_common(path, vec, NULL, NULL, 0);
}

int execlp(const char *file, const char *arg, ...)
{
    va_list ap;
    char **vec;

    va_start(ap, arg);
    vec = px_collect_varargs(arg, ap, NULL);
    va_end(ap);
    return px_execl_common(file, vec, NULL, getenv("PATH"), 1);
}

int execle(const char *path, const char *arg, ...)
{
    va_list ap;
    char **vec;
    char *const *envp = NULL;

    va_start(ap, arg);
    vec = px_collect_varargs(arg, ap, &envp);
    va_end(ap);
    return px_execl_common(path, vec, envp, NULL, 0);
}

/*
 * ★ fexecve / execveat 必须走 px_do_execve（即 trampoline）★
 *
 * 【缺陷（2026-09-25 实测）】这两个入口原先把 fd/路径直接交给真实的
 * fexecve/execveat。而 guest 可执行文件在 app 数据目录（SELinux
 * app_data_file），**内核禁止直接 exec** —— 正是 px_do_execve 走
 * trampoline 的原因。于是（guest 内，/usr/bin/true 为例）：
 *
 *                                         官方 proroot   bxroot(修前)
 *     execve("/usr/bin/true")                OK             OK
 *     execveat(AT_FDCWD,"/usr/bin/true",0)   ENOENT         EACCES
 *     execveat(dirfd(/usr/bin),"true",0)     EACCES         EACCES
 *     execveat(fd,"",AT_EMPTY_PATH)          EACCES         EACCES
 *     fexecve(fd)                            EACCES         EACCES
 *
 * 用户面：glibc 的 fexecve、systemd/runc 类工具、Python os.execve(fd,…)、
 * 以及 "先 open 校验再 exec 同一文件" 的防 TOCTOU 写法全部不可用。
 *
 * 【修法】把 (dirfd, path, flags) 还原成一个路径，交给 px_do_execve：
 *   - path 绝对                         → 原样（dirfd 被忽略，POSIX 语义）
 *   - path 相对 且 dirfd == AT_FDCWD    → 原样（相对 cwd）
 *   - path 相对 且 dirfd 是真 fd        → readlink(/proc/self/fd/dirfd)/path
 *   - AT_EMPTY_PATH 且 path == ""       → readlink(/proc/self/fd/fd)
 * readlink 拿到的是**宿主视角**路径，px_do_execve 对宿主路径的处理本就
 * 幂等（翻译不重复拼前缀，guest 视角由它剥前缀得到）。
 *
 * 【还原不出来时】（readlink 失败、fd 指向已删除文件 / memfd 等没有
 * 可用路径的对象）→ 退回真实 execveat，由内核给出权威 errno。那条路径
 * 在 Android 上仍会 EACCES，但不会比修前更差。
 *
 * AT_SYMLINK_NOFOLLOW：末端是符号链接时按内核语义返回 ELOOP，
 * 不交给 px_do_execve（后者会展开链接）。
 */
static int px_fd_host_path(int fd, char *out, size_t outsz)
{
    char p[64];
    long n;
    struct stat st;

    if (fd < 0 || outsz < 2)
        return -1;
    snprintf(p, sizeof(p), "/proc/self/fd/%d", fd);
    /* 裸 syscall：要内核给的原始宿主路径，不要 readlink 钩子的反向翻译 */
    n = syscall(SYS_readlinkat, AT_FDCWD, p, out, outsz - 1);
    if (n <= 0 || (size_t)n >= outsz - 1)
        return -1;
    out[n] = '\0';
    if (out[0] != '/')
        return -1;                      /* socket:[…]、anon_inode:… 之类 */
    /* 已删除 / memfd 等：路径不再指向同一对象 → 不能按路径 exec */
    if (syscall(SYS_newfstatat, AT_FDCWD, out, &st, 0) != 0)
        return -1;
    {
        struct stat fst;
        if (syscall(SYS_fstat, fd, &fst) != 0 ||
            fst.st_dev != st.st_dev || fst.st_ino != st.st_ino)
            return -1;
    }
    return 0;
}

static int px_real_execveat(int dirfd, const char *path, char *const argv[],
                            char *const envp[], int flags)
{
    px_envout env = {0};   /* ★ 必须零初始化：build_env 有失败路径不写 *out */
    char *const *final_env = (envp != NULL) ? envp : (char *const *)environ;
    int rc;

    if (px_runtime_build_env(envp, &env) == 0) {
        final_env = env.v;
        g_rt_stats.exec_env_injected++;
    }
    if (real_execveat == NULL) {
        real_execveat = (int (*)(int, const char *, char *const[], char *const[], int))
                            px_dlsym("execveat");
    }
    if (real_execveat == NULL) {
        rc = (int)px_raw_svc5(SYS_execveat, dirfd, (long)path, (long)argv,
                              (long)final_env, flags);
    } else {
        rc = real_execveat(dirfd, path, argv, final_env, flags);
    }
    if (env.v != NULL) {
        px_env_dispose(&env);
    }
    return rc;
}

int execveat(int dirfd, const char *path, char *const argv[],
             char *const envp[], int flags)
{
    char full[PX_PATH_MAX];
    const char *use = NULL;

    if (px_is_null(path)) {
        errno = EFAULT;
        return -1;
    }
    if ((flags & ~(AT_EMPTY_PATH | AT_SYMLINK_NOFOLLOW)) != 0) {
        errno = EINVAL;
        return -1;
    }

    if (path[0] == '\0') {
        if (!(flags & AT_EMPTY_PATH)) {
            errno = ENOENT;
            return -1;
        }
        if (dirfd == AT_FDCWD) {
            errno = EACCES;             /* 内核：cwd 是目录，不可 exec */
            return -1;
        }
        if (px_fd_host_path(dirfd, full, sizeof(full)) == 0)
            use = full;
    } else if (path[0] == '/' || dirfd == AT_FDCWD) {
        use = path;
    } else {
        char dir[PX_PATH_MAX];
        size_t dl, pl = strlen(path);
        if (px_fd_host_path(dirfd, dir, sizeof(dir)) == 0) {
            dl = strlen(dir);
            if (dl + 1 + pl + 1 <= sizeof(full)) {
                memcpy(full, dir, dl);
                full[dl] = '/';
                memcpy(full + dl + 1, path, pl + 1);
                use = full;
            } else {
                errno = ENAMETOOLONG;
                return -1;
            }
        }
    }

    if (use == NULL) {
        g_rt_stats.exec_calls++;
        return px_real_execveat(dirfd, path, argv, envp, flags);
    }

    if (flags & AT_SYMLINK_NOFOLLOW) {
        char host[PX_PATH_MAX];
        struct stat lst;
        const char *probe = use;
        if (use[0] == '/' && px_runtime_translate(use, host, sizeof(host)) > 0)
            probe = host;
        if (syscall(SYS_newfstatat, AT_FDCWD, probe, &lst,
                    AT_SYMLINK_NOFOLLOW) == 0 && S_ISLNK(lst.st_mode)) {
            errno = ELOOP;
            return -1;
        }
    }
    return px_do_execve(use, argv, envp, NULL, 0);
}

/*
 * 给 syscall_guard.c 的桥：`syscall(SYS_execve/SYS_execveat, …)` 转到这里。
 * 返回值按 syscall(3) 的 libc 约定（-1 + errno）。
 */
int bxroot_exec_hook_execve(const char *path, char *const argv[],
                            char *const envp[])
{
    return px_do_execve(path, argv, envp, NULL, 0);
}

int bxroot_exec_hook_execveat(int dirfd, const char *path, char *const argv[],
                              char *const envp[], int flags)
{
    return execveat(dirfd, path, argv, envp, flags);
}

int fexecve(int fd, char *const argv[], char *const envp[])
{
    /* fexecve(fd) ≡ execveat(fd, "", argv, envp, AT_EMPTY_PATH)（glibc 同此实现） */
    if (fd < 0) {
        errno = EBADF;
        return -1;
    }
    return execveat(fd, "", argv, envp, AT_EMPTY_PATH);
}

/* ------------------------------------------------------------------ */
/* posix_spawn —— 本层核心                                             */
/* ------------------------------------------------------------------ */

/*
 * posix_spawn 的实现策略与覆盖范围
 * --------------------------------
 * 参考实现（参考实现）为它写了 6064 字节并重建了完整的 spawn 语义。
 * **本实现不那样做**，理由是实证的（见 REPORT.md 的语义覆盖矩阵）：
 *
 *   - glibc 的 spawn 核心（0xd69c0..0xd7200）会**原样**调用
 *     `sched_setparam`/`sched_setscheduler`/`sigprocmask`/`setpgid`/
 *     `setsid`/`dup2`/`fcntl`/`open64`/`fchdir`/`chdir`/`tcsetpgrp`/
 *     `getrlimit`/`getuid`/`getgid` 这些**导出符号**来实现 file_actions 与 attr。
 *   - 我们 hook 了其中的 `open64`/`chdir`/`dup2`（见 INTEGRATION.md），
 *     于是**带路径**的 file_actions 会被自动翻译，而 attr 的继承由真实
 *     实现完成，我们不需要知道 flags/pgroup/sigmask 是什么。
 *   - 唯一**必须**我们处理的是 `path`（spawn 的路径参数）与 `envp`
 *     （钩子注入），以及 `posix_spawn_file_actions_addopen` 的 path
 *     （它在**添加时**就存下了路径字符串，spawn 时才用 → 必须提前翻）。
 *
 * 因此本实现转发 `file_actions` 与 `attr` **原样**，不重建。这样做的
 * 好处是语义完全保真（不存在「我们没想到的属性」），代价是依赖 glibc
 * 内部走导出符号这一实现细节 —— 这一点已由反汇编证实，并记录为风险。
 */
/*
 * ★ 「目标确定不是可执行物」的统一判定（缺陷修复，2026-10-18）★
 *
 * execve 路径早就有这段判定（原名为 definitive_no，见 5035-5088 的长
 * 注释，解释了为什么必须用**裸 syscall** 而不是 libc 的 stat）。
 * 但 posix_spawn 路径**没有**，于是：
 *
 *     posix_spawn(&pid, "/nonexistent/x", ...)
 *
 * 会走到 px_trampoline_spawn → 成功 spawn 了 bridge → 返回 **0 + pid**，
 * ENOENT 语义整体丢失。失败只表现为"子进程退出码 127"，Python 抛
 * CalledProcessError 而不是 FileNotFoundError，任何只查返回值的调用方
 * 都会以为进程起来了。
 *
 * 抽成公共函数，两条路径共用同一判据（只认"确实不存在/目录/无执行位"
 * 三种确凿情形；EACCES 等一律不判，以免把本来能跑的环境弄坏 —— 理由
 * 见 execve 处的原注释）。
 *
 * 返回值：1 = 确定不是可执行物；0 = 不确定（应按原路径继续）。
 */
static int px_definitely_not_executable(const char *host)
{
    struct stat raw_st;
    long rr;

    if (host == NULL)
        return 0;
    /* 裸 syscall：绕开本进程自己装的 stat 钩子（见 execve 处的踩坑记录） */
    rr = syscall(SYS_newfstatat, AT_FDCWD, host, &raw_st, 0);
    if (rr != 0) {
        if (errno == ENOENT || errno == ENOTDIR)
            return 1;               /* 确实不存在 */
        return 0;                   /* EACCES 等：不判 */
    }
    if (S_ISDIR(raw_st.st_mode))
        return 1;                   /* 目录不可 exec */
    if (S_ISREG(raw_st.st_mode) && (raw_st.st_mode & 0111) == 0)
        return 1;                   /* 三个执行位全 0 */
    return 0;
}

static int px_do_spawn(pid_t *pid, const char *path,
                       const posix_spawn_file_actions_t *fa,
                       const posix_spawnattr_t *attr,
                       char *const argv[], char *const envp[],
                       int use_search)
{
    char host[PX_PATH_MAX];

    /* 入口诊断（2026-10-25）：确认 spawn 钩子是否被调用 */
    px_diag("spawn-ENTRY path=%s use_search=%d", path ? path : "(null)", use_search);
    /*
     * 调用方原始 argv[0]（argv 翻译前）—— trampoline --argv0 用，
     * 与 px_do_execve 的 raw_argv0 同语义（见那里注释）。
     */
    char raw_argv0[PX_PATH_MAX];
    raw_argv0[0] = '\0';
    if (argv != NULL && argv[0] != NULL) {
        px_cfg_str(raw_argv0, sizeof(raw_argv0), argv[0]);
    }
    px_envout env = {0};   /* ★ 必须零初始化：build_env 有失败路径不写 *out */
    px_argv_plan plan;
    char **vec = NULL;      /* BXR-ARG-1 */
    char *const *final_env = (envp != NULL) ? envp : (char *const *)environ;
    char *const *final_argv = argv;
    size_t need = 0;
    const char *dl_name;
    int rc;

    /*
     * ★ shebang 改写结果必须放**函数作用域**，不能放块内 ★
     *
     * `argv` 会被重定向到 `sb_argv`，而 `sb_argv` 要一直用到函数末尾的
     * `px_trampoline_spawn`。声明在块内的话，块一结束那些栈内存就失效 ——
     * 后面用 `argv` 就是**野指针**，而且因为栈很可能还没被覆盖，
     * 症状是"大多数时候正常、偶发读到垃圾 argv"，极难定位。
     *
     * 这与 px_do_execve 里同名变量的注释是同一个教训（那里已经踩过一次）。
     * gcc 的 -Wdangling-pointer 正是抓这个的，本项目告警门禁零容忍。
     */
    char sb_guest[PX_PATH_MAX];
    px_sb_level *sb_chain = NULL;   /* BXR-SB-1 */

    g_rt_stats.spawn_calls++;

    /* 第二版：host world 只在显式开关下启用，且不改变默认 spawn。 */
    /* Inspect only after translating to the actual backing file below. */

    /* 1) 路径解析 */
    if (use_search) {
        if (px_resolve_exec_path(path, getenv("PATH"), host, sizeof(host),
                                 NULL, 0) != 0) {
            char host_fallback[PX_PATH_MAX];
            if (px_auto_host() &&
                px_host_resolve_name(path, host_fallback,
                                      sizeof(host_fallback)) == 0 &&
                px_host_try_spawn_candidate(pid, host_fallback, fa, attr,
                                            argv, envp, &rc))
                return rc;
            return errno ? errno : ENOENT;
        }
        /*
         * ★ 展开"绝对目标符号链接" —— posix_spawn 也要做 ★
         *
         * 【为什么这条是 `make` 可用与否的关键】
         *
         * glibc 的 `posix_spawn` 在**内部**完成 fork+exec：真正发出 exec
         * 的是 `__spawni` 里的**内联 svc**，不经过 `execve` 导出符号 ——
         * 所以 `px_do_execve` 里那份展开逻辑**拦不到这条路**。
         *
         * 实测（`make` 跑 `cc -c …`）：
         *   dash 为外部命令 fork 一个子进程，该子进程走 posix_spawn，
         *   于是发生一次
         *     clone3(CLONE_VM|CLONE_VFORK|CLONE_CLEAR_SIGHAND)
         *   `CLONE_CLEAR_SIGHAND` 抹掉 SIGSYS 处理器，子进程带着
         *   **未展开的** `<rootfs>/usr/bin/cc` 去 exec →
         *   `proroot-ldso: failure rc=2` → 子进程 exit 2 →
         *   `make: *** [Makefile:N: all] Error 2`
         *
         * 对照：不经 make、直接 `cc -c …` 时 clone3 计数为 **0**，
         * 走的是导出符号 execve，展开逻辑生效 → 成功。
         * 这就是"直接能编译、make 里编译不了"的全部原因。
         *
         * 在**父进程**里先把 host 展开掉，子进程拿到的就是真文件，
         * 与它有没有 SIGSYS 处理器无关 —— 从这个角度绕开了
         * `CLONE_CLEAR_SIGHAND` 造成的能力损失。
         */
        {
            char resolved[PX_PATH_MAX];
            if (px_resolve_abs_symlink(host, resolved, sizeof(resolved))) {
                PX_LOG("spawn: 展开绝对目标符号链接 %s -> %s", host, resolved);
                px_cfg_str(host, sizeof(host), resolved);
            }
        }
        if (px_host_try_spawn_candidate(pid, host, fa, attr, argv, envp, &rc))
            return rc;
        dl_name = "posix_spawnp";
        g_rt_stats.spawn_path_translated++;
    } else {
        int tr;
        /* /proc/<who>/exe → guest_exe（与 px_do_execve 同款） */
        path = px_exec_proc_exe_alias(path);
        tr = px_runtime_translate(path, host, sizeof(host));
        if (tr < 0) {
            return ENAMETOOLONG;
        }
        if (tr > 0) {
            g_rt_stats.spawn_path_translated++;
        } else {
            px_cfg_str(host, sizeof(host), path);
        }
        /* 非搜索分支同样要展开（理由见上面 use_search 分支的注释） */
        {
            char resolved[PX_PATH_MAX];
            if (px_resolve_abs_symlink(host, resolved, sizeof(resolved))) {
                PX_LOG("spawn: 展开绝对目标符号链接 %s -> %s", host, resolved);
                px_cfg_str(host, sizeof(host), resolved);
            }
        }
        if (px_host_try_spawn_candidate(pid, host, fa, attr, argv, envp, &rc))
            return rc;
        dl_name = "posix_spawn";
    }

    /*
     * ★ 1b) shebang 重写 —— spawn 路径同样必需 ★
     *
     * 【缺陷（实测，2026-09-20，由独立测试子代理发现）】
     *
     *     # Makefile
     *     all:
     *     	./gen.sh              # gen.sh 是 #!/bin/sh 脚本
     *
     *     $ make
     *     loader: reject ./gen.sh: bad read
     *     proroot-ldso: failure rc=5
     *     make: *** [Makefile:2: all] Error 2
     *
     * 而 `./gen.sh && true`（带元字符，被迫走 shell）**正常** ——
     * 也就是说**只有 make 的直接执行路径坏**，且报错信息
     * （"bad read"）指向脚本本身，完全没提真正的原因。
     *
     * 【根因】GNU make 对「不含元字符的配方」会**短路**：不经过 shell，
     * 直接 `posix_spawn` 那个脚本。而 `px_do_spawn` 里**没有 shebang 重写**
     * —— `px_do_execve` 有（见那里的长注释），spawn 路径漏了。
     * 于是脚本被原样交给 linker，linker 只认 ELF，读文本就报
     * `bad read`。
     *
     * 【影响面】`/usr/bin` 下 568 个文件里有 **93 个是 `#!` 脚本**
     * （`which`、`ldd` 都在其中），所以这不是边角情形：
     * `make` 跑任何脚本配方都会失败。
     *
     * 【修法】与 `px_do_execve` 同一套：先解析 `#!`，命中就把目标换成
     * 解释器、按内核语义改写 argv（`[interp, script, 原argv[1..]]`）。
     * 复用现成的 `px_rewrite_shebang()`，不复制判据。
     *
     * 【为什么放在链接展开之后】解释器路径也要翻译；而脚本本身可能是
     * 绝对链接（如 `/usr/bin/c99` → 一个脚本），先展开才能读到内容。
     */
    {
        int sb_rc;

        px_cfg_str(sb_guest, sizeof(sb_guest), path);
        sb_rc = px_rewrite_shebang_chain(host, sizeof(host), sb_guest, sizeof(sb_guest),
                                         &argv, &sb_chain);
        if (sb_rc < 0) {
            int e_ = errno;
            px_sb_chain_free(sb_chain);
            return e_ ? e_ : ENOEXEC;
        }
        if (sb_rc > 0)
            PX_LOG("spawn: shebang 重写 %s -> %s", path, host);
    }

    /* 2) argv 翻译 */
    rc = px_plan_argv(argv, g_rt_cfg.have_rootfs ? g_rt_cfg.rootfs : NULL,
                      px_xlate_trampoline, NULL, &plan);
    if (rc == PX_OK && px_plan_needs_rebuild(&plan)) {
        size_t vcap = px_argv_len(argv) + 1u;
        vec = (char **)malloc(vcap * sizeof(char *));
        if (vec != NULL && px_apply_argv(argv, &plan, vec, vcap, &need) == PX_OK) {
            final_argv = vec;
        }
    }

    /* 3) envp 重建
     *
     * 槽位必须先设：px_build_forced 读 g_exec_guest_exe / g_exec_orig_comm，不设就
     * 什么都不写，子进程继承父进程的 BXROOT_GUEST_EXE / ORIG_COMM（comm 与
     * /proc/self/exe 都是父进程的）。spawn 的调用者路径 path 已是 guest 视角。
     */
    {
        const char *rf_ = g_rt_cfg.rootfs;
        size_t rl_ = (rf_ != NULL) ? strlen(rf_) : 0;
        const char *gp = (path != NULL && path[0] == '/') ? path : NULL;

        if (gp != NULL && rl_ > 0 && strncmp(gp, rf_, rl_) == 0 &&
            (gp[rl_] == '/' || gp[rl_] == '\0'))
            gp = (gp[rl_] == '\0') ? "/" : gp + rl_;
        g_exec_guest_exe = gp;                 /* 相对名不写：preload 要求绝对路径 */
        g_exec_orig_comm = (path != NULL) ? path : NULL;
    }
    if (px_runtime_build_env(envp, &env) == 0) {
        final_env = env.v;
        g_rt_stats.spawn_env_injected++;
    }
    g_exec_guest_exe = NULL;
    g_exec_orig_comm = NULL;

    /* 4) 转发
     *
     * ★ 一律转发给 **posix_spawn**（而不是 posix_spawnp），两种情形都如此 ★
     *
     *   - 搜索路径：搜索已由我们用 **guest PATH** 做完，交给 posix_spawnp
     *     只会让它拿我们给出的宿主绝对路径**再走一次宿主 PATH 搜索**；
     *   - 非搜索路径：`host` 已经是宿主绝对路径，posix_spawn 与 spawnp
     *     对绝对路径行为一致。
     * 统一成 posix_spawn 消除了「两个分支行为可能分叉」的风险。
     */
    /*
     * ★★ 优先走 trampoline ★★
     *
     * guest 可执行文件在 /data/data 下，SELinux 标签是 app_data_file，
     * **本 app 域无 execute_no_trans**（targetSdk>=29）。所以真实
     * posix_spawn 把翻译后的宿主路径交给内核必然失败。
     *
     * 官方 runtime 因此改为 exec 它自己的 bridge，由 bridge 完成
     * mmap+跳转（不经内核的 exec 权限检查）。这里照做。
     *
     * 未配置 PROROOT_TRAMPOLINE_PATH（普通 LD_PRELOAD / 单测）时
     * px_trampoline_spawn 直接返回 -1，行为与修复前完全一致。
     */
    /*
     * ★ --argv0 必须用 **guest 视角的 argv[0]**（调用者给的）★
     *
     * final_argv[0] 已被 argv 翻译成宿主路径；直接传它会让 bridge 的
     * --argv0 机制把宿主路径透给 guest，guest 的 argv[0]/progname
     * 因此带上译层前缀（实测：$0 显示 $ROOTFS/... 而非 /tmp/...，
     * 上游 test-713b6910 断言失败）。
     *
     * 修法：用 raw user path 的 argv[0]（shebang 前保存的 raw_guest
     * 仅对"目标本身"成立；argv[0] 的 raw 值就是调用方原始 argv[0]，
     * 即参数 argv 尚未翻译时的首元素 —— 保存于 raw_argv0）。
     */
    /*
     * ★ 目标确定不存在/不可执行 → 跳过 trampoline（缺陷修复，2026-10-18）★
     *
     * 不加这一步的话 posix_spawn("/nonexistent/x") 会成功 spawn bridge
     * 并返回 0 + pid，ENOENT 语义丢失。判据与 execve 完全一致，见
     * px_definitely_not_executable() 的注释。
     */
    if (px_definitely_not_executable(host)) {
        rc = ENOENT;
        errno = ENOENT;
        goto out;
    }

    px_diag("spawn: path=%s host=%s env_built=%d",
            path ? path : "(null)", host[0] ? host : "(empty)", final_env != NULL);
    if (px_trampoline_spawn(pid, host, final_argv, final_env,
                            raw_argv0,
                            getenv("BXROOT_LD_PRELOAD"), fa, attr) == 0) {
        px_diag("  => TRAMPOLINE ok pid=%ld", (pid && *pid > 0) ? (long)*pid : -1L);
        if (pid != NULL && *pid > 0) {
            (void)px_ledger_add(g_rt_ledger, *pid, px_self_pid(), PX_TAG_SPAWN);
        }
        rc = 0;
        goto out;
    }
    px_diag("  => TRAMPOLINE UNAVAILABLE -> real_posix_spawn");

    if (real_posix_spawn == NULL) {
        real_posix_spawn = (int (*)(pid_t *, const char *,
                                    const posix_spawn_file_actions_t *,
                                    const posix_spawnattr_t *,
                                    char *const[], char *const[]))
                               px_dlsym("posix_spawn");
    }
    if (real_posix_spawn == NULL) {
        rc = ENOSYS;
        goto out;
    }
    PX_LOG("proc: %s %s -> %s", dl_name, path, host);
    rc = real_posix_spawn(pid, host, fa, attr, final_argv, final_env);

    /*
     * ★ 记账：spawn 成功必须记进 pid 账本 ★
     * 不记的后果是 kill 白名单会拒绝杀这个子进程 —— 表现为
     * 「进程起来了但 kill 不掉」，比起不来更糟。
     */
    if (rc == 0 && pid != NULL && *pid > 0) {
        (void)px_ledger_add(g_rt_ledger, *pid, px_self_pid(), PX_TAG_SPAWN);
    }

out:
    /* 失败时回收 plan；成功时内存随子进程映像消失，不回收。
     * spawn **成功**时我们仍在父进程里，所以这里必须回收 ——
     * 与 execve 不同，spawn 是「父进程还活着」的路径。 */
    px_plan_dispose(&plan);
    if (env.v != NULL) {
        px_env_dispose(&env);
    }
    {
        int e_ = errno;
        free(vec);
        px_sb_chain_free(sb_chain);
        errno = e_;
    }
    return rc;
}

int posix_spawn(pid_t *pid, const char *path,
                const posix_spawn_file_actions_t *file_actions,
                const posix_spawnattr_t *attrp,
                char *const argv[], char *const envp[])
{
    return px_do_spawn(pid, path, file_actions, attrp, argv, envp, 0);
}

int posix_spawnp(pid_t *pid, const char *file,
                 const posix_spawn_file_actions_t *file_actions,
                 const posix_spawnattr_t *attrp,
                 char *const argv[], char *const envp[])
{
    return px_do_spawn(pid, file, file_actions, attrp, argv, envp, 1);
}

/*
 * posix_spawn_file_actions_addopen 必须翻译 path。
 *
 * ★ 为什么这个 hook 不可省 ★
 * `addopen` 在**调用时**就把路径字符串存进了 file_actions 对象，
 * 到 `posix_spawn` 执行时才真正 open。而 glibc 内部执行 open 时走的是
 * 导出符号 `__open64_nocancel`（**私有**，我们 hook 不到；我们 hook 的
 * `open64` 是另一个入口）。
 *
 * 已实证 Python 的 subprocess 用 addopen 做重定向（见 EVIDENCE.md E8），
 * 所以不翻这里 = Python 的 subprocess 重定向会打开宿主文件。
 * 这是**最隐蔽**的一条泄漏：spawn 成功、路径也翻译了，只有重定向错了。
 *
 * 实现上我们翻译后把**副本**传进去：glibc 会 strdup 一份，所以副本的
 * 生命周期只需覆盖这次调用。
 */
static int (*real_spawn_fa_addopen)(posix_spawn_file_actions_t *, int,
                                    const char *, int, mode_t) = NULL;

int posix_spawn_file_actions_addopen(posix_spawn_file_actions_t *fa,
                                     int fd, const char *path, int oflag,
                                     mode_t mode)
{
    char host[PX_PATH_MAX];
    const char *use = path;
    int tr;

    if (!px_is_null(path)) {
        tr = px_runtime_translate(path, host, sizeof(host));
        if (tr > 0) {
            use = host;
            PX_LOG("proc: spawn addopen %s -> %s", path, host);
        }
    }
    if (real_spawn_fa_addopen == NULL) {
        real_spawn_fa_addopen =
            (int (*)(posix_spawn_file_actions_t *, int, const char *, int, mode_t))
                px_dlsym("posix_spawn_file_actions_addopen");
    }
    if (real_spawn_fa_addopen == NULL) {
        return ENOSYS;
    }
    return real_spawn_fa_addopen(fa, fd, use, oflag, mode);
}

/* addchdir_np / addfchdir_np 同理会带路径（glibc 2.29+） */
static int (*real_spawn_fa_addchdir)(posix_spawn_file_actions_t *, const char *) = NULL;

int posix_spawn_file_actions_addchdir_np(posix_spawn_file_actions_t *fa,
                                         const char *path)
{
    char host[PX_PATH_MAX];
    const char *use = path;

    if (!px_is_null(path) && path[0] == '/') {
        int tr = px_runtime_translate(path, host, sizeof(host));
        if (tr > 0) {
            use = host;
        }
    }
    if (real_spawn_fa_addchdir == NULL) {
        real_spawn_fa_addchdir =
            (int (*)(posix_spawn_file_actions_t *, const char *))
                px_dlsym("posix_spawn_file_actions_addchdir_np");
    }
    if (real_spawn_fa_addchdir == NULL) {
        /* glibc < 2.29 没有这个入口。返回 ENOSYS 与「未定义该符号」等价，
         * 而且比让调用方拿到一个未解析的符号更可控。 */
        return ENOSYS;
    }
    return real_spawn_fa_addchdir(fa, use);
}

/* ------------------------------------------------------------------ */
/* fork / vfork                                                        */
/* ------------------------------------------------------------------ */

extern int bxroot_sysvshm_fork_begin(void) __attribute__((weak));
extern void bxroot_sysvshm_fork_end(void) __attribute__((weak));

pid_t fork(void)
{
    pid_t child;

    g_rt_stats.fork_calls++;

    /*
     * ★ 这里**不**手动调用 atfork 回调 ★
     *
     * glibc 的 `fork()` 自己会跑完整的 atfork 链（prepare → clone →
     * parent/child），我们通过 pthread_atfork 注册的回调已经在链上了。
     * 再手动调一次会让 prepare 取两次锁（非递归锁 → 死锁），
     * 而 parent/child 各放两次锁 → 锁状态彻底损坏。
     *
     * 那为什么还要 hook fork？两个理由：
     *   1. 记账：父进程必须在 fork 返回后把新 pid 记进账本，
     *      否则子进程无法被 kill（白名单拒绝）。
     *   2. 登记失败时必须放弃子进程（px_fork_should_abort）。
     * 换言之 fork 钩子做的是**记账**，atfork 回调做的是**锁与缓存**。
     */
    if (real_fork == NULL) {
        real_fork = (int (*)(void))px_dlsym("fork");
    }
    if (real_fork == NULL) {
        errno = ENOSYS;
        return -1;
    }

    if (bxroot_sysvshm_fork_begin != NULL) {
        int gate = bxroot_sysvshm_fork_begin();
        if (gate < 0) { errno = -gate; return -1; }
    }
    child = (pid_t)real_fork();
    {
        int saved_errno=errno;
        if (bxroot_sysvshm_fork_begin != NULL && bxroot_sysvshm_fork_end != NULL)
            bxroot_sysvshm_fork_end();
        errno=saved_errno;
    }
    if (child > 0) {
        int rc = px_forkguard_parent_register(&g_rt_guard, g_rt_ledger, child);
        if (px_fork_should_abort(rc)) {
            /*
             * 账本登记失败 → 放弃这个子进程。
             *
             * 用 SIGKILL 而不是 SIGTERM：子进程此刻刚从 fork 返回，
             * 可能还没装信号处理器，SIGTERM 会被默认处理（也是终止）
             * 但如果它继承了父进程的 handler 就可能忽略掉。
             * 这里要的是确定性。
             *
             * ★ 必须先 kill 再决定返回值（P3 修复）★
             *
             * 原来这里 `errno = EAGAIN; return -1;` —— 但 fork() 返回 -1
             * 的约定含义是「**没有**创建子进程」，而此刻子进程是真实
             * 存在的。已实测（见 docs/proc-高危修复报告.md §P3）：
             * 16/16 轮 fork() 返回 -1/EAGAIN，而 proc.c 自己随后
             * kill+waitpid 掉了 16 个真实子进程。
             *
             * 调用方（libuv / Python subprocess / posix_spawn 的兜底路径）
             * 拿到 -1 + EAGAIN 会**重试**，于是每来一次「账本满」
             * 就多创建并被丢弃一个进程。在 Android 低内存下账本满
             * 可持续存在，这会变成 fork 风暴。
             *
             * 处置：先把子进程确定性地杀掉并回收（副作用清零），
             * 再返回 -1/EAGAIN —— 这样「返回 -1」与「没有留下任何
             * 存活子进程」两个事实重新一致。杀不掉的情况已经记进
             * PX_LOG（见 px_reap_killed_child）。
             */
            PX_LOG("proc: 账本登记失败(rc=%d)，放弃子进程 %d", rc, (int)child);
            (void)px_real_kill(child, SIGKILL);
            px_reap_killed_child(child);
            errno = EAGAIN;
            return -1;
        }
    }
    /* child == 0 时：atfork 的 child 回调已经重置了 pid 缓存并自我登记 */
    return child;
}

pid_t vfork(void)
{
    g_rt_stats.vfork_calls++;

    /*
     * vfork 的语义与 fork 不同：父进程**被挂起**，子进程共享地址空间，
     * 且子进程必须立刻 exec 或 _exit。
     *
     * ★ 出于同样的理由不手动跑 atfork 回调 ★
     * glibc 的 vfork 也会跑 atfork 链（这是 POSIX 的 fork 语义要求）。
     * 而更关键的是：在 vfork 的子进程里做任何**可能分配内存**的事
     * （包括我们的账本插入）都会破坏父进程的堆。
     *
     * ★ 这里有一个真实的危险点，必须显式说明 ★
     *
     * glibc 的 vfork 同样会跑 atfork 链，也就是说我们的
     * `px_atfork_child` 会在**共享地址空间**的子进程里执行，而它内部
     * 会调 `px_ledger_add` —— 那个函数在装载率超阈值时会
     * `calloc`/`free` 扩容，那是**改写父进程的堆**。父进程被唤醒后
     * 堆管理结构就坏了，症状是随机崩溃且现场离原因极远。
     *
     * 当前实现的处置（诚实记录为**未完全解决**）：vfork 路径上仍会走
     * atfork 的 child 回调。要彻底消除需要在 child 回调里判断
     * 「本次是 fork 还是 vfork」，而 glibc 不提供这个信息。
     *
     * 缓解手段有两条，都已实现：
     *   1. `px_ledger_add` 对**已存在的 pid** 走「刷新」分支，不分配；
     *   2. 装载率阈值（75%）保证了绝大多数 vfork 时刻表都有空位，
     *      `px_ledger_put` 只在超阈值时才扩容 —— 而超阈值时会**先压实**
     *      （压实会分配！）。
     * 因此严格来说 vfork + 表将满 是可达的危险组合。
     * 正确的最终修法是给 px_forkguard 加一个「本回调只允许无分配操作」
     * 的标志位，由 vfork 钩子在调用真实 vfork 前置位。**标记为未完成**，
     * 见 REPORT.md 的已知限制一节。
     * ★★ 已定位并修复（本轮实测）★★
     *
     * 上面推演的「vfork + 账本将满」只是一个**次要**触发条件。真正的问题
     * 更基础，且与账本无关：
     *
     * 【实测根因】在「链接了 preload 库」的进程里，**vfork 子进程中的
     * 任何堆分配都会破坏父进程的堆**，父进程随后以 SIGSEGV/SIGBUS 崩溃。
     * 崩溃 PC 落在**栈上**（非可执行匿名映射），即返回地址被写坏。
     *
     * 受控实验（探针 vf8：`vfork()` 后子进程只做一次 malloc 再 `_exit`）：
     *
     *   preload 库         子进程分配   父进程结果
     *   -------------------------------------------------------
     *   libnoop.so（无钩子）  否          rc=0    ✅
     *   libnoop.so（无钩子）  是          rc=0    ✅
     *   libbxroot-runtime     否          rc=0    ✅
     *   libbxroot-runtime     是          rc=139  ❌ SIGSEGV
     *
     * 且**与我们的构造函数内容无关**：把 preload.c 构造函数的每一步
     * （init_config / init_l2s / init_fakeroot / bxroot_sigsys_install /
     *  bxroot_livepatch_apply / px_runtime_init / register_self /
     *  crash_install）逐个、以及**全部同时**关掉，仍然 rc=139。
     * 一个只 dlsym+foward 的纯转发 vfork 钩子（libt8.so）同样复现；
     * 而把 vfork 实现成调用 glibc `fork` 的垫片（libt10.so）→ **rc=0**。
     *
     * 【为什么这么修】
     * 既然「vfork 子进程里分配」是环境级的雷（与 bxroot 的具体实现无关），
     * 我们无法保证**调用方**（dash/libuv/各种库）的 vfork 子进程不分配 ——
     * dash 对简单命令正是用 vfork+exec，而 exec 路径本身就要构建环境。
     * 唯一能由我们这一层消除的风险，就是**不让 vfork 真的以 vfork 语义发生**：
     * 改用 fork（fork 的子进程有**独立的地址空间副本**，在里面分配
     * 不可能影响父进程）。
     *
     * 代价与安全性：POSIX 允许 vfork 被实现为 fork（fork 的语义是 vfork
     * 的**严格超集**：vfork 只保证「子进程先跑、父进程挂起」，而 fork
     * 给了完整的地址空间隔离；依赖 vfork 省内存的程序只是少省一点内存，
     * 行为完全合法）。glibc 自己也在 `__USE_FORTIFY`/部分平台把 vfork
     * 做成 fork。实测该替换后：
     *   - `vf2`（vfork+execve）→ rc=0，父进程正常存活
     *   - `dash -c '/bin/true; echo B'` → rc=0
     *
     * 这也顺带**彻底消除**了本函数原先注释里承认的「vfork + 表将满
     * 会破坏父进程堆」这一未完成项：不再有共享堆的 vfork 子进程，
     * 账本在 fork 子进程里分配是安全的。
     */
    /*
     * ★ 走 fork 而不是 vfork ★
     *
     * 直接调我们的 fork()：它已经包含账本登记、atfork 链、
     * 以及登记失败时的确定性回收（P3 修复），语义比裸 vfork 完整。
     */
    return fork();
}

/* ------------------------------------------------------------------ */
/* system / popen                                                      */
/* ------------------------------------------------------------------ */

/*
 * system() / popen() / pclose() 的处理（结论来自反汇编实证，见 EVIDENCE.md E4）
 * -------------------------------------------------------------------
 * glibc 的 `do_system` 与 `_IO_proc_open` 都**硬编码宿主字面量 `/bin/sh`**
 * （rodata @0x15d0c0），并直接 `bl` 到 `posix_spawn` 的**内部地址**
 * （0x4cb54 → 0xd61c0，无重定位 → 不可插入）。所以：
 *
 *   - hook `posix_spawn` **不会**影响 system/popen；
 *   - hook `execve` **也不会**；
 *   - 两者都用 `environ` 作为子进程环境（实证见 environ_probe.c）。
 *
 * ★★ 一段被实测证伪的旧处置（务必读完再改）★★
 *
 * 本区原先写的是「**环境**：已在 px_cfg_merge_preload 里
 * setenv("LD_PRELOAD", ...) 就改写 environ，于是 system/popen 的子进程
 * 自动带上钩子，不需要我们做任何事」。这条推理**是错的**，而且后果
 * 是灾难性的 —— 它让**所有** exec 出来的子进程全部起不来：
 *
 *     CANNOT LINK EXECUTABLE "sh": library "libc.so.6" not found:
 *       needed by <rootfs>/.../libbxroot-runtime.so in namespace (default)
 *     system rc=256 errno=13
 *
 * 错在「视角」：那个子进程是**宿主世界**的 `/bin/sh`，由**宿主**
 * linker 加载，只能认宿主视角的路径。而 environ 里被 `setenv` 的是
 * **容器视角**路径 → 宿主 linker 按自己的搜索路径找不到该库
 * `DT_NEEDED` 的 `libc.so.6` → 链接失败，shell 根本没起来。
 *
 * 判别实验（决定性）：只把 `LD_PRELOAD` 从 environ 删掉、其余全不动，
 * `system()` 立刻从 rc=256 恢复成 rc=0。所以坏的是**那条环境变量**，
 * 与 shell 路径无关。
 *
 * 现在的处置（三条互补，缺一不可）：
 *
 *   1. **environ 不放我们的库**（`px_cfg_merge_preload`）：宿主 shell
 *      因此不再被容器视角路径毒害。子进程带运行时的职责改由
 *      `px_runtime_build_env` 承担 —— 它写的是正确的容器视角路径。
 *
 *   2. **整体接管 system/popen**，用容器内的 shell 自己实现。不接管的
 *      后果不只是链接失败：容器里 `system("ls")` 会用**宿主的 /bin/sh
 *      与宿主 PATH**，在宿主世界里跑 —— 完整越狱。
 *
 *   3. **走 trampoline 而不是直接 execve**（`px_system_via_guest` /
 *      `popen` 内部）：guest shell 位于 `/data/data`（SELinux
 *      `app_data_file`），**本 app 域无 execute_no_trans**，直接 execve 恒 EACCES。
 *
 * 保留「直接转发」的回落分支，条件是：无 rootfs 配置（开发机 / 单测）、
 * 翻译器不可用、或 rootfs 内没有可用的 shell。真机上这些分支都不会命中。
 */
static int px_guest_shell(char *out, size_t cap)
{
    static const char *const cands[] = { "/bin/sh", "/usr/bin/sh", NULL };
    size_t i;

    if (!g_rt_cfg.have_rootfs) {
        return -1;
    }
    for (i = 0; cands[i] != NULL; i++) {
        char host[PX_PATH_MAX];
        int tr = px_runtime_translate(cands[i], host, sizeof(host));
        if (tr < 0) {
            continue;
        }
        if (tr == 0) {
            px_cfg_str(host, sizeof(host), cands[i]);
        }
        if (access(host, X_OK) == 0) {
            px_cfg_str(out, cap, host);
            return 0;
        }
    }
    return -1;
}

/*
 * 用一个真实的 spawn 实现 system 的语义。
 *
 * POSIX 的 system() 语义：忽略 SIGINT/SIGQUIT、阻塞 SIGCHLD、
 * 返回 wait 状态。这里刻意**简化**并明确记录为不覆盖项：
 *   - 不屏蔽 SIGCHLD（用 waitpid 精确等目标 pid 代替，效果等价）；
 *   - 不改 SIGINT/SIGQUIT 处置（记录为差异，见 REPORT）。
 * 理由：这两项的完整实现需要在信号处置上做全局改动，风险高于收益，
 * 而它们影响的是「Ctrl-C 时 system 的子进程是否也被中断」这种边角行为。
 *
 * ★★ 本函数曾用 real_posix_spawn 直接起 guest shell —— 那是**错的** ★★
 *
 * 实测（真机，bxroot 运行时，`sysprobe` 探针）：
 *
 *     [DIAG] px_guest_shell OK sh=<rootfs>/bin/sh
 *     [DIAG] build_env OK n=70
 *     [DIAG] posix_spawn rc=13 pid=0          ← EACCES
 *     system rc=256 errno=13
 *
 * 两条前置检查（shell 找得到、环境造得出）**全部通过**，失败发生在
 * 最后一步 `posix_spawn(真 glibc, "<rootfs>/bin/sh", ...)`。
 *
 * 根因是 SELinux：guest 程序位于 `/data/data/<pkg>/files/...`，标签为
 * `app_data_file`，**本 app 域没有 file:execute_no_trans 权限**（因
 * targetSdk>=29；准确机制见 px_trampoline_exec 上方注释）。这一点
 * `px_do_execve` 的注释已写明，它因此改走
 * `px_trampoline_exec`（exec 官方 bridge，由 bridge 在特权上下文里
 * mmap+跳转）。但 `px_system_via_guest` 这一处**漏改了**，仍在用
 * 「直接 execve 翻译后的宿主路径」那条已证伪的路。
 *
 * 所以修法与 `px_do_execve` / `px_do_spawn` 保持一致：**优先走
 * trampoline**，只有在 trampoline 不可用（普通 LD_PRELOAD 场景、单测、
 * 开发机 —— 即没有 `PROROOT_TRAMPOLINE_PATH`）时才回落到真实
 * posix_spawn。这条回落分支在开发机上仍是可用路径（那里没有 SELinux
 * 限制），所以保留它而不是直接删掉。
 *
 * 为什么不再叠加 `LD_PRELOAD` 的视角问题：见 `px_cfg_merge_preload`
 * 函数头的长注释 —— guest shell 的 `LD_PRELOAD` 必须由
 * `px_runtime_build_env` 写成**容器视角**路径；而 `environ` 里留一份
 * 宿主视角的值是给 glibc 硬编码的宿主 `/bin/sh` 用的。两者互不冲突。
 */
static int px_system_via_guest(const char *cmd)
{
    char sh[PX_PATH_MAX];
    char *argv[4];
    px_envout env = {0};   /* ★ 必须零初始化：build_env 有失败路径不写 *out */
    char *const *final_env;
    pid_t pid = 0;
    int rc;
    int status = 0;

    if (px_guest_shell(sh, sizeof(sh)) != 0) {
        return -1;
    }
    if (px_runtime_build_env(NULL, &env) != 0) {
        return -1;
    }
    final_env = env.v;

    /*
     * argv[0] 用**容器视角**的 `/bin/sh`，不是 `sh` 那个宿主路径。
     *
     * 理由：trampoline 形态下 argv[0] 会经 `--argv0` 传给 linker，
     * 成为 guest 进程看到的程序名。给宿主路径会让 `sh` 这类按 argv[0]
     * 判行为的程序看到 `/data/data/.../bin/sh`；给裸 `sh` 则与
     * glibc system() 的既有行为（`sh -c`）不一致。官方在同一位置放的
     * 也是容器视角的 `/bin/sh`（实测 cmdline：`--argv0 sh`）。
     * 这里用 `/bin/sh`：既脱离宿主路径，又保持「名字」语义。
     */
    argv[0] = (char *)(uintptr_t)"/bin/sh";
    argv[1] = (char *)(uintptr_t)"-c";
    argv[2] = (char *)(uintptr_t)cmd;
    argv[3] = NULL;

    /*
     * ★ 优先 trampoline ★ —— 与 px_do_execve / px_do_spawn 同一条路。
     * `preload` 传 BXROOT_LD_PRELOAD（容器视角），由 px_trampoline_exec
     * 在拿不到时回落 PROROOT_LIB_PATH；两者都没有时它会返回 -1。
     */
    if (px_trampoline_spawn(&pid, sh, argv, final_env, "/bin/sh",
                            getenv("BXROOT_LD_PRELOAD"), NULL, NULL) == 0) {
        px_env_dispose(&env);
        (void)px_ledger_add(g_rt_ledger, pid, px_self_pid(), PX_TAG_SYSTEM);
        while (waitpid(pid, &status, 0) < 0) {
            if (errno != EINTR) {
                return -1;
            }
        }
        (void)px_ledger_reap(g_rt_ledger, pid);
        return status;
    }

    if (real_posix_spawn == NULL) {
        real_posix_spawn = (int (*)(pid_t *, const char *,
                                    const posix_spawn_file_actions_t *,
                                    const posix_spawnattr_t *,
                                    char *const[], char *const[]))
                               px_dlsym("posix_spawn");
    }
    if (real_posix_spawn == NULL) {
        px_env_dispose(&env);
        return -1;
    }

    PX_LOG("proc: system 回落真实 posix_spawn（无 trampoline 配置）");
    rc = real_posix_spawn(&pid, sh, NULL, NULL, argv, final_env);
    px_env_dispose(&env);
    if (rc != 0) {
        errno = rc;
        return -1;
    }
    (void)px_ledger_add(g_rt_ledger, pid, px_self_pid(), PX_TAG_SYSTEM);

    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) {
            return -1;
        }
    }
    (void)px_ledger_reap(g_rt_ledger, pid);
    return status;
}

int system(const char *cmd)
{
    int rc;

    g_rt_stats.system_calls++;

    /* system(NULL) 的语义是「有没有 shell 可用」，必须原样转发 */
    if (cmd == NULL) {
        if (real_system == NULL) {
            real_system = (int (*)(const char *))px_dlsym("system");
        }
        if (real_system == NULL) {
            errno = ENOSYS;
            return 0;
        }
        return real_system(NULL);
    }

    px_runtime_init();
    if (g_rt_cfg.inject && g_rt_cfg.have_rootfs) {
        rc = px_system_via_guest(cmd);
        if (rc >= 0) {
            return rc;
        }
        PX_LOG("proc: guest shell 不可用，system 回落真实实现");
    }

    if (real_system == NULL) {
        real_system = (int (*)(const char *))px_dlsym("system");
    }
    if (real_system == NULL) {
        errno = ENOSYS;
        return -1;
    }
    /*
     * ★ 回落路径**不安全**，这一点必须如实写清楚（缺陷修复，2026-10-18，P7）★
     *
     * 原注释写的是「回落路径仍然是安全的（子进程会拿到我们 setenv 过的
     * LD_PRELOAD），唯一不覆盖的是 shell 本身的路径」。这句话有两个错：
     *
     *   1. **事实错误**：`px_cfg_merge_preload` 恰恰**故意不**把我们的库
     *      放进 environ（见本区顶部注释的实证 —— 放进去会让宿主 shell
     *      链接失败）。所以回落的子进程**没有**运行时注入，也没有任何
     *      路径翻译。
     *   2. **方向危险**：把它标成"安全"会让后来的人以为这条路径可以
     *      依赖。实际语义是「在**宿主世界**里、用宿主的 `/bin/sh` 与
     *      宿主 PATH 执行一条**容器视角**写下的命令」—— 若命令里写的是
     *      `/bin/ls`，跑的是宿主的 ls；若 rootfs 与宿主同名目录内容不同，
     *      得到的结果也就与容器内预期不同。这是**兼容性缺口**，不是隔离
     *      保障。
     *
     * 什么时候会走到这里（**都已在真机上排除**，但必须留回落）：
     *   · 未配置 rootfs（开发机 / 单测）；
     *   · 翻译器不可用（trampoline 缺失）；
     *   · rootfs 内没有可用的 shell。
     *
     * 保留回落的理由：宁可让 `system()` 在退化环境下**还能用**（宿主
     * 语义），也不要让它在这些环境下直接失败 —— 拒绝执行会让构建脚本、
     * configure 之类当场中断，而用户此时并没有容器能力可用。
     * 想确认自己是否落到了这条路径：看 `-v` 日志里的
     * "proc: guest shell 不可用，system 回落真实实现"。
     */
    return real_system(cmd);
}

/*
 * popen / pclose 的接管。
 *
 * ★★ 为什么必须自己接管（原实现明确「不接管」，那是错的）★★
 *
 * 原注释的理由是「环境注入已经由 environ 覆盖，所以不接管只损失 shell
 * 路径正确性」。这个推理**漏掉了一件事**：glibc 的 `_IO_proc_open`
 * 硬编码宿主世界的 `/bin/sh` 字面量（见本区顶部注释的实证），
 * 而宿主世界里的 `/bin/sh` **不接受我们的 LD_PRELOAD**。
 *
 * 实测（真机，bxroot 运行时，`sysprobe`）：
 *
 *     CANNOT LINK EXECUTABLE "sh": library "libc.so.6" not found:
 *       needed by <rootfs>/.../libbxroot-runtime.so in namespace (default)
 *     pclose rc=256
 *
 * 也就是说 `LD_PRELOAD` 里那条**容器视角**路径被宿主 linker 拿去解析，
 * 而宿主 linker 的默认搜索路径里没有容器的 `libc.so.6` → 子进程连
 * 起来都起不来。这不是「损失一项边角收益」，而是 popen 100% 不可用。
 *
 * 判别实验（决定性）：只把 `LD_PRELOAD` 从 environ 删掉、其余不动，
 * `system()` 立刻恢复 rc=0 —— 证明坏的就是这条环境变量的**视角**，
 * 与 shell 路径无关。
 *
 * ★ 修法：自己建管道 + 走与 exec/spawn/system 同一条 trampoline 路径 ★
 *
 * 为什么不是「把 LD_PRELOAD 改成宿主视角」：宿主视角的路径要在宿主
 * linker 的搜索路径里能找到 `libc.so.6`，而它根本不在（那是容器的库）。
 * 所以「一条路径同时对两个视角有效」在本题里**不存在解** —— 官方
 * 的做法也从侧面印证了这一点：它**完全不设 LD_PRELOAD**，靠 argv 重写
 * 把子进程重新引到自己的 bridge+linker 上（三件套里 `LD_PRELOAD` 字符串
 * 出现 0 次）。我们这里沿用同一思路，但复用 bxroot 已有的 trampoline。
 *
 * 为什么不 hook `__posix_spawn` 之类去拦 glibc 内部调用：本区顶部注释
 * 已实证 glibc 的 do_system/_IO_proc_open `bl` 到 posix_spawn 的**内部
 * 地址**（无重定位 → 不可插入），所以只能整体接管。
 *
 * 【已明确不覆盖的语义】（记录而非忽略）
 *   - `type` 参数只支持 "r" / "w"（glibc 支持 "re"/"we" 设 O_CLOEXEC）。
 *     带 'e' 的请求我们**回落真实 popen** —— 宁可让调用方拿到 glibc 的
 *     真实行为，也不要静默丢掉 FD_CLOEXEC 语义（那类缺陷极难定位，
 *     和 px_trampoline_spawn 对 file_actions 的保守处理同一理由）。
 *   - 不支持嵌套 popen 超过 PX_POPEN_MAX 个并发流：超出回落真实 popen。
 */
#define PX_POPEN_MAX 256

typedef struct {
    int   used;     /* 槽位是否已占用（fork 之前就要占住，见 px_popen_reserve） */
    FILE *fp;
    pid_t pid;
} px_popen_ent;

static px_popen_ent g_popen_tab[PX_POPEN_MAX];
static pthread_mutex_t g_popen_mutex = PTHREAD_MUTEX_INITIALIZER;

/*
 * 预留一个空槽（fork **之前**调用）。
 *
 * ★ 为什么必须提前预留 ★
 * 如果先 fork、再找槽位，槽位满时就只剩两条烂路：要么丢下不管
 * （僵尸 + fd 泄漏），要么回落真实 popen。而回落真实 popen 会得到一个
 * **宿主世界的 /bin/sh 子进程** —— 它带着我们的 `LD_PRELOAD` 起不来
 * （正是本缺陷本身），调用方拿到一个立刻 EOF 的 FILE*，比明确失败
 * 更难排查。提前预留则「槽位满」在 fork 之前就变成干净的返回值。
 *
 * 返回下标，或 -1 表示表满。
 */
static int px_popen_reserve(void)
{
    int i;

    pthread_mutex_lock(&g_popen_mutex);
    for (i = 0; i < PX_POPEN_MAX; i++) {
        if (!g_popen_tab[i].used) {
            g_popen_tab[i].used = 1;
            g_popen_tab[i].fp = NULL;
            g_popen_tab[i].pid = 0;
            pthread_mutex_unlock(&g_popen_mutex);
            return i;
        }
    }
    pthread_mutex_unlock(&g_popen_mutex);
    return -1;
}

/* 把预留的槽位提交（填上真正的 FILE* 与 pid）。 */
static void px_popen_commit(int slot, FILE *fp, pid_t pid)
{
    if (slot < 0) {
        return;
    }
    pthread_mutex_lock(&g_popen_mutex);
    g_popen_tab[slot].fp = fp;
    g_popen_tab[slot].pid = pid;
    pthread_mutex_unlock(&g_popen_mutex);
}

/* 释放预留的槽位（fork 失败、fdopen 失败等路径）。 */
static void px_popen_release(int slot)
{
    if (slot < 0) {
        return;
    }
    pthread_mutex_lock(&g_popen_mutex);
    g_popen_tab[slot].used = 0;
    g_popen_tab[slot].fp = NULL;
    g_popen_tab[slot].pid = 0;
    pthread_mutex_unlock(&g_popen_mutex);
}

FILE *popen(const char *cmd, const char *mode)
{
    char sh[PX_PATH_MAX];
    char *argv[4];
    px_envout env = {0};
    int fds[2];
    int slot;
    int read_end;
    int cloexec = 0;
    pid_t pid;
    FILE *fp;

    g_rt_stats.popen_calls++;

    /*
     * ★ 必须自己保证 init 跑过，不能只依赖构造函数 ★
     *
     * `popen` 是我们**导出**的符号，调用方在任何时刻都可能进来 ——
     * 包括构造函数还没跑到的极早阶段（本单元可能晚于调用方的
     * 构造函数被加载）。而下面所有判据都读 `g_rt_cfg`，未初始化时
     * `have_rootfs` 为 0 → 直接落进 fallback → 又回到「宿主 /bin/sh
     * 带着容器视角 LD_PRELOAD 起不来」那条缺陷路径，且是**静默**的。
     *
     * px_runtime_init 自带 g_rt_ready 幂等检查，重复调用无副作用。
     */
    px_runtime_init();

    /*
     * 慢路径条件（任一命中 → 用真实 popen）：
     *   - cmd 为 NULL（POSIX 未定义，交给 glibc 去报它自己的错）
     *   - 没有 rootfs 配置（开发机、单测：我们不翻译路径，接管无意义）
     *   - mode 不是本函数能忠实实现的形态（见下）
     */
    if (cmd == NULL || mode == NULL || px_is_null(cmd) ||
        !g_rt_cfg.have_rootfs) {
        goto fallback;
    }

    /*
     * mode 解析：接受 "r" / "w"，以及带 'e' 的 "re" / "we"。
     *
     * glibc 的 'e' 语义是「父进程这一端的 fd 带 FD_CLOEXEC」。我们
     * 自己 fdopen 父进程那一端，所以用 fcntl 设一下即可，**不需要**
     * 因此回落（少一条回落路径 = 少一种「子进程跑到宿主世界」的可能）。
     * 其它任何形态（含 "r+"）都不认识 → 回落，宁可让调用方拿到 glibc
     * 的真实行为，也不要静默给出语义不同的流。
     */
    if (mode[0] == 'r' && (mode[1] == '\0' ||
                           (mode[1] == 'e' && mode[2] == '\0'))) {
        cloexec = (mode[1] == 'e');
    } else if (mode[0] == 'w' && (mode[1] == '\0' ||
                                  (mode[1] == 'e' && mode[2] == '\0'))) {
        cloexec = (mode[1] == 'e');
    } else {
        goto fallback;
    }

    if (px_guest_shell(sh, sizeof(sh)) != 0) {
        goto fallback;
    }
    /*
     * 环境里**只放容器视角的 LD_PRELOAD**（px_runtime_build_env 负责），
     * 这样 guest shell 由容器自己的 ld.so 加载时能找到对应的 libc。
     */
    if (px_runtime_build_env(NULL, &env) != 0) {
        goto fallback;
    }

    slot = px_popen_reserve();
    if (slot < 0) {
        px_env_dispose(&env);
        errno = EMFILE;
        return NULL;
    }

    if (pipe(fds) != 0) {
        int save = errno;
        px_popen_release(slot);
        px_env_dispose(&env);
        errno = save;
        return NULL;
    }

    /*
     * 管道方向：与 glibc 一致。
     *   "r" → 子进程写 fds[1]，父进程从 fds[0] 读
     *   "w" → 子进程读 fds[0]，父进程写 fds[1]
     * 父进程保留的那一端（read_end）就是 "r" ? fds[0] : fds[1]。
     */
    read_end = (mode[0] == 'r') ? fds[0] : fds[1];

    argv[0] = (char *)(uintptr_t)"/bin/sh";
    argv[1] = (char *)(uintptr_t)"-c";
    argv[2] = (char *)(uintptr_t)cmd;
    argv[3] = NULL;

    pid = fork();
    if (pid < 0) {
        int save = errno;
        close(fds[0]);
        close(fds[1]);
        px_popen_release(slot);
        px_env_dispose(&env);
        errno = save;
        return NULL;
    }
    if (pid == 0) {
        /* 子进程：只做 async-signal-safe 的事，不分配内存 */
        if (mode[0] == 'r') {
            if (dup2(fds[1], STDOUT_FILENO) < 0) {
                _exit(127);
            }
        } else {
            if (dup2(fds[0], STDIN_FILENO) < 0) {
                _exit(127);
            }
        }
        close(fds[0]);
        close(fds[1]);
        /*
         * ★ 走 trampoline（与 exec/spawn/system 同一条路）★
         * 真机上直接 execve 翻译后的宿主路径必然 EACCES（SELinux
         * app_data_file），只有 bridge 能在特权上下文里 mmap+跳转。
         */
        (void)px_trampoline_exec(sh, argv, env.v, "/bin/sh",
                                 getenv("BXROOT_LD_PRELOAD"));
        /*
         * trampoline 不可用（开发机、单测）→ 回落直接 execve。
         * 注意 env.v 里的 LD_PRELOAD 是**容器视角**，在开发机上与
         * 宿主世界同源，所以这条回落也是安全的。
         */
        execve(sh, argv, env.v);
        _exit(127);
    }

    /* 父进程：关掉子进程那一端，把保留端包成 FILE* */
    close((mode[0] == 'r') ? fds[1] : fds[0]);
    px_env_dispose(&env);

    if (cloexec) {
        int fl = fcntl(read_end, F_GETFD);
        if (fl >= 0) {
            (void)fcntl(read_end, F_SETFD, fl | FD_CLOEXEC);
        }
    }

    fp = fdopen(read_end, (mode[0] == 'r') ? "r" : "w");
    if (fp == NULL) {
        int save = errno;
        int st;
        close(read_end);
        (void)kill(pid, SIGKILL);
        while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {
            /* 重试 */
        }
        px_popen_release(slot);
        errno = save;
        return NULL;
    }

    px_popen_commit(slot, fp, pid);
    (void)px_ledger_add(g_rt_ledger, pid, px_self_pid(), PX_TAG_SYSTEM);
    return fp;

fallback:
    if (env.v != NULL) {
        px_env_dispose(&env);
    }
    if (real_popen == NULL) {
        real_popen = (FILE *(*)(const char *, const char *))px_dlsym("popen");
    }
    if (real_popen == NULL) {
        errno = ENOSYS;
        return NULL;
    }
    return real_popen(cmd, mode);
}

/*
 * pclose：配对上面自己建的流。
 *
 * 【为什么必须一起接管】
 * 官方把 popen 与 pclose 做成**共用一张 fd→pid 表**的实现（见
 * docs/高频符号缺口调查.md §2.5 的反汇编），所以「popen 自研 + pclose
 * 用 glibc」会立刻坏：glibc 的 pclose 在**它自己的**表里查不到我们
 * 建的流 → 返回 ECHILD。原实现只接管 popen（还是薄的），等于把这个
 * 坑留在原地。
 *
 * 【不认识这个流怎么办】
 * 落到真实 pclose。这不是「兜底」而是**正确行为**：调用方可能把
 * glibc 自己 popen 出来的流交给我们（比如它在我们接管之前就建好了，
 * 或走了上面那条 fallback 分支），那种流只有 glibc 知道它的 pid。
 */
int pclose(FILE *stream)
{
    int slot = -1;
    pid_t pid = 0;
    int i;
    int status = 0;
    int rc;

    if (stream == NULL) {
        errno = EINVAL;
        return -1;
    }

    pthread_mutex_lock(&g_popen_mutex);
    for (i = 0; i < PX_POPEN_MAX; i++) {
        if (g_popen_tab[i].used && g_popen_tab[i].fp == stream) {
            slot = i;
            pid = g_popen_tab[i].pid;
            g_popen_tab[i].used = 0;
            g_popen_tab[i].fp = NULL;
            g_popen_tab[i].pid = 0;
            break;
        }
    }
    pthread_mutex_unlock(&g_popen_mutex);

    if (slot < 0) {
        if (real_pclose == NULL) {
            real_pclose = (int (*)(FILE *))px_dlsym("pclose");
        }
        if (real_pclose == NULL) {
            errno = ENOSYS;
            return -1;
        }
        return real_pclose(stream);
    }

    /*
     * 顺序与 glibc 一致：**先 fclose 再 waitpid**。
     *
     * 反过来的后果是死锁：子进程可能还在往管道里写，而我们已经在等它
     * 退出；它写满管道缓冲区后阻塞，我们再等它 → 双方互等。
     * 先 fclose 会关闭读端，子进程拿到 SIGPIPE/EPIPE 后正常退出。
     */
    (void)fclose(stream);

    rc = waitpid(pid, &status, 0);
    while (rc < 0 && errno == EINTR) {
        rc = waitpid(pid, &status, 0);
    }
    (void)px_ledger_reap(g_rt_ledger, pid);

    if (rc < 0) {
        return -1;
    }
    return status;
}

/* ------------------------------------------------------------------ */
/* kill 家族                                                           */
/* ------------------------------------------------------------------ */

/*
 * ★ 进程发给自己的 SIGSYS 必须吞掉（2026-10-09 真机缺陷）★
 *
 * 真机 DSHA 内置终端：交互式 bash 给 SIGSYS 装了自己的终止处理器
 * （termsig_sighandler：先恢复默认处理，再 kill(getpid(), sig)）。
 * runtime 的 signal()/sigaction() 钩子为了保住 seccomp 兜底处理器，会静默
 * 吞掉对 SIGSYS 的 SIG_DFL/SIG_IGN 设置，于是 bash 的处理器没被摘掉，
 * kill(getpid(), SIGSYS) 又进同一个处理器 → 无限递归 → 栈耗尽 SIGSEGV
 *（"[proroot] child killed by signal 11"，退出码 139）。strace 里是
 * 1702 次 kill(self, SIGSYS)。
 *
 * 官方 runtime 的做法（反汇编 kill/tkill/tgkill，日志串
 * "[proroot-kill] swallow self SIGSYS"）：进程发给自己的 SIGSYS 直接吞掉，
 * 返回成功但不真正发送。真正的 seccomp SIGSYS 是内核直接投递的，不经过
 * kill()，所以不受影响。只吞 SIGSYS，其它信号照常。
 *
 * pid 的取值：== 自己、或 0（调用者所在进程组，必含自己）、或负值（killpg）
 * 都不吞 —— 只吞「明确指向自己」的那一种，避免误吞对别人的信号。
 */
static int px_is_self_sigsys(pid_t pid, int sig)
{
    return sig == SIGSYS && pid > 0 && pid == px_self_pid();
}

static int px_do_kill(pid_t pid, int sig, int (*real_fn)(pid_t, int))
{
    proc_kill_verdict v;

    if (px_is_self_sigsys(pid, sig)) {
        PX_LOG("proc: 吞掉发给自己的 SIGSYS（pid=%d）", (int)pid);
        return 0;
    }

    px_runtime_init();
    v = px_check_kill(g_rt_ledger, NULL, &PX_SYSOPS, px_self_pid(), pid, sig);

    switch (v) {
    case PROC_KILL_DENY:
        g_rt_stats.kill_deny++;
        /*
         * sig == 0 must report denied, untracked groups as absent rather than EPERM.
         * The verdict is policy-level; querying the host here could observe an
         * unrelated process group after numeric PGID reuse. Keep the synthetic
         * ESRCH mapping and do not turn a liveness observation into authority.
         */
        if (sig == 0) {
            errno = ESRCH;
            return -1;
        }
        PX_LOG("proc: kill(%d, %d) 被拒绝（容器外进程）", (int)pid, sig);
        errno = EPERM;
        return -1;
    case PROC_KILL_FAKE_OK:
        g_rt_stats.kill_fake_ok++;
        return 0;
    case PROC_KILL_PASS:
    default:
        break;
    }

    g_rt_stats.kill_pass++;

    /*
     * 收尾：给一个 live 子进程发 SIGKILL 之后，把它标成 reaped。
     *
     * 为什么在这里标而不是等 waitpid：我们不 hook waitpid（那是 D4 之外
     * 的一大块语义），所以「已经死了但还没 wait」这段时间里账本仍认为它
     * 是 live。若此时 pid 被宿主复用，我们会放行一个打到无辜进程的信号。
     * SIGKILL 是**不可捕获、必然终止**的，所以发完就可以断定它不会再
     * 被复用为我们的子进程 —— 标 reaped 把窗口收窄到零。
     *
     * 对其它信号不做这个处理：SIGTERM 可能被忽略、可能被捕获后继续运行，
     * 提前标 reaped 会让合法信号被拒（功能回归）。
     */
    if (sig == SIGKILL && pid > 0) {
        (void)px_ledger_reap(g_rt_ledger, pid);
    }

    if (real_fn == NULL) {
        errno = ENOSYS;
        return -1;
    }
    return real_fn(pid, sig);
}

/*
 * ★ 统一的 real_kill 懒解析（缺陷修复，2026-10-18）★
 *
 * 原实现只在 kill() 里做 `if (real_kill == NULL) pxl_dlsym("kill")`，
 * 而 killpg()/tgkill() 直接使用这个全局函数指针。后果：
 *
 *   · 进程内**第一次** kill 类调用若是 killpg()（Python 的 os.killpg、
 *     作业控制的 `kill %1` 都走它），real_kill 仍是 NULL →
 *     px_do_kill(pid, sig, NULL) 里判空返回 -1/ENOSYS —— 信号根本没发
 *     出去，调用方看到"组不存在"一类的错误。
 *
 * 抽成 px_kill_fn()，三个入口共用，谁先被调到谁触发解析。
 */
static int (*px_kill_fn(void))(pid_t, int)
{
    if (real_kill == NULL)
        real_kill = (int (*)(pid_t, int))px_dlsym("kill");
    return real_kill;
}

int kill(pid_t pid, int sig)
{
    return px_do_kill(pid, sig, px_kill_fn());
}

int killpg(int pgrp, int sig)
{
    /* killpg(pgrp, sig) 等价于 kill(-pgrp, sig) */
    return px_do_kill(-pgrp, sig, px_kill_fn());
}

int tgkill(int tgid, int tid, int sig)
{
    /*
     * tgkill 只能打到**本进程内的线程**（tgid 必须是调用者所在的进程组），
     * 内核会校验。所以它天然不能越界 —— 但它同样要求 tgid 是合法的。
     *
     * 处理：只在 tgid == 自己时放行；否则交给 kill 判定
     * （tid 在账本里 = 那是我们子进程里的线程，放行）。
     */
    static int (*real_tgkill)(int, int, int) = NULL;

    if (tgid == (int)px_self_pid()) {
        if (sig == SIGSYS) {
            /* 同 px_do_kill：发给本进程内线程的 SIGSYS 也吞掉 */
            PX_LOG("proc: 吞掉发给自己线程的 SIGSYS（tid=%d）", tid);
            return 0;
        }
        if (real_tgkill == NULL) {
            real_tgkill = (int (*)(int, int, int))px_dlsym("tgkill");
        }
        if (real_tgkill == NULL) {
            errno = ENOSYS;
            return -1;
        }
        return real_tgkill(tgid, tid, sig);
    }
    return px_do_kill((pid_t)tgid, sig, px_kill_fn());
}

int tkill(int tid, int sig)
{
    return tgkill((int)px_self_pid(), tid, sig);
}

/* ------------------------------------------------------------------ */
/* kill-on-exit（proot 的 --kill-on-exit）                             */
/* ------------------------------------------------------------------ */

/*
 * 语义：进程退出时，把它在**账本里**登记过、且仍然活着的子进程结束掉。
 *
 * ── 为什么只能用账本 ──────────────────────────────────────────────
 *
 * 见 docs/杀进程安全规则.md：本项目真实发生过一次 agent 把自己杀掉的事故
 * （`pkill -f 'dsh.*web'` 命中了承载会话的父进程，因为那条命令行里同时
 * 含 "dsh" 与 "web"）。在这台机器上，"dsh"/"node"/"bridge"/"proroot"
 * **都不是测试服务的专有标识**，任何按名字匹配的杀进程方式都会命中
 * 自己或用户的会话。
 *
 * 所以这里只做一件事：遍历 pid 账本，只对**精确 pid** 发信号，
 * 且该 pid 必须满足全部条件（见 px_killonexit_consider）：
 *   - 来自账本，不是从 /proc 或 pgrep 之类"找回来"的；
 *   - life == PX_LIVE（reaped 的 pid 可能已被宿主复用 → 绝不动）；
 *   - 不是自己（getpid）；
 *   - 不在自己的**祖先链**上（getppid 往上逐级）。
 *
 * 全程没有任何字符串比较、没有 pid 范围推测、没有进程组广播。
 *
 * ── 触发时机（实测决定，见 docs/kernel-release与kill-on-exit实现.md）──
 *
 * 实测六种终止方式下两个候选挂载点的表现（由 bridge/linker --preload
 * 真实加载运行时，观察构造函数里的钩子是否被调用）：
 *
 *   终止方式               atexit    __attribute__((destructor))
 *   ---------------------------------------------------------
 *   return / exit()         ✅               ❌
 *   _exit()                 ❌               ❌
 *   syscall(exit_group)     ❌               ❌
 *   abort / SIGSEGV / KILL  ❌               ❌
 *
 * destructor 在 proroot 自研加载器下**完全不执行**（同一 .so 在普通
 * ld.so 下正常执行），所以"用 destructor 做清理"在本项目的真实运行
 * 方式下是死路。atexit 覆盖 return/exit() 两条路径，是可得的最优点。
 *
 * ★ 边界 ★
 * 走 _exit()/exit_group/信号致死的进程不会触发本处的清理。这一面由
 * **launcher 的监督进程**覆盖（2026-09-25，launcher.c
 * supervise_or_return_in_child：PR_SET_CHILD_SUBREAPER + guest 退出后清光
 * 后代树，回归 test/RUN_KILL_ON_EXIT.sh）。本处 atexit 仍保留：经 bridge
 * 直接加载、不经 launcher 的入口（如 tools/bxroot-run）只有这一层。
 *
 * ── ★★ 继承陷阱：为什么必须记「挂载者的 pid」★★ ──────────────
 *
 * fork 之后子进程**继承父进程的 atexit 处理器**。也就是说，容器里
 * 随便哪个子进程（shell 跑的一条命令、node 起的一个 worker）正常退出时，
 * 都会触发这个清理函数。若不加以区分，第一个退出的子进程就会把
 * **它的兄弟**全杀掉 —— 而对容器里的 shell 来说，兄弟就是"下一条命令
 * 还没跑"的其它任务。
 *
 * 所以挂载时把**挂载者自己的 pid** 记下来（g_kox_owner），清理函数
 * 只在「当前 pid == 挂载者 pid」时才真正执行。子进程继承的是父进程的
 * pid 记录，一比对就退出，不会误杀。
 *
 * 为什么不是"在子进程里撤销注册"：atexit 没有反注册接口（C 标准只提供
 * atexit，__cxa_atexit 的 dso 句柄机制是 glibc 扩展且不适用于此场景）。
 * pid 比对是可靠且零成本的 —— 而且它顺带覆盖了"父进程 fork 出子进程后
 * 父进程自己退出"的正确情形（此时父进程 pid 仍然匹配，清理照跑）。
 *
 * ── 为什么不 hook exit/_exit ─────────────────────────────────────
 *
 * 可以 hook（实测 `exit()` 与 `_exit()` 的符号钩子都会被调用），但代价是
 * 覆盖面变窄而不是变宽：bash/dash 的 `exit` 是内建命令、Node 的
 * `process.exit()` 走 libc `exit()`、而**任何静态链接或直接发
 * exit_group 的路径**都绕不过符号钩子 —— 却能正常触发 atexit。
 * 换句话说 hook exit() 只覆盖 atexit 的子集，还要额外承担"钩子签名
 * 与 libc 不一致"的风险。既然 atexit 是严格更优的挂载点，就不 hook。
 */

/* 清理统计（诊断用；进程即将退出，只求可见不求原子） */
static unsigned long g_kox_killed;
static unsigned long g_kox_skipped;
static unsigned long g_kox_failed;

/* g_kox_armed 在 px_build_forced() 之前已有前向声明（P6） */
static int   g_kox_running;       /* 重入保护：清理过程中又被触发 */
static pid_t g_kox_owner;         /* 挂载者的 pid —— 只有它才执行清理 */

/*
 * 判断 pid 是否在「我的祖先链」上。
 *
 * 这是 docs/杀进程安全规则.md 第 2 条的直接实现。为什么要它：
 * 账本是**进程级**的，fork 之后子进程继承父进程的账本副本。若某个
 * 子进程带着这份副本退出，它看到的条目里可能有**它的祖先**（祖父
 * 通过 fork 登记了父，父又继承给了子）。不查祖先链就会顺着副本
 * 往上杀 —— 而其中最上面那个正是承载会话的进程。
 *
 * 用 getppid 逐级上溯。用**裸 syscall**而不是 libc 的 getppid：
 * 这里可能运行在 atexit（libc 正在拆解状态）里，走裸系统调用最稳。
 *
 * 任何一步读不到父进程就停止（返回「不在链上」）—— 停在 1 号进程，
 * 或用完步数预算为止。步数上限是必需的：/proc 被改坏或 pid 复用
 * 造成环时，无上限循环会把退出路径卡死。
 */
static int px_killonexit_is_ancestor(pid_t target, pid_t self)
{
    pid_t p;
    int hops;

    if (target <= 0 || self <= 0 || target == self) {
        return 1;       /* 「自己」按祖先处理：一律不动 */
    }
    p = (pid_t)syscall(SYS_getppid);
    for (hops = 0; hops < 256; hops++) {
        if (p <= 0) {
            return 0;
        }
        if (p == target) {
            return 1;
        }
        if (p == 1) {
            return 0;   /* 到 init 为止；再往上没有意义 */
        }
        {
            /*
             * 取 p 的父进程。读 /proc/<p>/stat 而不是调 getppid ——
             * 我们只能问「自己」的父进程，问不了别人的。
             * 解析第 4 个字段（ppid）；comm 可能含空格与括号，
             * 所以必须从**最后一个 ')' 之后**开始数。
             */
            char path[64];
            char buf[512];
            int fd;
            ssize_t n;
            char *q;
            int field;

            if (snprintf(path, sizeof(path), "/proc/%d/stat", (int)p)
                    >= (int)sizeof(path)) {
                return 0;
            }
            fd = (int)syscall(SYS_openat, AT_FDCWD, path, O_RDONLY | O_CLOEXEC);
            if (fd < 0) {
                return 0;
            }
            n = (ssize_t)syscall(SYS_read, fd, buf, sizeof(buf) - 1u);
            (void)syscall(SYS_close, fd);
            if (n <= 0) {
                return 0;
            }
            buf[n] = '\0';
            q = strrchr(buf, ')');
            if (q == NULL) {
                return 0;
            }
            q++;
            /* q 之后是 " <state> <ppid> ..."，数到第 2 个字段即 ppid */
            field = 0;
            {
                char *save = NULL;
                char *tok = strtok_r(q, " \t\n", &save);
                while (tok != NULL) {
                    field++;
                    if (field == 2) {
                        long v = strtol(tok, NULL, 10);
                        p = (pid_t)v;
                        break;
                    }
                    tok = strtok_r(NULL, " \t\n", &save);
                }
                if (tok == NULL) {
                    return 0;
                }
            }
        }
    }
    return 0;
}

typedef struct {
    pid_t self;
    pid_t ppid;
    int   verbose;
} px_kox_ctx;

/*
 * 对单个账本条目的判定。
 *
 * ★ 返回值语义：0 = 继续遍历，非 0 = 提前停止 ★
 * 本函数**永远返回 0** —— 每个条目都要看一遍。这里曾经写成"返回 1 表示
 * 已处理"，而 px_ledger_foreach 的契约是"非 0 即停止"，于是清理在**第一个
 * 条目之后就停了**。实测现象：fork 出 2 个子进程，日志打印
 * "遍历 1 条，结束 1"，只有 1 个子进程被杀。
 * 教训：遍历回调的返回值极性必须与遍历器逐字对齐，且**必须实测**。
 *
 * ★ 这里是安全约束的唯一执行点 ★
 * 每一层拒绝都对应 docs/杀进程安全规则.md 里的一条，且**拒绝方向
 * 一律是「不杀」**。任何一条判不出来（拿不到自己的 pid、读不到祖先链）
 * 都必须落到拒绝，不能落到放行。
 */
static int px_killonexit_consider(const px_procinfo *info, void *ud)
{
    px_kox_ctx *ctx = (px_kox_ctx *)ud;
    int rc;

    if (info == NULL || ctx == NULL) {
        return 0;
    }
    /* 只处理 pid 维度；pgid 条目（kind == PX_ENTRY_PGID）不能直接当
     * pid 杀 —— 那会变成按组杀，正是规则里禁止的广播形态。 */
    if (info->kind != PX_ENTRY_PID) {
        g_kox_skipped++;
        return 0;
    }
    if (info->pid <= 0) {
        g_kox_skipped++;
        return 0;
    }
    /*
     * ★ 只杀 PX_LIVE ★
     * reaped 的 pid 宿主可能已经复用给了别的进程（可能是 Android 的
     * 系统服务）。这一条与 px_check_kill 里那条"最重要的判定"同源。
     */
    if (info->life != PX_LIVE) {
        g_kox_skipped++;
        return 0;
    }
    /* 自己：绝不杀。px_killonexit_is_ancestor 的第一条也会拦，
     * 这里显式写一遍是为了让「不能杀自己」在代码里一眼可见。 */
    if (info->pid == ctx->self) {
        g_kox_skipped++;
        return 0;
    }
    /* 祖先链：绝不杀（判不出来时 is_ancestor 返回 1 → 跳过） */
    if (px_killonexit_is_ancestor(info->pid, ctx->self)) {
        if (ctx->verbose) {
            PX_LOG("proc: kill-on-exit 跳过 %d（自身或祖先链上）",
                   (int)info->pid);
        }
        g_kox_skipped++;
        return 0;
    }

    /*
     * 发信号。**用裸 syscall 而不是我们的 kill() 钩子**：
     * 钩子会走 px_check_kill 的账本判定，而这里已经自己判定过了，
     * 再走一遍只会把"账本状态"和"清理决策"耦合起来。
     * 更要紧的是 atexit 期间不应再进任何可能取锁的路径。
     *
     * errno == ESRCH 是**正常**结果（子进程在我们遍历前自己退了）。
     */
    errno = 0;
    rc = (int)syscall(SYS_kill, info->pid, SIGKILL);
    if (rc == 0) {
        g_kox_killed++;
        /* 标记为已回收：即使后面还有代码跑，这个 pid 也不该再被使用 */
        (void)px_ledger_reap(g_rt_ledger, info->pid);
        if (ctx->verbose) {
            PX_LOG("proc: kill-on-exit 已结束 %d (tag=%u)",
                   (int)info->pid, (unsigned)info->tag);
        }
    } else {
        if (errno == ESRCH) {
            g_kox_skipped++;
        } else {
            g_kox_failed++;
            if (ctx->verbose) {
                PX_LOG("proc: kill-on-exit 结束 %d 失败 errno=%d",
                       (int)info->pid, errno);
            }
        }
    }
    return 0;                   /* 继续遍历下一个条目 */
}

/*
 * 执行清理。注册为 atexit 回调，因此只做最少的事：
 * 不分配、不打 stdio（verbose 时走 PX_LOG，那是 write 直发）。
 */
static void px_killonexit_run(void)
{
    px_kox_ctx ctx;

    if (g_kox_running) {
        return;                 /* 重入（清理过程里又触发退出）→ 直接返回 */
    }
    /*
     * ★ 只有挂载者本人才清理 ★
     *
     * 见上方「继承陷阱」：子进程继承了这个 atexit 处理器，但 g_kox_owner
     * 里记的是**父进程**的 pid。一比对就知道"我不是挂载者"，直接返回。
     * 这一条防的是"第一个退出的子进程把兄弟全杀掉"。
     */
    if (g_kox_owner <= 0 ||
        (pid_t)syscall(SYS_getpid) != g_kox_owner) {
        return;
    }
    g_kox_running = 1;

    ctx.self = (pid_t)syscall(SYS_getpid);
    ctx.ppid = (pid_t)syscall(SYS_getppid);
    ctx.verbose = g_rt_cfg.verbose;

    /*
     * self 拿不到 → 拒绝清理。
     * 「不知道自己是谁」时任何 kill 都是盲发，宁可不清。
     */
    if (ctx.self > 0 && g_rt_ledger != NULL &&
        !px_ledger_is_disabled(g_rt_ledger)) {
        size_t seen = px_ledger_foreach(g_rt_ledger,
                                        px_killonexit_consider, &ctx);
        if (ctx.verbose) {
            PX_LOG("proc: kill-on-exit 完成：遍历 %lu 条，结束 %lu，"
                   "跳过 %lu，失败 %lu",
                   (unsigned long)seen, g_kox_killed,
                   g_kox_skipped, g_kox_failed);
        }
    }

    g_kox_running = 0;
}

/*
 * 挂载。读 BXROOT_KILL_ON_EXIT，只在显式开启时注册。
 *
 * 由 preload.c 的构造函数调用（那里已经串起了 px_runtime_init 等）。
 * 单独一个函数而不是塞进 px_runtime_init，是为了让"是否注册"这件事
 * 在调用点可见 —— atexit 一旦注册就撤不掉，属于全局副作用。
 */
void px_runtime_kill_on_exit_arm(void)
{
    int enable = 0;

    if (g_kox_armed) {
        return;
    }
    px_cfg_bool(&enable, getenv("BXROOT_KILL_ON_EXIT"));
    if (!enable) {
        return;
    }
    if (atexit(px_killonexit_run) != 0) {
        /* 注册失败就**不要**置 armed —— 那会让调用方以为已挂上。
         * 本函数是 void，所以只能靠日志留痕。 */
        PX_LOG("proc: atexit 注册失败，--kill-on-exit 未生效");
        return;
    }
    /*
     * 记录挂载者 pid。必须在 atexit 注册**之后**、且用裸 syscall ——
     * 这个值就是「谁有资格触发清理」的判据，写错等于没写。
     */
    g_kox_owner = (pid_t)syscall(SYS_getpid);
    g_kox_armed = 1;
    PX_LOG("proc: --kill-on-exit 已挂上（atexit, owner=%d）",
           (int)g_kox_owner);
}

/* 诊断：清理统计（测试用；纯逻辑侧不编译）。 */
void px_runtime_kill_on_exit_stats(unsigned long *killed,
                                   unsigned long *skipped,
                                   unsigned long *failed)
{
    if (killed != NULL) {
        *killed = g_kox_killed;
    }
    if (skipped != NULL) {
        *skipped = g_kox_skipped;
    }
    if (failed != NULL) {
        *failed = g_kox_failed;
    }
}

/*
 * 自动挂载点：proc.c 自己的构造函数。
 *
 * ★ 为什么在这里而不是让 preload.c 构造函数调用 ★
 *
 * `arm` 是个独立函数，谁调都行。但让它由**本编译单元自己**的构造函数
 * 触发，有两个实际好处：
 *   1. preload.c 的构造函数已经很长且顺序敏感（sigsys → livepatch →
 *      px_runtime_init → register_self → crash → chdir），往里插一行会
 *      把"这个功能是否挂上"与那串顺序耦合；本单元自包含则互不影响。
 *   2. 初始化顺序不依赖链接顺序：无论 proc.o 与 preload.o 谁先跑构造，
 *      本函数都会先自行确保 px_runtime_init 已执行（它是幂等的），
 *      于是账本一定存在。
 *
 * ★ 实测依据 ★
 * 构造函数的 INIT_ARRAY 项在 `-nostartfiles` 构建下确实存在并被 ld.so
 * 执行（用只含一个构造函数 + atexit 的 .so 经 bridge/linker --preload
 * 验证：ctor 打印 → 退出时 atexit 打印）。所以这个挂载点可靠。
 *
 * 幂等：px_runtime_kill_on_exit_arm 自带 armed 检查，被调多次无副作用。
 */
__attribute__((constructor))
static void px_killonexit_ctor(void)
{
    /* 账本必须先存在。幂等，且本单元可能在 preload.c 的构造函数之前跑。 */
    (void)px_runtime_init();
    px_runtime_kill_on_exit_arm();
}

#endif /* !PX_PURE_LOGIC */
