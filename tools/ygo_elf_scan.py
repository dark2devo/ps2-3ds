#!/usr/bin/env python3
r"""Survey of SLUS_209.40 for the EE HLE runtime (docs/ygo/ee-runtime.md).

The ELF has no symbols, so everything here is found by code shape:

* code regions -- the main text plus two small blocks that live in .data;
* functions    -- `jal` targets plus the word after each `jr ra` + delay;
* constants    -- a linear register tracker (lui/addiu/ori/move) run from
  the function start to a call site, which is how syscall numbers, SIF RPC
  server ids and function numbers, hardware register addresses and
  thread parameters are read back.

    python3 -I tools/ygo_elf_scan.py              # every section
    python3 -I tools/ygo_elf_scan.py syscalls hw  # just those
    python3 -I tools/ygo_elf_scan.py --xref 0x00440c40   # who loads an address
    python3 -I tools/ygo_elf_scan.py --callers 0x00282ee0

Sections: memory syscalls libs iop hw vu threads.

Stdlib only; the disc is found the way tools/ygo_disc.py finds it.
"""
import argparse
import bisect
import os
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import ygo_disc  # noqa: E402
import mipsdis   # noqa: E402

ELF_PATH = os.path.join(ygo_disc.DISC, "SLUS_209.40")
IRX_DIR = os.path.join(ygo_disc.DISC, "IRX")

# Where the EE code is. Text and data share one unnamed section, so these are
# found by hand and checked in Image.__init__:
#   main text   0x00100000.. : crt0 at 0x002790b8; the last `jr ra` is at
#                 0x003d8740 and zeros follow
#   kpatch      0x003fe5a8.. : libkernl's kernel patch, copied to
#                 0x80075000 by syscall 0x5a (see `syscalls`); runs in kernel
#                 mode, so it is listed but never recompiled
#   init text   0x0045a300.. : the static-initialiser functions (C++ ctors
#                 of Alchemy's meta objects), called from 0x00134c70
CODE = [
    ("text", 0x00100000, 0x003d8748),
    ("kpatch", 0x003fe5a8, 0x003ffac8),
    ("init", 0x0045a300, 0x0045bbd0),
]

REG = mipsdis.REG
A0, A1, A2, A3, T0, T1, T2, T3 = 4, 5, 6, 7, 8, 9, 10, 11
V1, SP, RA = 3, 29, 31
JR_RA = 0x03e00008
STACK_TOP = 0x7f000000      # symbolic sp for the register walk


class Image:
    def __init__(self, path=ELF_PATH):
        self.elf = ygo_disc.Elf(path)
        self.data = self.elf.data
        self.va0, self.off0, self.fsize = self.elf.segs[0]
        ph = struct.unpack_from("<8I", self.data,
                                struct.unpack_from("<I", self.data, 0x1c)[0])
        self.memsz = ph[5]
        self.entry = struct.unpack_from("<I", self.data, 0x18)[0]
        for name, lo, hi in CODE:
            assert self.u32(hi - 8) == JR_RA, (name, hex(hi))
        self._funcs = None
        self._calls = None

    # -- bytes --------------------------------------------------------------
    def has(self, va):
        return self.va0 <= va < self.va0 + self.fsize

    def u32(self, va):
        return struct.unpack_from("<I", self.data, self.off0 + va - self.va0)[0]

    def blob(self, va, n):
        o = self.off0 + va - self.va0
        return self.data[o:o + n]

    def cstr(self, va, limit=256):
        if not self.has(va):
            return None
        b = self.blob(va, limit)
        z = b.find(b"\0")
        b = b[:z] if z >= 0 else b
        if not b or any(c < 0x20 or c > 0x7e for c in b):
            return None
        return b.decode("ascii")

    def words(self, lo, hi):
        o = self.off0 + lo - self.va0
        n = (hi - lo) // 4
        return struct.unpack_from("<%dI" % n, self.data, o)

    def code_words(self):
        """(va, word) over every code region."""
        for _n, lo, hi in CODE:
            for i, w in enumerate(self.words(lo, hi)):
                yield lo + 4 * i, w

    def region(self, va):
        for n, lo, hi in CODE:
            if lo <= va < hi:
                return n
        return None

    # -- functions and calls ------------------------------------------------
    @property
    def calls(self):
        """target -> [call site] for every `jal` (and tail `j` to a known
        function start, filled in after functions are known)."""
        if self._calls is None:
            self._calls = {}
            for va, w in self.code_words():
                if w >> 26 == 3:
                    t = (va & 0xf0000000) | ((w & 0x03ffffff) << 2)
                    self._calls.setdefault(t, []).append(va)
        return self._calls

    @property
    def funcs(self):
        if self._funcs is None:
            starts = set(t for t in self.calls if self.region(t))
            for n, lo, hi in CODE:
                starts.add(lo)
                ws = self.words(lo, hi)
                i = 0
                while i < len(ws):
                    if ws[i] == JR_RA:
                        j = i + 2
                        while j < len(ws) and ws[j] == 0:
                            j += 1
                        if j < len(ws):
                            starts.add(lo + 4 * j)
                        i = j
                    else:
                        i += 1
            self._funcs = sorted(starts)
        return self._funcs

    def func_of(self, va):
        i = bisect.bisect_right(self.funcs, va) - 1
        return self.funcs[i] if i >= 0 else None

    def func_end(self, start):
        i = bisect.bisect_right(self.funcs, start)
        nxt = self.funcs[i] if i < len(self.funcs) else start + 4
        for n, lo, hi in CODE:
            if lo <= start < hi:
                nxt = min(nxt, hi)
        return nxt

    def callers(self, target):
        return self.calls.get(target, [])

    # -- constants ----------------------------------------------------------
    def regs_at(self, site, start=None):
        """Register constants just before the call at `site` executes:
        a linear walk from the function start (or `start`) through the
        delay slot. Unknown writes clear the register. sp starts at the
        symbolic STACK_TOP, and stores of known values through a stack
        address are kept in `stack` by address, so structures built on the
        stack (thread params) can be read back."""
        if start is None:
            start = self.func_of(site)
        r = {0: 0, SP: STACK_TOP}
        stack = {}
        a = start
        stop = site + 4
        while a <= stop:
            if a == site:
                a += 4
                continue
            self._step(self.u32(a), r, stack)
            if a > start and a - 4 != site and self._is_call(self.u32(a - 4)):
                self._clobber(r)
            a += 4
        # the delay slot runs before the callee
        return r, stack

    @staticmethod
    def _is_call(w):
        return w >> 26 == 3 or (w >> 26 == 0 and w & 63 == 9)

    @staticmethod
    def _clobber(r):
        """What a callee may change: v0/v1, the argument and temporary
        registers, at and ra (the EABI's caller-saved set)."""
        for k in [1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 24, 25,
                  31]:
            r.pop(k, None)

    @staticmethod
    def _step(w, r, stack):
        op = w >> 26
        rs, rt, rd = (w >> 21) & 31, (w >> 16) & 31, (w >> 11) & 31
        imm = w & 0xffff
        simm = imm - 0x10000 if imm & 0x8000 else imm
        fn = w & 63

        def put(reg, val):
            if reg:
                if val is None:
                    r.pop(reg, None)
                else:
                    r[reg] = val & 0xffffffff
        if op == 0x0f:                                  # lui
            put(rt, imm << 16)
        elif op in (0x09, 0x19, 0x08, 0x18):            # addiu/daddiu
            put(rt, r[rs] + simm if rs in r else None)
        elif op == 0x0d:                                # ori
            put(rt, r[rs] | imm if rs in r else None)
        elif op == 0x0c:                                # andi
            put(rt, r[rs] & imm if rs in r else None)
        elif op == 0 and fn in (0x21, 0x2d, 0x25, 0x20, 0x2c) and \
                (rt == 0 or rs == 0):                   # move
            src = rs if rt == 0 else rt
            put(rd, r.get(src))
        elif op == 0x1c and rt == 0 and ((fn == 0x28 and (w >> 6) & 31 ==
                                          0x18) or (fn == 0x29 and
                                                    (w >> 6) & 31 == 0x12)):
            put(rd, r.get(rs))      # paddub/por rd,rs,zero: Konami's move
        elif op == 0 and fn == 0x00 and w:              # sll
            sa = (w >> 6) & 31
            put(rd, r[rt] << sa if rt in r else None)
        elif op in (0x2b, 0x3f, 0x1f) and \
                r.get(rs, 0) >= STACK_TOP - 0x10000:    # sw/sd/sq to stack
            at = (r[rs] + simm) & 0xffffffff
            if rt in r:
                stack[at] = r[rt]
            else:
                stack.pop(at, None)
        elif op in (0x23, 0x37, 0x1e, 0x20, 0x24, 0x21, 0x25, 0x27, 0x22,
                    0x26):                              # loads
            put(rt, None)
        elif op == 0 or op == 0x1c:                     # other ALU -> rd
            if fn not in (0x08, 0x09, 0x0c, 0x0d, 0x0f) and not \
                    (op == 0 and fn in (0x18, 0x19, 0x1a, 0x1b)):
                put(rd, None)
            if op == 0 and fn == 0x09:                  # jalr
                put(rd, None)
        elif op in (0x0a, 0x0b, 0x0e):                  # slti/sltiu/xori
            put(rt, None)
        elif op == 0x12 and rs in (0x00, 0x01, 0x02):   # qmfc2/cfc2
            put(rt, None)
        elif op == 0x11 and rs in (0x00, 0x02):         # mfc1/cfc1
            put(rt, None)
        elif op == 0x10 and rs == 0x00:                 # mfc0
            put(rt, None)

    # -- address references -------------------------------------------------
    def refs(self):
        """(site, addr, kind) for every use of a lui-built register as an
        address: kind 'addr' (addiu/ori makes the pointer), 'ld' or 'st'
        (the low half is a load/store offset). Cached."""
        if getattr(self, "_refs", None) is not None:
            return self._refs
        out = []
        loads = set(range(0x20, 0x28)) | {0x37, 0x1e, 0x31, 0x35, 0x36}
        stores = set(range(0x28, 0x30)) | {0x3f, 0x1f, 0x39, 0x3d, 0x3e}
        for f in self.funcs:
            r = {0: 0}
            for a in range(f, self.func_end(f), 4):
                w = self.u32(a)
                op = w >> 26
                rs = (w >> 21) & 31
                imm = w & 0xffff
                simm = imm - 0x10000 if imm & 0x8000 else imm
                if rs and r.get(rs, 0) >= 0x10000:
                    base = r[rs]
                    if op in (0x09, 0x19):
                        out.append((a, (base + simm) & 0xffffffff, "addr"))
                    elif op == 0x0d:
                        out.append((a, base | imm, "addr"))
                    elif op in loads:
                        out.append((a, (base + simm) & 0xffffffff, "ld"))
                    elif op in stores:
                        out.append((a, (base + simm) & 0xffffffff, "st"))
                self._step(w, r, {})
                if a > f and self._is_call(self.u32(a - 4)):
                    self._clobber(r)
        self._refs = out
        return out

    def xref(self, target, span=1):
        return [(a, v, k) for a, v, k in self.refs()
                if target <= v < target + span]


# --------------------------------------------------------------------------
# 1. EE kernel syscalls
# --------------------------------------------------------------------------

# The EE kernel's table as libkernl / ps2sdk number it. A negative number is
# the interrupt-context (i*) form. Entries marked '?' are not settled.
SYSCALLS = {
    0: "RFU000_FullReset", 1: "ResetEE", 2: "SetGsCrt", 3: "RFU003",
    4: "Exit", 5: "RFU005", 6: "LoadExecPS2", 7: "ExecPS2",
    8: "RFU008", 9: "RFU009", 10: "AddSbusIntcHandler",
    11: "RemoveSbusIntcHandler", 12: "Interrupt2Iop",
    13: "SetVTLBRefillHandler", 14: "SetVCommonHandler",
    15: "SetVInterruptHandler", 16: "AddIntcHandler",
    17: "RemoveIntcHandler", 18: "AddDmacHandler", 19: "RemoveDmacHandler",
    20: "_EnableIntc", 21: "_DisableIntc", 22: "_EnableDmac",
    23: "_DisableDmac", 24: "SetAlarm(old)", 25: "ReleaseAlarm(old)",
    -26: "_iEnableIntc", -27: "_iDisableIntc", -28: "_iEnableDmac",
    -29: "_iDisableDmac", -30: "iSetAlarm(old)", -31: "iReleaseAlarm(old)",
    32: "CreateThread", 33: "DeleteThread", 34: "StartThread",
    35: "ExitThread", 36: "ExitDeleteThread", 37: "TerminateThread",
    -38: "iTerminateThread", 39: "DisableDispatchThread",
    40: "EnableDispatchThread", 41: "ChangeThreadPriority",
    -42: "iChangeThreadPriority", 43: "RotateThreadReadyQueue",
    -44: "iRotateThreadReadyQueue", 45: "ReleaseWaitThread",
    -46: "iReleaseWaitThread", 47: "GetThreadId", -47: "iGetThreadId",
    48: "ReferThreadStatus", -49: "iReferThreadStatus", 50: "SleepThread",
    51: "WakeupThread", -52: "iWakeupThread", 53: "CancelWakeupThread",
    -54: "iCancelWakeupThread", 55: "SuspendThread", -56: "iSuspendThread",
    57: "ResumeThread", -58: "iResumeThread", 59: "JoinThread",
    60: "SetupThread", 61: "SetupHeap", 62: "EndOfHeap", 63: "RFU063",
    64: "CreateSema", 65: "DeleteSema", 66: "SignalSema",
    -67: "iSignalSema", 68: "WaitSema", 69: "PollSema", -70: "iPollSema",
    71: "ReferSemaStatus", -72: "iReferSemaStatus", 73: "RFU073",
    74: "SetOsdConfigParam", 75: "GetOsdConfigParam", 76: "GetGsHParam",
    77: "GetGsVParam", 78: "SetGsHParam", 79: "SetGsVParam",
    80: "CreateEventFlag(RFU080)", 81: "DeleteEventFlag(RFU081)",
    82: "SetEventFlag(RFU082)", -83: "iSetEventFlag(RFU083)",
    84: "RFU084", -84: "?trampoline return (kpatch)",
    85: "PutTLBEntry", -85: "iPutTLBEntry", 86: "SetTLBEntry",
    -86: "iSetTLBEntry", 87: "GetTLBEntry", -87: "iGetTLBEntry",
    88: "ProbeTLBEntry", -88: "iProbeTLBEntry", 89: "ExpandScratchPad",
    90: "Copy (kernel memcpy)", -90: "iCopy?", 91: "GetEntryAddress",
    92: "EnableIntcHandler", -92: "iEnableIntcHandler",
    93: "DisableIntcHandler", -93: "iDisableIntcHandler",
    94: "EnableDmacHandler", -94: "iEnableDmacHandler",
    95: "DisableDmacHandler", -95: "iDisableDmacHandler",
    96: "KSeg0", 97: "EnableCache", 98: "DisableCache", 99: "GetCop0",
    100: "FlushCache", 102: "CpuConfig", -103: "iGetCop0",
    -104: "iFlushCache", -106: "iCpuConfig", 107: "sceSifStopDma",
    108: "SetCPUTimerHandler", 109: "SetCPUTimer",
    110: "SetOsdConfigParam2", 111: "GetOsdConfigParam2",
    112: "GsGetIMR", -112: "iGsGetIMR", 113: "GsPutIMR", -113: "iGsPutIMR",
    114: "SetPgifHandler", 115: "SetVSyncFlag", 116: "SetSyscall",
    117: "_print", 118: "sceSifDmaStat", -118: "isceSifDmaStat",
    119: "sceSifSetDma", -119: "isceSifSetDma", 120: "sceSifSetDChain",
    -120: "isceSifSetDChain", 121: "sceSifSetReg", 122: "sceSifGetReg",
    123: "ExecOSD", 124: "Deci2Call", 125: "PSMode", 126: "MachineType",
    127: "GetMemorySize", 128: "GetGsDxDyOffset?", 130: "InitTLB",
    131: "FindAddress?",
    # installed by libkernl's kernel patch (SetSyscall, see sec_syscalls)
    252: "SetAlarm", 253: "ReleaseAlarm", -254: "iSetAlarm",
    -255: "iReleaseAlarm",
    -8: "?kpatch private",
}


def syscall_sites(img):
    """(site, number, stub function) for every `addiu v1,zero,N; syscall`."""
    out = []
    for va, w in img.code_words():
        if w == 0x0000000c:
            p = img.u32(va - 4)
            if p >> 16 == 0x2403:
                n = p & 0xffff
                n = n - 0x10000 if n & 0x8000 else n
                out.append((va, n, img.func_of(va)))
    return out


def sec_syscalls(img):
    print("== 1. EE kernel syscalls ==")
    sites = syscall_sites(img)
    print("%d syscall sites (addiu v1,zero,N ; syscall)" % len(sites))
    print("%-10s %-10s %5s  %-28s %6s %6s  callers (first 4 functions)" %
          ("site", "function", "v1", "name", "calls", "funcs"))
    used = 0
    for va, n, f in sites:
        cs = img.callers(f)
        fs = sorted(set(img.func_of(c) for c in cs))
        if cs and f == va - 4:
            used += 1
        stub = "stub" if f == va - 4 else "inline"
        print("%08x   %08x   %5d  %-28s %6d %6d  %s %s" % (
            va, f, n, SYSCALLS.get(n, "?"), len(cs), len(fs),
            " ".join("%08x" % x for x in fs[:4]), "" if stub == "stub"
            else "(inline in %08x)" % f))
    print("%d of the %d one-function stubs have direct callers; %d sites "
          "are inline" % (used, sum(1 for v, _n, f in sites if f == v - 4),
                          sum(1 for v, _n, f in sites if f != v - 4)))
    # libkernl's kernel patch: syscall 0x5a copies it into kernel RAM and
    # 0x74 (SetSyscall) installs these numbers -> kernel addresses
    print("kernel patch syscall table at 0x003ffaf0 (number -> kernel addr):")
    a = 0x003ffaf0
    while img.u32(a) and img.u32(a + 4) >> 24 == 0x80:
        print("  0x%03x (%d) -> 0x%08x" % (img.u32(a), img.u32(a),
                                         img.u32(a + 4)))
        a += 8


# --------------------------------------------------------------------------
# 3. IOP side: SIF RPC
# --------------------------------------------------------------------------

SIF_BIND_RPC = 0x00285be8      # sends SIF command 0x80000009
SIF_CALL_RPC = 0x00285db8      # sends SIF command 0x8000000a
SIF_LOAD_MODULE = 0x0028ab08   # (path, argc, args) -> loadfile RPC fno 0
SIF_REBOOT_IOP = 0x0028b008    # "rom0:UDNL " + image
LOAD_IRX = 0x002b1f70          # the game's: retry sceSifLoadModule until >= 0
ALCHEMY_LOAD_IRX = 0x00188c40  # Alchemy's: builds the path from ALCHEMY.INI


def _h(v):
    return "?" if v is None else "0x%x" % v


def rpc_calls(img):
    """binds: [(site, func, cd, server id)], calls: [(site, func, cd, fno,
    mode, send, ssize, recv, rsize)]"""
    binds, calls = [], []
    for c in img.callers(SIF_BIND_RPC):
        r, _ = img.regs_at(c)
        binds.append((c, img.func_of(c), r.get(A0), r.get(A1)))
    for c in img.callers(SIF_CALL_RPC):
        r, _ = img.regs_at(c)
        calls.append((c, img.func_of(c), r.get(A0), r.get(A1), r.get(A2),
                      r.get(A3), r.get(T0), r.get(T1), r.get(T2)))
    return binds, calls


def sec_iop(img):
    print("== 3. SIF RPC ==")
    binds, calls = rpc_calls(img)
    srv_of = {}
    print("sceSifBindRpc %08x: %d sites" % (SIF_BIND_RPC, len(binds)))
    for c, f, cd, sid in binds:
        print("  %08x in %08x  cd=%s  server=%s" % (c, f, _h(cd), _h(sid)))
        if cd is not None:
            srv_of[cd] = sid
    print("sceSifCallRpc %08x: %d sites" % (SIF_CALL_RPC, len(calls)))
    print("  (wcall = direct callers of the wrapper function; 0 means it is "
          "only reached through a pointer, or never)")
    for c, f, cd, fno, mode, snd, ss, rcv, rs in calls:
        print("  %08x in %08x wcall=%-3d srv=%-10s fno=%-9s mode=%-4s "
              "send=%-10s ssize=%-6s recv=%-10s rsize=%s" % (
                  c, f, len(img.callers(f)), _h(srv_of.get(cd)), _h(fno),
                  _h(mode), _h(snd), _h(ss), _h(rcv), _h(rs)))
    print("sceSifLoadModule %08x (loadfile fno 0) callers:" % SIF_LOAD_MODULE)
    for c, f, r in call_args(img, SIF_LOAD_MODULE, (A0,)):
        print("  %08x in %08x  path=%r" % (c, f, img.cstr(r[A0] or 0)))
    print("game's load-module-until-ok wrapper %08x callers:" % LOAD_IRX)
    for c, f, r in call_args(img, LOAD_IRX, (A0,)):
        print("  %08x in %08x  path=%r" % (c, f, img.cstr(r[A0] or 0)))
    print("sceSifRebootIop %08x callers:" % SIF_REBOOT_IOP)
    for c, f, r in call_args(img, SIF_REBOOT_IOP, (A0,)):
        print("  %08x in %08x  image=%r" % (c, f, img.cstr(r[A0] or 0)))
    print("Alchemy IRX loader %08x (sonyModulePath=IRX) callers:" %
          ALCHEMY_LOAD_IRX)
    for c, f, r in call_args(img, ALCHEMY_LOAD_IRX, (A1, A2)):
        print("  %08x in %08x  name=%r sony=%s" % (
            c, f, img.cstr(r[A1] or 0), _h(r[A2])))


# --------------------------------------------------------------------------
# 4. Hardware registers
# --------------------------------------------------------------------------

_DMA_CH = [(0x10008000, "D0 VIF0"), (0x10009000, "D1 VIF1"),
           (0x1000a000, "D2 GIF"), (0x1000b000, "D3 fromIPU"),
           (0x1000b400, "D4 toIPU"), (0x1000c000, "D5 SIF0"),
           (0x1000c400, "D6 SIF1"), (0x1000c800, "D7 SIF2"),
           (0x1000d000, "D8 fromSPR"), (0x1000d400, "D9 toSPR")]
_DMA_REG = {0x00: "CHCR", 0x10: "MADR", 0x20: "QWC", 0x30: "TADR",
            0x40: "ASR0", 0x50: "ASR1", 0x80: "SADR"}
HWREGS = {
    0x10000000: "T0_COUNT", 0x10000010: "T0_MODE", 0x10000020: "T0_COMP",
    0x10000030: "T0_HOLD", 0x10000800: "T1_COUNT", 0x10000810: "T1_MODE",
    0x10000820: "T1_COMP", 0x10001000: "T2_COUNT", 0x10001010: "T2_MODE",
    0x10001800: "T3_COUNT", 0x10001810: "T3_MODE", 0x10001820: "T3_COMP",
    0x10002000: "IPU_CMD", 0x10002010: "IPU_CTRL", 0x10002020: "IPU_BP",
    0x10002030: "IPU_TOP", 0x10003000: "GIF_CTRL", 0x10003010: "GIF_MODE",
    0x10003020: "GIF_STAT", 0x10003800: "VIF0_STAT",
    0x10003810: "VIF0_FBRST", 0x10003c00: "VIF1_STAT",
    0x10003c10: "VIF1_FBRST", 0x10003c20: "VIF1_ERR",
    0x10003c30: "VIF1_MARK", 0x10004000: "VIF0_FIFO",
    0x10005000: "VIF1_FIFO", 0x10006000: "GIF_FIFO",
    0x10007000: "IPU_out_FIFO", 0x10007010: "IPU_in_FIFO",
    0x1000e000: "D_CTRL", 0x1000e010: "D_STAT", 0x1000e020: "D_PCR",
    0x1000e030: "D_SQWC", 0x1000e040: "D_RBSR", 0x1000e050: "D_RBOR",
    0x1000e060: "D_STADR", 0x1000f000: "I_STAT", 0x1000f010: "I_MASK",
    0x1000f130: "SIO_ISR", 0x1000f180: "SIO_TXFIFO",
    0x1000f520: "D_ENABLER", 0x1000f590: "D_ENABLEW",
    0x12000000: "GS PMODE", 0x12000010: "GS SMODE1",
    0x12000020: "GS SMODE2", 0x12000030: "GS SRFSH",
    0x12000040: "GS SYNCH1", 0x12000050: "GS SYNCH2",
    0x12000060: "GS SYNCV", 0x12000070: "GS DISPFB1",
    0x12000080: "GS DISPLAY1", 0x12000090: "GS DISPFB2",
    0x120000a0: "GS DISPLAY2", 0x120000b0: "GS EXTBUF",
    0x120000c0: "GS EXTDATA", 0x120000d0: "GS EXTWRITE",
    0x120000e0: "GS BGCOLOR", 0x12001000: "GS CSR", 0x12001010: "GS IMR",
    0x12001040: "GS BUSDIR", 0x12001080: "GS SIGLBLID",
}
for _b, _n in _DMA_CH:
    for _o, _r in _DMA_REG.items():
        HWREGS[_b + _o] = "%s_%s" % (_n, _r)


def hwname(v):
    if v in HWREGS:
        return HWREGS[v]
    base = v & ~0xf
    if base in HWREGS:
        return "%s+%d" % (HWREGS[base], v - base)
    if 0x11000000 <= v < 0x11010000:
        return "VU mem"
    return "?"


def is_hw(v):
    return (0x10000000 <= v < 0x10010000 or 0x11000000 <= v < 0x11010000
            or 0x12000000 <= v < 0x12002000)


def hw_refs(img):
    """{register: {'ld': set(funcs), 'st': set(funcs)}}; 'addr' (a pointer
    built and then used through another register) counts as both."""
    out = {}
    for a, v, k in img.refs():
        if not is_hw(v):
            continue
        d = out.setdefault(v, {"ld": set(), "st": set()})
        f = img.func_of(a)
        if k in ("ld", "addr"):
            d["ld"].add(f)
        if k in ("st", "addr"):
            d["st"].add(f)
    return out


def sec_hw(img):
    print("== 4. Hardware registers (lui-formed addresses) ==")
    refs = hw_refs(img)
    dropped = [v for v in refs if hwname(v) == "?"]
    for v in sorted(refs):
        if v in dropped:
            continue
        d = refs[v]
        fs = sorted(d["ld"] | d["st"])
        print("  %08x %-18s %2d funcs: %s" % (
            v, hwname(v), len(fs), " ".join("%08x" % f for f in fs[:10])))
    print("  (%d unnamed addresses dropped: the linear register tracker "
          "crossing a branch: %s)" % (len(dropped), " ".join(
              "%08x" % v for v in sorted(dropped))))
    print("pointer tables in data:")
    for va in range(0x003fe240, 0x003fe268, 4):
        v = img.u32(va)
        print("  %08x -> %08x %s" % (va, v, hwname(v)))


# --------------------------------------------------------------------------
# 5. VU microcode
# --------------------------------------------------------------------------

UCODE = 0x003d8780          # Alchemy's VU microcode library, raw 64-bit pairs
UCODE_SYMS = 0x003f98f0     # "vu1_entry_X;off;vu1_end_X;off;..." (byte offsets)
UCODE_MODS = 0x003f6d60     # "NAME;stage mask;;slot word;;;;SHARED." per module
UCODE_MGR = 0x00240d00      # module manager init: 384 records, VU0 512 / VU1 2048


def ucode_table(img):
    """[(name, entry offset, end offset)] from the symbol string, with the
    shared entries kept (several names can open at one offset)."""
    raw = img.blob(UCODE_SYMS, 0x4000)
    raw = raw[:raw.index(b"\0")].decode("ascii")
    f = raw.split(";")
    ent, end = {}, {}
    order = []
    for k in range(0, len(f) - 1, 2):
        name, off = f[k], int(f[k + 1])
        if name.startswith("vu1_entry_"):
            n = name[10:]
            ent[n] = off
            order.append(n)
        elif name.startswith("vu1_end_"):
            end[name[8:]] = off
    return [(n, ent[n], end.get(n)) for n in order]


def ucode_mods(img):
    """[(name, mask, slot word, shared group)] from the module string."""
    raw = img.blob(UCODE_MODS, 0x2000)
    raw = raw[:raw.index(b"\0")].decode("ascii")
    out = []
    for rec in raw.split("."):
        if not rec:
            continue
        f = rec.split(";")
        out.append((f[0], int(f[1]), int(f[3]), f[7] if len(f) > 7 else ""))
    return out


def vif_mpg_templates(img, lo=0x003ec6c0, hi=0x003fe240):
    """VIF MPG codes (cmd 0x4a) after a MARK (cmd 0x07) in the data past the
    library: the packet templates the uploader patches (NUM/ADDR are 0)."""
    out = []
    for va in range(lo, hi, 8):
        w = img.u32(va)
        if w >> 24 == 0x4a and img.u32(va - 8) >> 24 == 0x07:
            out.append((va, w))
    return out


def sec_vu(img):
    import vu1dis
    print("== 5. VU microcode ==")
    tab = ucode_table(img)
    total = [e for n, o, e in tab if n == "UCODE_BEGIN"]
    size = max(e for n, o, e in tab if e is not None)
    print("library at %08x..%08x: %d bytes = %d instruction pairs "
          "(VU1 micro memory holds 2048, VU0 512)" % (
              UCODE, UCODE + size, size, size // 8))
    mods = [(n, o, e) for n, o, e in tab if e is not None and
            n != "UCODE_BEGIN"]
    shared = [m for m in mods if "SHARED" in m[0]]
    print("%d entry symbols, %d with an end (%d of them SHARED blocks)" % (
        len(tab), len(mods), len(shared)))
    for n, o, e in mods:
        print("  %6d..%6d  %5d instr  %s" % (o, e, (e - o) // 8, n))
    md = ucode_mods(img)
    print("%d module records at %08x (name, stage mask, slot word, shared):"
          % (len(md), UCODE_MODS))
    for n, m, w, sh in md[:12]:
        print("  %-36s mask=0x%08x word=0x%06x %s" % (n, m, w, sh))
    print("  ...")
    t = vif_mpg_templates(img)
    print("VIF MPG templates in data: %s" % " ".join(
        "%08x:%08x" % x for x in t))
    print("module manager init %08x; library pointer loaded at 00240dc8" %
          UCODE_MGR)
    n, o, e = mods[0]
    print("first module %s, VU address 0x%x (listing by offset):" % (n, o))
    for a in range(o, e, 8):
        lo_, up = img.u32(UCODE + a), img.u32(UCODE + a + 4)
        u, l, fl = vu1dis.decode(lo_ | up << 32, a)
        print("  %05x  %-3s %-34s %s" % (a, fl, u, l))


# --------------------------------------------------------------------------
# 7. Memory layout
# --------------------------------------------------------------------------

CRT0_SETUP_THREAD = 0x00279278     # syscall 60 in crt0
CRT0_SETUP_HEAP = 0x00279294       # syscall 61 in crt0
SBRK = 0x00283360                  # EndOfHeap-checked sbrk
EE_RAM = 0x02000000
POOL_PRESIZE = 27839744            # ALCHEMY.INI [CORE] defaultPoolPreSize


def sec_memory(img):
    print("== 7. Memory layout ==")
    print("entry %08x; one PT_LOAD %08x..%08x on file, %08x in memory" % (
        img.entry, img.va0, img.va0 + img.fsize, img.va0 + img.memsz))
    for n, lo, hi in CODE:
        print("  code %-6s %08x..%08x  %7d bytes" % (n, lo, hi, hi - lo))
    lib_end = UCODE + max(e for _n, _o, e in ucode_table(img) if e)
    print("  vu ucode    %08x..%08x  %7d bytes" % (UCODE, lib_end,
                                                   lib_end - UCODE))
    bss = img.va0 + img.fsize
    end = img.va0 + img.memsz
    print("  .bss        %08x..%08x  %7d bytes" % (bss, end, end - bss))
    r, _ = img.regs_at(CRT0_SETUP_THREAD, img.entry)
    ssz = r.get(A2)
    print("SetupThread(gp=%s, stack=%s, size=%s, args=%s, root=%s)" % tuple(
        _h(r.get(k)) for k in (A0, A1, A2, A3, T0)))
    r, _ = img.regs_at(CRT0_SETUP_HEAP, img.entry)
    print("SetupHeap(start=%s, size=%s)" % (_h(r.get(A0)), _h(r.get(A1))))
    top = EE_RAM - (ssz or 0)
    print("heap %08x..%08x (stack=-1 puts the %s-byte stack at the top of "
          "32 MB): %d bytes" % (end, top, _h(ssz), top - end))
    print("defaultPoolPreSize %d (0x%x) leaves %d bytes of heap" % (
        POOL_PRESIZE, POOL_PRESIZE, top - end - POOL_PRESIZE))
    print("sbrk %08x callers: %s" % (SBRK, " ".join(
        "%08x" % img.func_of(c) for c in img.callers(SBRK))))


# --------------------------------------------------------------------------
# 2. Libraries
# --------------------------------------------------------------------------

# Identified entry points: (address, name, evidence). '?' marks a guess.
LIBFUNCS = [
    (0x002790b8, "_start (crt0)", "entry; SetupThread/SetupHeap"),
    (0x0028bc28, "_InitSys (libkernl)", "crt0, before main"),
    (0x00134c70, "_init (static ctors)?", "crt0, before main"),
    (0x002b70f0, "main", "crt0 passes argc/argv from 0x0047ec80"),
    (0x002792e8, "sceGsResetGraph", "GS CSR reset 0x200, GsPutIMR"),
    (0x00279478, "sceGsGetGParam", "returns 0x0040e200"),
    (0x00279488, "sceGsResetPath", "VIF1_FBRST, GIF_CTRL, VIF1_FIFO"),
    (0x00279918, "sceGsPutDispEnv", "PMODE/DISPFB/DISPLAY writes"),
    (0x002799d8, "sceGsSyncV", "I_STAT VBLANK_S poll, CSR FIELD"),
    (0x00279a70, "sceGsSyncPath", "D1/D2 TADR/MADR printf strings"),
    (0x00279ee0, "sceDmaGetChan", "channel base table 0x003fe240"),
    (0x00279f08, "sceDmaReset", "D_CTRL/D_STAT/D_PCR"),
    (0x0027a07c, "sceDmaPutEnv?", "D_CTRL/D_PCR/D_SQWC/D_RBSR/D_RBOR"),
    (0x0027a1f8, "sceDmaPutStallAddr?", "D_STADR"),
    (0x0027a520, "libdma/libipu D_ENABLEW helper?", "D_ENABLER/W"),
    (0x0027a5d0, "libmpeg (first function)", "MPEG decoder strings "
     "0x0027a5d0..0x002825e8"),
    (0x0027f5c0, "libmpeg/libipu DMA setup", "AddDmacHandler(3 fromIPU)"),
    (0x0027f858, "libmpeg/libipu DMA setup", "AddDmacHandler(4 toIPU)"),
    (0x00282840, "libkernl syscall stub table", "0x00282840..0x002830dc"),
    (0x002830f0, "libkernl vsync wait", "I_STAT bit 2 spin"),
    (0x00283360, "sbrk", "EndOfHeap"),
    (0x00283a38, "libkernl helper thread start?", "CreateThread 0x00283960"),
    (0x00284dd8, "sceSifInitCmd", "SetDChain, AddDmacHandler(5 SIF0)"),
    (0x002854a8, "sceSifInitRpc", "sceSifInitCmd + 4 cmd handlers"),
    (0x002850c0, "sceSifAddCmdHandler", "4 calls from sceSifInitRpc"),
    (0x00285250, "sceSifSendCmd", "sceSifSetDma"),
    (0x00285be8, "sceSifBindRpc", "SIF cmd 0x80000009"),
    (0x00285db8, "sceSifCallRpc", "SIF cmd 0x8000000a"),
    (0x00285fa8, "sceSifCheckStatRpc", "polled before each call"),
    (0x00286498, "sceSifRpcLoop?", "SleepThread"),
    (0x00286b30, "fileio bind", "bind 0x80000001"),
    (0x00286dc8, "fileio reset/init?", "after the IOP reboot"),
    (0x00286e00, "sceOpen", "FILEIO fno 0"),
    (0x00287088, "sceClose", "FILEIO fno 1"),
    (0x00287208, "sceLseek", "FILEIO fno 4"),
    (0x00287440, "sceRead", "FILEIO fno 2"),
    (0x002876a0, "sceWrite", "FILEIO fno 3"),
    (0x00287960, "sceIoctl", "FILEIO fno 5"),
    (0x00289bb8, "sceSifInitIopHeap", "bind 0x80000003"),
    (0x00289c40, "sceSifAllocIopHeap", "IOPHEAP fno 1"),
    (0x00289d30, "sceSifFreeIopHeap", "IOPHEAP fno 2"),
    (0x00289dc8, "sceSifLoadIopHeap", "IOPHEAP fno 3"),
    (0x0028a108, "loadfile bind", "bind 0x80000006"),
    (0x0028ab08, "sceSifLoadModule", "LOADFILE fno 0 via 0x0028a8e0"),
    (0x0028afd0, "sceSifSyncIop", "sceSifGetReg"),
    (0x0028b008, "sceSifRebootIop", "'rom0:UDNL ' + image"),
    (0x0028b268, "libkernl kernel patch install", "Copy/SetSyscall"),
    (0x0028b9a0, "DI", "around I_STAT/SIF work"),
    (0x0028b9e8, "EI", ""),
    (0x0028c860, "sceCdSearchFile", "bind 0x80000597, 0x12c send"),
    (0x0028cb98, "libcdvd NCMD bind", "bind 0x80000595"),
    (0x0028ceb0, "libcdvd SCMD bind", "bind 0x80000593"),
    (0x0028d0d0, "sceCdInit", "bind 0x80000592"),
    (0x0028d3b0, "sceCdDiskReady?", "bind 0x8000059a"),
    (0x0028d5a8, "libcdvd 0x8000059c user?", "bind 0x8000059c"),
    (0x0028d7b0, "sceCdRead", "NCMD fno 1, 0x18 send, nowait"),
    (0x0028de70, "sceCdSt* stream command?", "NCMD fno 9, 0x14 send"),
    (0x0028da28, "sceCdMmode?", "SCMD; Alchemy passes 1 or 2"),
    (0x0028e0f0, "scePadInit", "bind 0x80000100 / 0x80000101"),
    (0x0028f458, "sceSdRemoteInit", "bind 0x80000701"),
    (0x0028f598, "sceSdRemote", "libsdr, cmd 0x80xx"),
    (0x0028f858, "sceMcInit", "bind 0x80000400, fno 0xfe"),
    (0x00291070, "sceMtapInit", "bind 0x80000901..905"),
    (0x0029ee74, "strlen", ""),
    (0x00188c40, "Alchemy loadIRX", "sonyModulePath from ALCHEMY.INI"),
    (0x00188d50, "Alchemy IOP init", "RebootIop/InitRpc/CdInit"),
    (0x00190380, "Alchemy PS2 input driver init", "sio2man/padman"),
    (0x00240d00, "Alchemy VU microcode manager init", "ucode table"),
    (0x00242060, "Alchemy PS2 display init", "sceGsResetGraph per mode"),
    (0x00245a20, "Alchemy DMA handler install", "AddDmacHandler 0/1/2"),
    (0x00246090, "Alchemy DMA kick", "D0/D1/D2 CHCR/QWC/TADR"),
    (0x00261f30, "Alchemy render thread start", "ThreadParam 0x003fcc50"),
    (0x002b13d0, "game IOP boot", "IOPRP271.IMG, CdInit, IopHeap"),
    (0x002b1f70, "game loadIRX (retry loop)", "sceSifLoadModule"),
    (0x002b6b30, "game subsystem init", "MC IRX, sound init"),
    (0x002b6c80, "game frame step?", "calls the sound tick"),
    (0x002fddb0, "game sound init (Winky)", "6 IRX + bind 0x80006500"),
    (0x002fdbd0, "Winky RPC send", "fno = packed command"),
    (0x002fd830, "Winky data upload", "sceSifSetDma + RPC"),
    (0x002fe4d0, "sound tick", "music stream, SE, Winky state"),
    (0x003bb040, "game PSS movie player", "libmpeg + GIF DMA + SyncV"),
    (0x003d8720, "game GIF chain kick", "D2_TADR/QWC, CHCR=0x105"),
]


def sec_libs(img):
    print("== 2. Libraries ==")
    raw = img.data
    for key in (b"PsIIlib", b"[MPEG ERROR]", b"libmtap: bind",
                b"Intrinsic Alchemy", b"libpng error"):
        i = 0
        while True:
            i = raw.find(key, i)
            if i < 0:
                break
            t = raw[i:i + 48].split(b"\0")[0].decode("latin-1")
            print("  %08x %r" % (i - img.off0 + img.va0, t))
            i += len(key)
    print("identified functions (callers = direct jal sites):")
    for a, n, ev in LIBFUNCS:
        print("  %08x %-36s %4d  %s" % (a, n, len(img.callers(a)), ev))


# --------------------------------------------------------------------------
# 6. Threads, interrupts, frame
# --------------------------------------------------------------------------

CREATE_THREAD = 0x00282a60
ADD_INTC = 0x00282940
ADD_DMAC = (0x00282970, 0x00282980)
SET_ALARM = 0x002829e0
GS_RESET_GRAPH = 0x002792e8
GS_SYNCV = 0x002799d8
INTC = {0: "GS", 1: "SBUS", 2: "VBLANK_S", 3: "VBLANK_E", 4: "VIF0",
        5: "VIF1", 6: "VU0", 7: "VU1", 8: "IPU", 9: "TIM0", 10: "TIM1",
        11: "TIM2", 12: "TIM3", 13: "SFIFO", 14: "VU0WD"}
DMAC = {0: "VIF0", 1: "VIF1", 2: "GIF", 3: "fromIPU", 4: "toIPU",
        5: "SIF0", 6: "SIF1", 7: "SIF2", 8: "fromSPR", 9: "toSPR"}


def thread_param(img, site):
    """(entry, stack, size, gp, priority) of the ThreadParam a CreateThread
    call passes, when the walk to the call can see it: a struct built on
    the stack (a0 = sp + N), or one copied from a static template (the
    template is read instead)."""
    r, stack = img.regs_at(site)
    p = r.get(A0)
    if p is None:
        return None
    if p >= STACK_TOP - 0x10000:
        vals = tuple(stack.get(p + 4 * k) for k in range(1, 6))
        if any(v is not None for v in vals):
            return vals
    # a template copied in with lq/sq: look for one in the function
    for a, v, k in img.refs():
        if img.func_of(a) == img.func_of(site) and k == "addr" and \
                img.has(v) and img.region(img.u32(v + 4)) == "text":
            return tuple(img.u32(v + 4 * k2) for k2 in range(1, 6))
    return None


def sec_threads(img):
    print("== 6. Threads, interrupts, frame ==")
    print("CreateThread sites (entry, stack, size, gp, priority):")
    for c in img.callers(CREATE_THREAD):
        tp = thread_param(img, c)
        print("  %08x in %08x  %s" % (c, img.func_of(c), " ".join(
            _h(x) for x in tp) if tp else "(parameters set at run time)"))
    print("AddIntcHandler (cause, handler):")
    for c, f, r in call_args(img, ADD_INTC, (A0, A1)):
        print("  %08x in %08x  %s %s" % (c, f, INTC.get(r[A0], _h(r[A0])),
                                         _h(r[A1])))
    print("AddDmacHandler (channel, handler):")
    for t in ADD_DMAC:
        for c, f, r in call_args(img, t, (A0, A1)):
            print("  %08x in %08x  %s %s" % (c, f, DMAC.get(r[A0], _h(r[A0])),
                                             _h(r[A1])))
    print("  (00245a20 passes the channel in s2: 1 -> 00245550, "
          "2 -> 002456f0, 0 -> 002454f0; its compares at 00245afc..00245b5c)")
    print("SetAlarm (handler):")
    for c, f, r in call_args(img, SET_ALARM, (A1,)):
        print("  %08x in %08x  handler %s" % (c, f, _h(r[A1])))
    print("sceGsResetGraph(mode, interlace, omode, ffmd) sites:")
    for c, f, r in call_args(img, GS_RESET_GRAPH, (A0, A1, A2, A3)):
        print("  %08x in %08x  %s" % (c, f, " ".join(_h(r[k]) for k in
                                                    (A0, A1, A2, A3))))
    print("sceGsSyncV callers: %s" % " ".join(
        "%08x" % img.func_of(c) for c in img.callers(GS_SYNCV)))
    print("Alchemy display init 00242060 callers (mode, colour bits, "
          "z bits):")
    for c, f, r in call_args(img, 0x00242060, (A0, A1, A2)):
        print("  %08x in %08x  %s" % (c, f, " ".join(_h(r[k]) for k in
                                                    (A0, A1, A2))))


SECTIONS = ["memory", "syscalls", "libs", "iop", "hw", "vu", "threads"]


def summary(img, f):
    """One line per fact about the function at `f`: size, its callers, the
    functions it calls (with syscall names for stubs), the strings it loads."""
    end = img.func_end(f)
    stubs = dict((fn, n) for _s, n, fn in syscall_sites(img))
    print("function %08x..%08x (%d bytes), %d callers: %s" % (
        f, end, end - f, len(img.callers(f)),
        " ".join("%08x" % img.func_of(c) for c in img.callers(f)[:12])))
    for a in range(f, end, 4):
        w = img.u32(a)
        if w >> 26 == 3:
            t = (a & 0xf0000000) | ((w & 0x03ffffff) << 2)
            n = stubs.get(t)
            print("  %08x call %08x%s" % (a, t, "  [%s]" % SYSCALLS.get(n, n)
                                          if n is not None else ""))
    for a, v, k in img.refs():
        if f <= a < end:
            s = img.cstr(v)
            if s and len(s) >= 3:
                print("  %08x %s 0x%08x %r" % (a, k, v, s))
            elif v >> 24 in (0x10, 0x11, 0x12):
                print("  %08x %s 0x%08x (hw)" % (a, k, v))


def call_args(img, target, regs=(A0, A1, A2, A3, T0, T1, T2, T3)):
    """[(site, func, {reg: value})] for every direct call to `target`."""
    out = []
    for c in img.callers(target):
        r, _ = img.regs_at(c)
        out.append((c, img.func_of(c), dict((k, r.get(k)) for k in regs)))
    return out


def dis(img, a, n=1):
    for i in range(n):
        w = img.u32(a + 4 * i)
        print("  %08x  %08x  %s" % (a + 4 * i, w,
                                     mipsdis.decode(w, a + 4 * i)[0]))


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("sections", nargs="*")
    ap.add_argument("--xref", type=lambda s: int(s, 0))
    ap.add_argument("--callers", type=lambda s: int(s, 0))
    ap.add_argument("--dis", type=lambda s: int(s, 0))
    ap.add_argument("--func", type=lambda s: int(s, 0))
    ap.add_argument("--args", type=lambda s: int(s, 0))
    ap.add_argument("--count", type=int, default=40)
    args = ap.parse_args()
    img = Image()
    if args.xref is not None:
        for a, v, k in img.xref(args.xref):
            print("%08x  in %08x  %s 0x%08x" % (a, img.func_of(a), k, v))
        return
    if args.callers is not None:
        for s in img.callers(args.callers):
            print("%08x  in %08x" % (s, img.func_of(s)))
        return
    if args.args is not None:
        for c, f, r in call_args(img, args.args):
            print("%08x in %08x  %s" % (c, f, " ".join(
                "%s=%s" % (REG[k], _h(v)) for k, v in sorted(r.items()))))
        return
    if args.func is not None:
        summary(img, img.func_of(args.func))
        return
    if args.dis is not None:
        dis(img, args.dis, args.count)
        return
    secs = args.sections or SECTIONS
    for s in secs:
        globals()["sec_" + s](img)
        print()




if __name__ == "__main__":
    main()
