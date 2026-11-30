/* SPDX-License-Identifier: MIT
 *
 * Tests of loader/src/input_ring.c (in_ring_read) on the PC, with rings laid
 * out as hid's keyboard ring is (libounce's HidKeyboardLifo: a header of
 * four u64, then 17 entries of a sampling number and a 48-byte state):
 *
 *   cc -O2 -Wall -pthread -Iloader/src -o build/input-ring-test tests/input-ring-test.c loader/src/input_ring.c
 *   build/input-ring-test
 *
 * tests/input-test.sh builds and runs it. The cases: a full ring that has
 * wrapped, a partly filled one, max smaller than the count, a gap in the
 * numbers (where libounce's _hidGetStates would start over for ever: here
 * the newer side comes back), an entry out of step with the one after it,
 * a newest entry that a thread rewrites all the time (every call comes
 * back), and a ring whose count and tail are out of range.
 */
#include "input.h"

#include <pthread.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

typedef struct {
    uint64_t sampling_number, modifiers, keys[4];
} kstate;
typedef struct {
    uint64_t sampling_number;
    kstate state;
} kentry;
typedef struct {
    uint64_t unused, buffer_count, tail, count;
    kentry storage[17];
} kring;

static int g_pass, g_fail;

#define CHECK(cond, ...)                                \
    do {                                                \
        if (cond) {                                     \
            g_pass++;                                   \
        } else {                                        \
            g_fail++;                                   \
            printf("FAIL %s:%d: ", __func__, __LINE__); \
            printf(__VA_ARGS__);                        \
            printf("\n");                               \
        }                                               \
    } while (0)

/* Samples first .. last written in turn, as hid writes them. */
static void fill(kring *r, uint64_t first, uint64_t last)
{
    memset(r, 0, sizeof(*r));
    r->buffer_count = 17;
    uint64_t tail = 16;
    for (uint64_t sn = first; sn <= last; sn++) {
        tail = (tail + 1) % 17;
        r->storage[tail].sampling_number = sn;
        r->storage[tail].state.sampling_number = sn;
        r->storage[tail].state.keys[0] = sn * 3;
        if (r->count < 17)
            r->count++;
    }
    r->tail = tail;
}

static size_t rd(const kring *r, kstate *out, size_t max)
{
    return in_ring_read(&r->tail, &r->count, r->storage, 17, sizeof(kentry), offsetof(kentry, state),
                        sizeof(kstate), offsetof(kstate, sampling_number), out, max);
}

static void wrapped(void)
{
    kring r;
    kstate out[17];
    fill(&r, 1, 40);
    size_t n = rd(&r, out, 17);
    CHECK(n == 17, "a full ring gives 17, not %zu", n);
    int ok = 1;
    for (size_t i = 0; i < n; i++)
        ok &= out[i].sampling_number == 40 - i && out[i].keys[0] == (40 - i) * 3;
    CHECK(ok, "newest first, 40 down to 24, the states with them");
}

static void partial(void)
{
    kring r;
    kstate out[17];
    fill(&r, 100, 104);
    size_t n = rd(&r, out, 17);
    CHECK(n == 5 && out[0].sampling_number == 104 && out[4].sampling_number == 100, "5 samples: %zu", n);
    n = rd(&r, out, 2);
    CHECK(n == 2 && out[0].sampling_number == 104 && out[1].sampling_number == 103, "max 2: %zu", n);
    fill(&r, 1, 0);
    CHECK(rd(&r, out, 17) == 0, "an empty ring gives nothing");
}

static void gap(void)
{
    kring r;
    kstate out[17];
    fill(&r, 1, 30);
    /* The ring's numbers jump: 30 29 28 then 20 (as a ring that is not
     * strictly consecutive would). */
    size_t i3 = (r.tail + 17 - 3) % 17;
    r.storage[i3].sampling_number = r.storage[i3].state.sampling_number = 20;
    size_t n = rd(&r, out, 17);
    CHECK(n == 3 && out[0].sampling_number == 30 && out[2].sampling_number == 28,
          "a gap ends the read, the newer side kept: %zu", n);
    /* Numbers that grow by 2 everywhere: one sample a frame. */
    for (int k = 0; k < 17; k++)
        r.storage[k].sampling_number = r.storage[k].state.sampling_number *= 2;
    n = rd(&r, out, 17);
    CHECK(n == 1 && out[0].sampling_number == 60, "a ring that counts by 2 gives its newest: %zu", n);
}

/* A writer that never stops rewriting the newest entry (its number
 * changes between the two looks at it, every time or nearly). */
static kring g_hot;
static volatile int g_hot_stop;
static void *hot_writer(void *arg)
{
    (void)arg;
    uint64_t sn = 1000;
    while (!g_hot_stop) {
        __atomic_store_n(&g_hot.storage[g_hot.tail].sampling_number, ++sn, __ATOMIC_RELEASE);
        g_hot.storage[g_hot.tail].state.sampling_number = sn;
    }
    return NULL;
}

static void torn(void)
{
    kring r;
    kstate out[17];
    fill(&r, 1, 30);
    /* The fourth newest's state is not the one before the third's (written
     * meanwhile, or a ring out of step): the newer ones stand. */
    size_t i3 = (r.tail + 17 - 3) % 17;
    r.storage[i3].state.sampling_number = 99;
    size_t n = rd(&r, out, 17);
    CHECK(n == 3, "an entry out of step ends the read after the newer ones: %zu", n);
    /* The newest entry rewritten all the time: every call comes back. */
    fill(&g_hot, 1, 30);
    pthread_t th;
    g_hot_stop = 0;
    pthread_create(&th, NULL, hot_writer, NULL);
    size_t most = 0, calls = 0;
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (calls = 0; calls < 20000; calls++) {
        size_t m = rd(&g_hot, out, 17);
        most = m > most ? m : most;
    }
    clock_gettime(CLOCK_MONOTONIC, &t1);
    g_hot_stop = 1;
    pthread_join(th, NULL);
    double s = (double)(t1.tv_sec - t0.tv_sec) + (double)(t1.tv_nsec - t0.tv_nsec) / 1e9;
    CHECK(most <= 17 && s < 10.0, "20000 reads of a ring being written came back (%.2f s, at most %zu)", s, most);
}

static void odd_header(void)
{
    kring r;
    kstate out[17];
    fill(&r, 1, 40);
    r.count = 1000;
    size_t n = rd(&r, out, 17);
    CHECK(n == 17, "a count over 17 is 17: %zu", n);
    r.count = (uint64_t)-5;
    CHECK(rd(&r, out, 17) == 0, "a negative count is none");
    r.count = 3;
    r.tail = 17 * 5 + r.tail;   /* out of range: taken modulo 17 */
    n = rd(&r, out, 17);
    CHECK(n == 3 && out[0].sampling_number == 40, "a tail past the end wraps: %zu", n);
}

int main(void)
{
    wrapped();
    partial();
    gap();
    torn();
    odd_header();
    printf("input-ring-test: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail != 0;
}
