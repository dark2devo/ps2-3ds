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
 * Threaded mode (rt.gs_thread, docs/ygo/threads.md): VIF1, VU1, the GIF
 * and the GS model (with the platform's GS back end) belong to a second
 * host thread, the "GS side". The EE thread copies what it hands over
 * (VIF1 and GIF data, privileged register writes, vsyncs, VU1 starts,
 * platform calls) into a single-producer single-consumer queue and goes on;
 * it waits for the GS side to finish everything queued (rt_gsvu_sync)
 * only where serial execution would show it a result of that work:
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
#include <string.h>
#include "rt.h"
#include "ps2rt.h"
#include "vu_state.h"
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
    int      scanned;               /* threaded VIF1: MARK and the EE
                                     * cycles are done by vif1_scan */
    uint32_t cycle, mask, mode, row[4], col[4];
    uint32_t base, ofst, tops, itop, itops, dbf, mark;
    /* the command whose data is being received */
    uint32_t code, need;            /* need: data words still to come */
    uint32_t got;                   /* data words received */
    uint32_t mpg_addr;              /* MPG: next micro byte address */
    uint8_t  carry[8];
    uint32_t ncarry;
    uint8_t  stage[0x4400];         /* UNPACK data */
} Vif;

static Vif vif[2];

/* ---- threaded mode: state on the EE side ----------------------------- */

static int threaded;                /* the GS side runs on its own thread */
static uint32_t pend_irq;           /* SIGNAL/FINISH raised on the GS side */

/* the privileged registers only the EE writes, as gs_read_priv returns them */
static uint64_t sh_priv[(GS_SIGLBLID >> 4) + 1];

/* the VIF1 stream's command lengths (vif_exec's), for MARK and the cycles */
static struct { uint32_t cycle, need; } vscan;

/* ---- GS --------------------------------------------------------------------- */

/* host time of GS work (rt.prof_gs, and rt.prof_gs_in_vu inside VU
 * programs); no clock -> nothing measured */
static uint64_t prof_t0(void)
{
    return rt.clock ? rt.clock() : 0;
}

static void prof_gs_add(uint64_t t0)
{
    if (rt.clock) {
        uint64_t d = rt.clock() - t0;
        rt.prof_gs += d;
        if (rt.prof_in_vu)
            rt.prof_gs_in_vu += d;
    }
}

static void gs_irq(void *user, uint32_t bits)
{
    (void)user;
    if (threaded) {
        /* on the GS side: VSINT is raised by the EE side (rt_gs_vsync),
         * the rest when the EE has waited for this work (rt_gsvu_sync) */
        bits &= ~GS_CSR_VSINT;
        if (bits)
            __atomic_fetch_or(&pend_irq, bits, __ATOMIC_SEQ_CST);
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

static void vsync_exec(void)
{
    if (dump_f)
        gsdump_vsync(dump_f, (uint32_t)(gs_read_priv(GS_CSR) >> 13) & 1);
    gs_vsync();
}

void vu_xgkick(VUState *vu, uint16_t addr)
{
    size_t start = addr & 0x3ffu;
    uint64_t t0 = prof_t0();
    size_t n = gs_gif_kick(1, (const gs_u128 *)(const void *)vu->mem.b,
                           1024, start);
    prof_gs_add(t0);
    gif_qw[1] += (unsigned)n;
    if (dump_f) {
        /* the packet as sent, unwrapped from the ring */
        for (size_t i = 0; i < n; i++)
            gsdump_gif(dump_f, 1, vu->mem.b + ((start + i) & 0x3ffu) * 16, 1);
    }
    rt_trace(RT_T_GS, "XGKICK %03x: %u qwords\n", (unsigned)start,
             (unsigned)n);
}

/* ---- threaded mode: the queue ----------------------------------------- */

/* records of 16-byte multiples: a header, then the data (qword aligned) */
#define Q_SIZE   (4u << 20)
#define Q_CHUNK  (64u << 10)        /* the most data in one record */

enum { R_PAD, R_VIF1, R_GIF, R_PRIV, R_VSYNC, R_VU1, R_CALL, R_QUIT };

typedef struct QHdr {
    uint32_t type, size;            /* size: the whole record */
    uint32_t a, b;
} QHdr;

typedef void (*gs_call_fn)(void *data);

static void *q_mem;
static uint8_t *q_buf;
static void *ev_work, *ev_done;
/* positions, counted in bytes and wrapping at 2^32: head is written by
 * the EE thread only, tail by the GS thread only */
static uint32_t q_head, q_tail;
static uint32_t gs_sleeping;        /* the GS thread waits for ev_work */
static uint32_t ee_waiting, ee_target;  /* the EE waits for tail >= target */

static void vu_run(int unit, uint32_t addr);
static void vif_exec(Vif *v, const uint8_t *p, uint32_t nbytes, uint32_t ee);

static int q_reached(uint32_t target)
{
    return (int32_t)(__atomic_load_n(&q_tail, __ATOMIC_SEQ_CST) - target) >= 0;
}

/* the EE thread waits until the GS side has consumed up to target */
static void q_wait_tail(uint32_t target)
{
    if (q_reached(target))
        return;
    uint64_t t0 = prof_t0();
    for (int spin = 0; spin < 256 && !q_reached(target); spin++)
        ;
    if (!q_reached(target)) {
        __atomic_store_n(&ee_target, target, __ATOMIC_SEQ_CST);
        __atomic_store_n(&ee_waiting, 1, __ATOMIC_SEQ_CST);
        while (!q_reached(target))
            rt.gs_thread->event_wait(ev_done);
        __atomic_store_n(&ee_waiting, 0, __ATOMIC_SEQ_CST);
    }
    if (rt.clock)
        rt.prof_wait += rt.clock() - t0;
}

static void q_publish(uint32_t head)
{
    __atomic_store_n(&q_head, head, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&gs_sleeping, __ATOMIC_SEQ_CST))
        rt.gs_thread->event_signal(ev_work);
}

/* room for a record of n bytes, contiguous: the pointer to fill */
static uint8_t *q_reserve(uint32_t n)
{
    uint32_t off = q_head & (Q_SIZE - 1);
    if (off + n > Q_SIZE) {
        uint32_t pad = Q_SIZE - off;
        QHdr *h = (QHdr *)(void *)(q_buf + off);
        q_wait_tail(q_head + pad - Q_SIZE);
        h->type = R_PAD;
        h->size = pad;
        q_publish(q_head + pad);
    }
    q_wait_tail(q_head + n - Q_SIZE);
    return q_buf + (q_head & (Q_SIZE - 1));
}

static void q_put(uint32_t type, uint32_t a, uint32_t b, const void *d,
                  uint32_t n)
{
    uint32_t size = (16u + n + 15u) & ~15u;
    uint8_t *p = q_reserve(size);
    QHdr *h = (QHdr *)(void *)p;
    h->type = type;
    h->size = size;
    h->a = a;
    h->b = b;
    if (n)
        memcpy(p + 16, d, n);
    q_publish(q_head + size);
}

static void gs_thread_main(void *arg)
{
    uint32_t tail = q_tail;
    (void)arg;
    for (;;) {
        if (__atomic_load_n(&q_head, __ATOMIC_ACQUIRE) == tail) {
            __atomic_store_n(&gs_sleeping, 1, __ATOMIC_SEQ_CST);
            if (__atomic_load_n(&q_head, __ATOMIC_SEQ_CST) == tail)
                rt.gs_thread->event_wait(ev_work);
            __atomic_store_n(&gs_sleeping, 0, __ATOMIC_SEQ_CST);
            continue;
        }
        uint64_t t_rec = prof_t0();
        const QHdr *h = (const QHdr *)(const void *)
                        (q_buf + (tail & (Q_SIZE - 1)));
        const uint8_t *d = (const uint8_t *)(h + 1);
        int quit = 0;
        switch (h->type) {
        case R_VIF1: vif_exec(&vif[1], d, h->b, h->a); break;
        case R_GIF: gif_exec((int)h->a, d, h->b); break;
        case R_PRIV: {
            uint64_t v;
            memcpy(&v, d, 8);
            priv_exec(h->a, v);
            break;
        }
        case R_VSYNC: vsync_exec(); break;
        case R_VU1: vu_run(1, h->a); break;
        case R_CALL: {
            gs_call_fn fn;
            memcpy(&fn, d, sizeof fn);
            fn((void *)(uintptr_t)(d + 16));
            break;
        }
        case R_QUIT: quit = 1; break;
        default: break;
        }
        if (rt.clock)
            rt.prof_gs_busy += rt.clock() - t_rec;
        tail += h->size;
        __atomic_store_n(&q_tail, tail, __ATOMIC_SEQ_CST);
        if (__atomic_load_n(&ee_waiting, __ATOMIC_SEQ_CST) &&
            (int32_t)(tail - __atomic_load_n(&ee_target, __ATOMIC_SEQ_CST))
                >= 0)
            rt.gs_thread->event_signal(ev_done);
        if (quit)
            return;
    }
}

void rt_gsvu_sync(void)
{
    if (!threaded)
        return;
    rt.gs_syncs++;
    q_wait_tail(q_head);
    uint32_t bits = __atomic_exchange_n(&pend_irq, 0, __ATOMIC_SEQ_CST);
    if (bits) {
        rt_trace(RT_T_GS, "GS irq %x\n", bits);
        rt_intc_raise(0);
    }
}

void ps2rt_gs_sync(void)
{
    rt_gsvu_sync();
}

void ps2rt_gs_call(void (*fn)(void *data), const void *data, uint32_t len)
{
    if (!threaded) {
        fn((void *)(uintptr_t)data);
        return;
    }
    if (len > Q_CHUNK)
        rt_fatal("ps2rt_gs_call: %u bytes\n", len);
    static uint8_t buf[16 + Q_CHUNK];
    memset(buf, 0, 16);
    memcpy(buf, &fn, sizeof fn);
    if (len)
        memcpy(buf + 16, data, len);
    q_put(R_CALL, 0, 0, buf, 16 + len);
}

/* after queueing work that can raise SIGNAL or FINISH: with either
 * unmasked, serial mode would have raised the interrupt by now */
static void irq_check(void)
{
    if ((sh_priv[GS_IMR >> 4] & 0x300u) != 0x300u)
        rt_gsvu_sync();
}

/* the lengths of the VIF1 commands as vif_exec takes them (unpack_words) */
static uint32_t unpack_words_c(uint32_t cycle, uint32_t code);

static void vif1_scan(const uint8_t *p, uint32_t nbytes)
{
    uint32_t nw = nbytes / 4, i = 0;
    while (i < nw) {
        if (vscan.need) {
            uint32_t k = vscan.need < nw - i ? vscan.need : nw - i;
            vscan.need -= k;
            i += k;
            continue;
        }
        uint32_t code;
        memcpy(&code, p + i * 4, 4);
        i++;
        uint32_t cmd = (code >> 24) & 0x7f, imm = code & 0xffff;
        uint32_t num = (code >> 16) & 0xff;
        switch (cmd) {
        case 0x01: vscan.cycle = imm; break;
        case 0x07: rt.vif_mark[1] = imm; break;
        case 0x14: case 0x15: case 0x17: rt_cycles += VU_RUN_CYCLES; break;
        case 0x20: vscan.need = 1; break;
        case 0x30: case 0x31: vscan.need = 4; break;
        case 0x4a: vscan.need = (num ? num : 256) * 2; break;
        case 0x50: case 0x51: vscan.need = (imm ? imm : 65536) * 4; break;
        default:
            if ((cmd & 0x60) == 0x60)
                vscan.need = unpack_words_c(vscan.cycle, code);
        }
    }
}

/* ---- the GS side's entry points (from the EE) ------------------------- */

void rt_gif(int path, const uint8_t *p, uint32_t nqw)
{
    if (!threaded) {
        gif_exec(path, p, nqw);
        return;
    }
    while (nqw) {
        uint32_t k = nqw < Q_CHUNK / 16 ? nqw : Q_CHUNK / 16;
        q_put(R_GIF, (uint32_t)path, k, p, k * 16);
        p += k * 16;
        nqw -= k;
    }
    irq_check();
}

void rt_gs_priv_write(uint32_t off, uint64_t v)
{
    if (!threaded) {
        priv_exec(off, v);
        return;
    }
    off &= 0x1ff0;
    if (off == GS_IMR)
        sh_priv[GS_IMR >> 4] = v & 0x7f00;
    else if (off != GS_CSR && off <= GS_SIGLBLID)
        sh_priv[off >> 4] = v;
    q_put(R_PRIV, off, 0, &v, 8);
}

uint64_t rt_gs_priv_read(uint32_t off)
{
    if (!threaded)
        return gs_read_priv(off);
    off &= 0x1ff0;
    switch (off) {
    case GS_CSR: case GS_SIGLBLID:
        rt_gsvu_sync();
        return gs_read_priv(off);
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
    q_put(R_VSYNC, 0, 0, NULL, 0);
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

static void vu_run(int unit, uint32_t addr)
{
    VUState *vu = vus[unit];
    Vif *v = &vif[unit];
    if (unit == 1) {
        vu->top = v->tops;
        vu->itop = v->itops;
        /* double buffering: the next TOPS is the other half */
        v->dbf ^= 1;
        v->tops = v->base + (v->dbf ? v->ofst : 0);
    } else {
        vu->itop = v->itops;
    }
    vu->budget = VU_BUDGET;
#ifdef VU_PROFILE
    vu_record(unit, addr, vu);
#endif
    /* threaded: the GS side's VU1 time only (VU0 runs on the EE thread) */
    int prof = !threaded || unit == 1;
    uint64_t t0 = prof ? prof_t0() : 0;
    if (prof)
        rt.prof_in_vu++;
    int why = vu_exec(vu, addr);
    if (prof) {
        rt.prof_in_vu--;
        if (rt.clock)
            rt.prof_vu += rt.clock() - t0;
    }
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

static uint32_t get_elem(const uint8_t *d, uint32_t idx, uint32_t bits,
                         int usn)
{
    switch (bits) {
    case 32: { uint32_t x; memcpy(&x, d + idx * 4, 4); return x; }
    case 16: { uint16_t x; memcpy(&x, d + idx * 2, 2);
               return usn ? x : (uint32_t)(int32_t)(int16_t)x; }
    default: { uint8_t x = d[idx];
               return usn ? x : (uint32_t)(int32_t)(int8_t)x; }
    }
}

static void do_unpack(Vif *v)
{
    VUState *vu = vus[v->unit];
    uint32_t code = v->code, cmd = (code >> 24) & 0x7f;
    uint32_t num = (code >> 16) & 0xff, imm = code & 0xffff;
    uint32_t vn = (cmd >> 2) & 3, vl = cmd & 3, msk = (cmd >> 4) & 1;
    int usn = (imm >> 14) & 1;
    uint32_t qmask = vu->data_mask >> 4;
    uint32_t addr = imm & 0x3ff;
    if ((imm >> 15) & 1)
        addr += v->tops;
    uint32_t wl = (v->cycle >> 8) & 0xff, cl = v->cycle & 0xff;
    if (!wl) wl = 1;
    if (!cl) cl = 1;
    uint32_t n = num ? num : 256;
    uint32_t src = 0;                   /* vectors read from the stream */
    for (uint32_t i = 0; i < n; i++) {
        uint32_t blk = i / wl, pos = i % wl;
        uint32_t qa = wl <= cl ? addr + blk * cl + pos : addr + i;
        int from_stream = wl <= cl || pos < cl;
        uint32_t data[4] = {0, 0, 0, 0};
        if (from_stream) {
            if (vl == 3 && vn == 3) {       /* V4-5: RGBA 5551 */
                uint16_t c;
                memcpy(&c, v->stage + src * 2, 2);
                data[0] = (c & 0x1fu) << 3;
                data[1] = ((c >> 5) & 0x1fu) << 3;
                data[2] = ((c >> 10) & 0x1fu) << 3;
                data[3] = ((c >> 15) & 1u) << 7;
            } else {
                uint32_t bits = 32u >> vl, cnt = vn + 1;
                for (uint32_t k = 0; k < cnt; k++)
                    data[k] = get_elem(v->stage, src * cnt + k, bits, usn);
                if (vn == 0)
                    data[1] = data[2] = data[3] = data[0];
                else if (vn == 1) {     /* V2: z, w as the hardware: x, y */
                    data[2] = data[0];
                    data[3] = data[1];
                }
            }
            src++;
        }
        uint32_t *q = &vu->mem.w[(qa & qmask) * 4];
        uint32_t row = pos < 3 ? pos : 3;
        for (int lane = 0; lane < 4; lane++) {
            uint32_t m = msk ? (v->mask >> (row * 8 + (uint32_t)lane * 2)) & 3
                             : 0;
            if (!from_stream && m == 0)
                m = 2;      /* filling write without a mask: the column */
            if (vn == 2 && lane == 3 && m == 0 && !(vl == 3))
                continue;   /* V3 leaves w alone */
            switch (m) {
            case 0: {
                uint32_t d = data[lane];
                if (v->mode == 1)
                    d += v->row[lane];
                else if (v->mode == 2) {
                    d += v->row[lane];
                    v->row[lane] = d;
                }
                q[lane] = d;
                break;
            }
            case 1: q[lane] = v->row[lane]; break;
            case 2: q[lane] = v->col[row]; break;
            default: break;     /* write protect */
            }
        }
    }
}

/* ---- the VIF code stream ------------------------------------------------- */

static void mpg_data(Vif *v, const uint8_t *p, uint32_t nbytes, uint32_t ee)
{
    VUState *vu = vus[v->unit];
    const uint8_t *lib = rt.ram + VU_LIB_ADDR;
    /* whole pairs only; a split pair waits in carry */
    while (nbytes) {
        if (v->ncarry || nbytes < 8) {
            uint32_t k = 8 - v->ncarry;
            if (k > nbytes) k = nbytes;
            memcpy(v->carry + v->ncarry, p, k);
            v->ncarry += k;
            p += k; nbytes -= k; ee += k;
            if (v->ncarry == 8) {
                uint32_t ua = v->mpg_addr & vu->micro_mask;
                memcpy(vu->micro + ua, v->carry, 8);
                vu_unmap_code(vu, ua, 8);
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
            vu_map_code(vu, ua, ee - VU_LIB_ADDR, k, lib);
        } else {
            memcpy(vu->micro + ua, p, k);
            vu_unmap_code(vu, ua, k);
            rt_unimpl(0x7d000000u ^ ee, "VIF%d MPG of code outside the VU "
                      "library (EE %08x)\n", v->unit, ee);
        }
        v->mpg_addr += k;
        p += k; nbytes -= k; ee += k;
    }
}

static void vif_exec(Vif *v, const uint8_t *p, uint32_t nbytes, uint32_t ee)
{
    int unit = v->unit;
    uint32_t nw = nbytes / 4, i = 0;
    while (i < nw) {
        if (v->need) {
            uint32_t k = v->need < nw - i ? v->need : nw - i;
            uint32_t cmd = (v->code >> 24) & 0x7f;
            const uint8_t *d = p + i * 4;
            if (cmd == 0x4a) {
                mpg_data(v, d, k * 4, ee + i * 4);
            } else if (cmd == 0x50 || cmd == 0x51) {
                /* whole qwords to PATH2 (DIRECT data is qword aligned) */
                if (unit == 1)
                    gif_exec(2, d, k / 4);
                else
                    rt_gif(2, d, k / 4);
            } else if ((cmd & 0x60) == 0x60) {
                if ((v->got + k) * 4 <= sizeof v->stage)
                    memcpy(v->stage + v->got * 4, d, k * 4);
            } else if (cmd == 0x20) {
                memcpy(&v->mask, d, 4);
            } else if (cmd == 0x30 || cmd == 0x31) {
                for (uint32_t j = 0; j < k; j++)
                    memcpy(cmd == 0x30 ? &v->row[v->got + j]
                                       : &v->col[v->got + j], d + j * 4, 4);
            }
            v->got += k;
            v->need -= k;
            i += k;
            if (!v->need && (cmd & 0x60) == 0x60)
                do_unpack(v);
            continue;
        }
        uint32_t code;
        memcpy(&code, p + i * 4, 4);
        i++;
        uint32_t cmd = (code >> 24) & 0x7f, imm = code & 0xffff;
        uint32_t num = (code >> 16) & 0xff;
        v->code = code;
        v->got = 0;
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
            if (!v->scanned)
                rt.vif_mark[unit] = imm;
            break;
        case 0x10: case 0x11: case 0x13: break;             /* FLUSH* */
        case 0x14: case 0x15:                               /* MSCAL(F) */
            vu_run(unit, imm * 8u);
            if (!v->scanned)
                rt_cycles += VU_RUN_CYCLES;
            break;
        case 0x17:                                          /* MSCNT */
            vu_run(unit, vus[unit]->tpc);
            if (!v->scanned)
                rt_cycles += VU_RUN_CYCLES;
            break;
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
                v->need = unpack_words_c(v->cycle, code);
                if (!v->need)
                    do_unpack(v);
            } else {
                rt_unimpl(0x7f000000u | (uint32_t)(unit << 8) | cmd,
                          "VIF%d code %08x\n", unit, code);
            }
        }
    }
}

void rt_vif(int unit, const uint8_t *p, uint32_t nbytes, uint32_t ee)
{
    if (unit != 1 || !threaded) {
        vif_exec(&vif[unit], p, nbytes, ee);
        return;
    }
    vif1_scan(p, nbytes);
    while (nbytes) {
        uint32_t k = nbytes < Q_CHUNK ? nbytes : Q_CHUNK;
        q_put(R_VIF1, ee, k, p, k);
        p += k;
        ee += k;
        nbytes -= k;
    }
    irq_check();
}

/* ctc2 vi31 (CMSAR1): the EE starts VU1 directly */
void rt_vu1_start(uint32_t addr)
{
    rt_cycles += VU_RUN_CYCLES;
    if (!threaded) {
        vu_run(1, addr);
        return;
    }
    q_put(R_VU1, addr, 0, NULL, 0);
    irq_check();
}

/* threaded mode: the queue, the events, the GS thread; 0 if not possible */
static int gs_thread_start(void)
{
    const Ps2rtThreadOps *th = rt.gs_thread;
    if (!q_mem)
        q_mem = malloc(Q_SIZE + 16);
    if (!q_mem)
        return 0;
    q_buf = (uint8_t *)(((uintptr_t)q_mem + 15) & ~(uintptr_t)15);
    q_head = q_tail = 0;
    gs_sleeping = ee_waiting = ee_target = pend_irq = 0;
    if (!ev_work)
        ev_work = th->event_new();
    if (!ev_done)
        ev_done = th->event_new();
    if (!ev_work || !ev_done)
        return 0;
    memset(sh_priv, 0, sizeof sh_priv);
    for (uint32_t off = 0; off <= GS_SIGLBLID; off += 0x10)
        sh_priv[off >> 4] = gs_read_priv(off);
    memset(&vscan, 0, sizeof vscan);
    vif[1].scanned = 1;
    threaded = 1;
    if (th->start(gs_thread_main, NULL) != 0) {
        threaded = 0;
        vif[1].scanned = 0;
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
            rt_log("GS side: own thread (VIF1, VU1, GIF, GS)\n");
        else
            rt_log("GS side: no second thread, serial\n");
    }
}

void rt_gsvu_close(void)
{
    if (threaded) {
        q_put(R_QUIT, 0, 0, NULL, 0);
        q_wait_tail(q_head);
        rt.gs_thread->join();
        threaded = 0;
        vif[1].scanned = 0;
        rt_log("GS side: the EE waited for it %u times\n", rt.gs_syncs);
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
