/*
 * pmu3ds.c -- the main thread's core measured by the CPU itself (prof=1 on
 * hardware; docs/ygo/perf.md): caches, TLB and stalls, which Azahar does
 * not model.
 *
 * The ARM11 MPCore has a cycle counter and two event counters a core, read
 * through svcControlPerformanceCounter (in app.rsf's SystemCallAccess).
 * Each report (a second) has one pair of events and sets the next pair, so
 * a round of them takes PAIRS seconds. They count everything core 0 does:
 * in a 3D scene, the main thread. ygo_pmu_start also times dependent loads
 * over 8 KB (L1), 256 KB (L2) and 8 MB (memory), what a miss costs.
 */
#include <3ds.h>
#include <stdio.h>
#include <stdlib.h>
#include "ygo_pmu.h"

static const struct { u8 ev[2]; const char *name[2]; } pairs[] = {
    { { PERFCOUNTEREVT_CORE_INST_EXECUTED, PERFCOUNTEREVT_CORE_INST_CACHE_MISS },
      { "instructions", "I-cache misses" } },
    { { PERFCOUNTEREVT_CORE_STALL_BY_LACK_OF_INST, PERFCOUNTEREVT_CORE_STALL_BY_DATA_HAZARD },
      { "cycles without an instruction", "cycles waiting for data" } },
    { { PERFCOUNTEREVT_CORE_DATA_CACHE_READ_MISS, PERFCOUNTEREVT_CORE_DATA_CACHE_WRITE_MISS },
      { "read misses", "write misses" } },
    { { PERFCOUNTEREVT_CORE_MAIN_TLB_MISS, PERFCOUNTEREVT_CORE_INST_MICRO_TLB_MISS },
      { "main TLB misses", "instruction micro TLB misses" } },
    { { PERFCOUNTEREVT_CORE_STALL_BY_LSU_FULL, PERFCOUNTEREVT_CORE_BRANCH_MISS_PREDICTED },
      { "cycles with the load/store unit full", "branches mispredicted" } },
    { { PERFCOUNTEREVT_CORE_DATA_CACHE_READ, PERFCOUNTEREVT_CORE_DATA_CACHE_LINE_EVICTION },
      { "cached reads", "lines evicted" } },
};
#define PAIRS (sizeof pairs / sizeof pairs[0])

static int on;
static unsigned cur;
static u32 last[3];

static Result rd(u32 reg, u32 *v)
{
    u64 x = 0;
    Result r = svcControlPerformanceCounter(&x, PERFCOUNTEROP_GET_VALUE, reg, 0);
    *v = (u32)x;
    return r;
}

static Result set_pair(void)
{
    u64 x;
    Result r = 0;
    for (u32 i = 0; i < 2 && R_SUCCEEDED(r); i++)
        r = svcControlPerformanceCounter(&x, PERFCOUNTEROP_SET_EVENT,
                                         PERFCOUNTERREG_CORE_COUNT_REG_0 + i, pairs[cur].ev[i]);
    for (u32 i = 0; i < 3 && R_SUCCEEDED(r); i++)
        r = rd(PERFCOUNTERREG_CORE_COUNT_REG_0 + i, &last[i]);
    return r;
}

/* ns a load, each address from the one before, over size bytes of lines in
 * a scattered order */
static double chase(u32 *m, u32 size)
{
    const u32 n = size / 32, step = (n / 2 + n / 8) | 1u;   /* odd: every line */
    const u32 loads = 60000;
    for (u32 i = 0; i < n; i++)
        m[i * 8] = ((i + step) & (n - 1)) * 8;
    u32 p = 0;
    for (u32 i = 0; i < n && i < loads; i++)
        p = m[p];
    u64 t = svcGetSystemTick();
    for (u32 i = 0; i < loads; i++)
        p = m[p];
    t = svcGetSystemTick() - t;
    __asm__ volatile("" : : "r"(p));
    return (double)t * 1e9 / SYSCLOCK_ARM11 / loads;
}

void ygo_pmu_start(void)
{
    u32 *m = malloc(8u << 20);
    if (m) {
        double a = chase(m, 8u << 10), b = chase(m, 256u << 10), c = chase(m, 8u << 20);
        printf("pmu: a load takes %.1f ns over 8 KB, %.1f over 256 KB, %.1f over 8 MB\n", a, b, c);
        free(m);
    }
    u64 x = 0;
    Result r = svcControlPerformanceCounter(&x, PERFCOUNTEROP_ENABLE, 0, 0);
    if (R_SUCCEEDED(r))
        r = set_pair();
    on = R_SUCCEEDED(r);
    printf("pmu: the CPU's counters %s (0x%08lx)\n", on ? "on" : "not available", (unsigned long)r);
}

void ygo_pmu_report(double sec, unsigned vsyncs)
{
    if (!on)
        return;
    u32 v[3];
    for (u32 i = 0; i < 3; i++)
        if (R_FAILED(rd(PERFCOUNTERREG_CORE_COUNT_REG_0 + i, &v[i])))
            return;
    u32 cyc = v[2] - last[2];
    /* a second's counts; also by cycle, for the stalls */
    printf("  pmu last s: %s %.3f M, %s %.3f M, cycles %.1f M (%.1f%% %.1f%%; %.2f s, %u vsyncs)\n",
           pairs[cur].name[0], (v[0] - last[0]) * 1e-6, pairs[cur].name[1],
           (v[1] - last[1]) * 1e-6, cyc * 1e-6, cyc ? (v[0] - last[0]) * 100.0 / cyc : 0.0,
           cyc ? (v[1] - last[1]) * 100.0 / cyc : 0.0, sec, vsyncs);
    cur = (cur + 1) % PAIRS;
    if (R_FAILED(set_pair()))
        on = 0;
}

void ygo_pmu_stop(void)
{
    u64 x;
    if (on)
        svcControlPerformanceCounter(&x, PERFCOUNTEROP_DISABLE, 0, 0);
    on = 0;
}
