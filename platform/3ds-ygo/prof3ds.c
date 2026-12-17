/*
 * prof3ds.c -- the EE profile's sampler on the 3DS (EE_PROF=1 builds:
 * make -C platform/3ds-ygo PROF=1; see docs/ygo/perf.md).
 *
 * A thread above the main thread on its core wakes every millisecond and
 * copies the running EE thread's shadow call stack and the runtime tag
 * (ee_prof.h), in the vsyncs of PROF_WINS (the bench run's zoom and battle),
 * then writes them to sdmc:/ygocmc_prof.bin for tools/ygo_prof.py:
 * "YPF1", u32 samples, u32 words; per sample u32 (tag << 16 | k), then k
 * addresses, outermost first. Being above the main thread, it sees the
 * main thread where it was interrupted: a timer's view of the EE's time.
 */
#include <3ds.h>
#include <stdio.h>
#include <stdlib.h>
#include "rt.h"

void ygo_prof_start(void);

#if EE_PROF
/* the windows, first and end vsync; the log tells each one's samples */
static const uint32_t wins[][2] = { { 7640u, 8040u }, { 9550u, 10150u } };
#define PROF_WINS (sizeof wins / sizeof wins[0])
#define PROF_WORDS (1024u * 1024u)

static uint32_t *buf;
static volatile uint32_t *main_tag;     /* the main thread's ee_prof_tag */
static uint32_t nw, ns;

static void sampler(void *arg)
{
    (void)arg;
    uint32_t w = 0;
    for (;;) {
        svcSleepThread(1000000);
        uint32_t v = rt.vsync_count;
        if (v >= wins[w][1]) {
            printf("prof: %u samples up to vsync %u\n", (unsigned)ns,
                   (unsigned)wins[w][1]);
            if (++w == PROF_WINS)
                break;
            continue;
        }
        if (v < wins[w][0])
            continue;
        ee_prof_stack *s = ee_prof_cur;
        uint32_t n = s->n, k = n < EE_PROF_DEPTH ? n : EE_PROF_DEPTH;
        /* a deep chain (the scene graph's recursion): its 16 outermost and
         * 47 innermost entries, a gap word (~0) between */
        uint32_t head = k > 64 ? 16 : k, tail = k > 64 ? 47 : 0;
        if (nw + 2 + head + tail > PROF_WORDS)
            break;
        buf[nw++] = *main_tag << 16 | (head + (tail ? 1 + tail : 0));
        for (uint32_t i = 0; i < head; i++)
            buf[nw++] = s->a[i];
        if (tail) {
            buf[nw++] = ~0u;
            for (uint32_t i = k - tail; i < k; i++)
                buf[nw++] = s->a[i];
        }
        ns++;
    }
    FILE *f = fopen("sdmc:/ygocmc_prof.bin", "wb");
    if (f) {
        uint32_t h[3] = { 0x31465059u, ns, nw };    /* "YPF1" */
        fwrite(h, 4, 3, f);
        fwrite(buf, 4, nw, f);
        fclose(f);
    }
    printf("prof: %u samples written\n", (unsigned)ns);
}

void ygo_prof_start(void)
{
    buf = malloc(PROF_WORDS * 4u);
    if (!buf) {
        printf("prof: no memory for the samples\n");
        return;
    }
    main_tag = &ee_prof_tag;
    s32 prio = 0x30;
    svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    if (!threadCreate(sampler, NULL, 16 * 1024, prio > 0x18 ? prio - 1 : prio,
                      0, true))
        printf("prof: no sampler thread\n");
    else
        printf("prof: sampling\n");
}
#else
void ygo_prof_start(void) {}
#endif
