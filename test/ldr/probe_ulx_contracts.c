/*
 * Pure ULX contract fixture.  Build with:
 *   cc -std=c11 -Wall -Wextra -Werror -Wno-unused-function \
 *     test/ldr/probe_ulx_contracts.c -o /tmp/probe_ulx_contracts
 * This includes only the helpers under test.  The reservation test supplies a
 * mock release callback and never calls mmap/munmap or executes a guest image.
 */
#define ULX_CONTRACT_TEST 1
#include "../../src/ldr/ulx.c"

static unsigned mock_release_calls;
static void *mock_release_addr;
static size_t mock_release_len;

static int mock_release(void *addr, size_t length)
{
    mock_release_calls++;
    mock_release_addr = addr;
    mock_release_len = length;
    return 0;
}

static unsigned long mock_aux_value(unsigned long type)
{
    return type == AT_SECURE ? 1UL : 0UL;
}

#define CHECK(cond, message) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL: %s\n", message); \
        return 1; \
    } \
} while (0)

int main(void)
{
    unsigned long av[64] = {0};
    ulx_image img = { .base = 0, .entry = 0x2000, .phdr = 0x1000, .phnum = 3 };
    unsigned long expected = 0x10000UL;
    void *unexpected = (void *)0x20000UL;
    int na, rc, i, secure_count = 0;

    rc = ulx_check_fixed_reservation((void *)expected, expected, 0x3000,
                                     mock_release);
    CHECK(rc == 0, "exact ET_EXEC reservation should be accepted");
    CHECK(mock_release_calls == 0, "exact reservation must not be released");

    errno = 0;
    rc = ulx_check_fixed_reservation(unexpected, expected, 0x3000, mock_release);
    CHECK(rc == -1, "unexpected reservation address must be rejected");
    CHECK(errno == EEXIST, "unexpected reservation should report EEXIST");
    CHECK(mock_release_calls == 1, "unexpected reservation must be released once");
    CHECK(mock_release_addr == unexpected, "release mock must receive actual address");
    CHECK(mock_release_len == 0x3000, "release mock must receive reservation length");

    na = ulx_build_auxv(av, &img, 0x3000, 0x4000, mock_aux_value);
    CHECK(na > 0 && na <= (int)(sizeof av / sizeof av[0]),
          "auxv builder must stay within its output array");
    CHECK(av[na - 2] == AT_NULL && av[na - 1] == 0,
          "auxv must end with AT_NULL");
    for (i = 0; i < na; i += 2) {
        if (av[i] == AT_SECURE) {
            secure_count++;
            CHECK(av[i + 1] == 1, "AT_SECURE must preserve the injected secure value");
        }
    }
    CHECK(secure_count == 1, "auxv must contain exactly one AT_SECURE");

    puts("ULX_CONTRACTS_PASS");
    return 0;
}
