/*
 * iofile.c -- libkernl's fileio (server 0x80000001) at the function level:
 * sceOpen/sceClose/sceRead/sceWrite/sceLseek/sceIoctl on host files.
 *
 * cdrom0:/cdrom: paths are looked up on the virtual disc (cdvd.c);
 * rom0:ROMVER is a built-in string. Descriptors are small integers >= 3.
 */
#include <stdio.h>
#include <string.h>
#include "rt.h"
#include "hle.h"

#define MAX_FDS 32

static struct {
    int      used;
    FILE    *f;
    const char *mem;        /* built-in file */
    uint32_t mem_len, pos;
    char     name[96];
} fds[MAX_FDS];

/* the boot ROM's version string: 2.20, America, CEX, 2004-06-14 */
static const char romver[] = "0220AC20040614\n";

static int fd_alloc(void)
{
    for (int i = 3; i < MAX_FDS; i++)
        if (!fds[i].used) {
            memset(&fds[i], 0, sizeof fds[i]);
            fds[i].used = 1;
            return i;
        }
    return -1;
}

static int valid(int fd)
{
    return fd >= 0 && fd < MAX_FDS && fds[fd].used;
}

void hle_00286e00(EECtx *ctx)   /* sceOpen(name, flags) */
{
    char name[256], host[512];
    rt_rdstr(name, sizeof name, RT_ARG(ctx, 0));
    uint32_t flags = RT_ARG(ctx, 1);
    int fd = -1;
    if (!strncmp(name, "rom0:ROMVER", 11)) {
        fd = fd_alloc();
        if (fd >= 0) {
            fds[fd].mem = romver;
            fds[fd].mem_len = sizeof romver - 1;
        }
    } else if (!strncmp(name, "cdrom", 5) &&
               rt_cd_host_path(name, host, sizeof host) == 0 &&
               (flags & 3) == 1) {
        uint64_t t0 = rt_io_begin();
        FILE *f = fopen(host, "rb");
        rt_io_end(RT_IO_DISC, t0, 0, "sceOpen %s", name);
        if (f && (fd = fd_alloc()) >= 0)
            fds[fd].f = f;
        else if (f)
            fclose(f);
    }
    if (fd >= 0)
        snprintf(fds[fd].name, sizeof fds[fd].name, "%s", name);
    rt_trace(RT_T_FILE, "sceOpen(%s, %x) = %d\n", name, flags, fd);
    if (fd < 0)
        rt_log("sceOpen(%s, %x) failed (from %08x)\n", name, flags,
               ctx->r[31].w[0]);
    rt_ret(ctx, fd < 0 ? -2 : fd);   /* -ENOENT */
}

void hle_00287088(EECtx *ctx)   /* sceClose(fd) */
{
    int fd = RT_SARG(ctx, 0);
    if (!valid(fd)) {
        rt_ret(ctx, -9);
        return;
    }
    if (fds[fd].f)
        fclose(fds[fd].f);
    fds[fd].used = 0;
    rt_trace(RT_T_FILE, "sceClose(%d)\n", fd);
    rt_ret(ctx, 0);
}

void hle_00287440(EECtx *ctx)   /* sceRead(fd, buf, size) */
{
    int fd = RT_SARG(ctx, 0);
    uint32_t buf = RT_ARG(ctx, 1), size = RT_ARG(ctx, 2);
    if (!valid(fd)) {
        rt_ret(ctx, -9);
        return;
    }
    uint8_t *dst = rt_ptr(buf, size);
    int32_t n = 0;
    if (!dst) {
        rt_log("sceRead: bad buffer %08x+%u\n", buf, size);
        rt_ret(ctx, -14);
        return;
    }
    if (fds[fd].mem) {
        uint32_t left = fds[fd].mem_len - fds[fd].pos;
        n = (int32_t)(size < left ? size : left);
        memcpy(dst, fds[fd].mem + fds[fd].pos, (size_t)n);
        fds[fd].pos += (uint32_t)n;
    } else {
        uint64_t t0 = rt_io_begin();
        n = (int32_t)fread(dst, 1, size, fds[fd].f);
        rt_io_end(RT_IO_DISC, t0, n > 0 ? (uint32_t)n : 0,
                  "sceRead %s, %u bytes", fds[fd].name, size);
    }
    rt_trace(RT_T_FILE, "sceRead(%d %s, %08x, %u) = %d\n", fd, fds[fd].name,
             buf, size, n);
    rt_ret(ctx, n);
}

void hle_002876a0(EECtx *ctx)   /* sceWrite(fd, buf, size) */
{
    int fd = RT_SARG(ctx, 0);
    uint32_t size = RT_ARG(ctx, 2);
    rt_unimpl(0xf17e0000u, "sceWrite(%d, %u bytes)\n", fd, size);
    rt_ret(ctx, valid(fd) ? (int32_t)size : -9);
}

void hle_00287208(EECtx *ctx)   /* sceLseek(fd, offset, whence) */
{
    int fd = RT_SARG(ctx, 0), whence = RT_SARG(ctx, 2);
    int32_t off = RT_SARG(ctx, 1), r;
    if (!valid(fd)) {
        rt_ret(ctx, -9);
        return;
    }
    if (fds[fd].mem) {
        int32_t base = whence == 1 ? (int32_t)fds[fd].pos :
                       whence == 2 ? (int32_t)fds[fd].mem_len : 0;
        fds[fd].pos = (uint32_t)(base + off);
        r = (int32_t)fds[fd].pos;
    } else {
        fseek(fds[fd].f, off, whence == 1 ? SEEK_CUR :
                              whence == 2 ? SEEK_END : SEEK_SET);
        r = (int32_t)ftell(fds[fd].f);
    }
    rt_trace(RT_T_FILE, "sceLseek(%d, %d, %d) = %d\n", fd, off, whence, r);
    rt_ret(ctx, r);
}

void hle_00287960(EECtx *ctx)   /* sceIoctl(fd, request, param) */
{
    rt_unimpl(0xf1c70000u ^ RT_ARG(ctx, 1), "sceIoctl(%d, %x)\n",
              RT_SARG(ctx, 0), RT_ARG(ctx, 1));
    rt_ret(ctx, 0);
}
