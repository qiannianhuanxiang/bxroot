/* Pure ledger fault injection: no fork, process lookup, or signal calls. */
#define PX_PURE_LOGIC 1
#include "proc.h"

#include <stdio.h>
#include <stdlib.h>

struct allocator {
    int fail;
    unsigned failures;
    unsigned live;
};

static void *fault_calloc(void *opaque, size_t n, size_t size)
{
    struct allocator *a = opaque;
    if (a->fail) {
        ++a->failures;
        return NULL;
    }
    void *p = calloc(n, size);
    if (p != NULL)
        ++a->live;
    return p;
}

static void fault_free(void *opaque, void *p)
{
    struct allocator *a = opaque;
    if (p != NULL)
        --a->live;
    free(p);
}

#define REQUIRE(expr) do { \
    if (!(expr)) { \
        fprintf(stderr, "ledger pressure:%d: %s\n", __LINE__, #expr); \
        exit(1); \
    } \
} while (0)

static void require_live(px_ledger *l, pid_t key, px_entry_kind kind)
{
    px_procinfo info;
    REQUIRE(px_ledger_get(l, key, kind, &info) == PX_OK);
    REQUIRE(info.pid == key && info.kind == kind && info.life == PX_LIVE);
}

static void check_eligible_entry(void)
{
    struct allocator a = {0};
    const px_alloc ops = { .ud = &a, .calloc = fault_calloc, .free = fault_free };
    px_ledger *l = px_ledger_create(4, &ops);
    REQUIRE(l != NULL && px_ledger_eviction_enabled(l));
    REQUIRE(px_ledger_add(l, 101, 0, PX_TAG_FORK) == PX_OK);
    REQUIRE(px_ledger_add(l, 102, 0, PX_TAG_FORK) == PX_OK);
    REQUIRE(px_ledger_add(l, 103, 0, PX_TAG_FORK) == PX_OK);
    REQUIRE(px_ledger_reap(l, 102) == PX_OK);

    a.fail = 1;
    puts("LEDGER_PRESSURE phase=insert_after_growth_failure eligible=reaped");
    fflush(stdout);
    REQUIRE(px_ledger_add(l, 104, 0, PX_TAG_FORK) == PX_OK);
    REQUIRE(a.failures == 1);
    REQUIRE(px_ledger_count(l) == 3 && px_ledger_capacity(l) == 4);
    REQUIRE(px_ledger_has(l, 102, PX_ENTRY_PID) == 0);
    require_live(l, 101, PX_ENTRY_PID);
    require_live(l, 103, PX_ENTRY_PID);
    require_live(l, 104, PX_ENTRY_PID);
    REQUIRE(px_ledger_evict(l, 4) == 0);
    px_ledger_destroy(l);
    REQUIRE(a.live == 0);
}

static void check_full_live_table(void)
{
    struct allocator a = {0};
    const px_alloc ops = { .ud = &a, .calloc = fault_calloc, .free = fault_free };
    px_ledger *l = px_ledger_create(4, &ops);
    REQUIRE(l != NULL);
    for (pid_t key = 201; key <= 203; ++key)
        REQUIRE(px_ledger_add(l, key, 0, PX_TAG_FORK) == PX_OK);

    a.fail = 1;
    /* Growth fails, but adding the fourth entry can still use the last slot. */
    REQUIRE(px_ledger_add_pgid(l, 204, PX_TAG_UNKNOWN) == PX_OK);
    puts("LEDGER_PRESSURE phase=insert_into_full_table eligible=none");
    fflush(stdout);
    REQUIRE(px_ledger_add_pgid(l, 205, PX_TAG_UNKNOWN) == PX_EFULL);
    REQUIRE(a.failures == 2);
    REQUIRE(px_ledger_count(l) == 4 && px_ledger_capacity(l) == 4);
    REQUIRE(px_ledger_has(l, 205, PX_ENTRY_PGID) == 0);
    for (pid_t key = 201; key <= 203; ++key)
        require_live(l, key, PX_ENTRY_PID);
    require_live(l, 204, PX_ENTRY_PGID);

    a.fail = 0;
    REQUIRE(px_ledger_add_pgid(l, 205, PX_TAG_UNKNOWN) == PX_OK);
    REQUIRE(px_ledger_count(l) == 5 && px_ledger_capacity(l) == 8);
    require_live(l, 205, PX_ENTRY_PGID);
    require_live(l, 204, PX_ENTRY_PGID);
    px_ledger_destroy(l);
    REQUIRE(a.live == 0);
}

int main(void)
{
    check_eligible_entry();
    check_full_live_table();
    puts("RESULT: PASS ledger pressure");
    return 0;
}
