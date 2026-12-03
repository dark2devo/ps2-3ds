/*
 * ps2recomp/vu/vu_state.h -- the VU state and the VU runtime's API.
 *
 * This header is the contract between the VU microcode recompiler
 * (ps2recomp/vu/) and its users: the EE runtime (VIF1/VIF0 MPG uploads,
 * MSCAL/MSCNT, VU0 macro mode through COP2) and the GS back end (XGKICK).
 * Portable C99; builds with host gcc and arm-none-eabi-gcc. Assumes a
 * little-endian host (x86, ARM11), as the data memory is addressed as
 * 32-bit words in the PS2's byte order.
 *
 * Semantics: docs/ygo/vu-microcode.md. The reference implementation is
 * tools/vuemu.py; tools/ygo_vu_check.py checks this runtime + the
 * generated modules against it bit for bit.
 *
 * Usage, VU1:
 *
 *     VUState *vu1 = ...;  vu_reset(vu1, 1);
 *     vu_map_code(vu1, 0x0010, 16, 128);     // MPG of EXECUTE_PATH from the
 *                                            // library (library offset 16)
 *     vu1->top = ...; vu1->itop = ...;       // from VIF1
 *     int why = vu_exec(vu1, 0x0010);        // MSCAL 0x10/8 -> runs to the E-bit
 *     ...                                    // vu1->tpc is where MSCNT resumes
 *
 * The GS back end defines vu_xgkick(); it is called synchronously at each
 * XGKICK with the qword address of the GIF packet in vu->mem.
 */
#ifndef PS2RECOMP_VU_STATE_H
#define PS2RECOMP_VU_STATE_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define VU_DATA_SIZE   0x4000u   /* VU1 data memory; VU0 uses the first 4 KB */
#define VU_MICRO_SIZE  0x4000u   /* VU1 micro memory; VU0 uses the first 4 KB */
#define VU_NPAIRS      (VU_MICRO_SIZE / 8u)
#define VU_MAX_BLOCKS  256u      /* >= vu_nblocks (143)                     */

/* One VF register / ACC: lane 0 = x .. 3 = w, raw PS2 float bits. */
typedef union VUVec {
    uint32_t u[4];
    int32_t  s[4];
    float    f[4];   /* host view only; the VU float model works on u[] */
} VUVec;

typedef struct VUState {
    VUVec    vf[32];          /* vf[0] reads (0,0,0,1.0); writes ignored    */
    uint16_t vi[16];          /* vi[0] reads 0; writes ignored              */
    VUVec    acc;
    uint32_t i, q, p;         /* I, Q (committed), P (committed), raw bits  */
    uint32_t mac;             /* MAC flag, 16 bits: O U S Z nibbles, x high */
    uint32_t status;          /* status flag, 12 bits: Z S U O I D + sticky */
    uint32_t clip;            /* clip flag, 24 bits (4 x 6)                 */
    uint32_t top, itop;       /* VIF TOP/ITOP as XTOP/XITOP read them       */
    uint32_t tpc;             /* byte address where execution stopped       */
    uint32_t cycle;           /* the model's cycle counter                  */
    /* results in flight (see "Execution model" in the doc) */
    uint32_t q_next, q_ready, q_busy, q_flags;   /* q_flags: status I/D bits */
    uint32_t p_next, p_ready, p_busy;
    uint32_t fl_n, fl_ready[4], fl_mac[4];       /* MAC/status, oldest first */
    uint32_t cl_n, cl_ready[4], cl_bits[4];      /* clip results            */
    int32_t  budget;          /* decremented per dispatch and per taken
                                 backward branch; < 0 stops (VU_STOP_BUDGET) */
    uint32_t data_mask;       /* 0x3fff for VU1, 0x0fff for VU0             */
    uint32_t micro_mask;      /* 0x3fff for VU1, 0x0fff for VU0             */
    union {
        uint8_t  b[VU_DATA_SIZE];
        uint32_t w[VU_DATA_SIZE / 4];
    } mem;                    /* data memory                                */
    uint8_t  micro[VU_MICRO_SIZE];   /* micro memory (the uploaded bytes)   */
    uint16_t umap[VU_NPAIRS]; /* per micro pair: library pair index + 1, or
                                 0 if not uploaded from the library        */
    void    *user;            /* for the embedder (GS back end, VIF)       */
    /* vu_exec's check that a block is uploaded whole, cached: umap_gen
     * changes at every vu_map_code/vu_unmap_code; blk_gen/blk_base say
     * at which generation block k was found whole at base. */
    uint32_t umap_gen;
    uint32_t blk_gen[VU_MAX_BLOCKS];
    uint32_t blk_base[VU_MAX_BLOCKS];
} VUState;

/* Why vu_exec returned. tpc is the address concerned in every case. */
enum {
    VU_STOP_END    = 0,  /* E-bit: tpc = continue address (MSCNT)          */
    VU_STOP_BUDGET = 1,  /* budget ran out at a branch/dispatch            */
    VU_STOP_NOCODE = 2,  /* jumped to a pair not uploaded from the library */
    VU_STOP_BADPC  = 3,  /* library code, but not a known entry point      */
    VU_STOP_SPLIT  = 4,  /* the block around tpc is not uploaded in one piece */
    VU_RET_JUMP    = 5   /* internal: a module left through jr/fall-through */
};

/* Reset registers and memory; unit 0 = VU0 (4 KB), 1 = VU1 (16 KB). */
void vu_reset(VUState *vu, int unit);

/* Record an MPG upload of library bytes [lib_off, lib_off + nbytes) at
 * micro address micro_addr (bytes; both multiples of 8). The VIF layer
 * calls this when the MPG source lies in the library (EE address
 * 0x003d8780 + lib_off); it copies the bytes into vu->micro too when
 * `lib` (the 81728-byte library image) is not NULL. Other MPG data must
 * be written to vu->micro with vu_unmap_code(). */
void vu_map_code(VUState *vu, uint32_t micro_addr, uint32_t lib_off,
                 uint32_t nbytes, const uint8_t *lib);
void vu_unmap_code(VUState *vu, uint32_t micro_addr, uint32_t nbytes);

/* Run from micro address pc until the E-bit (or a stop). */
int vu_exec(VUState *vu, uint32_t pc);

/* Commit every Q/P/flag result in flight (what the hardware has done by
 * the time the EE looks after the program ended). vu_exec does it at the
 * E-bit. */
void vu_drain(VUState *vu);

/* Called at XGKICK with the packet's qword address (vi value, masked by
 * the GS side). Defined by the GS back end (or the test harness). */
void vu_xgkick(VUState *vu, uint16_t addr);

/* Serialise the architectural + in-flight state (not the micro memory or
 * umap) in the layout tools/vuemu.py's VU.save()/load() use. */
size_t vu_state_size(void);
void   vu_state_save(const VUState *vu, uint8_t *out);
void   vu_state_load(VUState *vu, const uint8_t *in);

/* Built with -DVU_PROFILE: per library entry pair (where vu_exec entered
 * a block), the dispatches, the model's cycles and the host time between
 * entering the block and leaving it (vu_xgkick included). Counting runs
 * while `clock` (ns) is set. */
#ifdef VU_PROFILE
#define VU_PROF_PAIRS 0x2800u
typedef struct VUProf {
    uint64_t (*clock)(void);
    const uint64_t *excl;    /* optional: time to leave out (GS in XGKICK) */
    uint32_t calls[VU_PROF_PAIRS];
    uint64_t pairs[VU_PROF_PAIRS], ns[VU_PROF_PAIRS];
} VUProf;
extern VUProf vu_prof;
#endif

/* The generated module table (build-ygo/vu/vu_modules.c). */
typedef int (*VUBlockFn)(VUState *vu, uint32_t entry, uint32_t base);
typedef struct VUBlock {
    uint32_t  lo, hi;        /* library byte offsets */
    VUBlockFn fn;
    const char *name;        /* first module name in the block */
} VUBlock;
typedef struct VUModule {
    const char *name;
    uint32_t    entry, end;  /* library byte offsets */
} VUModule;
extern const VUBlock  vu_blocks[];
extern const uint32_t vu_nblocks;
extern const VUModule vu_modules[];
extern const uint32_t vu_nmodules;
extern const uint16_t vu_pair_block[];   /* library pair -> block, 0xffff none */
extern const uint32_t vu_lib_npairs;

/* Native modules (vu_native.c): hand-written C for the hottest VU1
 * modules, run by vu_exec instead of the generated block when one of them
 * is entered at its start. vu_native_mode: 0 off, 1 on (default), 2 check
 * (run both, compare the final state and the XGKICKed packets, keep the
 * recompiled result; differences go to stderr and the stats). */
#define VU_NATIVE_N        3
#define VU_NATIVE_DECLINE  (-1)  /* the case is outside the native code */
typedef int (*VUNativeFn)(VUState *vu);
typedef struct VUNativeStats {
    uint32_t ran[VU_NATIVE_N], declined[VU_NATIVE_N];
    uint32_t checked[VU_NATIVE_N], mismatched[VU_NATIVE_N];
    uint32_t exact_vtx[VU_NATIVE_N];   /* vertices outside the float bounds,
                                          done with the fast mode's helpers
                                          (the last of each run included) */
} VUNativeStats;
extern int vu_native_mode;
extern VUNativeStats vu_native_stats;
extern uint8_t vu_native_blk[VU_MAX_BLOCKS];   /* block -> native + 1, 0 */
void vu_native_init(void);                     /* vu_reset calls it */
const char *vu_native_name(int k);
int vu_native_run(VUState *vu, int k, VUBlockFn ref, uint32_t base);
/* check mode: called at each XGKICK of the recompiled run (the GS back
 * end's vu_xgkick calls it when set) */
extern void (*vu_xgkick_tap)(VUState *vu, uint16_t addr);

#ifdef __cplusplus
}
#endif
#endif /* PS2RECOMP_VU_STATE_H */
