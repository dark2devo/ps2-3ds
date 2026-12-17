/*
 * ee_ctx.h -- the one interface between ps2recomp's generated C and the
 * runtime that hosts it.
 *
 * The generated code (one `void f_XXXXXXXX(EECtx *)` per guest function)
 * reads and writes guest state only through EECtx and the inline helpers in
 * ee_ops.h, and reaches the outside world only through the hooks declared
 * below. A runtime (the PS2 HLE on the 3DS, or the reference runtime the
 * tests use, ps2recomp/runtime/ee_runtime_ref.c) implements those hooks.
 *
 * Portable C99; builds with host gcc and with devkitARM (32-bit ARM, little
 * endian). The guest is little endian too, so guest memory is used as is.
 */
#ifndef EE_CTX_H
#define EE_CTX_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define EE_RAM_SIZE     0x02000000u   /* 32 MB main RAM, kuseg 0x00000000 */
#define EE_RAM_PAD      0x00010000u   /* the host allocation's margin on each side */
#define EE_SPR_BASE     0x70000000u   /* scratchpad */
#define EE_SPR_SIZE     0x00004000u   /* 16 KB */
#define EE_VU0_MEM_SIZE 0x00001000u   /* VU0 data memory, 4 KB */

/* A 128-bit GPR (or HI/LO). Non-MMI instructions write d[0] only and leave
 * the upper 64 bits alone, as the R5900 does. */
typedef union ee_u128 {
    uint64_t d[2];
    int64_t  sd[2];
    uint32_t w[4];
    int32_t  sw[4];
    uint16_t h[8];
    int16_t  sh[8];
    uint8_t  b[16];
    int8_t   sb[16];
} ee_u128;

typedef union ee_f32 {
    float    f;
    uint32_t u;
    int32_t  s;
} ee_f32;

typedef union ee_vf {
    float    f[4];     /* x y z w */
    uint32_t u[4];
    int32_t  s[4];
} ee_vf;

/* VU0 control registers, as cfc2/ctc2 number them (vi16..vi31) */
enum {
    EE_VI_STATUS = 16, EE_VI_MAC = 17, EE_VI_CLIP = 18, EE_VI_R = 20,
    EE_VI_I = 21, EE_VI_Q = 22, EE_VI_TPC = 26, EE_VI_CMSAR0 = 27,
    EE_VI_FBRST = 28, EE_VI_VPU_STAT = 29, EE_VI_CMSAR1 = 31
};

/* ee_cop0_op() operations */
enum {
    EE_C0_ERET = 0, EE_C0_EI = 1, EE_C0_DI = 2, EE_C0_TLBR = 3,
    EE_C0_TLBWI = 4, EE_C0_TLBWR = 5, EE_C0_TLBP = 6
};

typedef struct EECtx {
    ee_u128  r[32];      /* GPRs; r[0] must stay all zero */
    ee_u128  hi, lo;     /* hi.d[1] / lo.d[1] are HI1 / LO1 */
    uint32_t sa;         /* the SA register, in bytes (0..15) */
    uint32_t pc;         /* set before every hook call and indirect jump */

    ee_f32   f[32];      /* COP1 */
    ee_f32   facc;       /* COP1 ACC (adda.s/madd.s...) */
    uint32_t fcr31;      /* bit 23 is the condition bit; FCR0 reads 0x2E30 */

    ee_vf    vf[32];     /* VU0 vf00..vf31; vf00 reads as (0,0,0,1) */
    ee_vf    vacc;       /* VU0 ACC */
    ee_f32   vi[32];     /* vi00..vi15 (16-bit), then the control regs */

    uint32_t cop0[32];   /* for the runtime's use; generated code calls hooks */

    uint8_t *ram;        /* EE_RAM_SIZE bytes */
    uint8_t *spr;        /* EE_SPR_SIZE bytes */
    uint8_t *vu0mem;     /* EE_VU0_MEM_SIZE bytes */
    void    *user;       /* runtime private */
} EECtx;

typedef void (*ee_func_t)(EECtx *ctx);

/* ---- implemented by the runtime ------------------------------------- */

/* Accesses outside main RAM (0x00000000-0x01FFFFFF): the KSEG0/KSEG1 and
 * 0x20000000/0x30000000 uncached mirrors of RAM, the scratchpad at
 * 0x70000000, the hardware registers at 0x10000000-0x1000FFFF and
 * 0x12000000-0x1200FFFF, VU memory at 0x11000000. size is 1, 2, 4 or 8;
 * 128-bit accesses (lq/sq/lqc2/sqc2, already 16-aligned) use the _128 pair. */
uint64_t ee_mem_read_slow(EECtx *ctx, uint32_t addr, int size);
void     ee_mem_write_slow(EECtx *ctx, uint32_t addr, uint64_t v, int size);
void     ee_mem_read128_slow(EECtx *ctx, uint32_t addr, ee_u128 *out);
void     ee_mem_write128_slow(EECtx *ctx, uint32_t addr, const ee_u128 *v);

/* syscall: the PS2 kernel takes the call number from v1 (ctx->r[3]); code
 * is the instruction's 20-bit code field. */
void     ee_syscall(EECtx *ctx, uint32_t pc, uint32_t code);
/* break, and the trap instructions (teq, tne, tge... with their condition
 * true); kind 0 = break, 1 = trap */
void     ee_break(EECtx *ctx, uint32_t pc, uint32_t code, int kind);

uint32_t ee_cop0_read(EECtx *ctx, int reg, int sel);        /* mfc0 */
void     ee_cop0_write(EECtx *ctx, int reg, int sel, uint32_t v); /* mtc0 */
void     ee_cop0_op(EECtx *ctx, uint32_t pc, int op);       /* EE_C0_* */
int      ee_cop0_cond(EECtx *ctx);   /* bc0f/bc0t: CPCOND0 (DMA done) */
int      ee_cop2_cond(EECtx *ctx);   /* bc2f/bc2t: CPCOND2 (VU0 busy) */

/* vcallms / vcallmsr: run the VU0 micro program at byte address addr of
 * VU0 micro memory (vcallms imm15 * 8; vcallmsr CMSAR0 * 8). */
void     ee_vu0_callms(EECtx *ctx, uint32_t addr);
/* cfc2 of vi29 (VPU-STAT), ctc2 to vi28 (FBRST) and vi31 (CMSAR1: starts
 * VU1). Other control registers are plain storage in ctx->vi. */
uint32_t ee_vu_ctrl_read(EECtx *ctx, int reg);
void     ee_vu_ctrl_write(EECtx *ctx, int reg, uint32_t v);

void     ee_cache_op(EECtx *ctx, uint32_t op, uint32_t addr);   /* cache */

/* jr/jalr/branch to an address with no recompiled function. */
void     ee_unresolved_call(EECtx *ctx, uint32_t addr);
/* an encoding the recompiler could not translate (traced into data?) */
void     ee_bad_insn(EECtx *ctx, uint32_t pc, uint32_t word);

/* ---- generated by ps2recomp (recomp_dispatch.c) --------------------- */

/* Call the function at guest address addr (jalr, jr to a non-ra register,
 * unresolved tail calls); ee_unresolved_call() if there is none. */
void      ee_call_indirect(EECtx *ctx, uint32_t addr);
/* the same where 64-bit values may go through (ps2recomp/signext.py) */
void      ee_call_wide(EECtx *ctx, uint32_t addr);
void      ee_call_wret(EECtx *ctx, uint32_t addr);
/* The recompiled function starting at addr, or NULL. */
ee_func_t ee_lookup_func(uint32_t addr);
extern const uint32_t ee_func_count;
extern const uint32_t ee_func_addrs[];

#ifdef __cplusplus
}
#endif

#endif /* EE_CTX_H */
