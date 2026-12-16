/* ygo_pmu.h -- the CPU's performance counters (pmu3ds.c), main thread only. */
#ifndef YGO_PMU_H
#define YGO_PMU_H
void ygo_pmu_start(void);
/* the last second's counts, a line in the log */
void ygo_pmu_report(double sec, unsigned vsyncs);
void ygo_pmu_stop(void);
#endif
