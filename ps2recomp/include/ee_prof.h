/*
 * ee_prof.h -- the EE profile's shadow call stack (EE_PROF=1 builds only).
 *
 * With EE_PROF, every recompiled f_XXXXXXXX pushes its address on entry
 * and pops it on return (ps2recomp emits a wrapper around the body, which
 * becomes p_XXXXXXXX). One stack per EE thread (a coroutine), switched by
 * the scheduler; ee_prof_tag names the runtime work under way (VIF1
 * parser, sound, waits). A sampler (the 3DS platform's) reads them both:
 * each sample gives the whole guest call chain, so time adds up per
 * function itself and per function with everything it calls.
 * Without EE_PROF all of it compiles to nothing.
 */
#ifndef EE_PROF_H
#define EE_PROF_H

#include <stdint.h>

#ifndef EE_PROF
#define EE_PROF 0
#endif

#define EE_PROF_DEPTH 256

enum { EE_TAG_NONE, EE_TAG_VIF1, EE_TAG_SOUND, EE_TAG_WAIT,
       EE_TAG_GSCALL,   /* GIF DMA (PATH3) into q1 */
       EE_TAG_DMA,      /* rt_dma_kick, less the VIF1 parser below it */
       EE_TAG_UNPQ,     /* VIF1 parser: the quick UNPACK path */
       EE_TAG_UNP,      /* VIF1 parser: the general UNPACK path */
       EE_TAG_DIRECT,   /* VIF1 parser: DIRECT(HL) to PATH2 */
       EE_TAG_MSCAL,    /* VIF1 parser: MSCAL/MSCNT (a VU1 program) */
       EE_TAG_WAKE,     /* waking the VU thread (an event signal) */
       EE_TAG_RAWPUT,   /* VIF1 parser: a raw run into q1 */
       EE_TAG_IRQCHK,   /* the GS side's interrupts checked (a DMA kick's end) */
       EE_TAG_SCAN,     /* VIF1 parser: an UNPACK into a raw run (unp_scan) */
       EE_TAG_VSTATE,   /* VIF1 parser: the other commands' state */
       EE_TAG_N };

#if EE_PROF
typedef struct ee_prof_stack {
    volatile uint32_t n;            /* depth; entries past DEPTH not kept */
    uint32_t a[EE_PROF_DEPTH];
} ee_prof_stack;

extern ee_prof_stack *volatile ee_prof_cur;
extern __thread volatile uint32_t ee_prof_tag;  /* the VIF1 parser also runs on the VU thread */

static inline void ee_prof_in(uint32_t a)
{
    ee_prof_stack *s = ee_prof_cur;
    uint32_t n = s->n;
    if (n < EE_PROF_DEPTH)
        s->a[n] = a;
    s->n = n + 1;
}
static inline void ee_prof_out(void) { ee_prof_cur->n--; }
#define EE_PROF_IN(a)  ee_prof_in(a)
#define EE_PROF_OUT()  ee_prof_out()
#define EE_PROF_TAG_BEGIN(t) uint32_t ee_prof_tag_old_ = ee_prof_tag; ee_prof_tag = (t)
#define EE_PROF_TAG_END()    (ee_prof_tag = ee_prof_tag_old_)
#else
#define EE_PROF_IN(a)  ((void)0)
#define EE_PROF_OUT()  ((void)0)
#define EE_PROF_TAG_BEGIN(t) ((void)0)
#define EE_PROF_TAG_END()    ((void)0)
#endif

#endif
