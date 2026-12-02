/* gs_bench.c -- fill-rate figures for full-screen 640x448 primitives. */
#define _POSIX_C_SOURCE 199309L
#include <stdio.h>
#include <time.h>

#include "../gs.h"

static double now(void)
{
    /* process CPU time: steadier than wall time on a busy machine */
    struct timespec t;
    clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &t);
    return (double)t.tv_sec + (double)t.tv_nsec * 1e-9;
}

#define FULL ((uint64_t)(640 * 16) | (uint64_t)(448 * 16) << 16)

static void sprite_uv(uint64_t prim)
{
    gs_write_reg(GS_PRIM, prim);
    gs_write_reg(GS_UV, 0);
    gs_write_reg(GS_XYZ2, 0);
    gs_write_reg(GS_UV, FULL);
    gs_write_reg(GS_XYZ2, FULL);
}

int main(void)
{
    static uint8_t buf[GS_OUT_W * GS_OUT_H * 4];
    double t;
    int i, n = 40, w, h;
    gs_init();
    gs_write_reg(GS_FRAME_1, 10ull << 16);
    gs_write_reg(GS_ZBUF_1, 140 | 1ull << 24);
    gs_write_reg(GS_SCISSOR_1, 639ull << 16 | 447ull << 48);
    gs_write_reg(GS_TEST_1, 1ull << 16 | 1ull << 17);
    gs_write_reg(GS_PRMODECONT, 1);
    gs_write_reg(GS_TEX0_1, 0x2300 | 10ull << 14 | (uint64_t)GS_PSMT8 << 20 | 10ull << 26 | 9ull << 30 |
                 1ull << 35 | 0x3000ull << 37 | 2ull << 51 | 1ull << 61);

    t = now();
    for (i = 0; i < n; i++) sprite_uv(GS_SPRITE | 1 << 4 | 1 << 8);
    printf("T8 sprite, nearest:            %6.2f ms\n", (now() - t) * 1000 / n);
    gs_write_reg(GS_TEX1_1, 1 << 5 | 1 << 6);
    gs_write_reg(GS_ALPHA_1, 1 << 2 | 1 << 6);
    t = now();
    for (i = 0; i < n; i++) sprite_uv(GS_SPRITE | 1 << 4 | 1 << 6 | 1 << 8);
    printf("T8 sprite, bilinear + blend:   %6.2f ms\n", (now() - t) * 1000 / n);
    t = now();
    for (i = 0; i < n; i++) {
        gs_write_reg(GS_PRIM, GS_SPRITE);
        gs_write_reg(GS_RGBAQ, 0x80102030);
        gs_write_reg(GS_XYZ2, 0);
        gs_write_reg(GS_XYZ2, FULL);
    }
    printf("flat sprite:                   %6.2f ms\n", (now() - t) * 1000 / n);
    gs_write_reg(GS_TEST_1, 1ull << 16 | 2ull << 17);
    t = now();
    for (i = 0; i < n; i++) {
        /* two Gouraud, Z-tested triangles covering the screen */
        gs_write_reg(GS_PRIM, GS_TRISTRIP | 1 << 3);
        gs_write_reg(GS_RGBAQ, 0x800000ff); gs_write_reg(GS_XYZ2, 0 | 100ull << 32);
        gs_write_reg(GS_RGBAQ, 0x8000ff00); gs_write_reg(GS_XYZ2, 640 * 16 | 200ull << 32);
        gs_write_reg(GS_RGBAQ, 0x80ff0000); gs_write_reg(GS_XYZ2, (uint64_t)(448 * 16) << 16 | 300ull << 32);
        gs_write_reg(GS_RGBAQ, 0x80ffffff); gs_write_reg(GS_XYZ2, FULL | 400ull << 32);
    }
    printf("Gouraud + Z tristrip:          %6.2f ms\n", (now() - t) * 1000 / n);
    gs_write_reg(GS_TEST_1, 1ull << 16 | 1ull << 17);
    t = now();
    for (i = 0; i < n; i++) {
        gs_write_reg(GS_PRIM, GS_TRISTRIP | 1 << 3 | 1 << 4 | 1 << 8);
        gs_write_reg(GS_RGBAQ, 0x80808080);
        gs_write_reg(GS_UV, 0); gs_write_reg(GS_XYZ2, 0);
        gs_write_reg(GS_UV, 640 * 16); gs_write_reg(GS_XYZ2, 640 * 16);
        gs_write_reg(GS_UV, (uint64_t)(448 * 16) << 16); gs_write_reg(GS_XYZ2, (uint64_t)(448 * 16) << 16);
        gs_write_reg(GS_UV, FULL); gs_write_reg(GS_XYZ2, FULL);
    }
    printf("textured tristrip, bilinear:   %6.2f ms\n", (now() - t) * 1000 / n);
    gs_write_priv(GS_PMODE, 1 | 1 << 5 | 0xff << 8);
    gs_write_priv(GS_SMODE2, 1);
    gs_write_priv(GS_DISPFB1, 10 << 9);
    gs_write_priv(GS_DISPLAY1, 652 | 50 << 12 | 3 << 23 | 2559ull << 32 | 447ull << 44);
    t = now();
    for (i = 0; i < n; i++) gs_readback_display(buf, &w, &h);
    printf("readback 640x448:              %6.2f ms\n", (now() - t) * 1000 / n);
    {
        static uint8_t img[640 * 448];
        gs_u128 q[2];
        t = now();
        for (i = 0; i < 10; i++) {
            gs_write_reg(GS_BITBLTBUF, 0x2300ull << 32 | 10ull << 48 | (uint64_t)GS_PSMT8 << 56);
            gs_write_reg(GS_TRXPOS, 0);
            gs_write_reg(GS_TRXREG, 640 | 448ull << 32);
            gs_write_reg(GS_TRXDIR, 0);
            q[0].lo = (sizeof img / 16) | 1ull << 15 | 2ull << 58;
            q[0].hi = 0;
            gs_gif_transfer(3, q, 1);
            gs_gif_transfer(3, (const gs_u128 *)img, sizeof img / 16);
        }
        printf("upload 640x448 PSMT8:          %6.2f ms\n", (now() - t) * 1000 / 10);
    }
    {
        static uint8_t img[640 * 448 / 2];
        gs_u128 q[2];
        t = now();
        for (i = 0; i < 10; i++) {
            gs_write_reg(GS_BITBLTBUF, 0x2300ull << 32 | 10ull << 48 | (uint64_t)GS_PSMT4 << 56);
            gs_write_reg(GS_TRXPOS, 0);
            gs_write_reg(GS_TRXREG, 640 | 448ull << 32);
            gs_write_reg(GS_TRXDIR, 0);
            q[0].lo = (sizeof img / 16) | 1ull << 15 | 2ull << 58;
            q[0].hi = 0;
            gs_gif_transfer(3, q, 1);
            gs_gif_transfer(3, (const gs_u128 *)img, sizeof img / 16);
        }
        printf("upload 640x448 PSMT4:          %6.2f ms\n", (now() - t) * 1000 / 10);
    }
    return 0;
}
