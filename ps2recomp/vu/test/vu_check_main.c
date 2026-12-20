/*
 * ps2recomp/vu/test/vu_check_main.c -- the C side of tools/ygo_vu_check.py.
 *
 *   vu_check cases <in> <out>   run recompiled modules on saved states
 *   vu_check float <in> <out>   evaluate float-model ops
 *
 * VU_NATIVE=1 in the environment runs the native modules (vu_native.c),
 * VU_NATIVE=2 runs both and reports differences (stderr, and a summary).
 *
 * Formats are written/read by tools/ygo_vu_check.py (little endian).
 */
#include <fenv.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "vu_state.h"
#include "vu_float.h"
#include "vu_hle.h"

static FILE *g_out;
static uint32_t g_nkicks;
static uint8_t *g_kbuf;
static size_t g_kcap, g_klen;

static void kput(const void *p, size_t n)
{
    if (g_klen + n > g_kcap) {
        g_kcap = (g_klen + n) * 2;
        g_kbuf = (uint8_t *)realloc(g_kbuf, g_kcap);
    }
    memcpy(g_kbuf + g_klen, p, n);
    g_klen += n;
}

/* the GIF packet at addr, tags until EOP; same walk as vuemu.VU.kick */
void vu_xgkick(VUState *vu, uint16_t addr)
{
    uint32_t a = addr & 0x3ffu, start = (uint32_t)g_klen, nb, ad = addr;
    int t;
    if (vu_xgkick_tap)
        vu_xgkick_tap(vu, addr);
    kput(&ad, 4);
    kput(&nb, 4);
    for (t = 0; t < 64; t++) {
        uint32_t lo = vu->mem.w[a * 4], hi = vu->mem.w[a * 4 + 1];
        uint32_t nloop = lo & 0x7fffu, eop = (lo >> 15) & 1u;
        uint32_t flg = (hi >> 26) & 3u, nreg = hi >> 28, n, k;
        if (nreg == 0)
            nreg = 16;
        if (flg == 0)
            n = nloop * nreg;
        else if (flg == 1)
            n = (nloop * nreg + 1) / 2;
        else
            n = nloop;
        if (n > 1024)
            n = 1024;
        for (k = 0; k <= n; k++)
            kput(vu->mem.b + ((a + k) & 0x3ffu) * 16, 16);
        a = (a + n + 1) & 0x3ffu;
        if (eop)
            break;
    }
    nb = (uint32_t)g_klen - start - 8;
    memcpy(g_kbuf + start + 4, &nb, 4);
    g_nkicks++;
}

static uint32_t rd32(FILE *f)
{
    uint8_t b[4];
    if (fread(b, 1, 4, f) != 4) {
        fprintf(stderr, "vu_check: short read\n");
        exit(2);
    }
    return (uint32_t)b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 |
           (uint32_t)b[3] << 24;
}

static void wr32(FILE *f, uint32_t v)
{
    fwrite(&v, 4, 1, f);
}

static int run_cases(FILE *in, FILE *out)
{
    static VUState vu;
    size_t ss = vu_state_size();
    uint8_t *blob = (uint8_t *)malloc(ss);
    uint32_t n, c;
    if (rd32(in) != 0x31435556u) {      /* "VUC1" */
        fprintf(stderr, "vu_check: bad cases file\n");
        return 2;
    }
    n = rd32(in);
    for (c = 0; c < n; c++) {
        uint32_t unit = rd32(in), pc = rd32(in), nmap = rd32(in), m;
        int why;
        vu_reset(&vu, (int)unit);
        for (m = 0; m < nmap; m++) {
            uint32_t ua = rd32(in), lo = rd32(in), nb = rd32(in);
            vu_map_code(&vu, ua, lo, nb, NULL);
        }
        if (fread(blob, 1, ss, in) != ss) {
            fprintf(stderr, "vu_check: short state\n");
            return 2;
        }
        vu_state_load(&vu, blob);
        g_nkicks = 0;
        g_klen = 0;
        why = vu_exec(&vu, pc);
        wr32(out, (uint32_t)why);
        vu_state_save(&vu, blob);
        fwrite(blob, 1, ss, out);
        wr32(out, g_nkicks);
        fwrite(g_kbuf, 1, g_klen, out);
    }
    (void)g_out;
    free(blob);
    if (vu_native_mode) {
        int k;
        for (k = 0; k < VU_NATIVE_N; k++)
            fprintf(stderr, "native %-26s ran %u declined %u checked %u "
                    "differ %u\n", vu_native_name(k),
                    (unsigned)vu_native_stats.ran[k],
                    (unsigned)vu_native_stats.declined[k],
                    (unsigned)vu_native_stats.checked[k],
                    (unsigned)vu_native_stats.mismatched[k]);
    }
    return 0;
}

static int run_float(FILE *in, FILE *out)
{
    uint32_t n, k;
    if (rd32(in) != 0x31465556u) {      /* "VUF1" */
        fprintf(stderr, "vu_check: bad float file\n");
        return 2;
    }
    n = rd32(in);
    for (k = 0; k < n; k++) {
        uint32_t op = rd32(in), a = rd32(in), b = rd32(in), c = rd32(in);
        uint32_t r = 0, st = 0, v[4];
        unsigned fl = 0;
        switch (op) {
        case 0: r = vu_fadd(a, b, &fl); break;
        case 1: r = vu_fsub(a, b, &fl); break;
        case 2: r = vu_fmul(a, b, &fl); break;
        case 3: r = vu_fmadd(c, a, b, &fl); break;
        case 4: r = vu_div(a, b, &st); fl = st; break;
        case 5: r = vu_sqrt(b, &st); fl = st; break;
        case 6: r = vu_rsqrt(a, b, &st); fl = st; break;
        case 7: r = vu_ftoi(a, (int)b); break;
        case 8: r = vu_itof(a, (int)b); break;
        case 9: r = vu_fmax(a, b); break;
        case 10: r = vu_fmin(a, b); break;
        case 11: r = vu_clipbits(a, b, c, a ^ b); break;
        default:
            v[0] = a; v[1] = b; v[2] = c; v[3] = a ^ c;
            r = vu_efu((int)(op - 12), v, (int)(b & 3u));
            break;
        }
        wr32(out, r);
        wr32(out, fl);
    }
    return 0;
}

int main(int argc, char **argv)
{
    FILE *in, *out;
    int r;
    if (argc != 4) {
        fprintf(stderr, "usage: vu_check cases|float <in> <out>\n");
        return 2;
    }
    in = fopen(argv[2], "rb");
    out = fopen(argv[3], "wb");
    if (!in || !out) {
        perror("vu_check");
        return 2;
    }
    /* the FPU mode of the runners (the EE FPU chops): the fast mode's
     * float32 arithmetic relies on it, the exact model does not care */
    fesetround(FE_TOWARDZERO);
    /* the native modules (vu_native.c) only with VU_NATIVE=1 (or 2: run
     * both and compare, differences to stderr): the reference is the
     * recompiled code */
    vu_native_mode = getenv("VU_NATIVE") ? atoi(getenv("VU_NATIVE")) : 0;
    /* VU_HLE=2: the chains vu_hle.c takes over against the microcode's
     * packets (differences to stderr, the counts at the end); 3: taken */
    vu_hle_mode = getenv("VU_HLE") ? atoi(getenv("VU_HLE")) : 0;
    if (vu_hle_mode == 3) {     /* on, as the 3DS has it: for timing */
        vu_hle_mode = 1;
        vu_hle_clipcheck = vu_hle_flat = vu_hle_exact = 0;
    }
    r = strcmp(argv[1], "float") == 0 ? run_float(in, out)
                                      : run_cases(in, out);
    if (vu_hle_mode) {
        printf("vu_hle: %u taken, %u checked, %u differ, %u declined (%u to be clipped)\n",
               (unsigned)vu_hle_stats.runs, (unsigned)vu_hle_stats.checked, (unsigned)vu_hle_stats.mismatched,
               (unsigned)vu_hle_stats.declined, (unsigned)vu_hle_stats.clipped);
    }
    fclose(in);
    fclose(out);
    return r;
}
