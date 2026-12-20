"""Just enough ELF32 (little-endian MIPS) to lay a PS2 executable out in
memory: the PT_LOAD segments, the entry point and the .reginfo gp value."""
import struct


class Program(object):
    """The loaded image: one flat byte string from `base` to the end of the
    last segment's file bytes (.bss is not materialised)."""

    def __init__(self, path=None, data=None):
        if data is None:
            with open(path, "rb") as f:
                data = f.read()
        if data[:4] != b"\x7fELF":
            raise ValueError("not an ELF file")
        self.entry = struct.unpack_from("<I", data, 0x18)[0]
        phoff = struct.unpack_from("<I", data, 0x1c)[0]
        shoff = struct.unpack_from("<I", data, 0x20)[0]
        phentsize, phnum = struct.unpack_from("<2H", data, 0x2a)
        shentsize, shnum = struct.unpack_from("<2H", data, 0x2e)
        segs = []
        for i in range(phnum):
            p_type, off, vaddr, _pa, filesz, memsz, flags, _al = \
                struct.unpack_from("<8I", data, phoff + i * phentsize)
            if p_type == 1 and filesz:
                segs.append((vaddr, off, filesz, memsz, flags))
        if not segs:
            raise ValueError("no PT_LOAD segment with file bytes")
        self.segments = segs
        self.base = min(s[0] for s in segs)
        top = max(s[0] + s[2] for s in segs)
        self.mem_top = max(s[0] + s[3] for s in segs)
        img = bytearray(top - self.base)
        for vaddr, off, filesz, _m, _f in segs:
            img[vaddr - self.base:vaddr - self.base + filesz] = \
                data[off:off + filesz]
        self.image = bytes(img)
        self.end = top
        n = len(self.image) // 4
        self.words = struct.unpack("<%dI" % n, self.image[:n * 4])
        # gp from .reginfo (SHT_MIPS_REGINFO = 0x70000006): ri_gp_value is
        # the sixth word
        self.gp = 0
        for i in range(shnum):
            f = struct.unpack_from("<10I", data, shoff + i * shentsize)
            if f[1] == 0x70000006 and f[5] >= 24:
                self.gp = struct.unpack_from("<I", data, f[4] + 20)[0]

    def patch(self, addr, old, new):
        """another instruction at addr, which must hold `old`"""
        i = (addr - self.base) >> 2
        if not self.contains(addr) or self.words[i] != old:
            raise ValueError("patch at %08x: not %08x there" % (addr, old))
        self.words = self.words[:i] + (new,) + self.words[i + 1:]

    def contains(self, addr):
        return self.base <= addr < self.end

    def word(self, addr):
        return self.words[(addr - self.base) >> 2]
