#!/usr/bin/env python3
r"""IOP module (IRX) reader and disassembler, for the sound HLE (docs/ygo/sound.md).

An IRX is a relocatable MIPS R3000A ELF of type 0xff80 with a `.iopmod`
section (module id, entry, gp, sizes, name). It imports other modules'
functions through *stub tables* in .text:

    0x41e00000  0  version  name[8]  { jr ra ; addiu zero,zero,ORDINAL }...  0 0

and exports its own with a table that starts with 0x41c00000. This tool
parses all of that, applies the relocations (load base 0 by default, so the
addresses match the ELF's section addresses), names import stubs
`library.function` from the standard Sony ordinal tables below, and prints
a disassembly with jal targets, lui/addiu constants and strings resolved.

    python3 -I tools/irxdis.py SNDCTLTX              # summary: iopmod, imports, exports
    python3 -I tools/irxdis.py SNDCTLTX --dis 0x51c --count 80
    python3 -I tools/irxdis.py SNDCTLTX --func 0x51c # to the jr ra that ends it
    python3 -I tools/irxdis.py SNDCTLTX --all > /tmp/x.s  # whole .text
    python3 -I tools/irxdis.py SNDCTLTX --callers sceSifRegisterRpc
    python3 -I tools/irxdis.py SNDCTLTX --xref 0x2a10      # who forms an address

A module name is looked up in the disc's IRX directory (found the way
tools/ygo_disc.py finds the disc); a path works too. Stdlib only.

The ordinal tables are the public ones (ps2sdk's export tables, which match
Sony's for these libraries). The modular-synth libraries (modhsyn, modmidi,
modsein) are not in ps2sdk; their names here come from what each exported
function does in the module itself (see docs/ygo/sound.md) and are marked
with a trailing `?` where the name is a reading of the code, not a record.
"""
import argparse
import os
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import mipsdis  # noqa: E402

try:
    import ygo_disc  # noqa: E402
    IRX_DIR = os.path.join(ygo_disc.DISC, "IRX")
except Exception:  # pragma: no cover - no disc
    IRX_DIR = "."

REG = mipsdis.REG


def _t(start, names):
    return {start + i: n for i, n in enumerate(names) if n}


# library -> {ordinal: name}. 0..3 are module start/init/shutdown/reserved.
ORDINALS = {
    "loadcore": _t(3, [
        "GetLoadcoreInternalData", "FlushIcache", "FlushDcache",
        "RegisterLibraryEntries", "ReleaseLibraryEntries", "LinkImports",
        "UnlinkImports", "RegisterNonAutoLinkEntries",
        "QueryLibraryEntryTable", "QueryBootMode", "RegisterBootMode",
        "SetNonAutoLinkFlag", "UnsetNonAutoLinkFlag", "LinkModule",
        "UnlinkModule", "", "", "RegisterPostBootCallback",
        "SetRebootTimeLibraryHandlingMode"]),
    "sysmem": _t(4, [
        "AllocSysMemory", "FreeSysMemory", "QueryMemSize",
        "QueryMaxFreeMemSize", "QueryTotalFreeMemSize",
        "QueryBlockTopAddress", "QueryBlockSize", "", "", "",
        "Kprintf", "KprintfSet"]),
    "intrman": _t(4, [
        "RegisterIntrHandler", "ReleaseIntrHandler", "EnableIntr",
        "DisableIntr", "CpuDisableIntr", "CpuEnableIntr",
        "intrman_syscall_04", "intrman_syscall_08",
        "CpuGetICTRL", "CpuEnableICTRL", "intrman_syscall_0C", "",
        "", "CpuSuspendIntr", "CpuResumeIntr", "CpuSuspendIntr2?",
        "CpuResumeIntr2?", "", "QueryIntrContext", "QueryIntrStack",
        "iCatchMultiIntr", "", "", "SetNewCtxCb", "ResetNewCtxCb",
        "SetShouldPreemptCb", "ResetShouldPreemptCb"]),
    "sysclib": _t(4, [
        "setjmp", "longjmp", "toupper", "tolower", "look_ctype_table",
        "get_ctype_table", "memchr", "memcmp", "memcpy", "memmove",
        "memset", "bcmp", "bcopy", "bzero", "prnt", "sprintf", "strcat",
        "strchr", "strcmp", "strcpy", "strcspn", "index", "rindex",
        "strlen", "strncat", "strncmp", "strncpy", "strpbrk", "strrchr",
        "strspn", "strstr", "strtok", "strtol", "atob", "strtoul", "",
        "wmemcopy", "wmemset", "vsprintf", "strtok_r"]),
    "stdio": _t(4, ["printf", "getchar", "putchar", "puts", "gets",
                    "fdprintf", "fdgetc", "fdputc", "fdputs", "fdgets",
                    "vfdprintf"]),
    "thbase": _t(4, [
        "CreateThread", "DeleteThread", "StartThread", "StartThreadArgs",
        "ExitThread", "ExitDeleteThread", "TerminateThread",
        "iTerminateThread", "DisableDispatchThread",
        "EnableDispatchThread", "ChangeThreadPriority",
        "iChangeThreadPriority", "RotateThreadReadyQueue",
        "iRotateThreadReadyQueue", "ReleaseWaitThread",
        "iReleaseWaitThread", "GetThreadId", "CheckThreadStack",
        "ReferThreadStatus", "iReferThreadStatus", "SleepThread",
        "WakeupThread", "iWakeupThread", "CancelWakeupThread",
        "iCancelWakeupThread", "SuspendThread", "iSuspendThread",
        "ResumeThread", "iResumeThread", "DelayThread", "GetSystemTime",
        "SetAlarm", "iSetAlarm", "CancelAlarm", "iCancelAlarm",
        "USec2SysClock", "SysClock2USec", "GetSystemStatusFlag",
        "GetThreadCurrentPriority", "GetSystemTimeLow",
        "ReferSystemStatus", "ReferThreadRunStatus",
        "GetThreadStackFreeSize", "GetThreadmanIdList"]),
    "thsemap": _t(4, ["CreateSema", "DeleteSema", "SignalSema",
                      "iSignalSema", "WaitSema", "PollSema", "",
                      "ReferSemaStatus", "iReferSemaStatus"]),
    "thevent": _t(4, ["CreateEventFlag", "DeleteEventFlag", "SetEventFlag",
                      "iSetEventFlag", "ClearEventFlag", "iClearEventFlag",
                      "WaitEventFlag", "PollEventFlag", "",
                      "ReferEventFlagStatus", "iReferEventFlagStatus"]),
    "thmsgbx": _t(4, ["CreateMbx", "DeleteMbx", "SendMbx", "iSendMbx",
                      "ReceiveMbx", "PollMbx", "", "ReferMbxStatus",
                      "iReferMbxStatus"]),
    "timrman": _t(4, [
        "AllocHardTimer", "ReferHardTimer", "FreeHardTimer",
        "SetTimerMode", "GetTimerStatus", "SetTimerCounter",
        "GetTimerCounter", "SetTimerCompare", "GetTimerCompare",
        "SetHoldMode", "GetHoldMode", "GetHoldReg", "GetHardTimerIntrCode",
        "SetTimerHandler", "SetOverflowHandler", "SetupHardTimer",
        "StartHardTimer", "StopHardTimer"]),
    "sifman": _t(4, [
        "sceSifDma2Init", "sceSifInit", "sceSifSetDChain", "sceSifSetDma",
        "sceSifDmaStat", "sceSifSetMSFlag", "sceSifGetMSFlag",
        "sceSifSetSMFlag", "sceSifGetSMFlag", "sceSifSetMainAddr",
        "sceSifGetMainAddr", "sceSifSetSubAddr", "sceSifGetSubAddr",
        "sceSifIntrMain", "sceSifCheckInit", "sceSifSetDmaIntrHandler",
        "sceSifResetDmaIntrHandler", "sceSifSetDmaIntr"]),
    "sifcmd": _t(4, [
        "sceSifInitCmd", "sceSifExitCmd", "sceSifGetSreg", "sceSifSetSreg",
        "sceSifSetCmdBuffer", "sceSifSetSysCmdBuffer",
        "sceSifAddCmdHandler", "sceSifRemoveCmdHandler", "sceSifSendCmd",
        "isceSifSendCmd", "sceSifInitRpc", "sceSifBindRpc",
        "sceSifCallRpc", "sceSifRegisterRpc", "sceSifCheckStatRpc",
        "sceSifSetRpcQueue", "sceSifGetNextRequest", "sceSifExecRequest",
        "sceSifRpcLoop", "sceSifGetOtherData", "sceSifRemoveRpc",
        "sceSifRemoveRpcQueue", "sceSifSetSif1CB", "sceSifClearSif1CB",
        "sceSifSendCmdIntr", "isceSifSendCmdIntr"]),
    "ioman": _t(4, ["open", "close", "read", "write", "lseek", "ioctl",
                    "remove", "mkdir", "rmdir", "dopen", "dclose", "dread",
                    "getstat", "chstat", "format", "", "AddDrv", "DelDrv"]),
    "libsd": _t(2, [
        "sceSdQuit", "", "sceSdInit", "sceSdSetParam", "sceSdGetParam",
        "sceSdSetSwitch", "sceSdGetSwitch", "sceSdSetAddr", "sceSdGetAddr",
        "sceSdSetCoreAttr", "sceSdGetCoreAttr", "sceSdNote2Pitch",
        "sceSdPitch2Note", "sceSdProcBatch", "sceSdProcBatchEx",
        "sceSdVoiceTrans", "sceSdBlockTrans", "sceSdVoiceTransStatus",
        "sceSdBlockTransStatus", "sceSdSetTransCallback",
        "sceSdSetIRQCallback", "sceSdSetEffectAttr", "sceSdGetEffectAttr",
        "sceSdClearEffectWorkArea", "sceSdSetTransIntrHandler",
        "sceSdSetSpu2IntrHandler", "sceSdGetTransIntrHandlerArgument",
        "sceSdGetSpu2IntrHandlerArgument", "sceSdStopTrans",
        "sceSdCleanEffectWorkArea", "sceSdSetEffectMode",
        "sceSdSetEffectModeParams"]),
    # Sony's modular synthesizer. Not in ps2sdk: read from the modules'
    # export tables and what each entry does (docs/ygo/sound.md, "IOP
    # modules"). `?` = name inferred.
    "modhsyn": _t(4, [
        "sceHSyn_Init?", "sceHSyn_ATick?", "sceHSyn_Load?",
        "sceHSyn_VoiceTrans?", "sceHSyn_SetReservVoice?",
        "sceHSyn_SetEffectAttr?", "sceHSyn_SetVolume?",
        "sceHSyn_GetVolume?", "sceHSyn_SetOutputMode?",
        "sceHSyn_SetDebugInfoBuffer?", "sceHSyn_GetChStat?",
        "sceHSyn_SetVoiceStatBuffer?", "sceHSyn_SetVolumeEx?",
        "sceHSyn_SESetMaxVoices?", "sceHSyn_SEAllNoteOff?",
        "sceHSyn_SEAllSoundOff?", "sceHSyn_SERetrieveVoiceNumberByID?",
        "sceHSyn_MsgInit?", "sceHSyn_MsgSet?", "sceHSyn_GetReservVoice?",
        "sceHSyn_GetOutputMode?", "sceHSyn_Unload?",
        "sceHSyn_ResetAllControler?"]),
    "modmidi": _t(4, [
        "sceMidi_Init?", "sceMidi_ATick?", "sceMidi_Load?",
        "sceMidi_SelectSong?", "sceMidi_SongPlaySwitch?",
        "sceMidi_SongSetVolume?", "sceMidi_SongVolumeChange?",
        "sceMidi_SongSetAbsoluteTempo?", "sceMidi_SongSetRelativeTempo?",
        "sceMidi_SongSetLocation?", "sceMidi_SelectMidi?",
        "sceMidi_MidiPlaySwitch?", "sceMidi_MidiSetLocation?",
        "sceMidi_MidiSetVolume?", "sceMidi_MidiVolumeChange?",
        "sceMidi_MidiSetAbsoluteTempo?", "sceMidi_MidiGetAbsoluteTempo?",
        "sceMidi_MidiSetRelativeTempo?", "sceMidi_MidiGetRelativeTempo?",
        "sceMidi_MidiSetUSecTempo?", "sceMidi_MidiGetUSecTempo?",
        "sceMidi_GetEnv?", "sceMidi_isInPlay?", "sceMidi_isDataEnd?",
        "sceMidi_SongPlaySwitch2?"]),
    "modsein": _t(4, [
        "sceSEIn_Init?", "sceSEIn_ATick?", "sceSEIn_Load?",
        "sceSEIn_NoteOn?", "sceSEIn_PitchOn?", "sceSEIn_NoteOff?",
        "sceSEIn_PitchOff?", "sceSEIn_Volume?", "sceSEIn_Panpot?",
        "sceSEIn_Pitch?", "sceSEIn_TimeVolume?", "sceSEIn_TimePanpot?",
        "sceSEIn_TimePitch?", "sceSEIn_MsgSet?", "sceSEIn_AllNoteOff?",
        "sceSEIn_AllSoundOff?", "sceSEIn_MakeNoteOn?"]),
}

RELOC = {0: "NONE", 2: "32", 4: "26", 5: "HI16", 6: "LO16",
         250: "MHI16", 251: "ADDEND"}

IMPORT_MAGIC = 0x41e00000
EXPORT_MAGIC = 0x41c00000
JR_RA = 0x03e00008


class Irx:
    def __init__(self, path, base=0):
        if not os.path.exists(path):
            cand = os.path.join(IRX_DIR, path.upper())
            if not cand.endswith(".IRX"):
                cand += ".IRX"
            path = cand
        self.path = path
        d = open(path, "rb").read()
        self.raw = d
        if d[:4] != b"\x7fELF":
            raise SystemExit("%s: not an ELF" % path)
        etype, mach = struct.unpack_from("<HH", d, 16)
        if etype != 0xff80 or mach != 8:
            raise SystemExit("%s: type 0x%x machine %d, not an IRX" %
                             (path, etype, mach))
        self.entry = struct.unpack_from("<I", d, 24)[0] + base
        shoff = struct.unpack_from("<I", d, 0x20)[0]
        shentsize, shnum, shstrndx = struct.unpack_from("<3H", d, 0x2e)
        secs = []
        for i in range(shnum):
            f = struct.unpack_from("<10I", d, shoff + i * shentsize)
            secs.append(dict(zip(("name", "type", "flags", "addr", "off",
                                  "size", "link", "info", "align",
                                  "entsize"), f)))
        st = secs[shstrndx]
        for s in secs:
            p = st["off"] + s["name"]
            s["name"] = d[p:d.index(b"\0", p)].decode()
        self.secs = secs
        self.base = base
        # memory image: every allocated section at its address
        top = max(s["addr"] + s["size"] for s in secs if s["flags"] & 2)
        self.size = top
        mem = bytearray(top)
        for s in secs:
            if s["flags"] & 2 and s["type"] != 8:
                mem[s["addr"]:s["addr"] + s["size"]] = \
                    d[s["off"]:s["off"] + s["size"]]
        self.text = next(s for s in secs if s["name"] == ".text")
        self.relocs = {}          # address -> type
        for s in secs:
            if s["type"] == 9:    # SHT_REL
                for i in range(s["size"] // 8):
                    off, info = struct.unpack_from("<2I", d, s["off"] + 8 * i)
                    self.relocs[off] = info & 0xff
        self._relocate(mem, base)
        self.mem = bytes(mem)
        self._iopmod()
        self._imports()
        self._exports()
        self.funcs = self._functions()

    # -- loading -------------------------------------------------------
    def _relocate(self, mem, base):
        """Apply REL relocations for a load at `base` (pairs HI16 with the
        next LO16, as the IOP loader does)."""
        if base == 0:
            return
        items = sorted(self.relocs.items())
        pend = []
        for off, typ in items:
            w = struct.unpack_from("<I", mem, off)[0]
            if typ == 2:
                w = (w + base) & 0xffffffff
            elif typ == 4:
                w = (w & 0xfc000000) | (((w & 0x3ffffff) + (base >> 2)) & 0x3ffffff)
            elif typ == 5:
                pend.append(off)
                continue
            elif typ == 6:
                lo = w & 0xffff
                lo = lo - 0x10000 if lo & 0x8000 else lo
                for h in pend:
                    hw = struct.unpack_from("<I", mem, h)[0]
                    v = ((hw & 0xffff) << 16) + lo + base
                    hi = ((v + 0x8000) >> 16) & 0xffff
                    struct.pack_into("<I", mem, h, (hw & 0xffff0000) | hi)
                pend = []
                w = (w & 0xffff0000) | ((lo + base) & 0xffff)
            struct.pack_into("<I", mem, off, w)

    def _iopmod(self):
        s = next((s for s in self.secs if s["name"] == ".iopmod"), None)
        self.modinfo = {}
        if not s:
            return
        d = self.raw[s["off"]:s["off"] + s["size"]]
        mid, start, gp, ts, ds, bs = struct.unpack_from("<6I", d, 0)
        ver = struct.unpack_from("<H", d, 24)[0]
        name = d[26:].split(b"\0")[0].decode("latin-1")
        self.modinfo = dict(id=mid, start=start, gp=gp, text=ts, data=ds,
                            bss=bs, version=ver, name=name)

    def word(self, a):
        return struct.unpack_from("<I", self.mem, a)[0]

    def _imports(self):
        self.imports = {}         # stub address -> "lib.name"
        self.import_tabs = []     # (addr, lib, version, [(ord, addr)])
        t0, t1 = self.text["addr"], self.text["addr"] + self.text["size"]
        a = t0
        while a < t1 - 20:
            if self.word(a) == IMPORT_MAGIC and self.word(a + 4) == 0:
                ver = self.word(a + 8) & 0xffff
                lib = self.mem[a + 12:a + 20].split(b"\0")[0].decode("latin-1")
                p, ents = a + 20, []
                while p < t1 and self.word(p) == JR_RA:
                    nxt = self.word(p + 4)
                    if nxt >> 16 != 0x2400:
                        break
                    o = nxt & 0xffff
                    ents.append((o, p))
                    nm = ORDINALS.get(lib, {}).get(o, "%s_%d" % (lib, o))
                    self.imports[p] = "%s.%s" % (lib, nm)
                    p += 8
                self.import_tabs.append((a, lib, ver, ents))
                a = p
                continue
            a += 4

    def _exports(self):
        self.exports = []         # (table addr, lib, version, [(ord, func)])
        self.export_names = {}
        t0, t1 = self.text["addr"], self.size
        a = t0
        while a < t1 - 20:
            if self.word(a) == EXPORT_MAGIC and self.word(a + 4) == 0:
                ver = self.word(a + 8) & 0xffff
                lib = self.mem[a + 12:a + 20].split(b"\0")[0].decode("latin-1")
                p, ents, o = a + 20, [], 0
                # entry 0 (the module's start) may be a null pointer
                while p < t1 and (self.word(p) or o == 0):
                    f = self.word(p)
                    if f >= self.size:
                        break
                    ents.append((o, f))
                    if o >= 4:
                        nm = ORDINALS.get(lib, {}).get(o, "%s_%d" % (lib, o))
                        self.export_names.setdefault(f, "export:%s" % nm)
                    o += 1
                    p += 4
                self.exports.append((a, lib, ver, ents))
                a = p
                continue
            a += 4

    def _functions(self):
        t0, t1 = self.text["addr"], self.text["addr"] + self.text["size"]
        fs = {self.entry, t0}
        for a in range(t0, t1, 4):
            w = self.word(a)
            if w >> 26 == 3:
                fs.add((w & 0x3ffffff) << 2)
            if w == JR_RA and a + 8 < t1:
                fs.add(a + 8)
        for _a, _l, _v, ents in self.exports:
            for _o, f in ents:
                fs.add(f)
        fs = {f for f in fs if t0 <= f < t1 and f not in self.imports}
        return sorted(fs)

    # -- naming --------------------------------------------------------
    def label(self, a):
        if a in self.imports:
            return self.imports[a]
        if a in self.export_names:
            return self.export_names[a]
        if a == self.entry:
            return "_start"
        return None

    def string_at(self, a):
        if not (0 <= a < self.size):
            return None
        end = self.mem.find(b"\0", a)
        if end < 0 or end - a < 3 or end - a > 200:
            return None
        s = self.mem[a:end]
        if all(32 <= c < 127 or c in (9, 10) for c in s):
            return s.decode().replace("\n", "\\n")
        return None

    # -- disassembly ---------------------------------------------------
    def lines(self, start, end):
        """Yield (addr, word, text, comment) with a register tracker for
        lui/addiu/ori constants (reset at every function start)."""
        regs, sym = {}, {}
        fset = set(self.funcs)
        for a in range(start, end, 4):
            if a in fset:
                regs, sym = {}, {}
            w = self.word(a)
            text, tgt = mipsdis.decode(w, a, self)
            op = w >> 26
            rs, rt = (w >> 21) & 31, (w >> 16) & 31
            imm = w & 0xffff
            simm = imm - 0x10000 if imm & 0x8000 else imm
            cmt = []
            if op == 0x0f:
                regs[rt] = imm << 16
            elif op == 0x09 and rs in regs:          # addiu
                v = (regs[rs] + simm) & 0xffffffff
                regs[rt] = v
                cmt.append("=0x%x" % v)
            elif op == 0x0d and rs in regs:          # ori
                v = regs[rs] | imm
                regs[rt] = v
                cmt.append("=0x%x" % v)
            elif 0x20 <= op <= 0x2e and rs in regs:  # loads/stores
                v = (regs[rs] + simm) & 0xffffffff
                cmt.append("[0x%x]" % v)
                if op in (0x20, 0x21, 0x23, 0x24, 0x25):
                    regs.pop(rt, None)
            elif 0x20 <= op <= 0x2e and rs in sym:   # table[reg] access
                c, r = sym[rs]
                cmt.append("[0x%x+%s]" % ((c + simm) & 0xffffffff, r))
                if op in (0x20, 0x21, 0x23, 0x24, 0x25):
                    regs.pop(rt, None)
                    sym.pop(rt, None)
            elif op == 0 and (w & 63) == 0x21 and (rs in regs) != (rt in regs):
                # `lui at,hi ; addu at,at,reg` -- a table indexed by reg
                c, r = (regs[rs], REG[rt]) if rs in regs else (regs[rt], REG[rs])
                sym[(w >> 11) & 31] = (c, r)
                regs.pop((w >> 11) & 31, None)
            elif op == 0x09 and rs == 0:
                regs[rt] = simm & 0xffffffff
            elif op == 0x0d and rs == 0:
                regs[rt] = imm
            else:
                # anything else writing rt/rd invalidates it
                if op == 0:
                    regs.pop((w >> 11) & 31, None)
                elif op not in (0x04, 0x05, 0x06, 0x07, 0x01, 0x02, 0x03) \
                        and not (0x28 <= op <= 0x2e):
                    regs.pop(rt, None)
            if cmt and "+" not in cmt[-1]:
                v = int(cmt[-1].strip("=[]"), 16)
                s = self.string_at(v)
                if s:
                    cmt.append('"%s"' % s)
            r = self.relocs.get(a)
            if r is not None:
                cmt.append("R_%s" % RELOC.get(r, r))
            yield a, w, text, " ".join(cmt)

    def print_range(self, start, end, out=sys.stdout):
        tgts = set()
        for a in range(start, end, 4):
            _t, tg = mipsdis.decode(self.word(a), a, None)
            if tg is not None and start <= tg < end:
                tgts.add(tg)
        fset = set(self.funcs)
        for a, w, text, cmt in self.lines(start, end):
            if a in fset:
                lab = self.label(a)
                print("\n%s:" % (lab or "func_%04x" % a), file=out)
            mark = ">" if a in tgts else " "
            print("%s %05x  %08x  %-40s %s" % (mark, a, w, text,
                                                ("; " + cmt) if cmt else ""),
                  file=out)

    def func_end(self, a):
        t1 = self.text["addr"] + self.text["size"]
        nxt = next((f for f in self.funcs if f > a), t1)
        return nxt

    def callers(self, target):
        out = []
        for a in range(self.text["addr"], self.text["addr"] + self.text["size"], 4):
            w = self.word(a)
            if w >> 26 in (2, 3) and (w & 0x3ffffff) << 2 == target:
                out.append(a)
        return out

    def owner(self, a):
        best = None
        for f in self.funcs:
            if f <= a:
                best = f
            else:
                break
        return best

    def xref(self, value):
        out = []
        for a, _w, text, cmt in self.lines(self.text["addr"],
                                           self.text["addr"] + self.text["size"]):
            if ("=0x%x" % value) in cmt.split() or ("[0x%x]" % value) in cmt.split():
                out.append((a, text, cmt))
        return out

    def summary(self, out=sys.stdout):
        mi = self.modinfo
        print("%s: entry 0x%x" % (self.path, self.entry), file=out)
        if mi:
            print("  iopmod: name %r version 0x%04x id-info 0x%x gp 0x%x "
                  "text 0x%x data 0x%x bss 0x%x" % (
                      mi["name"], mi["version"], mi["id"], mi["gp"],
                      mi["text"], mi["data"], mi["bss"]), file=out)
        for s in self.secs:
            if s["name"]:
                print("  %-10s addr 0x%05x size 0x%05x" %
                      (s["name"], s["addr"], s["size"]), file=out)
        print("  %d relocations, %d functions" %
              (len(self.relocs), len(self.funcs)), file=out)
        for a, lib, ver, ents in self.exports:
            print("export table 0x%x: %s v0x%x, %d entries" %
                  (a, lib, ver, len(ents)), file=out)
            for o, f in ents:
                print("  %2d  0x%05x  %s" % (
                    o, f, ORDINALS.get(lib, {}).get(o, "")), file=out)
        for a, lib, ver, ents in self.import_tabs:
            print("import 0x%x: %s v0x%x" % (a, lib, ver), file=out)
            for o, p in ents:
                n = len(self.callers(p))
                print("  %2d  stub 0x%05x  %-40s %d call sites" % (
                    o, p, self.imports[p], n), file=out)


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("irx", help="module name (SNDCTLTX) or path")
    ap.add_argument("--base", type=lambda s: int(s, 0), default=0)
    ap.add_argument("--dis", type=lambda s: int(s, 0))
    ap.add_argument("--count", type=int, default=64)
    ap.add_argument("--func", type=lambda s: int(s, 0))
    ap.add_argument("--all", action="store_true")
    ap.add_argument("--callers", help="address or import name")
    ap.add_argument("--xref", type=lambda s: int(s, 0))
    ap.add_argument("--funcs", action="store_true", help="list functions")
    ap.add_argument("--strings", action="store_true")
    a = ap.parse_args()
    m = Irx(a.irx, a.base)
    if a.dis is not None:
        m.print_range(a.dis, a.dis + 4 * a.count)
    elif a.func is not None:
        m.print_range(a.func, m.func_end(a.func))
    elif a.all:
        m.print_range(m.text["addr"], m.text["addr"] + m.text["size"])
    elif a.callers:
        try:
            t = int(a.callers, 0)
        except ValueError:
            t = next(p for p, n in m.imports.items()
                     if n.endswith("." + a.callers) or n == a.callers)
        for s in m.callers(t):
            print("0x%05x  in func_%04x" % (s, m.owner(s) or 0))
    elif a.xref is not None:
        for s, text, cmt in m.xref(a.xref):
            print("0x%05x  %-36s %s" % (s, text, cmt))
    elif a.funcs:
        for f in m.funcs:
            print("0x%05x  %s  callers %d" % (f, m.label(f) or "",
                                              len(m.callers(f))))
    elif a.strings:
        p = 0
        while p < m.size:
            s = m.string_at(p)
            if s and len(s) >= 4:
                print("0x%05x  %s" % (p, s))
                p += len(s) + 1
            else:
                p += 1
    else:
        m.summary()


if __name__ == "__main__":
    main()
