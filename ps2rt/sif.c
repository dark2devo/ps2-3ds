/*
 * sif.c -- SIF RPC at the library level, the IOP RAM model and the simple
 * IOP servers.
 *
 * libkernl's sceSifInitRpc/InitCmd/BindRpc/CallRpc/CheckStatRpc and
 * sceSifRebootIop/SyncIop are replaced (ps2recomp --hle) by native
 * functions; a call is answered at once by a native server, the reply is
 * copied into the receive buffer, and the end function (if any) runs like
 * the SIF interrupt would have run it: in interrupt context, at the next
 * poll point after a short virtual delay.
 *
 * SifRpcClientData: hdr {pkt_addr 0, rpc_id 4, sema_id 8, mode 12},
 * command 16, buff 20, cbuff 24, end_function 28, end_param 32, server 36.
 * A bound client gets pkt_addr 0 and a non-zero server pointer, which the
 * libraries poll; sceSifCheckStatRpc reports a client busy while its end
 * function is pending.
 */
#include <stdio.h>
#include <string.h>
#include "rt.h"
#include "hle.h"

#define RPC_END_DELAY 2000u
#define MAX_CLIENTS   64
#define IOP_HEAP_BASE 0x00080000u

static struct { uint32_t cd, sid; } clients[MAX_CLIENTS];
static int nclients;
static int next_modid = 16;

/* IOP heap: first fit from the low end, like sysmem's AllocSysMemory(0)
 * (sceSifAllocIopHeap / sceSifFreeIopHeap). The BGM streamer frees and
 * re-allocates its four 64 KB blocks on every track change, so frees
 * must be honoured. Blocks are kept sorted by address. */
#define MAX_IOP_BLOCKS 512
static struct { uint32_t addr, size; } iop_blocks[MAX_IOP_BLOCKS];
static int niop_blocks;

uint32_t rt_iop_alloc(uint32_t size)
{
    uint32_t a = IOP_HEAP_BASE;
    int i;
    size = (size + 255u) & ~255u;
    if (!size)
        size = 256;
    for (i = 0; i < niop_blocks; i++) {
        if (a + size <= iop_blocks[i].addr)
            break;
        a = iop_blocks[i].addr + iop_blocks[i].size;
    }
    if (a + size > RT_IOP_RAM_SIZE || niop_blocks == MAX_IOP_BLOCKS) {
        rt_log("IOP heap: out of memory (%u bytes)\n", size);
        return 0;
    }
    memmove(&iop_blocks[i + 1], &iop_blocks[i],
            (size_t)(niop_blocks - i) * sizeof iop_blocks[0]);
    iop_blocks[i].addr = a;
    iop_blocks[i].size = size;
    niop_blocks++;
    return a;
}

void rt_iop_free(uint32_t addr)
{
    for (int i = 0; i < niop_blocks; i++)
        if (iop_blocks[i].addr == addr) {
            memmove(&iop_blocks[i], &iop_blocks[i + 1],
                    (size_t)(niop_blocks - i - 1) * sizeof iop_blocks[0]);
            niop_blocks--;
            return;
        }
}

void rt_sif_dma(uint32_t list, int count)
{
    for (int i = 0; i < count; i++) {
        uint32_t src = rt_rd32(list + (uint32_t)i * 16);
        uint32_t dst = rt_rd32(list + (uint32_t)i * 16 + 4) & 0x1fffffu;
        uint32_t size = rt_rd32(list + (uint32_t)i * 16 + 8);
        rt_trace(RT_T_RPC, "SIF DMA %08x -> IOP %06x (%u bytes)\n", src, dst,
                 size);
        if (dst + size > RT_IOP_RAM_SIZE)
            size = RT_IOP_RAM_SIZE - dst;
        rt_rdmem(rt.iop_ram + dst, src, size);
    }
}

static uint32_t client_sid(uint32_t cd)
{
    for (int i = 0; i < nclients; i++)
        if (clients[i].cd == cd)
            return clients[i].sid;
    return 0;
}

/* ---- overrides ---------------------------------------------------------- */

void hle_002854a8(EECtx *ctx)   /* sceSifInitRpc(mode) */
{
    rt_trace(RT_T_RPC, "sceSifInitRpc\n");
    rt_ret(ctx, 0);
}

void hle_00284dd8(EECtx *ctx)   /* sceSifInitCmd */
{
    rt_ret(ctx, 0);
}

void hle_00285be8(EECtx *ctx)   /* sceSifBindRpc(cd, sid, mode) */
{
    uint32_t cd = RT_ARG(ctx, 0), sid = RT_ARG(ctx, 1);
    int i;
    for (i = 0; i < nclients; i++)
        if (clients[i].cd == cd)
            break;
    if (i == nclients) {
        if (nclients == MAX_CLIENTS)
            rt_fatal("too many SIF RPC clients\n");
        nclients++;
    }
    clients[i].cd = cd;
    clients[i].sid = sid;
    rt_wr32(cd + 0, 0);
    rt_wr32(cd + 4, 0);
    rt_wr32(cd + 16, 0);
    rt_wr32(cd + 36, 0x0001f000u + (uint32_t)i * 0x40u);   /* "server" */
    rt_trace(RT_T_RPC, "sceSifBindRpc(%08x, %08x) from %08x\n", cd, sid,
             ctx->r[31].w[0]);
    rt_ret(ctx, 0);
}

void hle_00285db8(EECtx *ctx)
    /* sceSifCallRpc(cd, fno, mode, send, ssize, recv, rsize, end, param) */
{
    uint32_t cd = RT_ARG(ctx, 0), fno = RT_ARG(ctx, 1), mode = RT_ARG(ctx, 2);
    uint32_t send = RT_ARG(ctx, 3), ssize = RT_ARG(ctx, 4);
    uint32_t recv = RT_ARG(ctx, 5), rsize = RT_ARG(ctx, 6);
    uint32_t endf = RT_ARG(ctx, 7);
    uint32_t endp = rt_rd32(ctx->r[29].w[0]);
    uint32_t sid = client_sid(cd);
    static uint8_t sbuf[0x10000], rbuf[0x10000];

    if (ssize > sizeof sbuf) ssize = sizeof sbuf;
    if (rsize > sizeof rbuf) rsize = sizeof rbuf;
    memset(sbuf, 0, ssize);
    if (send && ssize)
        rt_rdmem(sbuf, send, ssize);
    /* the receive buffer starts as the game left it: some servers only
     * fill part of it */
    memset(rbuf, 0, rsize);
    if (RT_TRACING(RT_T_RPC)) {
        uint32_t w[4] = {0};
        memcpy(w, sbuf, ssize < 16 ? ssize : 16);
        rt_trace(RT_T_RPC, "RPC %08x fno %x mode %u send %08x/%x recv %08x/%x "
                 "end %08x [%08x %08x %08x %08x] from %08x\n", sid, fno, mode,
                 send, ssize, recv, rsize, endf, w[0], w[1], w[2], w[3],
                 ctx->r[31].w[0]);
    }
    if (!sid)
        rt_unimpl(0x5f000000u ^ cd, "sceSifCallRpc on unbound client %08x "
                  "from %08x\n", cd, ctx->r[31].w[0]);
    int r = rt_rpc_call(sid, fno, sbuf, ssize, rbuf, rsize, send, recv);
    uint32_t io = rt_cd_taken();
    if (io && !endf)
        rt_cd_finish();
    if (recv && rsize)
        rt_wrmem(recv, rbuf, rsize);
    if (endf) {
        if (rt.ncbs == 64)
            rt_fatal("too many pending RPC end functions\n");
        RtCallback *cb = &rt.cbs[rt.ncbs++];
        cb->when = rt_cycles + (io > RPC_END_DELAY ? io : RPC_END_DELAY);
        cb->io = io != 0;
        cb->func = endf;
        cb->arg = endp;
        cb->gp = ctx->r[28].w[0];
        rt_soft_changed();
        cb->cd = cd;
        rt_update_next_event();
    }
    rt_ret(ctx, r);
}

void hle_00285fa8(EECtx *ctx)   /* sceSifCheckStatRpc(cd) */
{
    /* busy until the call's end function has run, as libkernl clears
     * pkt_addr only after it (libmc's sceMcSync relies on that: the end
     * function delivers GetInfo's and Read's results) */
    uint32_t cd = RT_ARG(ctx, 0);
    for (int i = 0; i < rt.ncbs; i++)
        if (rt.cbs[i].cd == cd) {
            rt_ret(ctx, 1);
            return;
        }
    rt_ret(ctx, 0);
}

void hle_0028b008(EECtx *ctx)   /* sceSifRebootIop(image) */
{
    char name[128];
    rt_rdstr(name, sizeof name, RT_ARG(ctx, 0));
    rt_log("IOP reboot with %s (ignored)\n", name);
    rt_ret(ctx, 1);
}

void hle_0028afd0(EECtx *ctx)   /* sceSifSyncIop */
{
    rt_ret(ctx, 1);
}

/* ---- the game's frame step: the bring-up milestone counter -------------- */

void hle_002b6c80(EECtx *ctx)
{
    rt.frame_steps++;
    if (rt.frame_steps == 1 || RT_TRACING(RT_T_CALL))
        rt_log("frame step %u (vsync %u, flips %u, cycle %llu)\n",
               rt.frame_steps, rt.vsync_count, rt.flips,
               (unsigned long long)rt_cycles);
    if (rt.max_frames && rt.frame_steps > rt.max_frames) {
        rt_log("reached %u frames\n", rt.max_frames);
        rt.quit = 1;
        rt_reschedule();
    }
    /* step_fields: the main thread sleeps, so the game's others run; before
     * the game reads its clock, which then has the wait in it */
    if (rt.step_fields && !rt.in_irq) {
        uint32_t held = 0;
        while (!rt.quit && rt.vsync_count - rt.step_vsync < rt.step_fields) {
            rt_block(TW_FIELD, 0);
            held = 1;
        }
        rt.steps_held += held;
    }
    rt.step_vsync = rt.vsync_count;
    orig_002b6c80(ctx);
}

/* ---- servers -------------------------------------------------------------- */

static void put32(uint8_t *b, uint32_t rsize, uint32_t off, uint32_t v)
{
    if (off + 4 <= rsize)
        memcpy(b + off, &v, 4);
}

static uint32_t get32(const uint8_t *b, uint32_t off)
{
    uint32_t v;
    memcpy(&v, b + off, 4);
    return v;
}

int rt_rpc_call(uint32_t sid, uint32_t fno, uint8_t *send, uint32_t ssize,
                uint8_t *recv, uint32_t rsize, uint32_t send_addr,
                uint32_t recv_addr)
{
    (void)send_addr; (void)recv_addr;
    switch (sid) {
    case 0x80000001:    /* FILEIO: the calls themselves are overridden */
        if (fno != 0xff)
            rt_unimpl(0x80000001u ^ (fno << 8), "FILEIO fno %x\n", fno);
        return 0;
    case 0x80000003:    /* IOP heap */
        if (fno == 1) {
            uint32_t a = rt_iop_alloc(get32(send, 0));
            rt_trace(RT_T_RPC, "  IOP alloc %u -> %06x\n", get32(send, 0), a);
            put32(recv, rsize, 0, a);
        } else if (fno == 2) {
            rt_trace(RT_T_RPC, "  IOP free %06x\n", get32(send, 0));
            rt_iop_free(get32(send, 0));
            put32(recv, rsize, 0, 0);
        } else if (fno != 0xff) {
            rt_unimpl(0x80000003u ^ (fno << 8), "IOP heap fno %x\n", fno);
        }
        return 0;
    case 0x80000006:    /* LOADFILE */
        if (fno == 0 || fno == 6) {
            char name[260], host[512];
            memcpy(name, send + 8, 252);
            name[252] = 0;
            if (!strncmp(name, "cdrom", 5) &&
                rt_cd_host_path(name, host, sizeof host) < 0) {
                /* not on the disc (igFileIO.irx): KE_NOFILE */
                rt_log("IOP load module %s: not on the disc\n", name);
                put32(recv, rsize, 0, (uint32_t)-203);
                put32(recv, rsize, 4, 0);
                return 0;
            }
            rt_log("IOP load module %s -> id %d\n", name, next_modid);
            put32(recv, rsize, 0, (uint32_t)next_modid++);
            put32(recv, rsize, 4, 0);
        } else if (fno == 0xff) {
            /* init: the IOP module's version, checked against libkernl's */
            if (rsize >= 4)
                memcpy(recv, "2710", 4);
        } else {
            rt_unimpl(0x80000006u ^ (fno << 8), "LOADFILE fno %x\n", fno);
        }
        return 0;
    case 0x80000592: case 0x80000593: case 0x80000595: case 0x80000597:
    case 0x8000059a: case 0x8000059c:
        return rt_cd_rpc(sid, fno, send, ssize, recv, rsize);
    case 0x80000100: case 0x80000101:   /* PADMAN */
        return rt_pad_rpc(sid, fno, send, ssize, recv, rsize);
    case 0x80000701:                    /* libsdr remote */
    case 0x80006500:                    /* WinkySoundDriver */
        return rt_sound_rpc(sid, fno, send, ssize, recv, rsize);
    case 0x80000400:                    /* MCSERV */
        return rt_mc_rpc(sid, fno, send, ssize, recv, rsize);
    }
    rt_unimpl(sid ^ 0x40000000u ^ fno, "RPC to unknown server %08x fno %x\n",
              sid, fno);
    return 0;
}

void rt_sif_init(void)
{
    nclients = 0;
    niop_blocks = 0;
    next_modid = 16;
}
