/*
 * gsvu.c -- VIF0/VIF1, VU0/VU1 (ps2recomp/vu) and the GS (gs/).
 *
 * VIF code streams arrive from the DMA channels (and the FIFO registers)
 * as arbitrary chunks; a command's data may continue in the next DMA tag,
 * so the parser is a word-by-word state machine. UNPACK writes VU data
 * memory, MPG maps library microcode (vu_map_code) or copies foreign code,
 * MSCAL/MSCALF/MSCNT run the VU synchronously (vu_exec), DIRECT/DIRECTHL
 * go to GIF PATH2. XGKICK sends PATH1 packets from VU1 memory. The GS model
 * owns CSR/IMR/SIGLBLID; its interrupt callback raises INTC 0.
 *
 * Everything the GS receives is also written to <dump-dir>/gs.gsdump
 * (gs/gs_dump.h format, replayable by gs/tools/gsdump_render).
 *
 * Threaded mode (rt.gs_thread, docs/ygo/threads.md): VIF1 and VU1 belong
 * to a second host thread (the VU thread); the GIF and the GS model (with
 * the platform's GS back end) to the "GS stage", which runs on a third
 * thread (rt.gs_stage_thread) or on the EE thread inside its waits. The
 * EE thread copies what it hands over (VIF1
 * and GIF data, privileged register writes, vsyncs, VU1 starts, platform
 * calls) into a queue to the VU thread and goes on; the VU thread passes
 * what goes to the GS (with its XGKICK packets and DIRECT data) on through
 * a second queue to the GS stage. The EE waits for the GS side to finish
 * everything queued (rt_gsvu_sync) only where serial execution would show
 * it a result of that work:
 *   - reads of CSR or SIGLBLID (the GS stream sets SIGNAL/FINISH/LABEL);
 *   - VU1 memory or micro memory read or written by the EE;
 *   - work queued while SIGNAL or FINISH is unmasked in IMR (its interrupt
 *     must reach the EE inside the same DMA kick, as in serial mode);
 *   - the platform reading the GS model (ps2rt_gs_sync), the per-field GIF
 *     counters with --dump-dir, the end of the run.
 * Everything else the EE can see is kept on its side: the other privileged
 * registers (written only by the EE) in a shadow, VSINT raised from the
 * shadow IMR, and a length-only scan of the VIF1 stream that does MARK and
 * the EE cycles each VU1 program costs. The GS side's own results never
 * flow back except through those waits, so runs stay deterministic and
 * equal to serial ones.
 */
#include <stdio.h>
#include <stdlib.h>
#include <stddef.h>
#include <string.h>
#include "rt.h"
#include "qcpy.h"
#include "ps2rt.h"
#include "vu_state.h"
#include "vu_hle.h"
#include "gs.h"
#include "gs_dump.h"

#define VU_LIB_ADDR  0x003d8780u
#define VU_LIB_SIZE  81728u
#define VU_BUDGET    4000000
#define VU_RUN_CYCLES 2000u         /* EE cycles charged per VU program */

static VUState *vus[2];
static FILE *dump_f;
static unsigned gif_qw[4];          /* per-frame counters by path */
static unsigned vu_runs[2], vu_fail[2];

typedef struct Vif {
    int      unit;
    int      rec;                   /* threaded VIF1: parsed on the EE
                                     * thread into q1 records (R_UNP,
                                     * R_MPG*, R_VU1, R_GIF) */
    uint32_t cycle, mask, mode, row[4], col[4];
    uint32_t base, ofst, tops, itop, itops, dbf, mark;
    /* the command whose data is being received */
    uint32_t code, need;            /* need: data words still to come */
    uint32_t got;                   /* data words received */
    uint32_t mpg_addr;              /* MPG: next micro byte address */
    uint8_t  carry[8];
    uint32_t ncarry;
    /* the UNPACK being received (unpack_begin) */
    void   (*u_fast)(struct Vif *v, uint32_t *mem, const uint8_t *s,
                     uint32_t k);   /* STMOD 0, WL <= CL: the format's loop */
    uint32_t u_fmt, u_usn, u_msk, u_vsz, u_left;
    uint32_t u_n, u_i, u_wl, u_cl, u_pos, u_qa, u_qmask;
    uint32_t u_dsel[4][8], u_cval[4][4];    /* masked: per row */
    uint8_t  u_en[4];               /* masked, rec: the lanes written, per
                                     * row */
    uint32_t u_mkey;                /* what u_dsel/u_cval/u_en were made
                                     * for: V3 + 1, 0 = to be made again
                                     * (STMASK, STROW, STCOL, STMOD 2) */
    uint8_t  ucarry[16];            /* a vector split between chunks */
    uint32_t nucarry;
} Vif;

static Vif vif[2];

/* ---- threaded mode: state on the EE side ----------------------------- */

static int threaded;                /* the GS side runs on its own thread */
static int vif_own;                 /* threaded: VIF1's parser too, on the VU
                                     * thread (vif[1] is its; see vt_put) */
static uint32_t pend_irq;           /* SIGNAL/FINISH raised: by the VU
                                     * thread's register shadow (vs_*) */

/* the privileged registers only the EE writes, as gs_read_priv returns them */
static uint64_t sh_priv[(GS_SIGLBLID >> 4) + 1];

/* ---- GS --------------------------------------------------------------------- */

/* host time of GS work (rt.prof_gs, and rt.prof_gs_in_vu inside VU
 * programs): only with rt.prof_detail -- two clock reads per GIF transfer
 * and XGKICK are too dear on the 3DS (svcGetSystemTick) to leave on */
static uint64_t prof_t0(void)
{
    return rt.prof_detail ? rt.clock() : 0;
}

static void prof_gs_add(uint64_t t0)
{
    if (rt.prof_detail) {
        uint64_t d = rt.clock() - t0;
        rt.prof_gs += d;
        if (rt.prof_in_vu && !threaded)
            rt.prof_gs_in_vu += d;
    }
}

static void gs_irq(void *user, uint32_t bits)
{
    (void)user;
    if (threaded) {
        /* the GS stage: VSINT is raised by the EE side (rt_gs_vsync),
         * SIGNAL and FINISH from the VU thread's shadow (vs_raise), which
         * sees the same stream earlier */
        return;
    }
    rt_trace(RT_T_GS, "GS irq %x\n", bits);
    rt_intc_raise(0);
}

static void gif_exec(int path, const uint8_t *p, uint32_t nqw)
{
    if (!nqw)
        return;
    gif_qw[path & 3] += nqw;
    if (dump_f)
        gsdump_gif(dump_f, path, p, nqw);
    uint64_t t0 = prof_t0();
    gs_gif_transfer(path, (const gs_u128 *)(const void *)p, nqw);
    prof_gs_add(t0);
}

static void priv_exec(uint32_t off, uint64_t v)
{
    if (dump_f)
        gsdump_priv(dump_f, off, v);
    gs_write_priv(off, v);
}

/* vsyncs queued by the EE, and done by the GS stage (ps2rt_gs_ahead) */
static uint32_t ee_vsyncs, gs_vsyncs;

static void vsync_exec(void)
{
    if (dump_f)
        gsdump_vsync(dump_f, (uint32_t)(gs_read_priv(GS_CSR) >> 13) & 1);
    gs_vsync();
}

/* PATH1 packet from VU1 memory (a ring of 1024 qwords) at start: the GS */
static size_t kick_exec(const uint8_t *mem, size_t ring, size_t start)
{
    uint64_t t0 = prof_t0();
    size_t n = gs_gif_kick(1, (const gs_u128 *)(const void *)mem, ring, start);
    prof_gs_add(t0);
    gif_qw[1] += (unsigned)n;
    if (dump_f) {
        /* the packet as sent, unwrapped from the ring */
        for (size_t i = 0; i < n; i++)
            gsdump_gif(dump_f, 1, mem + ((start + i) % ring) * 16, 1);
    }
    return n;
}

static void kick_queue(const VUState *vu, size_t start);
static void fs_kick_serial(const uint8_t *mem, size_t start);

/* a VU1 chain taken over (vu_hle.c), at the GS: drawn by the GS back end
 * if it can (gs_hw_hle_hook), else as the packets the chain would have
 * kicked */
int (*gs_hw_hle_hook)(const VuHleBatch *b);

static void hle_kick(void *user, const uint32_t *qw, uint32_t n)
{
    (void)user;
    kick_exec((const uint8_t *)(const void *)qw, n, 0);
}

static void hle_exec(VuHleBatch *b)
{
    vu_hle_take(b);
    if (gs_hw_hle_hook && !dump_f) {
        uint64_t t0 = prof_t0();
        int ok = gs_hw_hle_hook(b);
        prof_gs_add(t0);
        if (ok)
            return;
    }
    vu_hle_build(b, hle_kick, NULL);
}

static void hle_queue(const VuHleBatch *b);

static void hle_emit(const VuHleBatch *b);

void vu_xgkick(VUState *vu, uint16_t addr)
{
    size_t start = addr & 0x3ffu;
    if (vu_xgkick_tap)                     /* vu_native_mode 2 */
        vu_xgkick_tap(vu, addr);
    if (threaded) {
        kick_queue(vu, start);
        return;
    }
    if (rt.frameskip)
        fs_kick_serial(vu->mem.b, start);
    size_t n = kick_exec(vu->mem.b, 1024, start);
    rt_trace(RT_T_GS, "XGKICK %03x: %u qwords\n", (unsigned)start,
             (unsigned)n);
}

/* ---- threaded mode: the queues --------------------------------------- */

/*
 * Two single-producer single-consumer rings of records (16-byte multiples:
 * a header, then the data, qword aligned):
 *   q1, EE thread -> VU thread: VIF1 data, VU1 starts, and what goes on
 *       to the GS (GIF data, privileged writes, vsyncs, platform calls);
 *   q2, VU thread -> the GS stage: XGKICK packets (copied out of VU1
 *       memory), DIRECT data and the records passed on from q1, in order.
 * The GS stage (the GIF, the GS model, the platform's GS back end) runs on
 * the EE thread, inside its waits: the EE waits for the GS side at least
 * once a frame (the GS interrupt handler's CSR read), and spends most of a
 * frame there. So all GS and citro3d work stays on the main thread.
 */
#define Q1_SIZE  (4u << 20)
#define Q2_SIZE  (2u << 20)
#define Q_CHUNK  (64u << 10)        /* the most data in one record */
/* GIF data: a DMA tag's IMAGE data in one record up to this, so that the
 * GS stage gets a whole texture transfer at once (gs_texpack.c needs its
 * hash before it writes; Area 1's largest: 256 KB) */
#define GIF_CHUNK (512u << 10)
static uint32_t gif_chunk = GIF_CHUNK;  /* (less with small queues) */
static uint32_t raw_words = Q1_SIZE / 16;   /* a raw run is cut after this */
#define Q1_BATCH (16u << 10)        /* as Q2_BATCH, for q1 */
#define Q2_BATCH (8u << 10)         /* q2 data published at least this often */

enum { R_PAD, R_UNP, R_MPGMAP, R_MPGCOPY, R_GIF, R_PRIV, R_VSYNC, R_VU1,
       R_CALL, R_QUIT, R_KICK, R_HLE, R_UNPQ, R_VIFRAW, R_TKHINT, R_GIFREF,
       R_VIFREF, R_VIFTAG, R_VIFTREF, R_EXPECT, R_VU1AT };

typedef struct QHdr {
    uint32_t type, size;            /* size: the whole record */
    uint32_t a, b;
} QHdr;

typedef struct Queue {
    void    *mem;
    uint8_t *buf;
    uint32_t size;
    /* positions, counted in bytes and wrapping at 2^32: head is written
     * by the producer only, tail by the consumer only */
    uint32_t head, tail;
} Queue;

typedef void (*gs_call_fn)(void *data);

static Queue q1, q2;
static uint32_t q1w;                /* q1's head as the EE fills it (q1.head:
                                     * what it has published) */
static uint32_t q2_head;            /* q2's head as the VU thread fills it
                                     * (q2.head: what it has published) */
static void *ev_work, *ev_done, *ev_space;
static uint32_t vu_sleeping;        /* the VU thread waits for q1 work */
static uint32_t vu_space, vu_space_target;  /* ... for q2 tail >= target */
static uint32_t ee_waiting, ee_target;  /* the EE waits for q1 tail >= target
                                         * or for q2 data */
/* the GS stage on a thread of its own (rt.gs_stage_thread): it runs q2's
 * records and sleeps on ev_gs when q2 is empty (gss_sleeping); the EE
 * thread then only waits */
static int gs_own;
static void *ev_gs;
static uint32_t gss_sleeping;
/* a GIF path's GIFtag state as the GS will have it: the VU thread's copy
 * of PATH1 (p1s) gives the length of each XGKICK packet, the EE's copies
 * of PATH2 and PATH3 (p2s, p3s) follow the GIF data it queues. Each walk
 * also tells whether the data writes SIGNAL or FINISH (an A+D qword with
 * address 0x60 or 0x61: the only way, as REGLIST and the other PACKED
 * descriptors reach registers 0x00..0x0f only) */
typedef struct GifWalk {
    int active, flg, nreg, eop, reg, ad;    /* ad: PACKED with an A+D */
    uint32_t nloop;
    uint64_t regs;
} GifWalk;
static GifWalk p1s, p2s, p3s;
/* the VU thread's copies of PATH2 and PATH3 (for the register shadow) */
static GifWalk v2s, v3s;

/* CSR (SIGNAL, FINISH, VSINT, FIELD), IMR and SIGLBLID as the GS model
 * will have them, kept by the VU thread: q1's order is the order the GS
 * stage sees the stream in, and the VU thread walks every GIFtag of it
 * (PATH1 for the packet lengths; PATH2/PATH3 here), so when it has
 * consumed q1 up to a point, these are the GS's registers at that point.
 * The EE reads CSR and SIGLBLID, and takes the SIGNAL/FINISH interrupts,
 * from here: it waits for VU1, not for the GS stage. Written by the VU
 * thread only, read by the EE after q1's tail has passed (seq_cst). */
static uint64_t vs_csr, vs_siglblid;
static uint32_t vs_imr;

/* as gs_raise: SIGNAL/FINISH unmasked in IMR interrupt the EE */
/* VU thread: a VU1 run whose interrupts the EE raised itself (ee_kick_irq):
 * the ones it raises go to vu_quiet_fired, to be checked, not pend_irq */
static int vu_quiet;
static uint32_t vu_quiet_fired;

static void vs_raise(uint32_t bits)
{
    uint32_t fire = 0;
    vs_csr |= bits;
    if ((bits & GS_CSR_SIGNAL) && !(vs_imr & (1u << 8)))
        fire |= GS_CSR_SIGNAL;
    if ((bits & GS_CSR_FINISH) && !(vs_imr & (1u << 9)))
        fire |= GS_CSR_FINISH;
    if (fire && vu_quiet)
        vu_quiet_fired |= fire;
    else if (fire)
        __atomic_fetch_or(&pend_irq, fire, __ATOMIC_SEQ_CST);
}

/* an A+D write to SIGNAL, FINISH or LABEL, as gs_write_reg does it */
static void vs_reg(uint32_t a, uint64_t v)
{
    uint32_t id = (uint32_t)v, msk = (uint32_t)(v >> 32), cur;
    switch (a) {
    case GS_SIGNAL:
        cur = (uint32_t)vs_siglblid;
        vs_siglblid = (vs_siglblid & ~0xffffffffull) |
                      ((cur & ~msk) | (id & msk));
        vs_raise(GS_CSR_SIGNAL);
        break;
    case GS_FINISH: vs_raise(GS_CSR_FINISH); break;
    case GS_LABEL:
        cur = (uint32_t)(vs_siglblid >> 32);
        vs_siglblid = (vs_siglblid & 0xffffffffull) |
                      (uint64_t)((cur & ~msk) | (id & msk)) << 32;
        break;
    default: break;
    }
}

/* a privileged write reaching the GS, as gs_write_priv does it */
static void vs_priv(uint32_t off, uint64_t v)
{
    switch (off) {
    case GS_CSR:
        vs_csr &= ~(v & 0x1f);
        if (v & GS_CSR_RESET) {
            vs_csr &= ~(uint64_t)0x1f;
            memset(&p1s, 0, sizeof p1s);    /* as the GS's paths */
            memset(&v2s, 0, sizeof v2s);
            memset(&v3s, 0, sizeof v3s);
        }
        break;
    case GS_IMR: vs_imr = (uint32_t)v & 0x7f00; break;
    case GS_SIGLBLID: vs_siglblid = v; break;
    default: break;
    }
}

static void vifref_apply(const QHdr *h);
static void vu_go(int unit, uint32_t addr, uint32_t top, uint32_t itop);
static void unp_apply(const QHdr *h);

static void q1_flush(void);

static int reached(const Queue *q, uint32_t target)
{
    return (int32_t)(__atomic_load_n(&q->tail, __ATOMIC_SEQ_CST) - target)
           >= 0;
}

static int q2_ready(void)
{
    return __atomic_load_n(&q2.head, __ATOMIC_SEQ_CST) != q2.tail;
}

/* ---- the GS stage (EE thread) ---- */

/* one record of q2; 0 if there is none */
/* the GS stage: hashes the VU thread made for the next R_GIF's IMAGE runs */
static uint32_t tkh[GS_TRX_HINTS][4], tkh_n;

static uint64_t rec_end;    /* the last record's end (prof), 0 after a sleep */
static unsigned rec_ty;     /* and its type */

static int q2_run(void)
{
    uint32_t tail = q2.tail;
    if (__atomic_load_n(&q2.head, __ATOMIC_ACQUIRE) == tail)
        return 0;
    const QHdr *h = (const QHdr *)(const void *)(q2.buf + (tail & (q2.size - 1)));
    const uint8_t *d = (const uint8_t *)(h + 1);
    uint64_t pt0 = 0, po0 = 0;
    const unsigned pty = h->type & 15u;
    if (gs_own && gs_prof_clock) {
        pt0 = gs_prof_clock();
        po0 = gs_cat_other_at(pt0);
        if (rec_end && rt.prof_gap_t[0]) {
            uint64_t g = pt0 - rec_end;
            int b = g < rt.prof_gap_t[0] ? 0 : g < rt.prof_gap_t[1] ? 1 :
                    g < rt.prof_gap_t[2] ? 2 : 3;
            rt.prof_gapb[b] += g;
            rt.prof_gapb_n[b]++;
            rt.prof_gap_after[rec_ty] += g;
        }
    }
    switch (h->type) {
    case R_KICK: {
        size_t n = kick_exec(d, h->b, 0);
        if (n != h->b)
            rt_unimpl(0x7c000000u, "XGKICK: the GS took %u of %u qwords\n",
                      (unsigned)n, (unsigned)h->b);
        break;
    }
    case R_GIFREF:
        memcpy(&d, d, sizeof d);
        /* fall through */
    case R_GIF:
        if (tkh_n) {
            for (uint32_t i = 0; i < tkh_n; i++)
                gs_trx_hint(d + tkh[i][0] * 16u, tkh[i][1] * 16u, &tkh[i][2]);
            gif_exec((int)h->a, d, h->b);
            gs_trx_hints_clear();
            tkh_n = 0;
        } else {
            gif_exec((int)h->a, d, h->b);
        }
        break;
    case R_TKHINT:
        tkh_n = h->a < GS_TRX_HINTS ? h->a : GS_TRX_HINTS;
        memcpy(tkh, d, tkh_n * 16u);
        break;
    case R_HLE: hle_exec((VuHleBatch *)(uintptr_t)d); break;
    case R_PRIV: {
        uint64_t v;
        memcpy(&v, d, 8);
        priv_exec(h->a, v);
        break;
    }
    case R_VSYNC:
        vsync_exec();
        __atomic_store_n(&gs_vsyncs, gs_vsyncs + 1, __ATOMIC_SEQ_CST);
        if (gs_own && __atomic_load_n(&ee_waiting, __ATOMIC_SEQ_CST))
            rt.gs_thread->event_signal(ev_done);    /* ps2rt_gs_ahead */
        break;
    case R_CALL: {
        gs_call_fn fn;
        memcpy(&fn, d, sizeof fn);
        fn((void *)(uintptr_t)(d + 16));
        break;
    }
    default: break;
    }
    if (pt0) {
        uint64_t t = gs_prof_clock();
        rt.prof_rec[pty] += t - pt0;
        rt.prof_rec_other[pty] += gs_cat_other_at(t) - po0;
        rt.prof_rec_n[pty]++;
        rec_end = t;
        rec_ty = pty;
    }
    tail += h->size;
    __atomic_store_n(&q2.tail, tail, __ATOMIC_SEQ_CST);
    /* the GS stage's own thread: a full wait of the EE ends when q2 is
     * empty (the EE re-checks; a spare signal only wakes it early) */
    if (gs_own && __atomic_load_n(&ee_waiting, __ATOMIC_SEQ_CST) &&
        __atomic_load_n(&q2.head, __ATOMIC_SEQ_CST) == tail)
        rt.gs_thread->event_signal(ev_done);
    if (__atomic_load_n(&vu_space, __ATOMIC_SEQ_CST) &&
        (int32_t)(tail - __atomic_load_n(&vu_space_target, __ATOMIC_SEQ_CST))
            >= 0)
        rt.gs_thread->event_signal(ev_space);
    if (pt0 && rt.prof_gap_t[0])
        rt.prof_gap_sig += gs_prof_clock() - rec_end;
    return 1;
}

/* the EE thread waits until the VU thread has consumed q1 up to target,
 * running the GS stage meanwhile; full: and until the GS stage has done
 * everything that came of it */
static int ee_done(uint32_t target, int full)
{
    /* the VU thread publishes q2 before it moves q1's tail */
    return reached(&q1, target) &&
           (!full || __atomic_load_n(&q2.tail, __ATOMIC_SEQ_CST) ==
                         __atomic_load_n(&q2.head, __ATOMIC_SEQ_CST));
}

/* ee_wait with the GS stage on its own thread: nothing to run here */
static void ee_wait_own(uint32_t target, int full)
{
    uint64_t t0 = rt.clock ? rt.clock() : 0;
    int spin = 0;
    while (!ee_done(target, full)) {
        if (spin++ < 256)
            continue;
        spin = 0;
        __atomic_store_n(&ee_target, target, __ATOMIC_SEQ_CST);
        __atomic_store_n(&ee_waiting, 1, __ATOMIC_SEQ_CST);
        if (!ee_done(target, full)) {
            uint64_t t1 = rt.clock ? rt.clock() : 0;
            rt.gs_thread->event_wait(ev_done);
            if (rt.clock)
                rt.prof_ee_idle += rt.clock() - t1;
        }
        __atomic_store_n(&ee_waiting, 0, __ATOMIC_SEQ_CST);
    }
    if (rt.clock)
        rt.prof_wait += rt.clock() - t0;
}

static void ee_wait(uint32_t target, int full)
{
    if (!full && reached(&q1, target))
        return;
    q1_flush();
    if (gs_own) {
        ee_wait_own(target, full);
        return;
    }
    uint64_t t0 = rt.clock ? rt.clock() : 0;
    int spin = 0;
    for (;;) {
        if (q2_run()) {
            spin = 0;
            continue;
        }
        if (reached(&q1, target)) {
            /* the VU thread publishes q2 before it moves q1's tail */
            if (full && q2_ready())
                continue;
            break;
        }
        if (spin++ < 256)
            continue;
        spin = 0;
        __atomic_store_n(&ee_target, target, __ATOMIC_SEQ_CST);
        __atomic_store_n(&ee_waiting, 1, __ATOMIC_SEQ_CST);
        if (!reached(&q1, target) && !q2_ready()) {
            uint64_t t1 = rt.clock ? rt.clock() : 0;
            rt.gs_thread->event_wait(ev_done);
            if (rt.clock)
                rt.prof_ee_idle += rt.clock() - t1;
        }
        __atomic_store_n(&ee_waiting, 0, __ATOMIC_SEQ_CST);
    }
    if (rt.clock)
        rt.prof_wait += rt.clock() - t0;
}

/* ---- q1 (EE thread -> VU thread) ---- */

static void q1_flush(void)
{
    if (q1.head == q1w)
        return;
    __atomic_store_n(&q1.head, q1w, __ATOMIC_SEQ_CST);
    /* one signal a sleep: the VU thread takes a while to wake, and each
     * record published meanwhile would signal again (a kernel call) */
    if (__atomic_load_n(&vu_sleeping, __ATOMIC_SEQ_CST) &&
        __atomic_exchange_n(&vu_sleeping, 0, __ATOMIC_SEQ_CST)) {
        EE_PROF_TAG_BEGIN(EE_TAG_WAKE);
        rt.gs_thread->event_signal(ev_work);
        EE_PROF_TAG_END();
    }
}

/* the EE's records up to head are written: the VU thread sees them Q1_BATCH
 * bytes at a time, at the end of each DMA kick, at a vsync and before the
 * EE waits (a record costs two barriers when published alone, and there
 * are ~3 000 a vsync) */
static void q1_publish(uint32_t head)
{
    q1w = head;
    if (head - q1.head >= Q1_BATCH)
        q1_flush();
}

/* a full queue: the producer waits until a quarter of it is free (at
 * most everything published, head), not just room for one record -- on
 * the 3DS each wake-up is a kernel call and a switch, and with the queue
 * full the consumer otherwise wakes the producer once a record (run 15:
 * the GS thread ~70 % outside its parts) */
static uint32_t room_target(const Queue *q, uint32_t need, uint32_t head)
{
    if (reached(q, need))
        return need;
    uint32_t t = need + q->size / 4u;
    return (int32_t)(t - head) > 0 ? head : t;
}

/* room for a record of up to size bytes in q1: where to write it (it is
 * published with q1_publish(q1.head + its size)) */
static uint8_t *q1_reserve(uint32_t size)
{
    uint32_t off = q1w & (q1.size - 1);
    if (off + size > q1.size) {
        uint32_t pad = q1.size - off;
        QHdr *h = (QHdr *)(void *)(q1.buf + off);
        ee_wait(q1w + pad - q1.size, 0);
        h->type = R_PAD;
        h->size = pad;
        q1_publish(q1w + pad);
    }
    ee_wait(room_target(&q1, q1w + size - q1.size, q1w), 0);
    return q1.buf + (q1w & (q1.size - 1));
}

static void q1_put(uint32_t type, uint32_t a, uint32_t b, const void *d,
                   uint32_t n)
{
    uint32_t size = (16u + n + 15u) & ~15u;
    uint8_t *p = q1_reserve(size);
    QHdr *h = (QHdr *)(void *)p;
    h->type = type;
    h->size = size;
    h->a = a;
    h->b = b;
    if (n)
        qcpy(p + 16, d, n);
    q1_publish(q1w + size);
}

/* ---- q2 (VU thread -> GS stage) ---- */

static void q2_publish(void)
{
    if (q2.head == q2_head)
        return;
    __atomic_store_n(&q2.head, q2_head, __ATOMIC_SEQ_CST);
    if (gs_own) {
        if (__atomic_load_n(&gss_sleeping, __ATOMIC_SEQ_CST) &&
            __atomic_exchange_n(&gss_sleeping, 0, __ATOMIC_SEQ_CST))
            rt.gs_thread->event_signal(ev_gs);      /* (as q1_publish) */
    } else if (__atomic_load_n(&ee_waiting, __ATOMIC_SEQ_CST)) {
        rt.gs_thread->event_signal(ev_done);
    }
}

/* the VU thread waits for q2's tail to reach target */
static void q2_wait_space(uint32_t target)
{
    if (reached(&q2, target))
        return;
    q2_publish();               /* the GS stage can only free what it sees */
    uint64_t t0 = rt.clock ? rt.clock() : 0;
    while (!reached(&q2, target)) {
        __atomic_store_n(&vu_space_target, target, __ATOMIC_SEQ_CST);
        __atomic_store_n(&vu_space, 1, __ATOMIC_SEQ_CST);
        if (!reached(&q2, target))
            rt.gs_thread->event_wait(ev_space);
        __atomic_store_n(&vu_space, 0, __ATOMIC_SEQ_CST);
    }
    if (rt.clock) {
        uint64_t d = rt.clock() - t0;
        rt.prof_gs_idle += d;
        rt.prof_vu_q2 += d;
        /* a wait inside an XGKICK is idle time, not VU1's: kept out of
         * the VU column through prof_gs_in_vu (otherwise unused when
         * threaded) */
        if (rt.prof_in_vu)
            rt.prof_gs_in_vu += d;
    }
}

/* room for a record of size bytes in q2: where to write it */
static uint8_t *q2_reserve(uint32_t size)
{
    uint32_t off = q2_head & (q2.size - 1);
    if (off + size > q2.size) {
        uint32_t pad = q2.size - off;
        QHdr *h = (QHdr *)(void *)(q2.buf + off);
        q2_wait_space(q2_head + pad - q2.size);
        h->type = R_PAD;
        h->size = pad;
        q2_head += pad;
    }
    q2_wait_space(gs_own ? room_target(&q2, q2_head + size - q2.size, q2_head)
                         : q2_head + size - q2.size);
    return q2.buf + (q2_head & (q2.size - 1));
}

static void q2_commit(uint32_t size)
{
    q2_head += size;
    if (q2_head - q2.head >= Q2_BATCH)
        q2_publish();
}

/* one step of the GIF's walk over mem (qword i of a ring of mask + 1
 * qwords): a GIFtag, or as much of the current tag's data as there is up
 * to limit qwords (skipped in one step unless the tag has an A+D). Returns
 * the qwords taken; *sig is set if an A+D among them writes SIGNAL or
 * FINISH; apply: LABEL too, and (1, the VU thread) the A+D writes to
 * SIGNAL, FINISH and LABEL go to the register shadow. */
static uint32_t gif_walk_step(GifWalk *w, const uint8_t *mem, uint32_t mask,
                              uint32_t i, uint32_t limit, int *sig, int apply)
{
    if (!w->active) {
        uint64_t lo, hi;
        int nreg, r;
        memcpy(&lo, mem + (i & mask) * 16, 8);
        memcpy(&hi, mem + (i & mask) * 16 + 8, 8);
        w->nloop = (uint32_t)(lo & 0x7fff);
        w->eop = (int)(lo >> 15) & 1;
        w->flg = (int)(lo >> 58) & 3;
        nreg = (int)(lo >> 60) & 15;
        w->nreg = nreg ? nreg : 16;
        w->reg = 0;
        w->regs = hi;
        w->ad = 0;
        if (w->flg == 0)
            for (r = 0; r < w->nreg; r++)
                if (((hi >> (4 * r)) & 15) == 0xe)
                    w->ad = 1;
        w->active = w->nloop > 0;
        return 1;
    }
    /* the tag's qwords still to come: PACKED one register each,
     * REGLIST two, IMAGE one loop each */
    uint32_t nreg = (uint32_t)w->nreg;
    uint32_t regs = w->nloop * nreg - (uint32_t)w->reg;
    uint32_t left = w->flg == 0 ? regs
                  : w->flg == 1 ? (regs + 1) / 2 : w->nloop;
    uint32_t c = limit;
    if (w->ad) {
        uint32_t r = (uint32_t)w->reg;
        for (uint32_t j = 0; j < c && j < left; j++) {
            if (((w->regs >> (4 * r)) & 15) == 0xe) {
                const uint8_t *q = mem + ((i + j) & mask) * 16;
                uint8_t a = q[8];
                if (a == GS_SIGNAL || a == GS_FINISH)
                    *sig |= 1;
                else if (a == GS_LABEL)
                    *sig |= apply ? 1 : 2;  /* scan only: LABEL apart */
                if (apply == 1 && a >= GS_SIGNAL && a <= GS_LABEL) {
                    uint64_t v;
                    memcpy(&v, q, 8);
                    vs_reg(a, v);
                }
            }
            if (++r == nreg)
                r = 0;
        }
    }
    if (left <= c) {
        c = left;
        w->nloop = 0;
        w->reg = 0;
        w->active = 0;
    } else if (w->flg <= 1) {
        uint32_t done = (uint32_t)w->reg + c * (w->flg ? 2u : 1u);
        w->nloop -= done / nreg;
        w->reg = (int)(done % nreg);
    } else {
        w->nloop -= c;
    }
    return c;
}

/* ---- frame skip (rt.frameskip) ---- */

/* per VU1 program start (micro address / 8): FS_RAN once a run of it has
 * ended, FS_SIG once one of its XGKICK packets wrote SIGNAL, FINISH or
 * LABEL (set before FS_RAN). Written where VU1 runs, read by the EE. */
#define FS_RAN 1u
#define FS_SIG 2u
static uint8_t fs_prog[2048];
static uint32_t fs_cur;             /* the VU1 program running: its slot */
static int fs_last_skipped;         /* EE: the last VU1 start was skipped */
/* fields without a flip after which skipping stops */
#define FS_STALL 8u

static void fs_mark(uint32_t slot, uint8_t bits)
{
    __atomic_fetch_or(&fs_prog[slot & 2047u], bits, __ATOMIC_SEQ_CST);
}

/* the EE: may this VU1 start (~0: MSCNT, where the last one stopped) be
 * skipped in a stretch that is not shown? Only programs that have run
 * before and never wrote SIGNAL, FINISH or LABEL: their packets only
 * draw, and the GS registers the EE reads stay as they would be. */
static int fs_skippable(uint32_t addr)
{
    if (addr == ~0u)
        return fs_last_skipped;
    return __atomic_load_n(&fs_prog[(addr >> 3) & 2047u], __ATOMIC_SEQ_CST)
           == FS_RAN;
}

/* ---- the EE's foresight of a kick's interrupts (threaded) ----
 *
 * At a VIF1 kick's end the EE waits for the VU thread if VU1 programs it
 * queued may write SIGNAL or FINISH, and raises their interrupts then
 * (irq_check). Nearly all those waits (~135 a second in Area 1, ~14 % of
 * the main thread) are for one program, XGKICK_GS (library 0x240: xtop,
 * xgkick), which kicks the packet the EE itself has just unpacked at TOP:
 * the game's frame fences (SIGNAL, LABEL) and plain drawing alike. So the
 * EE keeps which library code its MPGs put at each micro address
 * (ee_ulib) and the V4-32 vectors it unpacked since the last VU1 start
 * (ee_sh; valid per qword in ee_shv: a VU1 program may write its memory),
 * walks such a packet itself and, if all of it is known, raises at the
 * kick's end the interrupts its SIGNAL/FINISH writes raise (IMR as the
 * EE wrote it: the GS sees it in the same order) without waiting. The
 * record tells the VU thread, which keeps CSR and SIGLBLID as before but
 * raises nothing for that run, and counts a run that raised other than
 * foreseen (rt.vu_sig_late; then raised at the next sync). Any other
 * program that has run and never written SIGNAL or FINISH (fs_skippable:
 * the drawing chains) is foreseen to raise nothing, checked the same way.
 * (Whether the VU thread has marked a program's first run yet only
 * decides whether the EE waits, never what it raises.) */
#define LIB_XGKICK_GS 0x240u
static uint16_t ee_ulib[2048];      /* micro address / 8 -> library / 8 + 1 */
static uint8_t ee_sh[1024 * 16];
static uint32_t ee_shv[32];
static uint32_t ee_pred_irq;        /* foreseen this kick: GS_CSR_* bits */

/* CSR and SIGLBLID as the GS will have them once everything queued has
 * run, kept by the EE (ee_csr_ok) while it can foresee every write: the
 * game reads them in its SIGNAL handler, right after the kick, and a read
 * waited for the VU thread (~180 a second in Area 1). Taken from the VU
 * thread's shadow at each sync; then the EE's own CSR/SIGLBLID writes and
 * vsyncs, and the foreseen packets' SIGNAL/FINISH/LABEL writes, as vs_*
 * does them; anything else that may write them (a VU1 run not foreseen,
 * GIF data with SIGNAL, FINISH or LABEL) leaves it unknown until the next
 * sync. YGO_CSR_CHECK=1 (PC): every read waits all the same and compares. */
static uint64_t ee_csr, ee_siglblid;
static int ee_csr_ok, ee_csr_check;

static void ee_reg(uint32_t a, uint64_t v)
{
    uint32_t id = (uint32_t)v, msk = (uint32_t)(v >> 32), cur;
    switch (a) {
    case GS_SIGNAL:
        cur = (uint32_t)ee_siglblid;
        ee_siglblid = (ee_siglblid & ~0xffffffffull) |
                      ((cur & ~msk) | (id & msk));
        ee_csr |= GS_CSR_SIGNAL;
        break;
    case GS_FINISH: ee_csr |= GS_CSR_FINISH; break;
    case GS_LABEL:
        cur = (uint32_t)(ee_siglblid >> 32);
        ee_siglblid = (ee_siglblid & 0xffffffffull) |
                      (uint64_t)((cur & ~msk) | (id & msk)) << 32;
        break;
    default: break;
    }
}

static void ee_sh_put(uint32_t qa, const void *q)
{
    qa &= 0x3ffu;
    memcpy(ee_sh + qa * 16u, q, 16);
    ee_shv[qa >> 5] |= 1u << (qa & 31u);
}

static void ee_sh_drop(uint32_t qa)
{
    qa &= 0x3ffu;
    ee_shv[qa >> 5] &= ~(1u << (qa & 31u));
}

/* n qwords from qa, one run (wrapping at 1024) */
static void ee_sh_drop_run(uint32_t qa, uint32_t n)
{
    if (n >= 1024u) {
        memset(ee_shv, 0, sizeof ee_shv);
        return;
    }
    while (n) {
        uint32_t b = qa & 31u, k = 32u - b;
        qa &= 0x3ffu;
        if (k > n)
            k = n;
        ee_shv[qa >> 5] &= ~(k == 32u ? ~0u : ((1u << k) - 1u) << b);
        qa += k;
        n -= k;
    }
}

/* n qwords from p to qa on, one run (wrapping at 1024): copied in one go
 * and marked valid a word of bits at a time (V4-32 UNPACKs with
 * WL = CL: most of the vertex data) */
static void ee_sh_put_run(uint32_t qa, const uint8_t *p, uint32_t n)
{
    if (n > 1024u) {
        p += (n - 1024u) * 16u;
        qa += n - 1024u;
        n = 1024u;
    }
    while (n) {
        qa &= 0x3ffu;
        uint32_t k = 1024u - qa < n ? 1024u - qa : n;
        qcpy(ee_sh + qa * 16u, p, k * 16u);
        uint32_t q = qa, m = k;
        while (m) {
            uint32_t b = q & 31u, j = 32u - b;
            if (j > m)
                j = m;
            ee_shv[q >> 5] |= j == 32u ? ~0u : ((1u << j) - 1u) << b;
            q += j;
            m -= j;
        }
        p += k * 16u;
        qa += k;
        n -= k;
    }
}

/* the packet at top: 1 and the SIGNAL/FINISH interrupts it raises in
 * *fire (IMR as now), its SIGNAL/FINISH/LABEL writes in kw (up to 16, *nk),
 * or 0 if any of it is not known */
static int ee_kick_irq(uint32_t top, uint32_t *fire, uint32_t *ka,
                       uint64_t *kv, uint32_t *nk)
{
    GifWalk w;
    uint32_t i = 0, imr = (uint32_t)sh_priv[GS_IMR >> 4];
    int sig = 0;
    memset(&w, 0, sizeof w);
    *fire = 0;
    *nk = 0;
    while (i < 1024) {
        uint32_t qa = (top + i) & 0x3ffu;
        if (!(ee_shv[qa >> 5] >> (qa & 31u) & 1u))
            return 0;
        if (w.active && w.ad && w.flg == 0) {
            /* PACKED: this qword's register */
            if (((w.regs >> (4 * w.reg)) & 15) == 0xe) {
                uint8_t a = ee_sh[qa * 16u + 8];
                if (a == GS_SIGNAL && !(imr & (1u << 8)))
                    *fire |= GS_CSR_SIGNAL;
                if (a == GS_FINISH && !(imr & (1u << 9)))
                    *fire |= GS_CSR_FINISH;
                if (a == GS_SIGNAL || a == GS_FINISH || a == GS_LABEL) {
                    if (*nk == 16)
                        return 0;
                    ka[*nk] = a;
                    memcpy(&kv[*nk], ee_sh + qa * 16u, 8);
                    (*nk)++;
                }
            }
        }
        i += gif_walk_step(&w, ee_sh, 0x3ffu, top + i, 1, &sig, 0);
        if (!w.active && w.eop)
            return 1;
    }
    return 0;
}

/* Skipping goes by the game's own flips (a DISPFB write that changes the
 * displayed buffer, in the EE's program order): the VU1 work between two
 * flips -- one frame, drawn into the buffer the second flip shows -- is
 * skipped or drawn as a whole, every second one skipped, and a picture is
 * shown only if nothing of the frame on display was skipped. (Toggling
 * where the platform asks, at a vblank after the flip, cut a frame whose
 * drawing ran over into the next field in two: the NOW LOADING screen
 * after Free Battle draws the island's 3D scene and then covers it, and
 * the cover was skipped.) */
static int fs_frame_skipped;        /* a VU1 start skipped since the flip */
static int fs_shown_ok;             /* the frame on display is complete */
static uint32_t fs_disp_fbp = ~0u;  /* DISPFB's FBP at the last flip */
static uint32_t fs_flip_vsync;      /* the vsync of the last flip */
static uint32_t fs_skip_vsync;      /* the vsync of the last VU1 skip */
static uint32_t fs_seen_flips;      /* rt.flips at the last frame_shown */

/* a DISPFB1/2 write that changed it (value v) */
void rt_fs_flip(uint64_t v)
{
    uint32_t fbp = (uint32_t)v & 0x1ffu;
    if (!rt.frameskip || fbp == fs_disp_fbp)
        return;                     /* the other DISPFB of the same flip */
    fs_disp_fbp = fbp;
    fs_flip_vsync = rt.vsync_count;
    fs_shown_ok = !fs_frame_skipped;
    fs_frame_skipped = 0;
    /* a complete frame shown: skip the next one; else draw it */
    rt.vu_skip = fs_shown_ok;
}

/* each vblank: no flip for a while (a game drawing into the buffer on
 * display, or one long frame): stop skipping */
void rt_fs_vblank(void)
{
    if (rt.frameskip && rt.vu_skip &&
        rt.vsync_count - fs_flip_vsync >= FS_STALL)
        rt.vu_skip = 0;
}

int ps2rt_frame_shown(void)
{
    if (!rt.frameskip)
        return 1;
    if (rt.flips != fs_seen_flips) {
        fs_seen_flips = rt.flips;
        return fs_shown_ok;
    }
    /* no flip since the last picture (the platform's every-60-fields
     * one): the buffer on display is drawn into; only if nothing was
     * skipped lately */
    return rt.vsync_count - fs_skip_vsync > FS_STALL;
}

/* the length of the PATH1 packet at start, as gs_gif_kick will take it
 * (its loop, without the registers); its SIGNAL/FINISH/LABEL writes go to
 * the register shadow; *sig: it has some */
static size_t kick_len(const uint8_t *mem, size_t start, int *sig)
{
    uint32_t i = 0;
    while (i < 1024) {
        i += gif_walk_step(&p1s, mem, 0x3ffu, (uint32_t)start + i, 1024 - i,
                           sig, 1);
        if (!p1s.active && p1s.eop)
            return i;
    }
    return 1024;
}

/* serial mode, frame skip on: does the packet write SIGNAL, FINISH or
 * LABEL (each packet ends with its last GIFtag, so p1s, unused in serial
 * mode, starts it idle) */
static void fs_kick_serial(const uint8_t *mem, size_t start)
{
    int sig = 0;
    uint32_t i = 0;
    while (i < 1024) {
        i += gif_walk_step(&p1s, mem, 0x3ffu, (uint32_t)start + i, 1024 - i,
                           &sig, 2);
        if (!p1s.active && p1s.eop)
            break;
    }
    if (sig)
        fs_mark(fs_cur, FS_SIG);
}

/* GIF data the EE queues for PATH2 or PATH3: whether it writes SIGNAL or
 * FINISH */
static int gif_data_sig(int path, const uint8_t *p, uint32_t nqw)
{
    GifWalk *w = path == 2 ? &p2s : &p3s;
    uint32_t i = 0;
    int sig = 0;
    while (i < nqw)
        i += gif_walk_step(w, p, ~0u, i, nqw - i, &sig, 0);
    return sig;
}

/*
 * GIF data reaching the GS (VU thread): its part in the register shadow,
 * and its IMAGE runs hashed for the GS stage (R_TKHINT ahead of the data:
 * {qword offset, qwords, the hash} each). Area 1 sends ~35 MB of textures
 * a second, all known to the pack; hashing them to find each was a third
 * of the GS thread, which is the busier one. A run is hashed whole, so it
 * helps only a transfer it holds exactly (gs_trx_hint checks).
 */
#define TKH_MIN 16u                 /* qwords: 256 bytes, as tk_begin */
static uint32_t tkh_turn;           /* two runs of three: the rest the GS
                                     * stage hashes itself (thread balance) */
/*
 * Hashes of texture data sent by reference, by EE address (not exact, by
 * choice): a run at the same address and of the same length whose sample
 * (16 bytes of every 256, another column each time: a portrait's left
 * ones are all empty) is unchanged takes the hash it had. Hashed whole all
 * the same when the address was not drawn from for TKC_GAP vsyncs (its
 * texture was put away: the next one there may look the same to the
 * sample; the dialogue after a battle showed a piece of another portrait
 * so) and one time in TKC_CHECK, so that no mistake lasts.
 */
#define GIF_REF_MIN 256u            /* qwords: 4 KB (texture data by reference,
                                     * below at rt_gif) */
#define TKC_N 4096u
#define TKC_GAP 16u
#define TKC_CHECK 16u               /* (a power of 2) */
static struct { uint32_t a, n, s[2], h[2], v; } tkc[TKC_N];

static void gif_run_hash(const uint8_t *p, uint32_t nqw, uint32_t src,
                         uint32_t h[2])
{
    if (src == ~0u || nqw < GIF_REF_MIN) {
        gs_trx_hash(p, nqw * 16u, h);
        return;
    }
    static uint32_t turn;
    uint32_t a = 0x811c9dc5u, b = 0x9e3779b9u, v[4];
    const uint32_t now = rt.vsync_count;
    for (uint32_t i = 0, c = 0; i + 16u <= nqw; i += 16, c += 7u) {
        memcpy(v, p + (i + (c & 15u)) * 16u, 16);
        a = ((a ^ v[0]) * 0x9e3779b1u + v[1]) ^ a >> 15;
        b = ((b ^ v[2]) * 0x85ebca77u + v[3]) ^ b >> 13;
    }
    uint32_t k = (src >> 4) & (TKC_N - 1u);
    const uint32_t was = tkc[k].v;
    tkc[k].v = now;
    if (tkc[k].a == src && tkc[k].n == nqw && tkc[k].s[0] == a &&
        tkc[k].s[1] == b && now - was <= TKC_GAP && (++turn & (TKC_CHECK - 1u))) {
        h[0] = tkc[k].h[0];
        h[1] = tkc[k].h[1];
        return;
    }
    gs_trx_hash(p, nqw * 16u, h);
    tkc[k].a = src;
    tkc[k].n = nqw;
    tkc[k].s[0] = a;
    tkc[k].s[1] = b;
    tkc[k].h[0] = h[0];
    tkc[k].h[1] = h[1];
}

static void gif_data_apply(int path, const uint8_t *p, uint32_t nqw,
                           uint32_t src)
{
    GifWalk *w = path == 2 ? &v2s : &v3s;
    uint32_t i = 0, run[GS_TRX_HINTS][4], nrun = 0;
    int sig = 0;
    while (i < nqw) {
        int img = w->active && w->flg == 2;
        uint32_t c = gif_walk_step(w, p, ~0u, i, nqw - i, &sig, 1);
        if (img && c >= TKH_MIN && nrun < GS_TRX_HINTS &&
            (src != ~0u || (tkh_turn++ % 3u) != 0)) {
            run[nrun][0] = i;
            run[nrun][1] = c;
            gif_run_hash(p + i * 16, c, src == ~0u ? ~0u : src + i * 16u,
                         &run[nrun][2]);
            nrun++;
        }
        i += c;
    }
    if (nrun) {
        uint32_t size = 16u + nrun * 16u;
        uint8_t *q = q2_reserve(size);
        QHdr *h = (QHdr *)(void *)q;
        h->type = R_TKHINT;
        h->size = size;
        h->a = nrun;
        h->b = 0;
        memcpy(q + 16, run, nrun * 16u);
        q2_commit(size);
    }
}

/* (VU thread) VU1's fixed data may have changed since the last model batch
 * (vt_ref) */
static int tm_dirty;
static uint32_t tm_n;               /* the templates known */

static uint32_t kicks_queued;       /* (VU thread) */

/* XGKICK on the VU thread: the packet, copied out of VU1 memory */
static void kick_queue(const VUState *vu, size_t start)
{
    int sig = 0;
    uint32_t n = (uint32_t)kick_len(vu->mem.b, start, &sig);
    if (sig)
        fs_mark(fs_cur, FS_SIG);
    /* a GIFtag with EOP, no loops and no PRIM: nothing for the GS (the
     * clip stage's end; ~10 % of the duel's kicks) */
    if (n == 1) {
        uint32_t w[2];
        memcpy(w, vu->mem.b + start * 16, sizeof w);
        if ((w[0] & 0xffffu) == 0x8000u && !((w[1] >> 14) & 1u))
            return;
    }
    kicks_queued++;
    uint32_t size = 16u + n * 16u, first = 1024u - (uint32_t)start;
    uint8_t *p = q2_reserve(size);
    QHdr *h = (QHdr *)(void *)p;
    h->type = R_KICK;
    h->size = size;
    h->a = (uint32_t)start;
    h->b = n;
    if (first >= n) {
        qcpy(p + 16, vu->mem.b + start * 16, n * 16u);
    } else {
        qcpy(p + 16, vu->mem.b + start * 16, first * 16u);
        qcpy(p + 16 + first * 16u, vu->mem.b, (n - first) * 16u);
    }
    q2_commit(size);
    rt_trace(RT_T_GS, "XGKICK %03x: %u qwords\n", (unsigned)start,
             (unsigned)n);
}

/* a taken-over chain's batch, on to the GS stage */
static void hle_queue(const VuHleBatch *b)
{
    uint32_t size = 16u + b->size;
    uint8_t *p = q2_reserve(size);
    QHdr *h = (QHdr *)(void *)p;
    h->type = R_HLE;
    h->size = size;
    h->a = h->b = 0;
    qcpy(p + 16, b, b->size);
    q2_commit(size);
}

/* a batch captured straight into q2 (hle_buf: the space reserved, not
 * yet committed; a declined capture leaves it for the next) */
static uint8_t *hle_slot;

static void *hle_buf(uint32_t max)
{
    if (!threaded)
        return NULL;
    hle_slot = q2_reserve(16u + ((max + 15u) & ~15u));
    return hle_slot + 16;
}

static void hle_emit(const VuHleBatch *b)
{
    if (threaded && hle_slot && (const uint8_t *)b == hle_slot + 16) {
        QHdr *h = (QHdr *)(void *)hle_slot;
        h->type = R_HLE;
        h->size = 16u + b->size;
        h->a = h->b = 0;
        hle_slot = NULL;
        q2_commit(h->size);
    } else if (threaded) {
        hle_queue(b);
    } else {
        hle_exec((VuHleBatch *)(uintptr_t)b);
    }
}

/* ---- the VU thread ---- */

static void unp_qapply(const QHdr *h);
static void vifraw_rec(const QHdr *h);
static void vt_run(const uint8_t *p, uint32_t nbytes, uint32_t ee);
static void vt_ref(const QHdr *h);
static void vt_expect(const QHdr *h);
static void vt_start(uint32_t addr);

static void gs_thread_main(void *arg)
{
    uint32_t tail = q1.tail;
    (void)arg;
    for (;;) {
        if (__atomic_load_n(&q1.head, __ATOMIC_ACQUIRE) == tail) {
            q2_publish();
            __atomic_store_n(&vu_sleeping, 1, __ATOMIC_SEQ_CST);
            if (__atomic_load_n(&q1.head, __ATOMIC_SEQ_CST) == tail) {
                /* the VU thread's idle time: the clock only when it sleeps */
                uint64_t t0 = rt.clock ? rt.clock() : 0;
                rt.gs_thread->event_wait(ev_work);
                if (rt.clock)
                    rt.prof_gs_idle += rt.clock() - t0;
            }
            __atomic_store_n(&vu_sleeping, 0, __ATOMIC_SEQ_CST);
            continue;
        }
        const QHdr *h = (const QHdr *)(const void *)
                        (q1.buf + (tail & (q1.size - 1)));
        const uint8_t *d = (const uint8_t *)(h + 1);
        int quit = 0;
        switch (h->type) {
        case R_UNP: unp_apply(h); break;
        case R_UNPQ: unp_qapply(h); break;
        case R_VIFRAW: vifraw_rec(h); break;
        case R_VIFREF: vifref_apply(h); break;
        case R_VIFTAG: vt_run(d, h->a, h->b); break;
        case R_VIFTREF: vt_ref(h); break;
        case R_EXPECT: vt_expect(h); break;
        case R_VU1AT: vt_start(h->a); break;
        case R_MPGMAP: {
            uint32_t off;
            memcpy(&off, d, 4);
            vu_map_code(vus[1], h->a, off, h->b, rt.ram + VU_LIB_ADDR);
            break;
        }
        case R_MPGCOPY:
            memcpy(vus[1]->micro + h->a, d, h->b);
            vu_unmap_code(vus[1], h->a, h->b);
            break;
        case R_VU1: {
            /* bit 31: the EE raised its interrupts (bits 29, 30: SIGNAL,
             * FINISH it expects) */
            uint32_t want = (h->b >> 29) & 3u;
            vu_quiet = (int)(h->b >> 31);
            vu_quiet_fired = 0;
            vu_go(1, h->a == ~0u ? vus[1]->tpc : h->a, h->b & 0xffffu,
                  (h->b >> 16) & 0x3ffu);
            if (vu_quiet) {
                uint32_t got = (vu_quiet_fired & GS_CSR_SIGNAL ? 1u : 0u) |
                               (vu_quiet_fired & GS_CSR_FINISH ? 2u : 0u);
                vu_quiet = 0;
                if (got != want) {
                    /* not as the EE foresaw: raised late, counted */
                    __atomic_fetch_add(&rt.vu_sig_late, 1u, __ATOMIC_SEQ_CST);
                    if (vu_quiet_fired)
                        __atomic_fetch_or(&pend_irq, vu_quiet_fired,
                                          __ATOMIC_SEQ_CST);
                }
            }
            break;
        }
        case R_PRIV: {
            uint64_t v;
            memcpy(&v, d, 8);
            vs_priv(h->a, v);
            goto pass;
        }
        case R_GIF:
            gif_data_apply((int)h->a, d, h->b, ~0u);
            goto pass;
        case R_GIFREF: {
            const uint8_t *r;
            memcpy(&r, d, sizeof r);
            gif_data_apply((int)h->a, r, h->b, (uint32_t)(r - rt.ram));
            goto pass;
        }
        case R_VSYNC:
            vs_csr ^= GS_CSR_FIELD;
            vs_csr |= GS_CSR_VSINT;     /* its interrupt: the EE's side */
            goto pass;
        case R_QUIT:
            quit = 1;
            if (!gs_own)
                break;
            /* the GS stage's thread stops at it too */
            /* fall through */
        case R_CALL:
        pass: {
            /* on to the GS stage, as it is */
            uint8_t *p = q2_reserve(h->size);
            qcpy(p, h, h->size);
            q2_commit(h->size);
            break;
        }
        default: break;
        }
        q2_publish();
        tail += h->size;
        __atomic_store_n(&q1.tail, tail, __ATOMIC_SEQ_CST);
        if (__atomic_load_n(&ee_waiting, __ATOMIC_SEQ_CST) &&
            (int32_t)(tail - __atomic_load_n(&ee_target, __ATOMIC_SEQ_CST))
                >= 0)
            rt.gs_thread->event_signal(ev_done);
        if (quit)
            return;
    }
}

/* ---- the GS stage's own thread (rt.gs_stage_thread) ---- */

static void gs_stage_main(void *arg)
{
    (void)arg;
    for (;;) {
        uint32_t tail = q2.tail;
        if (__atomic_load_n(&q2.head, __ATOMIC_ACQUIRE) == tail) {
            __atomic_store_n(&gss_sleeping, 1, __ATOMIC_SEQ_CST);
            if (__atomic_load_n(&q2.head, __ATOMIC_SEQ_CST) == tail) {
                uint64_t t0 = rt.clock ? rt.clock() : 0;
                rec_end = 0;
                rt.gs_thread->event_wait(ev_gs);
                if (rt.clock)
                    rt.prof_gss_idle += rt.clock() - t0;
            }
            __atomic_store_n(&gss_sleeping, 0, __ATOMIC_SEQ_CST);
            continue;
        }
        const QHdr *h = (const QHdr *)(const void *)(q2.buf + (tail & (q2.size - 1)));
        int quit = h->type == R_QUIT;
        q2_run();
        if (quit)
            return;
    }
}

/* the EE waits until the VU thread has consumed everything queued (full:
 * and the GS stage has run all of it), then takes the SIGNAL/FINISH
 * interrupts the register shadow recorded */
static void side_sync(int full, int site)
{
    uint64_t w0 = rt.prof_wait;
    rt.gs_syncs++;
    ee_wait(q1w, full);
    /* the VU thread has run everything queued: its shadow is current */
    ee_csr = vs_csr;
    ee_siglblid = vs_siglblid;
    ee_csr_ok = 1;
    rt.prof_wait_site[site] += rt.prof_wait - w0;
    rt.wait_site_n[site]++;
    uint32_t bits = __atomic_exchange_n(&pend_irq, 0, __ATOMIC_SEQ_CST);
    if (bits) {
        rt_trace(RT_T_GS, "GS irq %x\n", bits);
        rt_intc_raise(0);
    }
    if (full && (vs_csr != gs_read_priv(GS_CSR) ||
                 vs_siglblid != gs_read_priv(GS_SIGLBLID)))
        rt_unimpl(0x7d000000u, "GS register shadow: CSR %llx/%llx "
                  "SIGLBLID %llx/%llx\n", (unsigned long long)vs_csr,
                  (unsigned long long)gs_read_priv(GS_CSR),
                  (unsigned long long)vs_siglblid,
                  (unsigned long long)gs_read_priv(GS_SIGLBLID));
}

void rt_gsvu_sync(void)
{
    if (threaded)
        side_sync(1, RT_WAIT_FULL);
}

/* VU1's memories: the VU thread done is enough */
void rt_gsvu_vu_sync(void)
{
    if (threaded) {
        side_sync(0, RT_WAIT_VUMEM);
        memset(ee_shv, 0, sizeof ee_shv);   /* the EE may write VU memory */
    }
}

void ps2rt_gs_sync(void)
{
    rt_gsvu_sync();
}

/* The EE waits until the GS stage is at most n vsyncs behind it. The
 * queues hold dozens of menu pictures (run 28): that many pictures late the
 * buttons show, and the game writes new data over buffers the queued
 * pictures still point to (the PS2 has read them after a picture). */
void ps2rt_gs_ahead(uint32_t n)
{
    if (!threaded || !gs_own)
        return;
    uint32_t target = ee_vsyncs - n;
    if ((int32_t)(__atomic_load_n(&gs_vsyncs, __ATOMIC_SEQ_CST) - target) >= 0)
        return;
    uint64_t t0 = rt.clock ? rt.clock() : 0;
    q1_flush();
    for (;;) {
        __atomic_store_n(&ee_waiting, 1, __ATOMIC_SEQ_CST);
        int done = (int32_t)(__atomic_load_n(&gs_vsyncs, __ATOMIC_SEQ_CST) -
                             target) >= 0;
        if (!done)
            rt.gs_thread->event_wait(ev_done);
        __atomic_store_n(&ee_waiting, 0, __ATOMIC_SEQ_CST);
        if (done)
            break;
    }
    if (rt.clock) {
        uint64_t d = rt.clock() - t0;
        rt.prof_ee_idle += d;
        rt.prof_wait += d;
    }
}

void ps2rt_gs_call(void (*fn)(void *data), const void *data, uint32_t len)
{
    if (!threaded) {
        fn((void *)(uintptr_t)data);
        return;
    }
    if (len > Q_CHUNK)
        rt_fatal("ps2rt_gs_call: %u bytes\n", len);
    /* the record: the function in 16 bytes, then the data */
    uint32_t size = 32u + ((len + 15u) & ~15u);
    uint8_t *p = q1_reserve(size);
    QHdr *h = (QHdr *)(void *)p;
    h->type = R_CALL;
    h->size = size;
    h->a = h->b = 0;
    memset(p + 16, 0, 16);
    memcpy(p + 16, &fn, sizeof fn);
    if (len)
        memcpy(p + 32, data, len);
    q1_publish(q1w + size);
    q1_flush();
}

/* queued since the last irq_check: GIF data that writes SIGNAL or FINISH
 * (found by the EE's walk of PATH2/PATH3), VU1 starts (whose XGKICK
 * packets the VU thread walks) */
static int irq_due_sig, irq_due_vu;
static void vt_kick_end(void);

/* after queueing work that can raise SIGNAL or FINISH: with either
 * unmasked, serial mode would have raised the interrupt by now. Only work
 * that writes SIGNAL or FINISH can raise one: GIF data the EE's walk
 * found it in, or VU1 programs (whose packets only the VU thread sees).
 * For those the EE waits until the VU thread has consumed the work: its
 * register shadow then holds the interrupts the GS will raise for it.
 * The GS stage runs the work later. Otherwise there is nothing to wait
 * for: serial mode would have raised nothing. */
static void irq_check(void)
{
    vt_kick_end();
    q1_flush();
    int sig = irq_due_sig, vu = irq_due_vu;
    uint32_t pred = ee_pred_irq;
    irq_due_sig = irq_due_vu = 0;
    ee_pred_irq = 0;
    if (pred) {
        /* foreseen (ee_kick_irq): raised as side_sync would */
        rt_trace(RT_T_GS, "GS irq %x (foreseen)\n", pred);
        rt_intc_raise(0);
    }
    if ((sh_priv[GS_IMR >> 4] & 0x300u) == 0x300u)
        return;
    if (sig || vu)
        side_sync(0, RT_WAIT_KICK);
    else if (vif_own && __atomic_load_n(&pend_irq, __ATOMIC_RELAXED) &&
             __atomic_exchange_n(&pend_irq, 0, __ATOMIC_SEQ_CST))
        rt_intc_raise(0);       /* late (vt_expect) */
}

/* VIF1/GIF data queued since the last rt_gsvu_irq_check */
static int irq_check_due;

/* the end of a DMA kick (before rt_update_next_event) or of a FIFO write:
 * the GS interrupts the data queued in it may raise. Serially they are
 * raised while the chain is walked, which only sets INTC's status and asks
 * for a poll that rt_update_next_event then overrides; nothing in between
 * looks at either. So one wait per kick, at its end, raises them at the
 * same point as serial mode -- instead of one per DMA tag (~100 a vsync
 * in the campaign, which leaves SIGNAL unmasked). */
void rt_gsvu_irq_check(void)
{
    q1_flush();
    if (!irq_check_due)
        return;
    irq_check_due = 0;
    irq_check();
}

/* ---- the GS side's entry points (from the EE) ------------------------- */

/*
 * Texture data by reference (not exact, by choice): a DMA chunk of PATH3
 * that is all IMAGE data, in EE RAM and at least GIF_REF_MIN qwords goes
 * to the VU thread and the GS stage as a pointer to the EE's RAM, not a
 * copy (~1.1 MB a field in Area 1, copied twice: ~6 % of the EE thread and
 * as much of the VU thread). The data is the game's resident textures,
 * which nothing writes while they are drawn; a write to them before the
 * GS stage reads them (a level loading over textures still queued) would
 * show the new bytes a field early. Packets (GIFtags, A+D) are copied.
 * Decided before the walk: the tag it continues is IMAGE and covers it.
 */
static int gif_ref_ok(int path, const uint8_t *p, uint32_t nqw)
{
    const GifWalk *w = path == 2 ? &p2s : &p3s;
    return path == 3 && nqw >= GIF_REF_MIN && w->active && w->flg == 2 &&
           w->nloop >= nqw && p >= rt.ram && p + nqw * 16u <= rt.ram + EE_RAM_SIZE;
}

void rt_gif(int path, const uint8_t *p, uint32_t nqw)
{
    if (!threaded) {
        gif_exec(path, p, nqw);
        return;
    }
    int ref = gif_ref_ok(path, p, nqw);
    int g = gif_data_sig(path, p, nqw);
    if (g & 1)
        irq_due_sig = 1;
    if (g)
        ee_csr_ok = 0;
    if (ref) {
        q1_put(R_GIFREF, (uint32_t)path, nqw, &p, sizeof p);
        irq_check_due = 1;
        return;
    }
    while (nqw) {
        uint32_t k = nqw < gif_chunk / 16 ? nqw : gif_chunk / 16;
        q1_put(R_GIF, (uint32_t)path, k, p, k * 16);
        p += k * 16;
        nqw -= k;
    }
    irq_check_due = 1;
}

void rt_gs_priv_write(uint32_t off, uint64_t v)
{
    if (!threaded) {
        priv_exec(off, v);
        return;
    }
    off &= 0x1ff0;
    if (off == GS_CSR && (v & GS_CSR_RESET)) {
        memset(&p2s, 0, sizeof p2s);        /* as the GS's paths */
        memset(&p3s, 0, sizeof p3s);
    }
    if (off == GS_IMR)
        sh_priv[GS_IMR >> 4] = v & 0x7f00;
    else if (off != GS_CSR && off <= GS_SIGLBLID)
        sh_priv[off >> 4] = v;
    if (off == GS_CSR) {                /* as vs_priv */
        ee_csr &= ~(v & 0x1f);
        if (v & GS_CSR_RESET)
            ee_csr &= ~(uint64_t)0x1f;
    } else if (off == GS_SIGLBLID) {
        ee_siglblid = v;
    }
    q1_put(R_PRIV, off, 0, &v, 8);
}

uint64_t rt_gs_priv_read(uint32_t off)
{
    if (!threaded)
        return gs_read_priv(off);
    off &= 0x1ff0;
    switch (off) {
    case GS_CSR: case GS_SIGLBLID:
        if (ee_csr_ok && !ee_csr_check)
            return off == GS_CSR ? ee_csr : ee_siglblid;
        if (ee_csr_ok) {
            uint64_t c = ee_csr, l = ee_siglblid;
            side_sync(0, RT_WAIT_CSR);
            if (c != vs_csr || l != vs_siglblid) {
                rt.vu_sig_late++;
                rt_log("CSR/SIGLBLID foreseen %llx/%llx, are %llx/%llx\n",
                       (unsigned long long)c, (unsigned long long)l,
                       (unsigned long long)vs_csr,
                       (unsigned long long)vs_siglblid);
            }
        } else {
            /* the shadow, once the VU thread has caught up */
            side_sync(0, RT_WAIT_CSR);
        }
        return off == GS_CSR ? vs_csr : vs_siglblid;
    /* the registers gs_read_priv returns that only the EE writes */
    case GS_PMODE: case GS_SMODE1: case GS_SMODE2: case GS_DISPFB1:
    case GS_DISPLAY1: case GS_DISPFB2: case GS_DISPLAY2: case GS_BGCOLOR:
    case GS_IMR: case GS_BUSDIR:
        return sh_priv[off >> 4];
    default:
        return 0;
    }
}

void rt_gs_vsync(void)
{
    if (!threaded) {
        vsync_exec();
        return;
    }
    q1_put(R_VSYNC, 0, 0, NULL, 0);
    q1_flush();
    ee_vsyncs++;
    ee_csr ^= GS_CSR_FIELD;             /* as the VU thread's R_VSYNC */
    ee_csr |= GS_CSR_VSINT;
    if (!(sh_priv[GS_IMR >> 4] & (1u << 11))) {
        rt_trace(RT_T_GS, "GS irq %x\n", GS_CSR_VSINT);
        rt_intc_raise(0);
    }
}

void rt_gs_frame_stats(unsigned out[4])
{
    if (threaded) {
        /* the GS side's counters: only the --dump-dir index wants them */
        if (!rt.dump_dir) {
            memset(out, 0, 4 * sizeof out[0]);
            return;
        }
        rt_gsvu_sync();
    }
    memcpy(out, gif_qw, sizeof gif_qw);
    memset(gif_qw, 0, sizeof gif_qw);
}

/* ---- VU ------------------------------------------------------------------- */

#ifdef VU_PROFILE
/* YGO_VU_REC=FILE,V0,V1[,MAX]: the VU programs started in vsyncs
 * [V0, V1), up to MAX of them (default 4000), as cases for
 * vu_check (tools/ygo_vu_fastcheck.py): unit, start
 * address, the code upload map as runs, the state (vu_state_save). */
static FILE *rec_f;
static uint32_t rec_v0, rec_v1, rec_max = 4000, rec_n;
static int rec_init;

static void put32(uint32_t v)
{
    fwrite(&v, 4, 1, rec_f);   /* little-endian host */
}

static void vu_record(int unit, uint32_t addr, const VUState *vu)
{
    static uint8_t blob[64 * 1024];
    uint32_t k, n, runs = 0, pass;
    if (!rec_init) {
        const char *e = getenv("YGO_VU_REC");
        char path[512];
        rec_init = 1;
        if (e && sscanf(e, "%511[^,],%u,%u,%u", path, &rec_v0, &rec_v1,
                        &rec_max) >= 3 && (rec_f = fopen(path, "wb"))) {
            fwrite("VUC1", 1, 4, rec_f);
            put32(0);
        }
    }
    if (!rec_f || rt.vsync_count < rec_v0 || rt.vsync_count >= rec_v1 ||
            rec_n >= rec_max || vu_state_size() > sizeof blob)
        return;
    n = (vu->micro_mask + 1u) / 8u;
    put32((uint32_t)unit);
    put32(addr);
    for (pass = 0; pass < 2; pass++) {
        if (pass)
            put32(runs);
        for (k = 0; k < n; ) {
            uint32_t e = k + 1;
            if (!vu->umap[k]) {
                k++;
                continue;
            }
            while (e < n && vu->umap[e] == vu->umap[e - 1] + 1u)
                e++;
            if (pass) {
                put32(k * 8u);
                put32((vu->umap[k] - 1u) * 8u);
                put32((e - k) * 8u);
            } else {
                runs++;
            }
            k = e;
        }
    }
    vu_state_save(vu, blob);
    fwrite(blob, 1, vu_state_size(), rec_f);
    rec_n++;
    fseek(rec_f, 4, SEEK_SET);
    put32(rec_n);
    fseek(rec_f, 0, SEEK_END);
}
#endif

/* a VU program with TOP and ITOP as the VIF gave them (VU0: ITOP only) */
static void vu_go(int unit, uint32_t addr, uint32_t top, uint32_t itop)
{
    VUState *vu = vus[unit];
    if (unit == 1)
        vu->top = top;
    vu->itop = itop;
    vu->budget = VU_BUDGET;
#ifdef VU_PROFILE
    vu_record(unit, addr, vu);
#endif
    /* threaded: the GS side's VU1 time only (VU0 runs on the EE thread) */
    int prof = rt.prof_detail && (!threaded || unit == 1);
    uint64_t t0 = prof ? prof_t0() : 0;
    if (prof)
        rt.prof_in_vu++;
    if (unit == 1)
        fs_cur = addr >> 3;
    int why = vu_exec(vu, addr);
    if (prof) {
        rt.prof_in_vu--;
        rt.prof_vu += rt.clock() - t0;
    }
    if (unit == 1 && why == VU_STOP_END)
        fs_mark(fs_cur, FS_RAN);
    vu_runs[unit]++;
    rt_trace(RT_T_DMA, "VU%d exec %04x -> %d tpc %04x\n", unit, addr, why,
             vu->tpc);
    if (why != VU_STOP_END) {
        vu_fail[unit]++;
        rt_unimpl(0x7e000000u ^ (uint32_t)(unit << 20) ^ addr ^ (uint32_t)why,
                  "VU%d program at %04x stopped (%d) at %04x\n", unit, addr,
                  why, vu->tpc);
    }
}

/* the VIF starts a VU program at addr (~0: MSCNT, where it stopped). The
 * VIF's side -- TOP, ITOP, VU1's double buffering -- is done here, on the
 * EE thread when VIF1 is threaded; VU1 then runs on the VU thread */
static void vu_run(int unit, uint32_t addr)
{
    Vif *v = &vif[unit];
    uint32_t top = v->tops, itop = v->itops;
    if (unit == 1) {
        /* double buffering: the next TOPS is the other half */
        v->dbf ^= 1;
        v->tops = v->base + (v->dbf ? v->ofst : 0);
        if (vif_own) {
            tm_dirty = 1;
            if ((addr == ~0u || rt.vsync_count < rt.vu1_from) &&
                fs_skippable(addr)) {
                fs_last_skipped = 1;
                return;
            }
            fs_last_skipped = 0;
            vu_go(1, addr == ~0u ? vus[1]->tpc : addr, top, itop);
            return;
        }
        /* frame skip: a skipped frame (or MSCNT after a skip) */
        if ((rt.vu_skip || addr == ~0u) && fs_skippable(addr)) {
            fs_last_skipped = 1;
            fs_frame_skipped = 1;
            fs_skip_vsync = rt.vsync_count;
            rt.vu_skipped++;
            return;
        }
        fs_last_skipped = 0;
        if (threaded) {
            uint32_t fire = 0, b = top | itop << 16, ka[16], nk;
            uint64_t kv[16];
            if (addr != ~0u &&
                ee_ulib[(addr >> 3) & 2047u] == LIB_XGKICK_GS / 8u + 1u &&
                ee_kick_irq(top, &fire, ka, kv, &nk)) {
                b |= 1u << 31 | (fire & GS_CSR_SIGNAL ? 1u << 29 : 0u) |
                     (fire & GS_CSR_FINISH ? 1u << 30 : 0u);
                ee_pred_irq |= fire;
                for (uint32_t j = 0; j < nk; j++)
                    ee_reg(ka[j], kv[j]);
            } else if (addr != ~0u && fs_skippable(addr)) {
                /* a program that has run, never writing SIGNAL or FINISH
                 * (the drawing chains): foreseen to raise nothing */
                b |= 1u << 31;
            } else {
                irq_due_vu = 1;
                ee_csr_ok = 0;
            }
            memset(ee_shv, 0, sizeof ee_shv);
            q1_put(R_VU1, addr, b, NULL, 0);
            return;
        }
    }
    vu_go(unit, addr == ~0u ? vus[unit]->tpc : addr, top, itop);
}

/* ---- UNPACK ------------------------------------------------------------- */

static uint32_t unpack_bits(uint32_t cmd)
{
    uint32_t vn = (cmd >> 2) & 3, vl = cmd & 3;
    if (vl == 3)
        return 16;                      /* V4-5 */
    return (32u >> vl) * (vn + 1);
}

static uint32_t unpack_count(uint32_t cycle, uint32_t num)
{
    uint32_t wl = (cycle >> 8) & 0xff, cl = cycle & 0xff;
    uint32_t n = num ? num : 256;
    if (wl > cl && cl) {
        /* filling write: only cl of every wl vectors come from the stream */
        return (n / wl) * cl + (n % wl < cl ? n % wl : cl);
    }
    return n;
}

static uint32_t unpack_words_c(uint32_t cycle, uint32_t code)
{
    uint32_t cmd = (code >> 24) & 0x7f, num = (code >> 16) & 0xff;
    return (unpack_count(cycle, num) * unpack_bits(cmd) + 31) / 32;
}

/*
 * UNPACK is streamed: the data is decoded straight from the DMA chunk (or
 * queue record) into VU memory as it arrives, with no staging copy; only a
 * vector split between two chunks waits in ucarry. The common case -- STMOD
 * 0 and no filling write (WL <= CL) -- runs one loop per format, with plain
 * stores or, under a mask, per-row select masks computed once per UNPACK.
 * The rest (STMOD 1/2, WL > CL) goes vector by vector through the per-lane
 * rules (unp_store_slow). Either way the same words are written in the
 * same order as by a model that waits for the whole command.
 */

static inline uint32_t rd32(const uint8_t *s)
{
    uint32_t x;
    memcpy(&x, s, 4);
    return x;
}

static inline uint32_t rd16(const uint8_t *s)
{
    uint16_t x;
    memcpy(&x, s, 2);
    return x;
}

/* the vector's lanes as the stream gives them (V2: z, w = x, y; S: all x;
 * V3: w unused) */
#define UNP_S32   x = rd32(s); y = z = w = x
#define UNP_V2_32 x = rd32(s); y = rd32(s + 4); z = x; w = y
#define UNP_V3_32 x = rd32(s); y = rd32(s + 4); z = rd32(s + 8); w = 0
#define UNP_V4_32 x = rd32(s); y = rd32(s + 4); z = rd32(s + 8); \
                  w = rd32(s + 12)
#define UNP_S16(T)   x = (uint32_t)(T)rd16(s); y = z = w = x
#define UNP_V2_16(T) x = (uint32_t)(T)rd16(s); y = (uint32_t)(T)rd16(s + 2); \
                     z = x; w = y
#define UNP_V3_16(T) x = (uint32_t)(T)rd16(s); y = (uint32_t)(T)rd16(s + 2); \
                     z = (uint32_t)(T)rd16(s + 4); w = 0
#define UNP_V4_16(T) x = (uint32_t)(T)rd16(s); y = (uint32_t)(T)rd16(s + 2); \
                     z = (uint32_t)(T)rd16(s + 4); w = (uint32_t)(T)rd16(s + 6)
#define UNP_S8(T)    x = (uint32_t)(T)s[0]; y = z = w = x
#define UNP_V2_8(T)  x = (uint32_t)(T)s[0]; y = (uint32_t)(T)s[1]; z = x; w = y
#define UNP_V3_8(T)  x = (uint32_t)(T)s[0]; y = (uint32_t)(T)s[1]; \
                     z = (uint32_t)(T)s[2]; w = 0
#define UNP_V4_8(T)  x = (uint32_t)(T)s[0]; y = (uint32_t)(T)s[1]; \
                     z = (uint32_t)(T)s[2]; w = (uint32_t)(T)s[3]
#define UNP_V45   { uint32_t c_ = rd16(s); x = (c_ & 0x1fu) << 3;           \
                    y = ((c_ >> 5) & 0x1fu) << 3;                           \
                    z = ((c_ >> 10) & 0x1fu) << 3;                          \
                    w = ((c_ >> 15) & 1u) << 7; }

typedef void (*UnpFn)(Vif *v, uint32_t *mem, const uint8_t *s, uint32_t k);

/*
 * Threaded VIF1 (v->rec): the parser runs on the EE thread and an UNPACK's
 * vectors go into an R_UNP record of q1, finished -- row/column, STMOD and
 * masks applied -- with the lanes each one writes; the VU thread only
 * stores them (unp_apply). The lanes a vector leaves alone (write protect,
 * V3's w) are the only part that depends on VU memory, so the result is
 * the same. Record: QHdr {R_UNP, size, a = n vectors}, UnpRec, n qwords,
 * n lane-mask bytes. One record per UNPACK and DMA chunk.
 */
typedef struct UnpRec {
    uint32_t qa, pos, wl, skip;     /* the first vector's address and
                                     * position in its WL cycle; the step */
} UnpRec;

#define UR_MAX (16u + 16u + 256u * 16u + 256u)
static uint8_t *ur_base;            /* the record being filled, or NULL */
static uint32_t *ur_out;            /* its next vector */
static uint32_t ur_n;
static uint8_t ur_en[256];          /* the lanes written, per vector */

static void ur_open(const Vif *v)
{
    if (ur_base)
        return;
    ur_base = q1_reserve(UR_MAX);
    UnpRec *r = (UnpRec *)(void *)(ur_base + 16);
    r->qa = v->u_qa;
    r->pos = v->u_pos;
    r->wl = v->u_wl;
    r->skip = v->u_wl <= v->u_cl ? v->u_cl - v->u_wl : 0;
    ur_out = (uint32_t *)(void *)(ur_base + 32);
    ur_n = 0;
}

static void ur_close(void)
{
    if (!ur_base)
        return;
    if (ur_n) {
        uint32_t size = 32u + ur_n * 16u + ((ur_n + 15u) & ~15u);
        QHdr *h = (QHdr *)(void *)ur_base;
        memcpy(ur_base + 32 + ur_n * 16u, ur_en, ur_n);
        h->type = R_UNP;
        h->size = size;
        h->a = ur_n;
        h->b = 0;
        q1_publish(q1w + size);
    }
    ur_base = NULL;
}

/* the VU thread: an R_UNP record into VU1 data memory */
static void unp_apply(const QHdr *h)
{
    const UnpRec *r = (const UnpRec *)(const void *)(h + 1);
    const uint32_t *d = (const uint32_t *)(const void *)(r + 1);
    uint32_t n = h->a;
    const uint8_t *en = (const uint8_t *)(d + n * 4);
    uint32_t *mem = vus[1]->mem.w, qm = vus[1]->data_mask >> 4;
    uint32_t qa = r->qa, pos = r->pos, wl = r->wl, skip = r->skip;
    for (uint32_t i = 0; i < n; i++, d += 4) {
        uint32_t *q = mem + (qa & qm) * 4, e = en[i];
        if (e == 15) {
            q[0] = d[0];
            q[1] = d[1];
            q[2] = d[2];
            q[3] = d[3];
        } else if (e == 7) {
            q[0] = d[0];
            q[1] = d[1];
            q[2] = d[2];
        } else {
            for (int l = 0; l < 4; l++)
                if (e >> l & 1)
                    q[l] = d[l];
        }
        qa++;
        if (++pos == wl) {
            pos = 0;
            qa += skip;
        }
    }
}

/* k whole vectors from s, STMOD 0, WL <= CL. W3: the format writes w (all
 * but V3); MASKED: each lane through the row's select masks; REC: into the
 * open R_UNP record (mem = its next vector) instead of VU memory */
#define UNP_FN(NAME, VSZ, DECODE, W3, MASKED, REC)                           \
static void NAME(Vif *v, uint32_t *mem, const uint8_t *s, uint32_t k)        \
{                                                                            \
    uint32_t qa = v->u_qa, pos = v->u_pos, wl = v->u_wl;                     \
    uint32_t skip = v->u_cl - wl, qm = v->u_qmask;                           \
    uint8_t *en = ur_en + ur_n;                                              \
    (void)en; (void)qm;                                                      \
    for (; k; k--, s += (VSZ)) {                                             \
        uint32_t x, y, z, w;                                                 \
        uint32_t *q = (REC) ? mem : mem + (qa & qm) * 4;                     \
        DECODE;                                                              \
        if (MASKED) {                                                        \
            uint32_t r = pos < 3 ? pos : 3;                                  \
            const uint32_t *ds = v->u_dsel[r], *cv = v->u_cval[r];           \
            if (REC) {                                                       \
                q[0] = (x & ds[0]) | cv[0];                                  \
                q[1] = (y & ds[1]) | cv[1];                                  \
                q[2] = (z & ds[2]) | cv[2];                                  \
                q[3] = (w & ds[3]) | cv[3];                                  \
                *en++ = v->u_en[r];                                          \
            } else {                                                         \
                q[0] = (q[0] & ds[4]) | (x & ds[0]) | cv[0];                 \
                q[1] = (q[1] & ds[5]) | (y & ds[1]) | cv[1];                 \
                q[2] = (q[2] & ds[6]) | (z & ds[2]) | cv[2];                 \
                q[3] = (q[3] & ds[7]) | (w & ds[3]) | cv[3];                 \
            }                                                                \
        } else {                                                             \
            q[0] = x;                                                        \
            q[1] = y;                                                        \
            q[2] = z;                                                        \
            if ((W3) || (REC))                                               \
                q[3] = w;                                                    \
            if (REC)                                                         \
                *en++ = (W3) ? 15 : 7;                                       \
        }                                                                    \
        if (REC)                                                             \
            mem += 4;                                                        \
        qa++;                                                                \
        if (++pos == wl) {                                                   \
            pos = 0;                                                         \
            qa += skip;                                                      \
        }                                                                    \
    }                                                                        \
    v->u_qa = qa;                                                            \
    v->u_pos = pos;                                                          \
}

#define UNP_FNS(NAME, VSZ, DECODE, W3)                                       \
    UNP_FN(NAME, VSZ, DECODE, W3, 0, 0)                                      \
    UNP_FN(NAME##_m, VSZ, DECODE, W3, 1, 0)                                  \
    UNP_FN(NAME##_r, VSZ, DECODE, W3, 0, 1)                                  \
    UNP_FN(NAME##_m_r, VSZ, DECODE, W3, 1, 1)

UNP_FNS(unp_s32, 4, UNP_S32, 1)
UNP_FNS(unp_v2_32, 8, UNP_V2_32, 1)
UNP_FNS(unp_v3_32, 12, UNP_V3_32, 0)
UNP_FNS(unp_v4_32, 16, UNP_V4_32, 1)
UNP_FNS(unp_s16s, 2, UNP_S16(int16_t), 1)
UNP_FNS(unp_s16u, 2, UNP_S16(uint16_t), 1)
UNP_FNS(unp_v2_16s, 4, UNP_V2_16(int16_t), 1)
UNP_FNS(unp_v2_16u, 4, UNP_V2_16(uint16_t), 1)
UNP_FNS(unp_v3_16s, 6, UNP_V3_16(int16_t), 0)
UNP_FNS(unp_v3_16u, 6, UNP_V3_16(uint16_t), 0)
UNP_FNS(unp_v4_16s, 8, UNP_V4_16(int16_t), 1)
UNP_FNS(unp_v4_16u, 8, UNP_V4_16(uint16_t), 1)
UNP_FNS(unp_s8s, 1, UNP_S8(int8_t), 1)
UNP_FNS(unp_s8u, 1, UNP_S8(uint8_t), 1)
UNP_FNS(unp_v2_8s, 2, UNP_V2_8(int8_t), 1)
UNP_FNS(unp_v2_8u, 2, UNP_V2_8(uint8_t), 1)
UNP_FNS(unp_v3_8s, 3, UNP_V3_8(int8_t), 0)
UNP_FNS(unp_v3_8u, 3, UNP_V3_8(uint8_t), 0)
UNP_FNS(unp_v4_8s, 4, UNP_V4_8(int8_t), 1)
UNP_FNS(unp_v4_8u, 4, UNP_V4_8(uint8_t), 1)
UNP_FNS(unp_v45, 2, UNP_V45, 1)

/* by REC, format (vn * 3 + vl, 12 = V4-5), USN, mask */
#define UNP_ROW(A, B, S)                                                     \
    {{A##S, A##_m##S}, {B##S, B##_m##S}}
#define UNP_TABLE(S) {                                                       \
    UNP_ROW(unp_s32, unp_s32, S),                                            \
    UNP_ROW(unp_s16s, unp_s16u, S),                                          \
    UNP_ROW(unp_s8s, unp_s8u, S),                                            \
    UNP_ROW(unp_v2_32, unp_v2_32, S),                                        \
    UNP_ROW(unp_v2_16s, unp_v2_16u, S),                                      \
    UNP_ROW(unp_v2_8s, unp_v2_8u, S),                                        \
    UNP_ROW(unp_v3_32, unp_v3_32, S),                                        \
    UNP_ROW(unp_v3_16s, unp_v3_16u, S),                                      \
    UNP_ROW(unp_v3_8s, unp_v3_8u, S),                                        \
    UNP_ROW(unp_v4_32, unp_v4_32, S),                                        \
    UNP_ROW(unp_v4_16s, unp_v4_16u, S),                                      \
    UNP_ROW(unp_v4_8s, unp_v4_8u, S),                                        \
    UNP_ROW(unp_v45, unp_v45, S) }

static const UnpFn unp_fns[2][13][2][2] = { UNP_TABLE(), UNP_TABLE(_r) };

/* one vector of the current format (the slow path) */
static void unp_decode(const Vif *v, const uint8_t *s, uint32_t d[4])
{
    uint32_t x, y, z, w;
    int usn = (int)v->u_usn;
    switch (v->u_fmt) {
    case 0: UNP_S32; break;
    case 1: if (usn) { UNP_S16(uint16_t); } else { UNP_S16(int16_t); } break;
    case 2: if (usn) { UNP_S8(uint8_t); } else { UNP_S8(int8_t); } break;
    case 3: UNP_V2_32; break;
    case 4: if (usn) { UNP_V2_16(uint16_t); } else { UNP_V2_16(int16_t); }
            break;
    case 5: if (usn) { UNP_V2_8(uint8_t); } else { UNP_V2_8(int8_t); } break;
    case 6: UNP_V3_32; break;
    case 7: if (usn) { UNP_V3_16(uint16_t); } else { UNP_V3_16(int16_t); }
            break;
    case 8: if (usn) { UNP_V3_8(uint8_t); } else { UNP_V3_8(int8_t); } break;
    case 9: UNP_V4_32; break;
    case 10: if (usn) { UNP_V4_16(uint16_t); } else { UNP_V4_16(int16_t); }
             break;
    case 11: if (usn) { UNP_V4_8(uint8_t); } else { UNP_V4_8(int8_t); } break;
    default: UNP_V45; break;
    }
    d[0] = x;
    d[1] = y;
    d[2] = z;
    d[3] = w;
}

/* one vector by the per-lane rules (any STMOD, filling writes) */
static void unp_store_slow(Vif *v, const uint32_t data[4], int from_stream)
{
    uint32_t *q = v->rec ? ur_out
                         : &vus[v->unit]->mem.w[(v->u_qa & v->u_qmask) * 4];
    uint32_t row = v->u_pos < 3 ? v->u_pos : 3, en = 0xf;
    int v3 = v->u_fmt >= 6 && v->u_fmt <= 8;
    for (int lane = 0; lane < 4; lane++) {
        uint32_t m = v->u_msk ? (v->mask >> (row * 8 + (uint32_t)lane * 2)) & 3
                              : 0;
        if (!from_stream && m == 0)
            m = 2;      /* filling write without a mask: the column */
        if (v3 && lane == 3 && m == 0) {
            en &= ~(1u << lane);
            continue;   /* V3 leaves w alone */
        }
        switch (m) {
        case 0: {
            uint32_t d = data[lane];
            if (v->mode == 1)
                d += v->row[lane];
            else if (v->mode == 2) {
                d += v->row[lane];
                v->row[lane] = d;
                v->u_mkey = 0;
            }
            q[lane] = d;
            break;
        }
        case 1: q[lane] = v->row[lane]; break;
        case 2: q[lane] = v->col[row]; break;
        default: en &= ~(1u << lane); break;   /* write protect */
        }
    }
    if (v->rec) {
        ur_en[ur_n++] = (uint8_t)en;
        ur_out += 4;
    }
    v->u_i++;
    v->u_qa++;
    if (++v->u_pos == v->u_wl) {
        v->u_pos = 0;
        if (v->u_wl <= v->u_cl)
            v->u_qa += v->u_cl - v->u_wl;
    }
}

/* filling write: the vectors that do not come from the stream, up to the
 * next one that does (or to the end of the command) */
static void unp_fill(Vif *v)
{
    static const uint32_t none[4];
    while (v->u_i < v->u_n && v->u_wl > v->u_cl && v->u_pos >= v->u_cl)
        unp_store_slow(v, none, 0);
}

/* k whole vectors of stream data at s */
static void unp_vectors(Vif *v, const uint8_t *s, uint32_t k)
{
    if (v->u_fast) {
        if (v->rec) {
            v->u_fast(v, ur_out, s, k);
            ur_out += 4 * k;
            ur_n += k;
        } else {
            v->u_fast(v, vus[v->unit]->mem.w, s, k);
        }
        return;
    }
    for (; k; k--, s += v->u_vsz) {
        uint32_t d[4];
        unp_fill(v);
        if (v->u_i >= v->u_n)
            return;
        unp_decode(v, s, d);
        unp_store_slow(v, d, 1);
    }
}

static void unp_masks(Vif *v, uint32_t fmt);

/* an UNPACK command (v->code) starts */
static void unpack_begin(Vif *v)
{
    const VUState *vu = vus[v->unit];
    uint32_t code = v->code, cmd = (code >> 24) & 0x7f;
    uint32_t num = (code >> 16) & 0xff, imm = code & 0xffff;
    uint32_t vn = (cmd >> 2) & 3, vl = cmd & 3;
    uint32_t wl = (v->cycle >> 8) & 0xff, cl = v->cycle & 0xff;
    v->u_msk = (cmd >> 4) & 1;
    v->u_usn = (imm >> 14) & 1;
    v->u_fmt = vl == 3 ? 12 : vn * 3 + vl;
    v->u_vsz = unpack_bits(cmd) / 8;
    v->u_left = unpack_count(v->cycle, num) * v->u_vsz;
    v->u_n = num ? num : 256;
    v->u_i = 0;
    v->u_wl = wl ? wl : 1;
    v->u_cl = cl ? cl : 1;
    v->u_pos = 0;
    v->u_qa = imm & 0x3ff;
    if ((imm >> 15) & 1)
        v->u_qa += v->tops;
    v->u_qmask = vu->data_mask >> 4;
    v->nucarry = 0;
    v->u_fast = NULL;
    if (v->mode != 0 || v->u_wl > v->u_cl)
        return;
    v->u_fast = unp_fns[v->rec][v->u_fmt][v->u_usn][v->u_msk];
    if (v->u_msk)
        unp_masks(v, v->u_fmt);
}

/* the masked UNPACK's per-row tables, for format fmt (made again only
 * when the mask, row or column registers, or V3-ness, changed) */
static void unp_masks(Vif *v, uint32_t fmt)
{
    int v3 = fmt >= 6 && fmt <= 8;
    if (v->u_mkey == (uint32_t)v3 + 1u)
        return;
    v->u_mkey = (uint32_t)v3 + 1u;
    {
        /* per row: ds[0..3] the lanes from the data, ds[4..7] the lanes
         * kept, cv the row/column values */
        for (uint32_t r = 0; r < 4; r++) {
            uint32_t *ds = v->u_dsel[r], *cv = v->u_cval[r], en = 0xf;
            for (uint32_t lane = 0; lane < 4; lane++) {
                uint32_t m = (v->mask >> (r * 8 + lane * 2)) & 3;
                int keep = m == 3 || (m == 0 && v3 && lane == 3);
                ds[lane] = m == 0 && !keep ? ~0u : 0;
                ds[4 + lane] = keep ? ~0u : 0;
                cv[lane] = m == 1 ? v->row[lane] : m == 2 ? v->col[r] : 0;
                if (keep)
                    en &= ~(1u << lane);
            }
            v->u_en[r] = (uint8_t)en;
        }
    }
}

/* data words of the UNPACK being received */
static void unpack_data(Vif *v, const uint8_t *d, uint32_t nbytes)
{
    /* the stream's bytes; the rest of the last word is padding */
    if (nbytes > v->u_left)
        nbytes = v->u_left;
    v->u_left -= nbytes;
    if (v->rec)
        ur_open(v);
    if (v->nucarry) {
        uint32_t t = v->u_vsz - v->nucarry;
        if (t > nbytes)
            t = nbytes;
        memcpy(v->ucarry + v->nucarry, d, t);
        v->nucarry += t;
        d += t;
        nbytes -= t;
        if (v->nucarry < v->u_vsz)
            return;
        unp_vectors(v, v->ucarry, 1);
        v->nucarry = 0;
    }
    uint32_t k = nbytes / v->u_vsz;
    if (k)
        unp_vectors(v, d, k);
    v->nucarry = nbytes - k * v->u_vsz;
    memcpy(v->ucarry, d + k * v->u_vsz, v->nucarry);
}

/* the UNPACK's data is complete: a filling write's trailing vectors */
static void unpack_end(Vif *v)
{
    if (v->rec)
        ur_open(v);
    if (!v->u_fast)
        unp_fill(v);
    if (v->rec)
        ur_close();
}


/*
 * The quick UNPACK (threaded VIF1): STMOD 0, WL <= CL, all its data in
 * the DMA chunk at hand -- every UNPACK of Area 1 but ~1 %. The general
 * path above cost ~1 070 instructions an UNPACK of ~14 vectors on the 3DS
 * (Azahar: a tick an instruction), ~240 of them the vectors: the rest was
 * the streaming state (open record, carry, the per-vector lane bytes, two
 * divisions by the vector size, the mask tables made afresh). Here the
 * record is reserved at its size, the vectors decoded into it by one loop
 * per format with no address arithmetic (unp_q*), and the lanes written
 * go once per row in the header: R_UNPQ, QHdr {a = n, b = the lanes
 * written per row, 4 bits each}, UnpRec {qa, 0, WL, CL - WL}, n qwords.
 */
typedef void (*UnpQFn)(const Vif *v, uint32_t *q, const uint8_t *s,
                       uint32_t n, uint32_t wl);

#define UNPQ_FN(NAME, VSZ, DECODE, W3, MASKED)                               \
static void NAME(const Vif *v, uint32_t *q, const uint8_t *s, uint32_t n,    \
                 uint32_t wl)                                                \
{                                                                            \
    uint32_t pos = 0;                                                        \
    (void)v; (void)wl; (void)pos;                                            \
    for (; n; n--, s += (VSZ), q += 4) {                                     \
        uint32_t x, y, z, w;                                                 \
        DECODE;                                                              \
        if (MASKED) {                                                        \
            if (pos >= 3) {                                                  \
                /* rows 3 on share one table: a run of them, the table in \
                 * registers */                                              \
                uint32_t m = wl - pos < n ? wl - pos : n;                    \
                const uint32_t *ds = v->u_dsel[3], *cv = v->u_cval[3];       \
                uint32_t d0 = ds[0], d1 = ds[1], d2 = ds[2], d3 = ds[3];     \
                uint32_t c0 = cv[0], c1 = cv[1], c2 = cv[2], c3 = cv[3];     \
                n -= m - 1;                                                  \
                pos = 0;                                                     \
                for (;;) {                                                   \
                    q[0] = (x & d0) | c0;                                    \
                    q[1] = (y & d1) | c1;                                    \
                    q[2] = (z & d2) | c2;                                    \
                    q[3] = (w & d3) | c3;                                    \
                    if (!--m)                                                \
                        break;                                               \
                    s += (VSZ);                                              \
                    q += 4;                                                  \
                    DECODE;                                                  \
                }                                                            \
                continue;                                                    \
            }                                                                \
            const uint32_t *ds = v->u_dsel[pos], *cv = v->u_cval[pos];       \
            q[0] = (x & ds[0]) | cv[0];                                      \
            q[1] = (y & ds[1]) | cv[1];                                      \
            q[2] = (z & ds[2]) | cv[2];                                      \
            q[3] = (w & ds[3]) | cv[3];                                      \
            if (++pos == wl)                                                 \
                pos = 0;                                                     \
        } else {                                                             \
            q[0] = x;                                                        \
            q[1] = y;                                                        \
            q[2] = z;                                                        \
            if (W3)                                                          \
                q[3] = w;                                                    \
        }                                                                    \
    }                                                                        \
}

#define UNPQ_FNS(NAME, VSZ, DECODE, W3)                                      \
    UNPQ_FN(NAME##_q, VSZ, DECODE, W3, 0)                                    \
    UNPQ_FN(NAME##_qm, VSZ, DECODE, W3, 1)

UNPQ_FNS(unp_s32, 4, UNP_S32, 1)
UNPQ_FNS(unp_v2_32, 8, UNP_V2_32, 1)
UNPQ_FN(unp_v3_32_qm, 12, UNP_V3_32, 0, 1)
UNPQ_FNS(unp_v4_32, 16, UNP_V4_32, 1)
UNPQ_FNS(unp_s16s, 2, UNP_S16(int16_t), 1)
UNPQ_FNS(unp_s16u, 2, UNP_S16(uint16_t), 1)
UNPQ_FNS(unp_v2_16s, 4, UNP_V2_16(int16_t), 1)
UNPQ_FNS(unp_v2_16u, 4, UNP_V2_16(uint16_t), 1)
UNPQ_FNS(unp_v3_16s, 6, UNP_V3_16(int16_t), 0)
UNPQ_FNS(unp_v3_16u, 6, UNP_V3_16(uint16_t), 0)
UNPQ_FNS(unp_v4_16s, 8, UNP_V4_16(int16_t), 1)
UNPQ_FNS(unp_v4_16u, 8, UNP_V4_16(uint16_t), 1)
UNPQ_FNS(unp_s8s, 1, UNP_S8(int8_t), 1)
UNPQ_FNS(unp_s8u, 1, UNP_S8(uint8_t), 1)
UNPQ_FNS(unp_v2_8s, 2, UNP_V2_8(int8_t), 1)
UNPQ_FNS(unp_v2_8u, 2, UNP_V2_8(uint8_t), 1)
UNPQ_FNS(unp_v3_8s, 3, UNP_V3_8(int8_t), 0)
UNPQ_FNS(unp_v3_8u, 3, UNP_V3_8(uint8_t), 0)
UNPQ_FNS(unp_v45, 2, UNP_V45, 1)

/* The loops nearly every vector goes through, the vectors one after the
 * other in memory (n >= 1; s is word aligned, as all of a VIF stream).
 * ARM: load and store multiples, two to seven instructions a vector. */
#if defined(__arm__) && !defined(__thumb__)
#define UNP_ARM 1
#else
#define UNP_ARM 0
#endif

/* V3-32: x, y, z written, w as it was */
static void unp_v3_32_q(const Vif *v, uint32_t *q, const uint8_t *s,
                        uint32_t n, uint32_t wl)
{
    (void)v; (void)wl;
#if UNP_ARM
    __asm__ volatile(
        "1: ldmia %[s]!, {r4, r5, r6}\n"
        "   subs  %[n], %[n], #1\n"
        "   stmia %[q], {r4, r5, r6}\n"
        "   add   %[q], %[q], #16\n"
        "   bne   1b\n"
        : [s] "+r"(s), [q] "+r"(q), [n] "+r"(n)
        : : "r4", "r5", "r6", "cc", "memory");
#else
    for (; n; n--, s += 12, q += 4) {
        q[0] = rd32(s);
        q[1] = rd32(s + 4);
        q[2] = rd32(s + 8);
    }
#endif
}

/* V3-32 with w = c (STMASK 0x40404040: w from the row register) */
static void unp_v3_32_w(uint32_t *q, const uint8_t *s, uint32_t n, uint32_t c)
{
#if UNP_ARM
    register uint32_t c_ __asm__("r8") = c;
    __asm__ volatile(
        "1: ldmia %[s]!, {r4, r5, r6}\n"
        "   subs  %[n], %[n], #1\n"
        "   stmia %[q]!, {r4, r5, r6, r8}\n"
        "   bne   1b\n"
        : [s] "+r"(s), [q] "+r"(q), [n] "+r"(n)
        : "r"(c_) : "r4", "r5", "r6", "cc", "memory");
#else
    for (; n; n--, s += 12, q += 4) {
        q[0] = rd32(s);
        q[1] = rd32(s + 4);
        q[2] = rd32(s + 8);
        q[3] = c;
    }
#endif
}

/* V2-32, x and y written (STMASK 0xf0f0f0f0: z, w kept) */
static void unp_v2_32_xy(uint32_t *q, const uint8_t *s, uint32_t n)
{
#if UNP_ARM
    __asm__ volatile(
        "1: ldmia %[s]!, {r4, r5}\n"
        "   subs  %[n], %[n], #1\n"
        "   strd  r4, r5, [%[q]], #16\n"
        "   bne   1b\n"
        : [s] "+r"(s), [q] "+r"(q), [n] "+r"(n)
        : : "r4", "r5", "cc", "memory");
#else
    for (; n; n--, s += 8, q += 4) {
        q[0] = rd32(s);
        q[1] = rd32(s + 4);
    }
#endif
}

/* V4-8 unsigned (colours): one word load, the bytes split out */
static void unp_v4_8u_q(const Vif *v, uint32_t *q, const uint8_t *s,
                        uint32_t n, uint32_t wl)
{
    (void)v; (void)wl;
#if UNP_ARM
    __asm__ volatile(
        "1: ldr   r7, [%[s]], #4\n"
        "   subs  %[n], %[n], #1\n"
        "   uxtb  r4, r7\n"
        "   uxtb  r5, r7, ror #8\n"
        "   uxtb  r6, r7, ror #16\n"
        "   lsr   r7, r7, #24\n"
        "   stmia %[q]!, {r4, r5, r6, r7}\n"
        "   bne   1b\n"
        : [s] "+r"(s), [q] "+r"(q), [n] "+r"(n)
        : : "r4", "r5", "r6", "r7", "cc", "memory");
    return;
#endif
    for (; n; n--, s += 4, q += 4) {
        uint32_t c = rd32(s);
        q[0] = c & 0xffu;
        q[1] = (c >> 8) & 0xffu;
        q[2] = (c >> 16) & 0xffu;
        q[3] = c >> 24;
    }
}
UNPQ_FN(unp_v4_8u_qm, 4, UNP_V4_8(uint8_t), 1, 1)
UNPQ_FNS(unp_v4_8s, 4, UNP_V4_8(int8_t), 1)

/* by format, USN, mask */
#define UNPQ_ROW(A, B) {{A##_q, A##_qm}, {B##_q, B##_qm}}
static const UnpQFn unpq_fns[13][2][2] = {
    UNPQ_ROW(unp_s32, unp_s32), UNPQ_ROW(unp_s16s, unp_s16u),
    UNPQ_ROW(unp_s8s, unp_s8u), UNPQ_ROW(unp_v2_32, unp_v2_32),
    UNPQ_ROW(unp_v2_16s, unp_v2_16u), UNPQ_ROW(unp_v2_8s, unp_v2_8u),
    UNPQ_ROW(unp_v3_32, unp_v3_32), UNPQ_ROW(unp_v3_16s, unp_v3_16u),
    UNPQ_ROW(unp_v3_8s, unp_v3_8u), UNPQ_ROW(unp_v4_32, unp_v4_32),
    UNPQ_ROW(unp_v4_16s, unp_v4_16u), UNPQ_ROW(unp_v4_8s, unp_v4_8u),
    UNPQ_ROW(unp_v45, unp_v45) };

/* the UNPACK code at hand with avail data words after it: done here (the
 * words it took), or ~0u for the general path */
static uint32_t unp_quick(Vif *v, uint32_t code, const uint8_t *s,
                          uint32_t avail)
{
    /* bits a vector by VN * 4 + VL (VL 3: V4-5) */
    static const uint8_t bits[16] = { 32, 16, 8, 16, 64, 32, 16, 16,
                                      96, 48, 24, 16, 128, 64, 32, 16 };
    uint32_t cmd = (code >> 24) & 0x7f, num = (code >> 16) & 0xff;
    uint32_t imm = code & 0xffff, wl = (v->cycle >> 8) & 0xff;
    uint32_t cl = v->cycle & 0xff;
    wl = wl ? wl : 1;
    cl = cl ? cl : 1;
    if (v->mode != 0 || wl > cl)
        return ~0u;
    uint32_t n = num ? num : 256, b = bits[cmd & 15];
    uint32_t words = (n * b + 31) >> 5;
    if (words > avail)
        return ~0u;
    uint32_t vl = cmd & 3, fmt = vl == 3 ? 12 : ((cmd >> 2) & 3) * 3 + vl;
    uint32_t msk = (cmd >> 4) & 1, en4;
    if (msk) {
        unp_masks(v, fmt);
        en4 = (uint32_t)v->u_en[0] | (uint32_t)v->u_en[1] << 4 |
              (uint32_t)v->u_en[2] << 8 | (uint32_t)v->u_en[3] << 12;
    } else {
        en4 = fmt >= 6 && fmt <= 8 ? 0x7777u : 0xffffu;
    }
    uint32_t qa = imm & 0x3ff, size = 32u + n * 16u;
    if ((imm >> 15) & 1)
        qa += v->tops;
    uint8_t *p = q1_reserve(size);
    QHdr *h = (QHdr *)(void *)p;
    UnpRec *r = (UnpRec *)(void *)(p + 16);
    h->type = R_UNPQ;
    h->size = size;
    h->a = n;
    h->b = en4;
    r->qa = qa;
    r->pos = 0;
    r->wl = wl;
    r->skip = cl - wl;
    unpq_fns[fmt][(imm >> 14) & 1][msk](v, (uint32_t *)(void *)(p + 32), s,
                                        n, wl);
    q1_publish(q1w + size);
    /* the EE's copy (ee_kick_irq): V4-32 kept, anything else forgotten */
    if (fmt == 9 && !msk) {
        const uint32_t *d = (const uint32_t *)(const void *)(p + 32);
        uint32_t pos = 0;
        for (uint32_t j = 0; j < n; j++, d += 4) {
            ee_sh_put(qa, d);
            qa++;
            if (++pos == wl) {
                pos = 0;
                qa += cl - wl;
            }
        }
    } else if (cl == wl) {
        ee_sh_drop_run(qa, n);
    } else {
        uint32_t pos = 0;
        for (uint32_t j = 0; j < n; j++) {
            ee_sh_drop(qa);
            qa++;
            if (++pos == wl) {
                pos = 0;
                qa += cl - wl;
            }
        }
    }
    return words;
}

/* the VU thread: n decoded vectors d into VU1 data memory from qa, WL
 * rows then skip, the lanes written per row en4 (R_UNPQ, R_VIFRAW) */
static void unp_qput(uint32_t qa, uint32_t wl, uint32_t skip, uint32_t n,
                     uint32_t en4, const uint32_t *d)
{
    uint32_t *mem = vus[1]->mem.w, qm = vus[1]->data_mask >> 4;
    uint32_t pos = 0;
    if (en4 == 0xffffu && !skip) {
        /* whole vectors, one run (wrapping at the end of data memory) */
        while (n) {
            uint32_t q = qa & qm, k = qm + 1 - q;
            if (k > n)
                k = n;
            qcpy(mem + q * 4, d, k * 16u);
            d += k * 4;
            qa += k;
            n -= k;
        }
        return;
    }
    if (en4 == 0x7777u && !skip) {
        for (; n; n--, d += 4, qa++) {
            uint32_t *q = mem + (qa & qm) * 4;
            q[0] = d[0];
            q[1] = d[1];
            q[2] = d[2];
        }
        return;
    }
    for (; n; n--, d += 4) {
        uint32_t *q = mem + (qa & qm) * 4;
        uint32_t e = en4 >> ((pos < 3 ? pos : 3) * 4) & 15u;
        if (e == 15u) {
            q[0] = d[0];
            q[1] = d[1];
            q[2] = d[2];
            q[3] = d[3];
        } else if (e == 7u) {
            q[0] = d[0];
            q[1] = d[1];
            q[2] = d[2];
        } else {
            for (int l = 0; l < 4; l++)
                if (e >> l & 1)
                    q[l] = d[l];
        }
        qa++;
        if (++pos == wl) {
            pos = 0;
            qa += skip;
        }
    }
}

/* the VU thread: an R_UNPQ record into VU1 data memory */
static void unp_qapply(const QHdr *h)
{
    const UnpRec *r = (const UnpRec *)(const void *)(h + 1);
    unp_qput(r->qa, r->wl, r->skip, h->a, h->b,
             (const uint32_t *)(const void *)(r + 1));
}

/*
 * Raw spans (threaded VIF1). The EE's parse of the UNPACKs was ~16 % of
 * the main thread in Area 1 (~3 700 UNPACKs a vsync, ~560 ticks each for
 * ~11 vectors: the record's header, the decode, the queue), with the VU
 * thread mostly idle. Now the EE only scans the commands that need no
 * answer from it -- NOP, STCYCL, STMASK, STROW, STCOL, STMOD, ITOP, MARK,
 * MSKPATH3, FLUSH*, and the UNPACKs the quick path takes (unp_scan: the
 * EE's copy for ee_kick_irq kept as unp_quick keeps it, no decode) -- and
 * sends a run of them as they are: R_VIFRAW, QHdr {a = bytes}, the VIF
 * state at its start (VrState), the bytes. The VU thread runs them again
 * (vifraw_apply), decoding the vectors straight into VU1 data memory.
 * MSCAL, MPG, DIRECT, OFFSET, BASE and the other UNPACKs end a run and
 * go as before.
 */
typedef struct VrState {
    uint32_t cycle, mask, tops, pad, row[4], col[4];
} VrState;

/* vectors of an UNPACK in bits, by VN * 4 + VL (VL 3: V4-5) */
static const uint8_t unp_bits[16] = { 32, 16, 8, 16, 64, 32, 16, 16,
                                      96, 48, 24, 16, 128, 64, 32, 16 };

static Vif vif_vu;                  /* the VU thread's VIF state (masks) */
static uint32_t vr_tmp[256 * 4];    /* the VU thread's decoded vectors */

/* the VU thread: one whole UNPACK (STMOD 0, WL <= CL), data at s, into VU1
 * data memory; its words */
static inline uint32_t vr_unpack(Vif *w, uint32_t code, const uint8_t *s,
                                 uint32_t tops)
{
    uint32_t cmd = (code >> 24) & 0x7f;
    uint32_t *mem = vus[1]->mem.w, qm = vus[1]->data_mask >> 4;
    uint32_t num = (code >> 16) & 0xff, imm = code & 0xffff;
    uint32_t wl = (w->cycle >> 8) & 0xff, cl = w->cycle & 0xff;
    wl = wl ? wl : 1;
    cl = cl ? cl : 1;
    uint32_t n = num ? num : 256;
    uint32_t words = (n * unp_bits[cmd & 15] + 31) >> 5;
    uint32_t vl = cmd & 3;
    uint32_t fmt = vl == 3 ? 12 : ((cmd >> 2) & 3) * 3 + vl;
    uint32_t msk = (cmd >> 4) & 1, en4;
    uint32_t qa = imm & 0x3ff;
    if ((imm >> 15) & 1)
        qa += tops;
    else
        tm_dirty = 1;
    UnpQFn fn = unpq_fns[fmt][(imm >> 14) & 1][msk];
    if (msk) {
        /* the vertices' texture coordinates and positions: the
         * two masks the game uses, the same for every row */
        if (wl == cl && (qa & qm) + n <= qm + 1) {
            if (fmt == 3 && w->mask == 0xf0f0f0f0u) {
                unp_v2_32_xy(mem + (qa & qm) * 4, s, n);
                return words;
            }
            if (fmt == 6 && w->mask == 0x40404040u) {
                unp_v3_32_w(mem + (qa & qm) * 4, s, n, w->row[3]);
                return words;
            }
        }
        unp_masks(w, fmt);
        en4 = (uint32_t)w->u_en[0] | (uint32_t)w->u_en[1] << 4 |
              (uint32_t)w->u_en[2] << 8 | (uint32_t)w->u_en[3] << 12;
    } else {
        en4 = fmt >= 6 && fmt <= 8 ? 0x7777u : 0xffffu;
        if (wl == cl && (qa & qm) + n <= qm + 1) {
            /* one run in memory: decoded in place (V3 writes
             * three lanes, as en4 0x7777 says) */
            fn(w, mem + (qa & qm) * 4, s, n, wl);
            return words;
        }
    }
    fn(w, vr_tmp, s, n, wl);
    unp_qput(qa, wl, cl - wl, n, en4, vr_tmp);
    return words;
}

static void vifraw_apply(const VrState *st, const uint32_t *c, uint32_t nw)
{
    Vif *w = &vif_vu;
    uint32_t i = 0, tops = st->tops;
    if (w->mask != st->mask || memcmp(w->row, st->row, 16) ||
        memcmp(w->col, st->col, 16)) {
        w->mask = st->mask;
        memcpy(w->row, st->row, 16);
        memcpy(w->col, st->col, 16);
        w->u_mkey = 0;
    }
    w->cycle = st->cycle;
    while (i < nw) {
        uint32_t code = c[i++], cmd = (code >> 24) & 0x7f;
        if ((cmd & 0x60) == 0x60) {
            i += vr_unpack(w, code, (const uint8_t *)(c + i), tops);
            continue;
        }
        switch (cmd) {
        case 0x01: w->cycle = code & 0xffff; break;         /* STCYCL */
        case 0x20:                                          /* STMASK */
            if (i + 1 > nw)
                return;
            if (c[i] != w->mask) {
                w->mask = c[i];
                w->u_mkey = 0;
            }
            i++;
            break;
        case 0x30: case 0x31: {                             /* STROW/COL */
            if (i + 4 > nw)
                return;
            uint32_t *r = cmd == 0x30 ? w->row : w->col;
            if (memcmp(r, c + i, 16)) {
                memcpy(r, c + i, 16);
                w->u_mkey = 0;
            }
            i += 4;
            break;
        }
        default: break;     /* NOP, STMOD, ITOP, MARK, MSKPATH3, FLUSH* */
        }
    }
}

/* the EE: a run of nbytes at p, the VIF state at its start st */
static void vifraw_put(const VrState *st, const uint8_t *p, uint32_t nbytes)
{
    EE_PROF_TAG_BEGIN(EE_TAG_RAWPUT);
    uint32_t size = 16u + (uint32_t)sizeof(VrState) + ((nbytes + 15u) & ~15u);
    uint8_t *q = q1_reserve(size);
    QHdr *h = (QHdr *)(void *)q;
    h->type = R_VIFRAW;
    h->size = size;
    h->a = nbytes;
    h->b = 0;
    memcpy(q + 16, st, sizeof *st);
    qcpy(q + 16 + sizeof *st, p, nbytes);
    q1_publish(q1w + size);
    EE_PROF_TAG_END();
}

/* the EE: an UNPACK that can go in a raw run (unp_quick's conditions):
 * its data words, after keeping the EE's copy as unp_quick does; ~0u if
 * it cannot */
static uint32_t unp_scan(const Vif *v, uint32_t code, const uint8_t *s,
                         uint32_t avail)
{
    uint32_t cmd = (code >> 24) & 0x7f, num = (code >> 16) & 0xff;
    uint32_t imm = code & 0xffff, wl = (v->cycle >> 8) & 0xff;
    uint32_t cl = v->cycle & 0xff;
    wl = wl ? wl : 1;
    cl = cl ? cl : 1;
    if (v->mode != 0 || wl > cl)
        return ~0u;
    uint32_t n = num ? num : 256;
    uint32_t words = (n * unp_bits[cmd & 15] + 31) >> 5;
    if (words > avail)
        return ~0u;
    uint32_t qa = imm & 0x3ff;
    if ((imm >> 15) & 1)
        qa += v->tops;
    if ((cmd & 0x1f) == 0x0c && cl == wl) {
        ee_sh_put_run(qa, s, n);
    } else if ((cmd & 0x1f) == 0x0c) {
        /* V4-32 unmasked: the data is the vectors */
        uint32_t pos = 0;
        for (uint32_t j = 0; j < n; j++, s += 16) {
            ee_sh_put(qa, s);
            qa++;
            if (++pos == wl) {
                pos = 0;
                qa += cl - wl;
            }
        }
    } else if (cl == wl) {
        ee_sh_drop_run(qa, n);
    } else {
        uint32_t pos = 0;
        for (uint32_t j = 0; j < n; j++) {
            ee_sh_drop(qa);
            qa++;
            if (++pos == wl) {
                pos = 0;
                qa += cl - wl;
            }
        }
    }
    return words;
}

/* ---- the VIF code stream ------------------------------------------------- */

/* k bytes of microcode at ua: copied from p (lib_off ~0) or mapped from
 * the VU library; threaded VIF1, by the VU thread */
static void mpg_store(const Vif *v, uint32_t ua, const uint8_t *p, uint32_t k,
                      uint32_t lib_off)
{
    VUState *vu = vus[v->unit];
    if (v->rec) {
        for (uint32_t j = 0; j < k; j += 8)
            ee_ulib[((ua + j) >> 3) & 2047u] =
                lib_off != ~0u ? (uint16_t)((lib_off + j) / 8u + 1u) : 0u;
        if (lib_off != ~0u)
            q1_put(R_MPGMAP, ua, k, &lib_off, 4);
        else
            q1_put(R_MPGCOPY, ua, k, p, k);
    } else if (lib_off != ~0u) {
        tm_n = 0;
        tm_dirty = 1;
        vu_map_code(vu, ua, lib_off, k, rt.ram + VU_LIB_ADDR);
    } else {
        memcpy(vu->micro + ua, p, k);
        tm_n = 0;
        tm_dirty = 1;
        vu_unmap_code(vu, ua, k);
    }
}

static void mpg_data(Vif *v, const uint8_t *p, uint32_t nbytes, uint32_t ee)
{
    const VUState *vu = vus[v->unit];
    /* whole pairs only; a split pair waits in carry */
    while (nbytes) {
        if (v->ncarry || nbytes < 8) {
            uint32_t k = 8 - v->ncarry;
            if (k > nbytes) k = nbytes;
            memcpy(v->carry + v->ncarry, p, k);
            v->ncarry += k;
            p += k; nbytes -= k; ee += k;
            if (v->ncarry == 8) {
                mpg_store(v, v->mpg_addr & vu->micro_mask, v->carry, 8, ~0u);
                v->mpg_addr += 8;
                v->ncarry = 0;
            }
            continue;
        }
        uint32_t k = nbytes & ~7u;
        uint32_t ua = v->mpg_addr & vu->micro_mask;
        if (ua + k > vu->micro_mask + 1)
            k = vu->micro_mask + 1 - ua;
        if (ee >= VU_LIB_ADDR && ee + k <= VU_LIB_ADDR + VU_LIB_SIZE &&
            !((ee - VU_LIB_ADDR) & 7)) {
            mpg_store(v, ua, p, k, ee - VU_LIB_ADDR);
        } else {
            mpg_store(v, ua, p, k, ~0u);
            rt_unimpl(0x7d000000u ^ ee, "VIF%d MPG of code outside the VU "
                      "library (EE %08x)\n", v->unit, ee);
        }
        v->mpg_addr += k;
        p += k; nbytes -= k; ee += k;
    }
}

/* the VU thread: DIRECT data, as an R_GIF of path 2 */
static void vt_direct(const uint8_t *p, uint32_t nqw)
{
    while (nqw) {
        uint32_t k = nqw < 1024u ? nqw : 1024u, size = 16u + k * 16u;
        gif_data_apply(2, p, k, ~0u);
        uint8_t *q = q2_reserve(size);
        QHdr *h = (QHdr *)(void *)q;
        h->type = R_GIF;
        h->size = size;
        h->a = 2;
        h->b = k;
        qcpy(q + 16, p, k * 16u);
        q2_commit(size);
        p += k * 16u;
        nqw -= k;
    }
}

static void vif_exec(Vif *v, const uint8_t *p, uint32_t nbytes, uint32_t ee)
{
    int unit = v->unit;
    uint32_t nw = nbytes / 4, i = 0;
    /* the raw run being gathered (from word sp0; sp_use: it holds
     * something for the VU thread), and the state at its start */
    uint32_t sp0 = ~0u;
    int sp_use = 0;
    VrState sp_st;
    while (i < nw) {
        if (v->need) {
            uint32_t k = v->need < nw - i ? v->need : nw - i;
            uint32_t cmd = (v->code >> 24) & 0x7f;
            const uint8_t *d = p + i * 4;
            if (cmd == 0x4a) {
                mpg_data(v, d, k * 4, ee + i * 4);
            } else if (cmd == 0x50 || cmd == 0x51) {
                /* whole qwords to PATH2 (DIRECT data is qword aligned);
                 * threaded, VIF1's go through q1 like GIF data */
                EE_PROF_TAG_BEGIN(EE_TAG_DIRECT);
                if (vif_own && unit == 1)
                    vt_direct(d, k / 4);
                else
                    rt_gif(2, d, k / 4);
                EE_PROF_TAG_END();
            } else if ((cmd & 0x60) == 0x60) {
                EE_PROF_TAG_BEGIN(EE_TAG_UNP);
                unpack_data(v, d, k * 4);
                EE_PROF_TAG_END();
            } else if (cmd == 0x20) {
                /* the masked tables made again only if it changed (the
                 * game sets the same mask before most masked UNPACKs) */
                uint32_t m;
                memcpy(&m, d, 4);
                if (m != v->mask) {
                    v->mask = m;
                    v->u_mkey = 0;
                }
            } else if (cmd == 0x30 || cmd == 0x31) {
                for (uint32_t j = 0; j < k; j++) {
                    uint32_t *r = cmd == 0x30 ? &v->row[v->got + j]
                                              : &v->col[v->got + j], x;
                    memcpy(&x, d + j * 4, 4);
                    if (x != *r) {
                        *r = x;
                        v->u_mkey = 0;
                    }
                }
            }
            v->got += k;
            v->need -= k;
            i += k;
            if (!v->need && (cmd & 0x60) == 0x60)
                unpack_end(v);
            continue;
        }
        uint32_t code;
        memcpy(&code, p + i * 4, 4);
        i++;
        uint32_t cmd = (code >> 24) & 0x7f, imm = code & 0xffff;
        uint32_t num = (code >> 16) & 0xff;
        if (v->rec) {
            /* raw runs: which commands go in one (see VrState) */
            int raw = 0;
            uint32_t used = 0;
            if ((cmd & 0x60) == 0x60) {
                EE_PROF_TAG_BEGIN(EE_TAG_SCAN);
                used = unp_scan(v, code, p + i * 4, nw - i);
                EE_PROF_TAG_END();
                raw = used != ~0u ? 2 : 0;
            } else if (cmd <= 0x07 ? cmd != 0x02 && cmd != 0x03 :
                       cmd == 0x10 || cmd == 0x11 || cmd == 0x13 ||
                       cmd == 0x20 || cmd == 0x30 || cmd == 0x31) {
                raw = 1;
            }
            if (raw) {
                if (sp0 != ~0u && i - 1 - sp0 > raw_words) {
                    /* (only with a small q1: the record must fit) */
                    if (sp_use)
                        vifraw_put(&sp_st, p + sp0 * 4, (i - 1 - sp0) * 4);
                    sp0 = ~0u;
                    sp_use = 0;
                }
                if (sp0 == ~0u) {
                    sp0 = i - 1;
                    sp_st.cycle = v->cycle;
                    sp_st.mask = v->mask;
                    sp_st.tops = v->tops;
                    sp_st.pad = 0;
                    memcpy(sp_st.row, v->row, 16);
                    memcpy(sp_st.col, v->col, 16);
                }
                if (raw == 2) {
                    sp_use = 1;
                    i += used;
                    continue;
                }
                if (cmd == 0x01 || cmd >= 0x20)
                    sp_use = 1;
            } else if (sp0 != ~0u) {
                if (sp_use)
                    vifraw_put(&sp_st, p + sp0 * 4, (i - 1 - sp0) * 4);
                sp0 = ~0u;
                sp_use = 0;
            }
        }
        v->code = code;
        v->got = 0;
        EE_PROF_TAG_BEGIN(EE_TAG_VSTATE);
        switch (cmd) {
        case 0x00: break;                                   /* NOP */
        case 0x01: v->cycle = imm; break;                   /* STCYCL */
        case 0x02: v->ofst = imm & 0x3ff; v->dbf = 0;       /* OFFSET */
                   v->tops = v->base; break;
        case 0x03: v->base = imm & 0x3ff; break;            /* BASE */
        case 0x04: v->itops = imm & 0x3ff; break;           /* ITOP */
        case 0x05: v->mode = imm & 3; break;                /* STMOD */
        case 0x06: break;                                   /* MSKPATH3 */
        case 0x07:                                          /* MARK */
            v->mark = imm;
            if (!(vif_own && unit == 1))
                rt.vif_mark[unit] = imm;
            break;
        case 0x10: case 0x11: case 0x13: break;             /* FLUSH* */
        case 0x14: case 0x15:                               /* MSCAL(F) */
        case 0x17: {                                        /* MSCNT */
            EE_PROF_TAG_BEGIN(EE_TAG_MSCAL);
            vu_run(unit, cmd == 0x17 ? ~0u : imm * 8u);
            if (!(vif_own && unit == 1))    /* (else vt_put has counted it) */
                rt_cycles += VU_RUN_CYCLES;
            EE_PROF_TAG_END();
            break;
        }
        case 0x20: v->need = 1; break;                      /* STMASK */
        case 0x30: case 0x31: v->need = 4; break;           /* STROW/COL */
        case 0x4a:                                          /* MPG */
            v->need = (num ? num : 256) * 2;
            v->mpg_addr = imm * 8u;
            v->ncarry = 0;
            break;
        case 0x50: case 0x51:                               /* DIRECT(HL) */
            v->need = (imm ? imm : 65536) * 4;
            break;
        default:
            if ((cmd & 0x60) == 0x60) {
                if (v->rec) {
                    EE_PROF_TAG_BEGIN(EE_TAG_UNPQ);
                    uint32_t used = unp_quick(v, code, p + i * 4, nw - i);
                    EE_PROF_TAG_END();
                    if (used != ~0u) {
                        i += used;
                        break;
                    }
                }
                if (v->rec)
                    memset(ee_shv, 0, sizeof ee_shv);   /* rare: forgotten */
                v->need = unpack_words_c(v->cycle, code);
                unpack_begin(v);
                if (!v->need)
                    unpack_end(v);
            } else {
                rt_unimpl(0x7f000000u | (uint32_t)(unit << 8) | cmd,
                          "VIF%d code %08x\n", unit, code);
            }
        }
        EE_PROF_TAG_END();
    }
    if (sp0 != ~0u && sp_use)
        vifraw_put(&sp_st, p + sp0 * 4, (nw - sp0) * 4);
}

/*
 * Model data parsed once. In the 3D scenes ~95 % of VIF1's bytes are the
 * same, frame after frame: the models' vertices, at fixed addresses, ~520
 * DMA tags of 512 bytes or more a vsync in the zoom before a fight (~880 KB
 * of 1 MB), each a few UNPACKs and one MSCAL. The EE read and copied all of
 * it. Now such a tag, seen VC_LEARN times with the same samples, is kept:
 * a copy of its data and what the parse does (vc_learn: only commands a raw
 * run takes, and MSCAL). Later the EE looks at VC_SAMPLES x 16 bytes of it
 * and queues a pointer to the copy (R_VIFREF), never the game's memory: the
 * VU thread runs fields behind, and packets do change under it.
 *
 * Not exact, by choice: a change that the samples miss would show the old
 * data. The VU thread compares the copy with the game's memory every
 * VC_CHECK-th use and has it learnt again if they differ. (Free Battle,
 * vsyncs 4300-9790: 293 changes of tags of 256 bytes or more after four
 * equal ones, 4 of them not seen by the samples, all under 512 bytes.)
 */
#define VC_MIN     512u         /* bytes */
#define VC_MAX     (32u << 10)
#define VC_LEARN   4u
#define VC_CHECK   32u          /* a power of two */
#define VC_SAMPLES 4u
#define VC_SLOTS   8192u        /* a power of two */
#define VC_PROBE   4u
#define VC_ARENA   (8u << 20)
#define VC_SEGS    3u
#define VC_NEVER   0xffffu      /* seen: not for the cache */

typedef struct VcEnt {
    const uint8_t *p;           /* in the game's memory; NULL: free */
    uint32_t nbytes, seen, uses, used_at;
    uint32_t cycle;             /* the VIF's CYCLE the parse was made for */
    uint32_t nseg, mask, mark, code;    /* after it: STMASK (if has_*), MARK */
    uint8_t  has_mask, has_mark;
    uint32_t stale;             /* set by the VU thread: the memory differs */
    struct { uint32_t off, len, call, mask; uint8_t has_mask, use; } seg[VC_SEGS];
    const uint8_t *copy;        /* NULL: not learnt */
    struct VtMdl *mdl;    /* (vif_own) or NULL */
    uint32_t samp[VC_SAMPLES][4];
} VcEnt;

typedef struct VcRef {          /* an R_VIFREF's data, after the VrState */
    const uint8_t *copy, *live; /* live: the game's memory, to compare */
    uint32_t live_n;
    uint32_t *stale;
    struct VtMdl *mdl;    /* R_VIFTREF */
} VcRef;

/* a model batch (vt_mdl): its vertices as the chain's capture would have
 * them, made once from the copy; behind it cnt VuHleVtx */
typedef struct VtMdl {
    uint32_t n, ns, call, mask;
    uint16_t pos, nrm, col, stq;    /* where it unpacks them, from TOP */
    VuHleMdl m;
} __attribute__((aligned(16))) VtMdl;

static VcEnt *vc_tab;
static uint8_t *vc_mem, *vc_arena;
static uint32_t vc_used;

static void vc_init(void)
{
    vc_used = 0;
    if (rt.no_vif_cache)
        return;
    if (!vc_tab)
        vc_tab = calloc(VC_SLOTS, sizeof *vc_tab);
    else
        memset(vc_tab, 0, VC_SLOTS * sizeof *vc_tab);
    if (!vc_mem)
        vc_mem = malloc(VC_ARENA + 32u);
    if (!vc_tab || !vc_mem) {
        free(vc_tab);
        free(vc_mem);
        vc_tab = NULL;
        vc_mem = NULL;
        return;
    }
    vc_arena = (uint8_t *)(((uintptr_t)vc_mem + 31) & ~(uintptr_t)31);
}

static uint32_t vc_at(uint32_t nbytes, uint32_t i)
{
    return (nbytes - 16u) / (VC_SAMPLES - 1u) * i & ~15u;
}

static int vc_same(const VcEnt *e, const uint8_t *p)
{
    for (uint32_t i = 0; i < VC_SAMPLES; i++) {
        const uint32_t *a = (const uint32_t *)(const void *)(p + vc_at(e->nbytes, i));
        const uint32_t *b = e->samp[i];
        if ((a[0] ^ b[0]) | (a[1] ^ b[1]) | (a[2] ^ b[2]) | (a[3] ^ b[3]))
            return 0;
    }
    return 1;
}

/* parses a tag's data for the cache; 0 if it has anything but the
 * commands of a raw run without V4-32 UNPACKs (whose data the EE keeps,
 * ee_sh) or ITOP, and MSCALs, or does not end with a command's end */
static int vc_parse(VcEnt *e, const uint8_t *p, uint32_t nbytes, uint32_t cycle)
{
    const uint32_t *c = (const uint32_t *)(const void *)p;
    uint32_t nw = nbytes / 4u, i = 0, at = 0, wl = (cycle >> 8) & 0xff, cl = cycle & 0xff;
    int use = 0, sm = 0;
    if ((wl ? wl : 1) > (cl ? cl : 1))
        return 0;
    e->cycle = cycle;
    e->nseg = 0;
    e->has_mask = e->has_mark = 0;
    while (i < nw) {
        uint32_t code = c[i++], cmd = (code >> 24) & 0x7f;
        e->code = code;
        if ((cmd & 0x60) == 0x60) {
            uint32_t num = (code >> 16) & 0xff;
            if ((cmd & 0x1f) == 0x0c)
                return 0;
            i += ((num ? num : 256u) * unp_bits[cmd & 15] + 31u) >> 5;
            use = 1;
        } else if (cmd == 0x20) {
            if (i < nw)
                e->mask = c[i];
            i++;
            e->has_mask = 1;
            sm = use = 1;
        } else if (cmd == 0x07) {
            e->mark = code & 0xffff;
            e->has_mark = 1;
        } else if (cmd == 0x14 || cmd == 0x15) {
            if (e->nseg == VC_SEGS)
                return 0;
            e->seg[e->nseg].off = at * 4u;
            e->seg[e->nseg].len = (i - 1 - at) * 4u;
            e->seg[e->nseg].call = (code & 0xffff) * 8u;
            e->seg[e->nseg].mask = e->mask;
            e->seg[e->nseg].has_mask = (uint8_t)sm;
            e->seg[e->nseg].use = (uint8_t)use;
            e->nseg++;
            at = i;
            use = sm = 0;
        } else if (cmd != 0x00 && cmd != 0x10 && cmd != 0x11 && cmd != 0x13) {
            return 0;
        }
    }
    return i == nw && e->nseg && !use;
}

/* the EE: the tag's entry if it is as it was; NULL if new or changed (then
 * noted) */
static VcEnt *vc_find(const uint8_t *p, uint32_t nbytes)
{
    uint32_t k = ((uint32_t)(p - rt.ram) >> 4) * 2654435761u >> 19;
    VcEnt *e = NULL, *old = NULL;
    for (uint32_t i = 0; i < VC_PROBE; i++) {
        VcEnt *t = &vc_tab[(k + i) & (VC_SLOTS - 1u)];
        if (t->p == p) {
            e = t;
            break;
        }
        if (!old || (old->p && (!t->p || (int32_t)(t->used_at - old->used_at) < 0)))
            old = t;
    }
    if (!e || e->nbytes != nbytes || !vc_same(e, p) ||
        __atomic_load_n(&e->stale, __ATOMIC_RELAXED)) {
        /* new or changed (the old copy stays: it may be queued) */
        if (e && e->copy)
            rt.vc_changed++;
        if (!e)
            e = old;
        e->p = p;
        e->nbytes = nbytes;
        e->seen = e->uses = 0;
        e->used_at = rt.vsync_count;
        e->copy = NULL;
        __atomic_store_n(&e->stale, 0, __ATOMIC_RELAXED);
        for (uint32_t i = 0; i < VC_SAMPLES; i++)
            memcpy(e->samp[i], p + vc_at(nbytes, i), 16);
        return NULL;
    }
    e->used_at = rt.vsync_count;
    return e;
}

/* room for a copy; NULL: full, all is learnt again */
static uint8_t *vc_alloc(uint32_t nbytes)
{
    uint32_t n = (nbytes + 31u) & ~31u;
    if (vc_used + n > VC_ARENA) {
        /* once nothing queued points there */
        ee_wait(q1w, 1);
        memset(vc_tab, 0, VC_SLOTS * sizeof *vc_tab);
        vc_used = 0;
        rt.vc_flushes++;
        return NULL;
    }
    vc_used += n;
    return vc_arena + vc_used - n;
}

/* the EE: a tag's data (whole commands from here on, v->rec); 1 if it went
 * through the cache */
static int vc_try(Vif *v, const uint8_t *p, uint32_t nbytes)
{
    if (!vc_tab || nbytes > VC_MAX || (nbytes & 15u) || v->need || v->mode ||
        p < rt.ram || p + nbytes > rt.ram + EE_RAM_SIZE || ((uintptr_t)p & 3u))
        return 0;
    VcEnt *e = vc_find(p, nbytes);
    if (!e)
        return 0;
    if (!e->copy || e->cycle != v->cycle) {
        if (e->seen == VC_NEVER || ++e->seen < VC_LEARN)
            return 0;
        if (!vc_parse(e, p, nbytes, v->cycle)) {
            e->seen = VC_NEVER;
            return 0;
        }
        if (!e->copy) {
            uint8_t *q = vc_alloc(nbytes);
            if (!q)
                return 0;
            memcpy(q, p, nbytes);
            e->copy = q;
            rt.vc_learnt++;
        }
    }
    for (uint32_t i = 0; i < e->nseg; i++)
        if (ee_ulib[(e->seg[i].call >> 3) & 2047u] == LIB_XGKICK_GS / 8u + 1u)
            return 0;           /* (needs ee_sh as the parse keeps it) */
    rt.vc_hits++;
    const uint8_t *live = (++e->uses & (VC_CHECK - 1u)) ? NULL : p;
    for (uint32_t i = 0; i < e->nseg; i++) {
        if (e->seg[i].use) {
            uint32_t size = 16u + (uint32_t)((sizeof(VrState) + sizeof(VcRef) + 15u) & ~15u);
            uint8_t *q = q1_reserve(size);
            QHdr *h = (QHdr *)(void *)q;
            VrState *st = (VrState *)(void *)(h + 1);
            VcRef *r = (VcRef *)(void *)(st + 1);
            h->type = R_VIFREF;
            h->size = size;
            h->a = e->seg[i].len;
            h->b = 0;
            st->cycle = v->cycle;
            st->mask = v->mask;
            st->tops = v->tops;
            st->pad = 0;
            memcpy(st->row, v->row, 16);
            memcpy(st->col, v->col, 16);
            r->copy = e->copy + e->seg[i].off;
            r->live = live ? live + e->seg[i].off : NULL;
            r->live_n = e->seg[i].len;
            r->stale = &e->stale;
            q1_publish(q1w + size);
        }
        if (e->seg[i].has_mask && v->mask != e->seg[i].mask) {
            v->mask = e->seg[i].mask;
            v->u_mkey = 0;
        }
        EE_PROF_TAG_BEGIN(EE_TAG_MSCAL);
        vu_run(1, e->seg[i].call);      /* (forgets ee_sh, as the UNPACKs would) */
        rt_cycles += VU_RUN_CYCLES;
        EE_PROF_TAG_END();
    }
    if (e->has_mark) {
        v->mark = e->mark;
        rt.vif_mark[1] = e->mark;
    }
    v->code = e->code;
    v->got = 0;
    return 1;
}

static void vifraw_rec(const QHdr *h)
{
    const VrState *st = (const VrState *)(const void *)(h + 1);
    vifraw_apply(st, (const uint32_t *)(const void *)(st + 1), h->a / 4);
}

/* vif_exec for threaded VIF1 and the commands that make up nearly all of a
 * 3D scene's small tags (NOP, FLUSH*, MARK, STMASK, MSCAL, the UNPACKs of
 * a raw run), whole ones: from word i on; the word it stops at, for
 * vif_exec. Same records, less what a run has before its first and after
 * its last command with an effect */
static uint32_t vif1_small(Vif *v, const uint8_t *p, uint32_t nw)
{
    const uint32_t *c = (const uint32_t *)(const void *)p;
    uint32_t i = 0, mask = v->mask, last = v->code;
    uint32_t s0 = ~0u, s1 = 0;      /* the run so far, words [s0, s1) */
    VrState st;
    const uint32_t cycle = v->cycle;
    while (i < nw) {
        uint32_t code = c[i], cmd = (code >> 24) & 0x7f, used;
        if ((cmd & 0x60) == 0x60) {
            EE_PROF_TAG_BEGIN(EE_TAG_SCAN);
            used = unp_scan(v, code, (const uint8_t *)(c + i + 1), nw - i - 1);
            EE_PROF_TAG_END();
            if (used == ~0u)
                break;
            if (s0 == ~0u) {
                s0 = i;
                st.mask = mask;
            }
            i += 1 + used;
            s1 = i;
        } else if (cmd == 0x20) {
            if (i + 1 >= nw)
                break;
            if (s0 == ~0u) {
                s0 = i;
                st.mask = mask;
            }
            mask = c[i + 1];
            i += 2;
            s1 = i;
        } else if (cmd == 0x14 || cmd == 0x15) {
            if (s0 != ~0u) {
                st.cycle = cycle;
                st.tops = v->tops;
                st.pad = 0;
                memcpy(st.row, v->row, 16);
                memcpy(st.col, v->col, 16);
                vifraw_put(&st, p + s0 * 4, (s1 - s0) * 4);
                s0 = ~0u;
            }
            EE_PROF_TAG_BEGIN(EE_TAG_MSCAL);
            vu_run(1, (code & 0xffff) * 8u);
            rt_cycles += VU_RUN_CYCLES;
            EE_PROF_TAG_END();
            i++;
        } else if (cmd == 0x00 || cmd == 0x10 || cmd == 0x11 || cmd == 0x13) {
            i++;
        } else if (cmd == 0x07) {
            v->mark = code & 0xffff;
            rt.vif_mark[1] = v->mark;
            i++;
        } else {
            break;
        }
        last = code;
    }
    if (s0 != ~0u) {
        st.cycle = cycle;
        st.tops = v->tops;
        st.pad = 0;
        memcpy(st.row, v->row, 16);
        memcpy(st.col, v->col, 16);
        vifraw_put(&st, p + s0 * 4, (s1 - s0) * 4);
    }
    if (mask != v->mask) {
        v->mask = mask;
        v->u_mkey = 0;
    }
    v->code = last;
    v->got = 0;
    return i;
}

/* the VU thread: a raw run from the cache, compared with the game's memory
 * now and then */
static void vifref_apply(const QHdr *h)
{
    const VrState *st = (const VrState *)(const void *)(h + 1);
    const VcRef *r = (const VcRef *)(const void *)(st + 1);
    vifraw_apply(st, (const uint32_t *)(const void *)r->copy, h->a / 4);
    if (r->live && memcmp(r->live, r->copy, r->live_n)) {
        __atomic_store_n(r->stale, 1, __ATOMIC_RELAXED);
        rt.vc_stale++;
    }
}

/* ---- VIF1's parser on the VU thread (vif_own) ----------------------------
 *
 * The EE does not look into its VIF1 packets: it copies each DMA tag's data
 * to q1 as it is (tags one after another in an R_VIFTAG; model data as a
 * pointer to its copy, R_VIFTREF) and the VU thread parses the stream. Two
 * things the EE needs to know at once are found by a look at each word as
 * it is copied:
 *   MSCALs, for the EE cycles a VU1 program is charged with (a word that
 *     looks like one counts as one: it only moves the game's time);
 *   words 0x60..0x63, which an A+D write to SIGNAL, FINISH or LABEL has.
 * A tag with such a word is looked at (vt_signal): if it is in a GIF packet
 * a V4-32 UNPACK of the tag carries whole, the packet is taken to be kicked
 * (the game's fences are) and its interrupts raised at the kick's end
 * without waiting, as ee_kick_irq did. If it is anything else that might
 * be such a write, the EE waits for the VU thread at the kick's end. The
 * VU thread gathers what its programs and DIRECT data raise and compares
 * it at the kick's end (R_EXPECT): what was not foreseen is raised late
 * and counted (rt.vu_sig_late).
 */
#define VT_REC (16u << 10)          /* an R_VIFTAG grows to this */
#ifdef VT_EXACT
#define VT_RUNS(x) 0u
#else
#define VT_RUNS(x) (x)
#endif
static uint32_t vt_at, vt_end;      /* the open R_VIFTAG: positions in q1 */
static int vt_any;                  /* tags since the last R_EXPECT */

#if defined(__arm__) && !defined(__thumb__)
/* vt_copy's bulk: copies n quadwords, two at a time after an odd one, up
 * to the first with one of the words looked for; returns how many are left.
 * ~19 instructions a quadword; the zoom copies 9 200 of them a vsync, and
 * GS register numbers (small words) make a quicker test that only excludes
 * most words useless. */
uint32_t vt_copyq(uint32_t *d, const uint32_t *s, uint32_t n);
__asm__(".text\n\t.align 2\n\t.arm\n"
        "\t.type vt_copyq, %function\n"
        "vt_copyq:\n"
        "\tpush {r4-r11, lr}\n"
        "\tldr r3, =0xfefff800\n"
        "\ttst r2, #1\n"
        "\tbeq 3f\n"
        "\tldmia r1!, {r4-r7}\n"
        "\tand ip, r4, r3\n" "\tcmp ip, #0x14000000\n"
        "\tbicne ip, r4, #3\n" "\tcmpne ip, #0x60\n"
        "\tandne ip, r5, r3\n" "\tcmpne ip, #0x14000000\n"
        "\tbicne ip, r5, #3\n" "\tcmpne ip, #0x60\n"
        "\tandne ip, r6, r3\n" "\tcmpne ip, #0x14000000\n"
        "\tbicne ip, r6, #3\n" "\tcmpne ip, #0x60\n"
        "\tandne ip, r7, r3\n" "\tcmpne ip, #0x14000000\n"
        "\tbicne ip, r7, #3\n" "\tcmpne ip, #0x60\n"
        "\tbeq 2f\n"
        "\tstmia r0!, {r4-r7}\n"
        "\tsub r2, r2, #1\n"
        "3:\tcmp r2, #0\n"
        "\tbeq 2f\n"
        "1:\tldmia r1!, {r4-r11}\n"
        "\tand ip, r4, r3\n" "\tcmp ip, #0x14000000\n"
        "\tbicne ip, r4, #3\n" "\tcmpne ip, #0x60\n"
        "\tandne ip, r5, r3\n" "\tcmpne ip, #0x14000000\n"
        "\tbicne ip, r5, #3\n" "\tcmpne ip, #0x60\n"
        "\tandne ip, r6, r3\n" "\tcmpne ip, #0x14000000\n"
        "\tbicne ip, r6, #3\n" "\tcmpne ip, #0x60\n"
        "\tandne ip, r7, r3\n" "\tcmpne ip, #0x14000000\n"
        "\tbicne ip, r7, #3\n" "\tcmpne ip, #0x60\n"
        "\tandne ip, r8, r3\n" "\tcmpne ip, #0x14000000\n"
        "\tbicne ip, r8, #3\n" "\tcmpne ip, #0x60\n"
        "\tandne ip, r9, r3\n" "\tcmpne ip, #0x14000000\n"
        "\tbicne ip, r9, #3\n" "\tcmpne ip, #0x60\n"
        "\tandne ip, r10, r3\n" "\tcmpne ip, #0x14000000\n"
        "\tbicne ip, r10, #3\n" "\tcmpne ip, #0x60\n"
        "\tandne ip, r11, r3\n" "\tcmpne ip, #0x14000000\n"
        "\tbicne ip, r11, #3\n" "\tcmpne ip, #0x60\n"
        "\tbeq 2f\n"
        "\tstmia r0!, {r4-r11}\n"
        "\tsubs r2, r2, #2\n"
        "\tbne 1b\n"
        "2:\tmov r0, r2\n"
        "\tpop {r4-r11, pc}\n"
        "\t.ltorg\n"
        "\t.size vt_copyq, .-vt_copyq\n");
#endif

/* copies n bytes (of 16) and looks at the words: bit 0 a possible register
 * write; *runs: MSCALs */
static int vt_copy(uint32_t *restrict d, const uint32_t *restrict s, uint32_t n,
                   uint32_t *runs)
{
    uint32_t r = 0, hit = 0;
    const uint32_t *end = s + n / 4u;
    while (s != end) {
        const uint32_t *e = end;
#if defined(__arm__) && !defined(__thumb__)
        uint32_t k = (uint32_t)(end - s) >> 2, left = vt_copyq(d, s, k);
        s += 4u * (k - left);
        d += 4u * (k - left);
        if (left)
            e = s + (left & 1u ? 4 : 8);
#endif
        for (; s != e; s += 4, d += 4) {
            uint32_t a = s[0], b = s[1], c = s[2], f = s[3];
            d[0] = a;
            d[1] = b;
            d[2] = c;
            d[3] = f;
            /* an MSCAL(F): 0x14/0x15 and an address below 0x800 */
            if (!((a ^ 0x14000000u) & 0xfefff800u)) r++;
            if (!((b ^ 0x14000000u) & 0xfefff800u)) r++;
            if (!((c ^ 0x14000000u) & 0xfefff800u)) r++;
            if (!((f ^ 0x14000000u) & 0xfefff800u)) r++;
            if ((a & ~3u) == 0x60u || (b & ~3u) == 0x60u || (c & ~3u) == 0x60u ||
                (f & ~3u) == 0x60u)
                hit = 1;
        }
    }
    *runs += r;
    return (int)hit;
}

/* a tag with a word that may be A+D's SIGNAL, FINISH or LABEL address */
static void vt_signal(const uint8_t *p, uint32_t nbytes)
{
    const uint32_t *c = (const uint32_t *)(const void *)p;
    uint32_t nw = nbytes / 4u, i = 0, imr = (uint32_t)sh_priv[GS_IMR >> 4];
    while (i < nw) {
        uint32_t code = c[i++], cmd = (code >> 24) & 0x7f;
        uint32_t num = (code >> 16) & 0xff, words = 0;
        if ((cmd & 0x60) == 0x60)
            words = ((num ? num : 256u) * unp_bits[cmd & 15] + 31u) >> 5;
        else if (cmd == 0x20)
            words = 1;
        else if (cmd == 0x30 || cmd == 0x31)
            words = 4;
        else if (cmd == 0x50 || cmd == 0x51 || cmd == 0x4a || cmd == 0x17 ||
                 (cmd > 0x07 && cmd != 0x10 && cmd != 0x11 && cmd != 0x13 &&
                  cmd != 0x14 && cmd != 0x15))
            goto unknown;           /* DIRECT; MPG; or data of a command in
                                     * the tag before */
        if (words > nw - i)
            goto unknown;
        int hit = 0;
        for (uint32_t k = 0; k < words; k++)
            hit |= (c[i + k] & ~3u) == 0x60u;
        if (hit && (cmd & 0x6f) == 0x6c) {
            /* V4-32: a packet from its first vector on */
            const uint8_t *d = p + i * 4u;
            uint32_t n = words / 4u, q = 0, last = 0;
            GifWalk w;
            int sig = 0;
            memset(&w, 0, sizeof w);
            while (q < n) {
                if (w.active && w.ad && w.flg == 0 &&
                    ((w.regs >> (4 * w.reg)) & 15) == 0xe) {
                    uint8_t a = d[q * 16u + 8];
                    if (a == GS_SIGNAL && !(imr & (1u << 8)))
                        ee_pred_irq |= GS_CSR_SIGNAL;
                    if (a == GS_FINISH && !(imr & (1u << 9)))
                        ee_pred_irq |= GS_CSR_FINISH;
                    if (a == GS_SIGNAL || a == GS_FINISH || a == GS_LABEL) {
                        uint64_t val;
                        memcpy(&val, d + q * 16u, 8);
                        ee_reg(a, val);
                    }
                }
                q += gif_walk_step(&w, d, ~0u, q, 1, &sig, 0);
                if (!w.active && w.eop) {
                    last = q;
                    break;
                }
            }
            /* not a whole packet, or more behind it */
            if (!last)
                goto unknown;
            for (uint32_t k = last * 4u; k < words; k++)
                if ((c[i + k] & ~3u) == 0x60u)
                    goto unknown;
        }
        i += words;
    }
    return;
unknown:
    irq_due_vu = 1;
    ee_csr_ok = 0;
}

/* the EE: the model batch in a tag's data c, into d (NULL: only looked at):
 * STMASK, positions (V3-32), STMASK, normals (V3-32), colours (V4-8, may be
 * missing: col 0xffff), S T (V2-32), the header (n, ns: V4-8), MSCAL, all
 * at TOP, and nothing else. The count of vertices, 0 if it is not that */
static uint32_t vt_mdl(const uint32_t *c, uint32_t nw, VtMdl *d)
{
    uint32_t i = 0, cnt, code, num = 0;
    const uint32_t *pos, *nrm, *col = NULL, *stq, *hd;
    uint32_t ap, an, ac = 0xffffu, as;
#define NEXT() do { while (i < nw && !c[i]) i++; if (i >= nw) return 0; code = c[i++]; } while (0)
#define UNP(op, words) (code >> 24 == (op) && (code & 0x8000u) && \
                        (num = (code >> 16) & 0xffu) && num * (words) <= nw - i)
    NEXT();
    if (code >> 24 != 0x20u || i >= nw || c[i++] != 0x40404040u)
        return 0;
    NEXT();
    if (!UNP(0x78u, 3u))
        return 0;
    cnt = num; ap = code & 0x3ffu; pos = c + i; i += 3u * cnt;
    NEXT();
    if (code >> 24 != 0x20u || i >= nw || c[i++] != 0xf0f0f0f0u)
        return 0;
    NEXT();
    if (!UNP(0x68u, 3u) || num != cnt)
        return 0;
    an = code & 0x3ffu; nrm = c + i; i += 3u * cnt;
    NEXT();
    if (UNP(0x6eu, 1u) && num == cnt) {
        ac = code & 0x3ffu; col = c + i; i += cnt;
        if (!(code & 0x4000u))      /* signed */
            for (uint32_t k = 0; k < cnt; k++)
                if (col[k] & 0x80808080u)
                    return 0;
        NEXT();
    }
    if (!UNP(0x74u, 2u) || num != cnt)
        return 0;
    as = code & 0x3ffu; stq = c + i; i += 2u * cnt;
    NEXT();
    if (!UNP(0x6eu, 1u) || num != 1u || (code & 0x3ffu) || (c[i] & 0x8080u))
        return 0;
    hd = c + i++;
    NEXT();
    if (code >> 24 != 0x14u)
        return 0;
    uint32_t call = (code & 0xffffu) * 8u;
    while (i < nw)
        if (c[i++])
            return 0;
#undef NEXT
#undef UNP
    for (uint32_t k = 0; k < 3u * cnt; k++)
        if ((pos[k] & 0x7f800000u) == 0x7f800000u)
            return 0;
    if (!d)
        return cnt;
    d->m.cnt = cnt;
    d->m.gpu = 0;
    d->n = *hd & 0xffu;
    d->ns = *hd >> 8 & 0xffu;
    d->call = call;
    d->mask = 0xf0f0f0f0u;
    d->pos = (uint16_t)ap;
    d->nrm = (uint16_t)an;
    d->col = (uint16_t)ac;
    d->stq = (uint16_t)as;
    VuHleVtx *v = (VuHleVtx *)(void *)(d + 1);
    float lo[3], hi[3];
    for (uint32_t k = 0; k < cnt; k++, v++) {
        float p[3];
        memcpy(v->p, pos + 3u * k, 12);
        memcpy(v->n, nrm + 3u * k, 12);
        if (col)
            memcpy(v->c, col + k, 4);
        else
            memset(v->c, 1, 4);
        v->st[0] = stq[2u * k];
        v->st[1] = stq[2u * k + 1u];
        v->st[2] = 0;
        memcpy(p, v->p, 12);
        for (int a = 0; a < 3; a++) {
            if (!k || p[a] < lo[a]) lo[a] = p[a];
            if (!k || p[a] > hi[a]) hi[a] = p[a];
        }
    }
    for (int a = 0; a < 3; a++) {
        d->m.box[a] = (lo[a] + hi[a]) * 0.5f;
        d->m.box[3 + a] = (hi[a] - lo[a]) * 0.5f;
    }
    return cnt;
}

/* the EE: model data (VcEnt, with the copy only); 1 if queued */
static int vt_model(const uint8_t *p, uint32_t nbytes)
{
    if (!vc_tab || nbytes > VC_MAX || p < rt.ram ||
        p + nbytes > rt.ram + EE_RAM_SIZE)
        return 0;
    VcEnt *e = vc_find(p, nbytes);
    if (!e)
        return 0;
    if (!e->copy) {
        if (e->seen == VC_NEVER || ++e->seen < VC_LEARN)
            return 0;
        uint32_t cnt = rt.no_vif_models ? 0 :
            vt_mdl((const uint32_t *)(const void *)p, nbytes / 4u, NULL);
        uint32_t msize = cnt ? (uint32_t)(sizeof(VtMdl) + cnt * sizeof(VuHleVtx) + 31u) & ~31u : 0;
        uint8_t *q = vc_alloc(msize + nbytes);
        if (!q)
            return 0;
        VtMdl *md = cnt ? (VtMdl *)(void *)q : NULL;
        q += msize;
        uint32_t runs = 0;
        if (vt_copy((uint32_t *)(void *)q, (const uint32_t *)(const void *)p,
                    nbytes, &runs)) {
            e->seen = VC_NEVER;     /* (its place in the arena is lost) */
            return 0;
        }
        if (md)
            vt_mdl((const uint32_t *)(const void *)q, nbytes / 4u, md);
        e->mdl = md;
        e->copy = q;
        e->nseg = runs;
        rt.vc_learnt++;
    }
    rt.vc_hits++;
    uint32_t size = (16u + (uint32_t)sizeof(VcRef) + 15u) & ~15u;
    QHdr *h = (QHdr *)(void *)q1_reserve(size);
    VcRef *r = (VcRef *)(void *)(h + 1);
    h->type = R_VIFTREF;
    h->size = size;
    h->a = nbytes;
    h->b = 0;
    r->copy = e->copy;
    r->live = (++e->uses & (VC_CHECK - 1u)) ? NULL : p;
    r->live_n = nbytes;
    r->stale = &e->stale;
    r->mdl = e->mdl;
    q1_publish(q1w + size);
    rt_cycles += VT_RUNS(e->nseg) * VU_RUN_CYCLES;
    return 1;
}

#ifdef VT_EXACT
/* (to check the rest of this: the MSCALs counted by a real walk, so that
 * the game's time is as with vifthread=0) */
static uint32_t vt_walk(const uint8_t *p, uint32_t nbytes)
{
    static uint32_t need;
    const uint32_t *c = (const uint32_t *)(const void *)p;
    uint32_t nw = nbytes / 4u, i = 0, n = 0;
    while (i < nw) {
        if (need) {
            uint32_t k = need < nw - i ? need : nw - i;
            need -= k;
            i += k;
            continue;
        }
        uint32_t code = c[i++], cmd = (code >> 24) & 0x7f;
        uint32_t num = (code >> 16) & 0xff, imm = code & 0xffff;
        if ((cmd & 0x60) == 0x60)
            need = ((num ? num : 256u) * unp_bits[cmd & 15] + 31u) >> 5;
        else if (cmd == 0x20)
            need = 1;
        else if (cmd == 0x30 || cmd == 0x31)
            need = 4;
        else if (cmd == 0x4a)
            need = (num ? num : 256u) * 2u;
        else if (cmd == 0x50 || cmd == 0x51)
            need = (imm ? imm : 65536u) * 4u;
        else if (cmd == 0x14 || cmd == 0x15 || cmd == 0x17)
            n++;
    }
    return n;
}
#endif

static void vt_put(const uint8_t *p, uint32_t nbytes, uint32_t ee)
{
#ifdef VT_EXACT
    rt_cycles += vt_walk(p, nbytes) * VU_RUN_CYCLES;
#endif
    /* microcode is known by where it comes from: a record of its own */
    int lib = ee >= VU_LIB_ADDR && ee < VU_LIB_ADDR + VU_LIB_SIZE;
    vt_any = 1;
    if (!lib && nbytes >= VC_MIN && !(nbytes & 15u) && vt_model(p, nbytes))
        return;
    while (nbytes) {
        uint32_t n = nbytes < VT_REC ? nbytes : VT_REC, runs = 0;
        uint32_t m = (n + 15u) & ~15u, size = 16u + m;
        uint8_t *q;
        QHdr *h;
        if (!lib && vt_end == q1w && (int32_t)(q1.head - vt_at) <= 0 &&
            !(n & 15u) && vt_end - vt_at + m <= VT_REC &&
            (vt_at & (q1.size - 1)) + (vt_end - vt_at) + m <= q1.size &&
            reached(&q1, q1w + m - q1.size)) {
            /* on to the last record, which the VU thread does not see yet */
            h = (QHdr *)(void *)(q1.buf + (vt_at & (q1.size - 1)));
            q = q1.buf + (vt_at & (q1.size - 1)) + (vt_end - vt_at);
            h->size += m;
            h->a += n;
            size = m;
        } else {
            uint8_t *b = q1_reserve(size);
            h = (QHdr *)(void *)b;
            h->type = R_VIFTAG;
            h->size = size;
            h->a = n;
            h->b = ee;
            q = b + 16;
            /* (0: not to be added to) */
            vt_at = lib || (n & 15u) ? q1w - 1u : q1w;
        }
        int hit;
        if (n & 15u) {
            uint32_t t[4] = { 0 };
            uint32_t k = n & ~15u;
            hit = vt_copy((uint32_t *)(void *)q, (const uint32_t *)(const void *)p, k, &runs);
            memcpy(t, p + k, n - k);
            hit |= vt_copy((uint32_t *)(void *)(q + k), t, 16, &runs);
        } else {
            hit = vt_copy((uint32_t *)(void *)q, (const uint32_t *)(const void *)p, n, &runs);
        }
        if (!lib) {
            if (hit)
                vt_signal(p, n);
            rt_cycles += VT_RUNS(runs) * VU_RUN_CYCLES;
        }
        uint32_t end = q1w + size;
        vt_end = lib || (n & 15u) ? end - 1u : end;
        q1_publish(end);
        p += n;
        nbytes -= n;
        ee += n;
    }
}

/* dma.c: VIF1's DMA data goes to the VU thread as it is (rt_vif1_put) */
int rt_vif1_own(void)
{
    irq_check_due = 1;
    return vif_own;
}

void rt_vif1_put(const uint8_t *p, uint32_t nbytes, uint32_t ee)
{
    /* most tags (2 200 a vsync in the zoom, 68 bytes each) are short: they
     * go on to the open record, or into a new one of their own, without
     * vt_put's other ways */
    uint32_t mask = q1.size - 1u, head = q1w, at = head & mask;
    if (nbytes && nbytes < VC_MIN && !(nbytes & 15u) &&
        ee - VU_LIB_ADDR >= VU_LIB_SIZE && at + 16u + nbytes <= q1.size &&
        (int32_t)(__atomic_load_n(&q1.tail, __ATOMIC_RELAXED) -
                  (head + 16u + nbytes - q1.size)) >= 0) {
        uint32_t *d = (uint32_t *)(void *)(q1.buf + at);
        const uint32_t *f = (const uint32_t *)(const void *)p;
        if (vt_end == head && (int32_t)(q1.head - vt_at) <= 0 && at &&
            head - vt_at + nbytes <= VT_REC) {
            QHdr *h = (QHdr *)(void *)(q1.buf + (vt_at & mask));
            h->size += nbytes;
            h->a += nbytes;
        } else {
            QHdr *h = (QHdr *)(void *)d;
            h->type = R_VIFTAG;
            h->size = 16u + nbytes;
            h->a = nbytes;
            h->b = ee;
            vt_at = head;
            head += 16u;
            d += 4;
        }
#if defined(__arm__) && !defined(__thumb__)
        uint32_t left = vt_copyq(d, f, nbytes >> 4) * 16u;
#else
        uint32_t left = nbytes;
#endif
        if (left) {
            uint32_t runs = 0, done = (nbytes - left) / 4u;
            if (vt_copy(d + done, f + done, left, &runs))
                vt_signal(p, nbytes);
            rt_cycles += VT_RUNS(runs) * VU_RUN_CYCLES;
        }
#ifdef VT_EXACT
        rt_cycles += vt_walk(p, nbytes) * VU_RUN_CYCLES;
#endif
        vt_any = 1;
        vt_end = head + nbytes;
        q1_publish(vt_end);
        return;
    }
    vt_put(p, nbytes, ee);
}

/* the EE, at a kick's end: what the VU thread should find raised since the
 * last one; b 1: it raises them itself (the EE waits) */
static void vt_kick_end(void)
{
    if (!vt_any)
        return;
    vt_any = 0;
    q1_put(R_EXPECT, ee_pred_irq, (uint32_t)(irq_due_sig | irq_due_vu), NULL, 0);
}

/* the VU thread: the stream's next bytes */
static void vt_run(const uint8_t *p, uint32_t nbytes, uint32_t ee)
{
    Vif *v = &vif[1];
    const uint32_t *c = (const uint32_t *)(const void *)p;
    uint32_t nw = nbytes / 4u, i = 0;
    vu_quiet = 1;
    while (i < nw) {
        if (v->need) {
            uint32_t k = v->need < nw - i ? v->need : nw - i;
            vif_exec(v, p + i * 4u, k * 4u, ee + i * 4u);
            i += k;
            continue;
        }
        uint32_t code = c[i], cmd = (code >> 24) & 0x7f;
        if ((cmd & 0x60) == 0x60) {
            uint32_t num = (code >> 16) & 0xff;
            uint32_t wl = (v->cycle >> 8) & 0xff, cl = v->cycle & 0xff;
            uint32_t words = ((num ? num : 256u) * unp_bits[cmd & 15] + 31u) >> 5;
            if (v->mode == 0 && (wl ? wl : 1) <= (cl ? cl : 1) && words < nw - i) {
                vr_unpack(v, code, (const uint8_t *)(c + i + 1), v->tops);
                i += 1 + words;
                continue;
            }
        } else if (cmd == 0x00 || cmd == 0x07 || cmd == 0x10 || cmd == 0x11 ||
                   cmd == 0x13) {
            i++;
            continue;
        } else if (cmd == 0x20 && i + 1 < nw) {
            if (v->mask != c[i + 1]) {
                v->mask = c[i + 1];
                v->u_mkey = 0;
            }
            i += 2;
            continue;
        } else if (cmd == 0x14 || cmd == 0x15) {
            vu_run(1, (code & 0xffff) * 8u);
            i++;
            continue;
        }
        tm_dirty = 1;
        vif_exec(v, p + i * 4u, 4, ee + i * 4u);    /* its data: need */
        i++;
    }
    vu_quiet = 0;
}

/* ---- model batches without their program ----
 *
 * Nearly all model data is one batch (vt_mdl) whose program only runs a
 * chain vu_hle.c takes over. What such a program does is settled by VU1's
 * code and by the jump lists and constants in qwords 33..89 of its data;
 * the matrices, lights, fog and viewport are parameters. So when one has
 * run as a chain, with nothing else kicked and those qwords left as they
 * were, they are kept (a template), and while they are the same a model
 * batch goes to the GS stage as the parameters and a pointer to the
 * vertices made when it was learnt: no UNPACK, no program. VU memory at TOP
 * is then not written; the next program there unpacks its own. New
 * microcode forgets the templates. */
#define TM_MAX 16u
#define TM_Q0 33u               /* qwords kept: [Q0, P0), [P1, Q1); 32 is
                                 * the clip stage's buffer, no chain reads it */
#define TM_P0 44u               /* (44, 45: the viewport) */
#define TM_P1 46u
#define TM_Q1 90u
static struct { VuHleTmpl h; uint32_t call; uint32_t w[(TM_Q1 - TM_Q0) * 4u]; } tm[TM_MAX];
static uint32_t tm_cur, tm_next;    /* tm_cur: tm_n: none */

static int tm_same(const uint32_t *w)
{
    const uint32_t *m = vus[1]->mem.w + TM_Q0 * 4u;
    return !memcmp(w, m, (TM_P0 - TM_Q0) * 16u) &&
           !memcmp(w + (TM_P1 - TM_Q0) * 4u, m + (TM_P1 - TM_Q0) * 4u,
                   (TM_Q1 - TM_P1) * 16u);
}

static void tm_find(void)
{
    tm_dirty = 0;
    if (tm_cur < tm_n && tm_same(tm[tm_cur].w))
        return;
    for (uint32_t i = 0; i < tm_n; i++)
        if (tm_same(tm[i].w)) {
            tm_cur = i;
            return;
        }
    tm_cur = TM_MAX;
}

#ifdef VT_CHECK
static VuHleBatch *chk_b;
static uint32_t chk_n, chk_bad;
static void chk_keep(const VuHleBatch *b)
{
    static uint32_t buf[(sizeof(VuHleBatch) + sizeof(VuHlePar) + 16u * VU_HLE_MAXS) / 4u];
    memcpy(buf, b, b->size);
    chk_b = (VuHleBatch *)(void *)buf;
}
static void chk_cmp(const VuHleBatch *b)
{
    const VuHleBatch *k = chk_b;
    chk_n++;
    if (!k || k->kind != b->kind || k->ns != b->ns || k->nv != b->nv || k->clip != b->clip ||
        k->vf18w != b->vf18w || !k->npar || !b->npar || memcmp(k + 1, b + 1, sizeof(VuHlePar)) ||
        memcmp(vu_hle_tags(k), vu_hle_tags(b), 16u * b->ns) ||
        memcmp(vu_hle_vtx(k), vu_hle_vtx(b), b->nv * sizeof(VuHleVtx)))
        if (chk_bad++ < 10)
            printf("MODEL CHECK differs: kind %x/%x\n", k ? k->kind : 0xffffu, b->kind);
    chk_b = NULL;
    if (!(chk_n % 100000u))
        printf("MODEL CHECK %u batches, %u differ\n", chk_n, chk_bad);
    hle_emit(b);
}
#endif

static int vt_fast(Vif *v, VtMdl *d)
{
    if (v->need || v->mode || (v->cycle >> 8 & 0xffu) != (v->cycle & 0xffu) ||
        rt.vsync_count < rt.vu1_from)
        return 0;
    if (tm_dirty)
        tm_find();
    if (tm_cur >= tm_n)
        return 0;
    const VuHleTmpl *t = &tm[tm_cur].h;
    if (tm[tm_cur].call != d->call || t->pos != d->pos || t->nrm != d->nrm || t->stq != d->stq ||
        (t->kind & VU_HLE_LMAT ? d->col != 0xffffu : d->col != t->col))
        return 0;
    vus[1]->top = v->tops;
#ifdef VT_CHECK
    void *(*buf)(uint32_t) = vu_hle_buf;
    VuHleStats st = vu_hle_stats;
    vu_hle_buf = NULL;
    vu_hle_emit = chk_keep;
    chk_b = NULL;
    vu_hle_par_reset();
    if (vu_hle_model(vus[1], t, v->tops, d->n, d->ns, (const VuHleVtx *)(const void *)(d + 1), &d->m))
        vu_hle_emit = chk_cmp;
    else
        vu_hle_emit = hle_emit;
    vu_hle_par_reset();
    vu_hle_buf = buf;
    vu_hle_stats = st;
    return 0;
#endif
    if (!vu_hle_model(vus[1], t, v->tops, d->n, d->ns,
                      (const VuHleVtx *)(const void *)(d + 1), &d->m))
        return 0;
    /* what else the tag and its program leave */
    if (v->mask != d->mask) {
        v->mask = d->mask;
        v->u_mkey = 0;
    }
    v->dbf ^= 1;
    v->tops = v->base + (v->dbf ? v->ofst : 0);
    vu_runs[1]++;
    rt.vt_models++;
    return 1;
}

static void vt_ref(const QHdr *h)
{
    const VcRef *r = (const VcRef *)(const void *)(h + 1);
    if (!r->mdl) {
        vt_run(r->copy, h->a, 0);
    } else if (!vt_fast(&vif[1], r->mdl)) {
        uint32_t w[(TM_Q1 - TM_Q0) * 4u];
        uint32_t runs = vu_hle_stats.runs, kicks = kicks_queued;
        int learn = tm_cur >= tm_n;
        if (learn)
            memcpy(w, vus[1]->mem.w + TM_Q0 * 4u, sizeof w);
        vt_run(r->copy, h->a, 0);
#ifdef VT_CHECK
        if (vu_hle_emit == chk_cmp) {
            vu_hle_emit = hle_emit;
            if (chk_b)
                printf("MODEL CHECK: no batch\n");
        }
#endif
        if (learn && vu_hle_stats.runs == runs + 1u && kicks_queued == kicks &&
            !(vu_hle_last.kind & (VU_HLE_NRM | VU_HLE_TEXMAT | VU_HLE_LOCAL | VU_HLE_SETC |
                                   VU_HLE_ONE)) && tm_same(w)) {
            uint32_t i = tm_n < TM_MAX ? tm_n++ : tm_next++ % TM_MAX;
            tm[i].h = vu_hle_last;
            tm[i].call = r->mdl->call;
            memcpy(tm[i].w, w, sizeof w);
            tm_cur = i;
            rt.vt_tmpls++;
        }
    }
    if (r->live && memcmp(r->live, r->copy, r->live_n)) {
        __atomic_store_n(r->stale, 1, __ATOMIC_RELAXED);
        rt.vc_stale++;
    }
}

static void vt_start(uint32_t addr)
{
    vu_quiet = 1;
    vu_run(1, addr);
    vu_quiet = 0;
}

static void vt_expect(const QHdr *h)
{
    uint32_t got = vu_quiet_fired;
    vu_quiet_fired = 0;
    if (!h->b) {
        if (got == h->a)
            return;
        __atomic_fetch_add(&rt.vu_sig_late, 1u, __ATOMIC_SEQ_CST);
    }
    got &= ~h->a;
    if (got)
        __atomic_fetch_or(&pend_irq, got, __ATOMIC_SEQ_CST);
}

void rt_vif(int unit, const uint8_t *p, uint32_t nbytes, uint32_t ee)
{
    EE_PROF_TAG_BEGIN(unit == 1 ? EE_TAG_VIF1 : ee_prof_tag);
    if (unit == 1 && vif_own) {
        vt_put(p, nbytes, ee);
        irq_check_due = 1;
        EE_PROF_TAG_END();
        return;
    }
    if (!vif[unit].rec) {
        vif_exec(&vif[unit], p, nbytes, ee);
    } else if (nbytes < VC_MIN || !vc_try(&vif[unit], p, nbytes)) {
        uint32_t k = 0;
        if (!vif[unit].need && nbytes <= raw_words * 4u)
            k = vif1_small(&vif[unit], p, nbytes / 4u) * 4u;
        if (k < nbytes)
            vif_exec(&vif[unit], p + k, nbytes - k, ee + k);
    }
    if (unit == 1 && threaded) {
        ur_close();         /* an UNPACK that goes on in the next chunk */
        irq_check_due = 1;
    }
    EE_PROF_TAG_END();
}

/* ctc2 vi31 (CMSAR1): the EE starts VU1 directly */
void rt_vu1_start(uint32_t addr)
{
    rt_cycles += VU_RUN_CYCLES;
    if (vif_own) {
        q1_put(R_VU1AT, addr, 0, NULL, 0);
        vt_any = 1;
        irq_due_vu = 1;
        ee_csr_ok = 0;
    } else {
        vu_run(1, addr);
    }
    if (threaded)
        irq_check();
}

static int q_init(Queue *q, uint32_t size)
{
    if (!q->mem)
        q->mem = malloc(size + 16);
    if (!q->mem)
        return 0;
    q->buf = (uint8_t *)(((uintptr_t)q->mem + 15) & ~(uintptr_t)15);
    q->size = size;
    q->head = q->tail = 0;
    return 1;
}

static uint32_t q_bytes(uint32_t want, uint32_t def)
{
    return want >= 256u << 10 && want <= 4u << 20 && !(want & (want - 1)) ? want : def;
}

/* threaded mode: the queues, the events, the VU thread; 0 if not
 * possible */
static int gs_thread_start(void)
{
    const Ps2rtThreadOps *th = rt.gs_thread;
    uint32_t s1 = q_bytes(rt.q1_bytes, Q1_SIZE), s2 = q_bytes(rt.q2_bytes, Q2_SIZE);
    if (!q_init(&q1, s1) || !q_init(&q2, s2))
        return 0;
    /* a record takes at most half of either queue */
    gif_chunk = s1 < s2 ? s1 / 2 : s2 / 2;
    if (gif_chunk > GIF_CHUNK)
        gif_chunk = GIF_CHUNK;
    raw_words = s1 / 16;    /* a quarter of q1, in words */
    if (s1 != Q1_SIZE || s2 != Q2_SIZE)
        printf("GS side: queues of %u and %u KB\n", (unsigned)(s1 >> 10), (unsigned)(s2 >> 10));
    vc_init();
    q1w = 0;
    q2_head = 0;
    memset(&p1s, 0, sizeof p1s);
    memset(&p2s, 0, sizeof p2s);
    memset(&p3s, 0, sizeof p3s);
    memset(&v2s, 0, sizeof v2s);
    memset(&v3s, 0, sizeof v3s);
    vs_csr = gs_read_priv(GS_CSR);
    vs_imr = (uint32_t)gs_read_priv(GS_IMR);
    vs_siglblid = gs_read_priv(GS_SIGLBLID);
    ee_csr_ok = 0;
    ee_csr_check = getenv("YGO_CSR_CHECK") != NULL;
    irq_due_sig = irq_due_vu = 0;
    vu_sleeping = vu_space = vu_space_target = 0;
    ee_waiting = ee_target = pend_irq = 0;
    gss_sleeping = 0;
    gs_own = 0;
    if (rt.gs_stage_thread && !ev_gs && !(ev_gs = th->event_new()))
        return 0;
    if (!ev_work)
        ev_work = th->event_new();
    if (!ev_done)
        ev_done = th->event_new();
    if (!ev_space)
        ev_space = th->event_new();
    if (!ev_work || !ev_done || !ev_space)
        return 0;
    memset(sh_priv, 0, sizeof sh_priv);
    for (uint32_t off = 0; off <= GS_SIGLBLID; off += 0x10)
        sh_priv[off >> 4] = gs_read_priv(off);
    vif_own = !rt.frameskip && !rt.no_vif_thread;
    vif[1].rec = !vif_own;
    vt_at = vt_end = 1;         /* (no record open) */
    tm_n = 0;
    tm_dirty = 1;
    vt_any = 0;
    threaded = 1;
    /* the GS stage's thread first: it only waits for q2 until the VU
     * thread runs */
    if (rt.gs_stage_thread) {
        gs_own = 1;
        if (th->start_gs(gs_stage_main, NULL) != 0) {
            gs_own = 0;
            rt.gs_stage_thread = 0;
            rt_log("GS side: no thread for the GS stage, it runs in the EE "
                   "thread's waits\n");
        }
    }
    if (th->start(gs_thread_main, NULL) != 0) {
        if (gs_own) {
            /* the GS stage's thread stops at a QUIT record */
            QHdr *h = (QHdr *)(void *)q2.buf;
            h->type = R_QUIT;
            h->size = 16;
            q2_head = 16;
            q2_publish();
            th->join_gs();
            gs_own = 0;
            rt.gs_stage_thread = 0;
        }
        threaded = 0;
        vif[1].rec = 0;
        vif_own = 0;
        return 0;
    }
    return 1;
}

void rt_gsvu_init(void)
{
    for (int u = 0; u < 2; u++) {
        if (!vus[u])
            vus[u] = (VUState *)calloc(1, sizeof(VUState));  /* 16-aligned */
        if (!vus[u])
            rt_fatal("out of memory (VU)\n");
        vu_reset(vus[u], u);
        memset(&vif[u], 0, sizeof vif[u]);
        vif[u].unit = u;
        vu_runs[u] = vu_fail[u] = 0;
    }
    rt.vu0mem = vus[0]->mem.b;
    rt.vu0code = vus[0]->micro;
    rt.vu1mem = vus[1]->mem.b;
    rt.vu1code = vus[1]->micro;
    gs_init();
    gs_set_irq_callback(gs_irq, NULL);
    vu_hle_emit = hle_emit;
    vu_hle_buf = hle_buf;
    if (rt.dump_dir) {
        char path[1024];
        snprintf(path, sizeof path, "%s/gs.gsdump", rt.dump_dir);
        dump_f = gsdump_open(path);
        if (!dump_f)
            rt_log("cannot write %s\n", path);
    }
    threaded = 0;
    if (rt.gs_thread) {
        if (gs_thread_start())
            rt_log(gs_own ? "GS side: VIF1 stores and VU1 on a second thread, "
                            "the GS stage (GIF, GS model, back end) on a third\n"
                          : "GS side: VIF1 stores and VU1 on a second thread, "
                            "the GS stage in the EE thread's waits\n");
        else
            rt_log("GS side: no second thread, serial\n");
    }
}

void rt_gsvu_close(void)
{
    if (threaded) {
        q1_put(R_QUIT, 0, 0, NULL, 0);
        ee_wait(q1w, 1);
        rt.gs_thread->join();
        if (gs_own)
            rt.gs_thread->join_gs();
        gs_own = 0;
        threaded = 0;
        vif[1].rec = 0;
        vif_own = 0;
        rt_log("GS side: the EE waited for it %u times; interrupts not as "
               "foreseen %u\n", rt.gs_syncs, rt.vu_sig_late);
    }
#ifdef VU_PROFILE
    if (rec_f) {
        fclose(rec_f);
        rec_f = NULL;
    }
#endif
    if (dump_f) {
        fclose(dump_f);
        dump_f = NULL;
    }
    if (vu_runs[0] || vu_runs[1])
        rt_log("VU programs run: %u (%u stopped early)\n",
               vu_runs[0] + vu_runs[1], vu_fail[0] + vu_fail[1]);
}

/* for a stall report: the queues' positions and the events' names */
void rt_gsvu_diag(char *buf, size_t n)
{
    snprintf(buf, n, "q1 head %08x tail %08x (%u used of %u), q2 head %08x "
             "(VU side %08x) tail %08x (%u used of %u)",
             (unsigned)__atomic_load_n(&q1.head, __ATOMIC_RELAXED),
             (unsigned)__atomic_load_n(&q1.tail, __ATOMIC_RELAXED),
             (unsigned)(q1.head - q1.tail), (unsigned)q1.size,
             (unsigned)__atomic_load_n(&q2.head, __ATOMIC_RELAXED),
             (unsigned)q2_head,
             (unsigned)__atomic_load_n(&q2.tail, __ATOMIC_RELAXED),
             (unsigned)(q2.head - q2.tail), (unsigned)q2.size);
}

const char *rt_gsvu_ev_name(const void *e)
{
    if (!e) return "-";
    if (e == ev_work) return "ev_work (VU thread: for q1 work)";
    if (e == ev_done) return "ev_done (EE: for the VU thread)";
    if (e == ev_space) return "ev_space (VU thread: for room in q2)";
    if (e == ev_gs) return "ev_gs (GS thread: for q2 work)";
    return NULL;
}
