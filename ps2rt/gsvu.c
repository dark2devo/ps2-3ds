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
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "rt.h"
#include "vu_state.h"
#include "gs.h"
#include "gs_dump.h"

#define VU_LIB_ADDR  0x003d8780u
#define VU_LIB_SIZE  81728u
#define VU_BUDGET    4000000

static VUState *vus[2];
static FILE *dump_f;
static unsigned gif_qw[4];          /* per-frame counters by path */
static unsigned vu_runs, vu_fail;

typedef struct Vif {
    int      unit;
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
    rt_trace(RT_T_GS, "GS irq %x\n", bits);
    rt_intc_raise(0);
}

void rt_gif(int path, const uint8_t *p, uint32_t nqw)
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

void rt_gs_priv_write(uint32_t off, uint64_t v)
{
    if (dump_f)
        gsdump_priv(dump_f, off, v);
    gs_write_priv(off, v);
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

void rt_gs_vsync(void)
{
    if (dump_f)
        gsdump_vsync(dump_f, (uint32_t)(gs_read_priv(GS_CSR) >> 13) & 1);
    gs_vsync();
}

void rt_gs_frame_stats(unsigned out[4])
{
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
    uint64_t t0 = prof_t0();
    rt.prof_in_vu++;
    int why = vu_exec(vu, addr);
    rt.prof_in_vu--;
    if (rt.clock)
        rt.prof_vu += rt.clock() - t0;
    vu_runs++;
    rt_trace(RT_T_DMA, "VU%d exec %04x -> %d tpc %04x\n", unit, addr, why,
             vu->tpc);
    if (why != VU_STOP_END) {
        vu_fail++;
        rt_unimpl(0x7e000000u ^ (uint32_t)(unit << 20) ^ addr ^ (uint32_t)why,
                  "VU%d program at %04x stopped (%d) at %04x\n", unit, addr,
                  why, vu->tpc);
    }
    rt_cycles += 2000;
}

/* ---- UNPACK ------------------------------------------------------------- */

static uint32_t unpack_bits(uint32_t cmd)
{
    uint32_t vn = (cmd >> 2) & 3, vl = cmd & 3;
    if (vl == 3)
        return 16;                      /* V4-5 */
    return (32u >> vl) * (vn + 1);
}

static uint32_t unpack_count(Vif *v, uint32_t num)
{
    uint32_t wl = (v->cycle >> 8) & 0xff, cl = v->cycle & 0xff;
    uint32_t n = num ? num : 256;
    if (wl > cl && cl) {
        /* filling write: only cl of every wl vectors come from the stream */
        return (n / wl) * cl + (n % wl < cl ? n % wl : cl);
    }
    return n;
}

static uint32_t unpack_words(Vif *v, uint32_t code)
{
    uint32_t cmd = (code >> 24) & 0x7f, num = (code >> 16) & 0xff;
    return (unpack_count(v, num) * unpack_bits(cmd) + 31) / 32;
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

void rt_vif(int unit, const uint8_t *p, uint32_t nbytes, uint32_t ee)
{
    Vif *v = &vif[unit];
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
        case 0x07: v->mark = imm; rt.vif_mark[unit] = imm; break;
        case 0x10: case 0x11: case 0x13: break;             /* FLUSH* */
        case 0x14: case 0x15:                               /* MSCAL(F) */
            vu_run(unit, imm * 8u);
            break;
        case 0x17:                                          /* MSCNT */
            vu_run(unit, vus[unit]->tpc);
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
                v->need = unpack_words(v, code);
                if (!v->need)
                    do_unpack(v);
            } else {
                rt_unimpl(0x7f000000u | (uint32_t)(unit << 8) | cmd,
                          "VIF%d code %08x\n", unit, code);
            }
        }
    }
}

/* ctc2 vi31 (CMSAR1): the EE starts VU1 directly */
void rt_vu1_start(uint32_t addr)
{
    vu_run(1, addr);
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
}

void rt_gsvu_close(void)
{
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
    if (vu_runs)
        rt_log("VU programs run: %u (%u stopped early)\n", vu_runs, vu_fail);
}
