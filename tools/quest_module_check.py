"""Reads the Quest build's script modules as a second, independent view of the stock script graphs.

The Quest (Android, ARM64) build of the game ships every script it uses as `lib<asset>.so` beside the
engine, built from the same graphs as the Windows DLLs but by a different compiler, and with the full
symbol table kept: `execute_node_<id>` per node, `next_node` (the exit table), the node classes'
`<CLASS>::Execute` and the external functions' `funcdata_<hash>::paramnames`. This tool reads those
modules, from the user's own Quest APK, and writes per script:

  node  <node id>  <class or ->      every node with an execute_node body or a case in execute_node
  edge  <from>  <pin>  <to>          next_node's table, evaluated (pin `any` = taken for every pin)
  func  <hash>  <names>  <types>     an external function's parameter names and types (hashes)

Structure only: it reads names, node ids and the exit table, never Windows offsets or sizes.

The ARM64 decoder covers what clang -O0 emits for next_node and execute_node in the stock modules; an
instruction outside it ends that evaluation (no edge is guessed), and `--self-test` checks the decoder
against fixed encodings.

  python tools/quest_module_check.py --apk <EchoVR.apk | folder of lib*.so> --out quest_graphs.tsv
  python tools/quest_module_check.py --node-classes data/scripts/node_classes.tsv quest_graphs.tsv
  python tools/quest_module_check.py --compare a.tsv b.tsv
  python tools/quest_module_check.py --self-test

--node-classes compares the Quest class of each node with the PDB class in node_classes.tsv:
agreements, disagreements (exit 1) and nodes the PDB table leaves without a class that the Quest
module names. --compare diffs two dumps of this format (two builds, or a dump written from another
lift), exit 1 on any difference.

Python 3 standard library only. Nothing is written into the game folder or the APK.
"""
import argparse
import io
import os
import re
import struct
import sys
import zipfile

M64 = (1 << 64) - 1
PIN_ANY = "any"
SENTINEL = 0x5E7E5E7E5E7E5E7E
STACK = 0x7E0000000000
MAX_STEPS = 20000
LIB_NAME = re.compile(r"(?:^|/)lib([0-9a-f]{16})\.so$", re.I)


# ---------------------------------------------------------------------------------------------- ELF

class Elf:
    """The parts of an ELF64 little-endian shared object this tool needs: loadable segments, the
    .symtab functions and objects, and R_AARCH64_RELATIVE addends."""

    def __init__(self, data):
        if data[:4] != b"\x7fELF" or data[4] != 2 or data[5] != 1:
            raise ValueError("not an ELF64 little-endian file")
        self.data = data
        (phoff, shoff) = struct.unpack_from("<QQ", data, 0x20)
        (phentsize, phnum, shentsize, shnum) = struct.unpack_from("<HHHH", data, 0x36)
        self.segs = []
        for k in range(phnum):
            p_type, _, p_offset, p_vaddr, _, p_filesz, _, _ = struct.unpack_from("<IIQQQQQQ", data, phoff + k * phentsize)
            if p_type == 1:
                self.segs.append((p_vaddr, p_offset, p_filesz))
        secs = []
        for k in range(shnum):
            secs.append(struct.unpack_from("<IIQQQQIIQQ", data, shoff + k * shentsize))
        self.funcs = {}       # addr -> (name, size)
        self.objs = {}        # name -> (addr, size)
        self.relative = {}
        self.got = {}         # GOT slot -> imported symbol name
        for name_i, sh_type, _, _, off, size, link, _, _, entsize in secs:
            if sh_type == 2:  # SHT_SYMTAB
                stroff = secs[link][4]
                for p in range(off, off + size, entsize or 24):
                    st_name, st_info, _, st_shndx, st_value, st_size = struct.unpack_from("<IBBHQQ", data, p)
                    if not st_name or st_shndx == 0:
                        continue
                    name = self._cstr_at(stroff + st_name)
                    kind = st_info & 0xF
                    if kind == 2 and st_value:
                        self.funcs.setdefault(st_value, (name, st_size))
                    elif kind == 1:
                        self.objs.setdefault(name, (st_value, st_size))
            elif sh_type == 4:  # SHT_RELA
                dyn = secs[link] if link < len(secs) else None
                for p in range(off, off + size, entsize or 24):
                    r_offset, r_info, r_addend = struct.unpack_from("<QQq", data, p)
                    r_type, r_sym = r_info & 0xFFFFFFFF, r_info >> 32
                    if r_type == 1027:  # R_AARCH64_RELATIVE
                        self.relative[r_offset] = r_addend & M64
                    elif r_type in (1025, 1026) and r_sym and dyn is not None:  # GLOB_DAT, JUMP_SLOT
                        st_name = struct.unpack_from("<I", data, dyn[4] + r_sym * (dyn[9] or 24))[0]
                        self.got[r_offset] = self._cstr_at(secs[dyn[6]][4] + st_name)
        self.func_by_name = {}
        for a, (n, _) in sorted(self.funcs.items()):
            self.func_by_name.setdefault(n, a)

    def _cstr_at(self, off):
        end = self.data.find(b"\0", off)
        return self.data[off:end].decode("latin1")

    def file_off(self, va):
        for v, o, fs in self.segs:
            if v <= va < v + fs:
                return o + va - v
        return None

    def read(self, va, n):
        o = self.file_off(va)
        return b"\0" * n if o is None else self.data[o:o + n].ljust(n, b"\0")

    def u64(self, va):
        if va in self.relative:
            return self.relative[va]
        return struct.unpack("<Q", self.read(va, 8))[0]

    def callee_name(self, addr):
        """A call target's symbol: a defined function, or a PLT stub (adrp x16; ldr x17, [x16, #off])
        resolved through its GOT slot's relocation."""
        if addr in self.funcs:
            return self.funcs[addr][0]
        w0, w1 = struct.unpack("<II", self.read(addr, 8))
        op0, f0 = decode(w0, addr)
        op1, f1 = decode(w1, addr + 4)
        if op0 == "adr" and f0["rd"] == 16 and op1 == "mem" and f1["rn"] == 16 and f1["opc"] == 1:
            return self.got.get((f0["val"] + f1["off"]) & M64)
        return None

    def words(self, addr):
        """(address, instruction word) for one function."""
        _, size = self.funcs[addr]
        raw = self.read(addr, size)
        return [(addr + k, struct.unpack_from("<I", raw, k)[0]) for k in range(0, size - size % 4, 4)]


# -------------------------------------------------------------------------------- Itanium names

def nested_name(mangled):
    """['CLASS', 'Execute'] for _ZN5CLASS7ExecuteE..., [name] for _ZL<n>name..., None otherwise."""
    if mangled.startswith("_ZN"):
        p, parts = 3, []
        while p < len(mangled) and mangled[p].isdigit():
            q = p
            while mangled[q].isdigit():
                q += 1
            n = int(mangled[p:q])
            parts.append(mangled[q:q + n])
            p = q + n
        return parts if p < len(mangled) and mangled[p] == "E" else None
    m = re.match(r"_ZL?(\d+)", mangled)
    if m:
        n = int(m.group(1))
        return [mangled[m.end():m.end() + n]]
    return None


def node_class_name(mangled):
    """The node class a call target belongs to: `<CLASS>::...` with an upper-case class name
    (node and expression classes are spelled upper-case; value helpers such as actor_var_t and the
    EXECUTION_* runtime structs are not node classes)."""
    parts = nested_name(mangled)
    if not parts or len(parts) < 2:
        return None
    cls = parts[0]
    if not re.fullmatch(r"[A-Z0-9_]+", cls) or cls.startswith("EXECUTION_"):
        return None
    return cls


# ------------------------------------------------------------------------------------ A64 decoder

def _sx(v, bits):
    v &= (1 << bits) - 1
    return v - (1 << bits) if v >> (bits - 1) else v


def _bitmask_imm(n, immr, imms, bits):
    """DecodeBitMasks (logical immediate). None for a reserved encoding."""
    combined = (n << 6) | (~imms & 0x3F)
    if combined == 0:
        return None
    length = combined.bit_length() - 1
    size = 1 << length
    if size > bits:
        return None
    levels = size - 1
    s, r = imms & levels, immr & levels
    if s == levels:
        return None
    welem = (1 << (s + 1)) - 1
    welem = ((welem >> r) | (welem << (size - r))) & ((1 << size) - 1)
    out = 0
    for k in range(0, bits, size):
        out |= welem << k
    return out


COND = ("eq", "ne", "hs", "lo", "mi", "pl", "vs", "vc", "hi", "ls", "ge", "lt", "gt", "le", "al", "nv")


def decode(w, pc):
    """One instruction word -> (op, fields) for the subset this tool evaluates, else ("?", w).
    Register numbers are 0..31; `sp31` says whether 31 means SP (else the zero register)."""
    sf = w >> 31
    bits = 64 if sf else 32
    rd, rn = w & 31, (w >> 5) & 31
    # move wide
    if (w >> 23) & 0x3F == 0b100101:
        opc, hw, imm = (w >> 29) & 3, (w >> 21) & 3, (w >> 5) & 0xFFFF
        if opc in (0, 2, 3):
            return ({0: "movn", 2: "movz", 3: "movk"}[opc], dict(rd=rd, imm=imm, sh=hw * 16, bits=bits))
    # add / sub immediate
    if (w >> 23) & 0x3F == 0b100010:
        op, s = (w >> 30) & 1, (w >> 29) & 1
        imm = ((w >> 10) & 0xFFF) << (12 if (w >> 22) & 1 else 0)
        return ("subi" if op else "addi", dict(rd=rd, rn=rn, imm=imm, s=s, bits=bits))
    # add / sub shifted register
    if (w >> 24) & 0x1F == 0b01011 and not (w >> 21) & 1:
        op, s, shift, rm, imm6 = (w >> 30) & 1, (w >> 29) & 1, (w >> 22) & 3, (w >> 16) & 31, (w >> 10) & 0x3F
        return ("subr" if op else "addr", dict(rd=rd, rn=rn, rm=rm, s=s, shift=shift, amt=imm6, bits=bits))
    # add / sub extended register
    if (w >> 24) & 0x1F == 0b01011 and (w >> 21) & 1:
        op, s, rm, option, imm3 = (w >> 30) & 1, (w >> 29) & 1, (w >> 16) & 31, (w >> 13) & 7, (w >> 10) & 7
        return ("subx" if op else "addx", dict(rd=rd, rn=rn, rm=rm, s=s, option=option, amt=imm3, bits=bits))
    # logical shifted register
    if (w >> 24) & 0x1F == 0b01010:
        opc, shift, nflag, rm, imm6 = (w >> 29) & 3, (w >> 22) & 3, (w >> 21) & 1, (w >> 16) & 31, (w >> 10) & 0x3F
        return ("logr", dict(opc=opc, rd=rd, rn=rn, rm=rm, shift=shift, amt=imm6, neg=nflag, bits=bits))
    # logical immediate
    if (w >> 23) & 0x3F == 0b100100:
        opc, n, immr, imms = (w >> 29) & 3, (w >> 22) & 1, (w >> 16) & 0x3F, (w >> 10) & 0x3F
        imm = _bitmask_imm(n, immr, imms, bits)
        if imm is not None:
            return ("logi", dict(opc=opc, rd=rd, rn=rn, imm=imm, bits=bits))
    # conditional select (csel / csinc; cset is csinc zr, zr, invert(cond))
    if (w >> 21) & 0x3FF == 0b0011010100 and not (w >> 29) & 1:
        op2 = (w >> 10) & 3
        if op2 in (0, 1) and not (w >> 30) & 1:
            return ("csel" if op2 == 0 else "csinc",
                    dict(rd=rd, rn=rn, rm=(w >> 16) & 31, cond=(w >> 12) & 15, bits=bits))
    # bitfield move (sbfm / ubfm: sxtw, lsl, lsr, asr, uxtb ...)
    if (w >> 23) & 0x3F == 0b100110:
        opc = (w >> 29) & 3
        if opc in (0, 2):
            return ("sbfm" if opc == 0 else "ubfm", dict(rd=rd, rn=rn, immr=(w >> 16) & 0x3F, imms=(w >> 10) & 0x3F, bits=bits))
    # madd / msub (mul is madd with ra = zr)
    if (w >> 21) & 0x3FF == 0b0011011000 and not (w >> 15) & 1:
        return ("madd", dict(rd=rd, rn=rn, rm=(w >> 16) & 31, ra=(w >> 10) & 31, bits=bits))
    # branches
    if (w >> 26) == 0b000101:
        return ("b", dict(to=(pc + _sx(w & 0x3FFFFFF, 26) * 4) & M64))
    if (w >> 26) == 0b100101:
        return ("bl", dict(to=(pc + _sx(w & 0x3FFFFFF, 26) * 4) & M64))
    if (w >> 24) == 0b01010100 and not (w >> 4) & 1:
        return ("bcond", dict(to=(pc + _sx((w >> 5) & 0x7FFFF, 19) * 4) & M64, cond=w & 15))
    if (w >> 25) & 0x3F == 0b011010:
        return ("cbnz" if (w >> 24) & 1 else "cbz",
                dict(rt=w & 31, to=(pc + _sx((w >> 5) & 0x7FFFF, 19) * 4) & M64, bits=bits))
    if (w >> 25) & 0x3F == 0b011011:
        bit = ((w >> 31) << 5) | ((w >> 19) & 31)
        return ("tbnz" if (w >> 24) & 1 else "tbz",
                dict(rt=w & 31, bit=bit, to=(pc + _sx((w >> 5) & 0x3FFF, 14) * 4) & M64))
    if w & 0xFFFFFC1F == 0xD65F0000:
        return ("ret", dict(rn=rn))
    if w & 0xFFFFFC1F in (0xD63F0000, 0xD61F0000):
        return ("blr", dict(rn=rn))
    if w == 0xD503201F:
        return ("nop", {})
    # adr / adrp
    if (w >> 24) & 0x1F == 0b10000:
        imm = _sx(((w >> 5) & 0x7FFFF) << 2 | ((w >> 29) & 3), 21)
        if w >> 31:
            return ("adr", dict(rd=rd, val=((pc & ~0xFFF) + (imm << 12)) & M64))
        return ("adr", dict(rd=rd, val=(pc + imm) & M64))
    # loads / stores, general registers only (bit 26 = 0)
    if (w >> 27) & 7 == 0b111 and not (w >> 26) & 1:
        size, opc = w >> 30, (w >> 22) & 3
        kind = (w >> 24) & 3
        if kind == 1:   # unsigned offset
            return ("mem", dict(size=size, opc=opc, rt=w & 31, rn=rn, off=((w >> 10) & 0xFFF) << size, mode="off"))
        if kind == 0 and not (w >> 21) & 1:
            imm9 = _sx((w >> 12) & 0x1FF, 9)
            mode = {0: "off", 1: "post", 3: "pre"}.get((w >> 10) & 3)
            if mode:
                return ("mem", dict(size=size, opc=opc, rt=w & 31, rn=rn, off=imm9, mode=mode))
        if kind == 0 and (w >> 21) & 1 and (w >> 10) & 3 == 2:
            return ("memr", dict(size=size, opc=opc, rt=w & 31, rn=rn, rm=(w >> 16) & 31,
                                 option=(w >> 13) & 7, scaled=(w >> 12) & 1))
    if (w >> 24) & 0x3B == 0x18 and not (w >> 26) & 1:   # ldr (literal)
        opc = w >> 30
        if opc in (0, 1, 2):
            return ("ldrlit", dict(rt=w & 31, addr=(pc + _sx((w >> 5) & 0x7FFFF, 19) * 4) & M64,
                                   size={0: 2, 1: 3, 2: 2}[opc], signed=opc == 2))
    return ("?", dict(word=w))


# ---------------------------------------------------------------------------------- A64 evaluator

class Abort(Exception):
    pass


class Eval:
    """Runs a leaf -O0 function on concrete arguments. Returns x0, or None when it meets anything
    outside the decoded subset, a call, or an address outside the image."""

    def __init__(self, elf):
        self.elf = elf
        self.cache = {}
        self.cmp_watch = None
        self.cmp_seen = set()

    def code(self, start):
        if start not in self.cache:
            self.cache[start] = {a: decode(w, a) for a, w in self.elf.words(start)}
        return self.cache[start]

    def call(self, start, *args):
        try:
            return self._run(start, args)
        except Abort:
            return None

    def _run(self, start, args):
        elf, code = self.elf, self.code(start)
        R = [0] * 32
        for k, v in enumerate(args):
            R[k] = v & M64
        sp = [STACK]
        W = {}
        flags = [0, 0, 64]

        def rd(n, bits=64, sp31=False):
            if n == 31:
                v = sp[0] if sp31 else 0
            else:
                v = R[n]
            return v & (M64 if bits == 64 else 0xFFFFFFFF)

        def wr(n, v, bits=64, sp31=False):
            v &= M64 if bits == 64 else 0xFFFFFFFF
            if n == 31:
                if sp31:
                    sp[0] = v
                return
            R[n] = v

        def watch(a, b):
            if self.cmp_watch is not None:
                if a == self.cmp_watch:
                    self.cmp_seen.add(b & M64)
                elif b == self.cmp_watch:
                    self.cmp_seen.add(a & M64)

        def load(a, n):
            if a in W:
                return W[a][0] & ((1 << (8 * n)) - 1)
            if a < 0x100000000:
                if n == 8 and a in elf.relative:
                    return elf.relative[a]
                return int.from_bytes(elf.read(a, n), "little")
            raise Abort("load")

        def cond(c):
            a, b, bits = flags
            r = (a - b) & ((1 << bits) - 1)
            z, n = r == 0, bool(r >> (bits - 1))
            carry = a >= b
            v = (_sx(a, bits) - _sx(b, bits)) != _sx(r, bits)
            res = {0: z, 1: carry, 2: n, 3: v, 4: carry and not z, 5: n == v, 6: not z and n == v, 7: True}[c >> 1]
            return (not res) if (c & 1 and c != 15) else res

        def shifted(v, shift, amt, bits):
            mask = (1 << bits) - 1
            if shift == 0:
                return (v << amt) & mask
            if shift == 1:
                return (v & mask) >> amt
            if shift == 2:
                return (_sx(v, bits) >> amt) & mask
            return ((v >> amt) | (v << (bits - amt))) & mask

        def extended(v, option, amt, bits):
            width = (8, 16, 32, 64)[option & 3]
            v &= (1 << width) - 1
            if option & 4:
                v = _sx(v, width)
            return (v << amt) & ((1 << bits) - 1)

        pc, steps = start, 0
        while True:
            steps += 1
            if steps > MAX_STEPS:
                raise Abort("steps")
            ins = code.get(pc)
            if ins is None:
                raise Abort("pc")
            op, f = ins
            nxt = pc + 4
            if op == "ret":
                return R[0]
            if op == "b":
                pc = f["to"]
                continue
            if op == "bcond":
                pc = f["to"] if cond(f["cond"]) else nxt
                continue
            if op in ("cbz", "cbnz"):
                v = rd(f["rt"], f["bits"])
                if self.cmp_watch is not None and v == self.cmp_watch:
                    self.cmp_seen.add(0)
                pc = f["to"] if (v == 0) == (op == "cbz") else nxt
                continue
            if op in ("tbz", "tbnz"):
                bit = (rd(f["rt"]) >> f["bit"]) & 1
                pc = f["to"] if bit == (op == "tbnz") else nxt
                continue
            if op in ("bl", "blr", "?"):
                raise Abort(op)
            if op in ("movz", "movn", "movk"):
                bits = f["bits"]
                if op == "movz":
                    wr(f["rd"], f["imm"] << f["sh"], bits)
                elif op == "movn":
                    wr(f["rd"], ~(f["imm"] << f["sh"]), bits)
                else:
                    wr(f["rd"], (rd(f["rd"], bits) & ~(0xFFFF << f["sh"])) | (f["imm"] << f["sh"]), bits)
            elif op in ("addi", "subi", "addr", "subr", "addx", "subx"):
                bits, s = f["bits"], f["s"]
                sp_n = op in ("addi", "subi", "addx", "subx")
                a = rd(f["rn"], bits, sp31=sp_n)
                if op in ("addi", "subi"):
                    b = f["imm"]
                elif op in ("addr", "subr"):
                    b = shifted(rd(f["rm"], bits), f["shift"], f["amt"], bits)
                else:
                    b = extended(rd(f["rm"], 64), f["option"], f["amt"], bits)
                if op.startswith("add"):
                    if s:
                        raise Abort("adds")
                    r = a + b
                else:
                    r = a - b
                    if s:
                        flags[:] = [a, b & ((1 << bits) - 1), bits]
                        watch(a, b)
                wr(f["rd"], r, bits, sp31=sp_n and not s)
            elif op in ("logr", "logi"):
                bits = f["bits"]
                a = rd(f["rn"], bits, sp31=False)
                if op == "logr":
                    b = shifted(rd(f["rm"], bits), f["shift"], f["amt"], bits)
                    if f["neg"]:
                        b = ~b & ((1 << bits) - 1)
                else:
                    b = f["imm"]
                if f["opc"] == 3:
                    raise Abort("ands")
                r = {0: a & b, 1: a | b, 2: a ^ b}[f["opc"]]
                wr(f["rd"], r, bits, sp31=op == "logi")
            elif op in ("csel", "csinc"):
                bits = f["bits"]
                if cond(f["cond"]):
                    r = rd(f["rn"], bits)
                else:
                    r = rd(f["rm"], bits) + (1 if op == "csinc" else 0)
                wr(f["rd"], r, bits)
            elif op in ("sbfm", "ubfm"):
                bits, immr, imms = f["bits"], f["immr"], f["imms"]
                src = rd(f["rn"], bits)
                if imms >= immr:
                    width = imms - immr + 1
                    v = (src >> immr) & ((1 << width) - 1)
                    if op == "sbfm":
                        v = _sx(v, width)
                else:
                    width = imms + 1
                    v = (src & ((1 << width) - 1)) << (bits - immr)
                    if op == "sbfm":
                        v = _sx(v, width + bits - immr)
                wr(f["rd"], v, bits)
            elif op == "madd":
                bits = f["bits"]
                wr(f["rd"], rd(f["ra"], bits) + rd(f["rn"], bits) * rd(f["rm"], bits), bits)
            elif op == "adr":
                wr(f["rd"], f["val"])
            elif op in ("mem", "memr"):
                size, opc = f["size"], f["opc"]
                base = rd(f["rn"], 64, sp31=True)
                if op == "mem":
                    a = base if f["mode"] == "post" else base + f["off"]
                else:
                    a = base + extended(rd(f["rm"], 64), f["option"], size if f["scaled"] else 0, 64)
                a &= M64
                n = 1 << size
                if size == 3 and opc >= 2:
                    raise Abort("prfm")
                if opc == 0:
                    W[a] = (rd(f["rt"], 64) & ((1 << (8 * n)) - 1), n)
                elif opc == 1:
                    wr(f["rt"], load(a, n), 64 if size == 3 else 32)
                else:
                    v = _sx(load(a, n), 8 * n)
                    wr(f["rt"], v, 64 if opc == 2 else 32)
                if op == "mem" and f["mode"] in ("pre", "post"):
                    wr(f["rn"], base + f["off"], 64, sp31=True)
            elif op == "ldrlit":
                n = 1 << f["size"]
                v = load(f["addr"], n)
                wr(f["rt"], _sx(v, 32) if f["signed"] else v, 64 if f["size"] == 3 or f["signed"] else 32)
            elif op == "nop":
                pass
            else:
                raise Abort(op)
            pc = nxt


# --------------------------------------------------------------------------------------- reading

def looks_like_hash(v):
    """A node id (32-bit, or its 0x1_/0x2_ thread-entry variant) or a full-width symbol hash."""
    if v in (0, M64):
        return False
    if v < 0x400000000:
        return v >= 0x1000
    return (v >> 48) != 0


def tracked_consts(elf, addr):
    """(constants compared by cmp/subs, every constant built by mov/movk) in one function, linear."""
    R, compared, built = {}, set(), set()
    for pc, w in elf.words(addr):
        op, f = decode(w, pc)
        if op in ("movz", "movn"):
            v = (f["imm"] << f["sh"]) if op == "movz" else ~(f["imm"] << f["sh"])
            v &= M64 if f["bits"] == 64 else 0xFFFFFFFF
            R[f["rd"]] = v & M64
            if op == "movz":
                built.add(R[f["rd"]])
        elif op == "movk":
            v = ((R.get(f["rd"], 0) & ~(0xFFFF << f["sh"])) | (f["imm"] << f["sh"])) & M64
            R[f["rd"]] = v
            built.add(v)
        elif op == "logi" and f["opc"] == 1 and f["rn"] == 31:
            R[f["rd"]] = f["imm"]
            built.add(f["imm"])
        elif op in ("subi", "subr", "subx") and f["s"]:
            regs = [f["rn"]] + ([f["rm"]] if op != "subi" else [])
            for r in regs:
                if r in R:
                    compared.add(R[r])
    return compared, built


def is_script_module(elf):
    return "_ZL9next_nodexx" in elf.func_by_name and "_ZL12execute_nodeR16EXECUTION_THREAD" in elf.func_by_name


def node_bodies(elf):
    out = {}
    for a, (name, _) in elf.funcs.items():
        m = re.match(r"_ZL\d+execute_node_([0-9a-f]+)R16EXECUTION_THREAD$", name)
        if m:
            out[int(m.group(1), 16) & M64] = a
    return out


def node_class(elf, addr):
    """The class whose ::Execute the node body calls; failing that, the first node-class method it calls."""
    fallback = None
    for pc, w in elf.words(addr):
        op, f = decode(w, pc)
        if op != "bl":
            continue
        name = elf.callee_name(f["to"])
        cls = node_class_name(name) if name else None
        if not cls:
            continue
        if (nested_name(name) or [None, None])[1] == "Execute":
            return cls
        fallback = fallback or cls
    return fallback


def funcdata(elf):
    out = {}
    for name, (addr, size) in elf.objs.items():
        parts = nested_name(name)
        if not parts or len(parts) != 2 or parts[1] != "paramnames" or not parts[0].startswith("funcdata_"):
            continue
        h = parts[0][len("funcdata_"):]
        names = [elf.u64(addr + k) for k in range(0, size, 8)]
        types = []
        for tname, (taddr, tsize) in elf.objs.items():
            if nested_name(tname) == [parts[0], "paramtypes"]:
                types = [elf.u64(taddr + k) for k in range(0, tsize, 8)]
        out[int(h, 16) & M64] = (names, types)
    return out


def edges_of(elf, nodes):
    """next_node(cur, pin) driven per node: one run with a sentinel pin records the pins the code
    compares against; each is then evaluated. A sentinel result is an edge for any pin."""
    ev = Eval(elf)
    nn = elf.func_by_name["_ZL9next_nodexx"]
    comp, built = tracked_consts(elf, nn)
    extra = {v for v in comp | built if looks_like_hash(v) and v >> 48} | {0, 1}

    def valid(to, a, p):
        return to not in (0, M64) and to != a and to != p and looks_like_hash(to)

    out = set()
    for a in sorted(nodes):
        ev.cmp_watch, ev.cmp_seen = SENTINEL, set()
        r = ev.call(nn, a, SENTINEL)
        ev.cmp_watch = None
        if r is None:
            continue
        seen = set(ev.cmp_seen)
        default = valid(r, a, SENTINEL)
        if default:
            out.add((a, PIN_ANY, r))
        if not seen and not default:
            continue
        for p in sorted(seen | (extra if seen else set())):
            rr = ev.call(nn, a, p)
            if rr is not None and valid(rr, a, p) and not (default and rr == r):
                out.add((a, p, rr))
    return out


def read_module(data):
    """(nodes {id: class or None}, edges {(from, pin, to)}, funcs {hash: (names, types)}) or None."""
    elf = Elf(data)
    if not is_script_module(elf):
        return None
    compared, _ = tracked_consts(elf, elf.func_by_name["_ZL12execute_nodeR16EXECUTION_THREAD"])
    bodies = node_bodies(elf)
    ids = {v for v in compared if looks_like_hash(v)} | set(bodies)
    nodes = {h: (node_class(elf, bodies[h]) if h in bodies else None) for h in ids}
    return nodes, edges_of(elf, ids), funcdata(elf)


def modules(src):
    """(asset, bytes) for every lib<asset>.so in an APK or a folder."""
    if os.path.isdir(src):
        for name in sorted(os.listdir(src)):
            m = LIB_NAME.search(name)
            if m:
                with open(os.path.join(src, name), "rb") as f:
                    yield int(m.group(1), 16), f.read()
        return
    with zipfile.ZipFile(src) as z:
        for name in sorted(z.namelist()):
            m = LIB_NAME.search(name)
            if m and "/arm64-v8a/" in "/" + name:
                yield int(m.group(1), 16), z.read(name)


# ----------------------------------------------------------------------------------------- dumps

def h16(v):
    return PIN_ANY if v == PIN_ANY else "%016x" % v


def dump_rows(asset, nodes, edges, funcs):
    a = "%016x" % asset
    for h in sorted(nodes):
        yield (a, "node", h16(h), nodes[h] or "-")
    for f, p, t in sorted(edges, key=lambda e: (e[0], -1 if e[1] == PIN_ANY else e[1], e[2])):
        yield (a, "edge", h16(f), h16(p), h16(t))
    for h in sorted(funcs):
        names, types = funcs[h]
        yield (a, "func", h16(h), ",".join(h16(x) for x in names) or "-", ",".join(h16(x) for x in types) or "-")


HEADER = "# quest_module_check: Quest script modules read as graphs (node / edge / func rows; see the tool's docstring)"


def write_dump(src, out):
    count = skipped = 0
    with open(out, "w", encoding="utf-8", newline="\n") as f:
        f.write(HEADER + "\n")
        for asset, data in modules(src):
            try:
                got = read_module(data)
            except (ValueError, struct.error, IndexError) as e:
                print("SKIP %016x: %s" % (asset, e))
                skipped += 1
                continue
            if got is None:
                skipped += 1
                continue
            for row in dump_rows(asset, *got):
                f.write("\t".join(row) + "\n")
            count += 1
    print("%d script modules read, %d other libraries skipped -> %s" % (count, skipped, out))
    return 0 if count else 2


def read_dump(path):
    """{asset: {"node": {id: class}, "edge": set, "func": {hash: (names, types)}}}."""
    out = {}
    with open(path, encoding="utf-8") as f:
        for line in f:
            if line.startswith("#") or not line.strip():
                continue
            c = line.rstrip("\n").split("\t")
            s = out.setdefault(c[0], {"node": {}, "edge": set(), "func": {}})
            if c[1] == "node":
                s["node"][c[2]] = c[3]
            elif c[1] == "edge":
                s["edge"].add((c[2], c[3], c[4]))
            elif c[1] == "func":
                s["func"][c[2]] = (c[3], c[4])
    return out


def compare(a_path, b_path):
    a, b = read_dump(a_path), read_dump(b_path)
    diffs = 0
    for asset in sorted(set(a) | set(b)):
        if asset not in a or asset not in b:
            print("%s only in %s" % (asset, a_path if asset in a else b_path))
            diffs += 1
            continue
        x, y = a[asset], b[asset]
        for kind in ("node", "edge", "func"):
            xs = set(x[kind].items()) if kind != "edge" else x[kind]
            ys = set(y[kind].items()) if kind != "edge" else y[kind]
            if xs != ys:
                diffs += 1
                print("%s %s: %d only in A, %d only in B" % (asset, kind, len(xs - ys), len(ys - xs)))
                for row in sorted(xs - ys)[:5]:
                    print("   A", row)
                for row in sorted(ys - xs)[:5]:
                    print("   B", row)
    print("compare: %d difference group(s) over %d scripts" % (diffs, len(set(a) | set(b))))
    return 1 if diffs else 0


def node_classes(table, dump_path):
    """Quest class vs the PDB class table (asset, node, class, body)."""
    pdb = {}
    with open(table, encoding="utf-8") as f:
        for line in f:
            if line.startswith(("#", "asset\t")) or not line.strip():
                continue
            c = line.rstrip("\n").split("\t")
            pdb[(c[0], c[1])] = c[2]
    quest = read_dump(dump_path)
    agree, disagree, fills, quest_only = 0, [], {}, 0
    for asset, s in quest.items():
        for node, cls in s["node"].items():
            if cls == "-":
                continue
            key = (asset, node)
            if key not in pdb:
                quest_only += 1
            elif not pdb[key]:
                fills.setdefault(cls, []).append(key)
            elif pdb[key] == cls:
                agree += 1
            else:
                disagree.append((asset, node, pdb[key], cls))
    print("node classes: %d agree, %d disagree, %d nodes the PDB table leaves without a class, "
          "%d Quest nodes not in the table" % (agree, len(disagree), sum(len(v) for v in fills.values()), quest_only))
    for asset, node, p, q in disagree[:50]:
        print("DISAGREE %s %s pdb=%s quest=%s" % (asset, node, p, q))
    for cls in sorted(fills, key=lambda k: (-len(fills[k]), k)):
        print("FILL %-40s %5d  e.g. %s %s" % (cls, len(fills[cls]), *fills[cls][0]))
    return 1 if disagree else 0


# ------------------------------------------------------------------------------------- self-test

def _enc_movz(rd, imm, sh=0, sf=1):
    return (sf << 31) | (0b10 << 29) | (0b100101 << 23) | ((sh // 16) << 21) | (imm << 5) | rd


def _enc_movk(rd, imm, sh, sf=1):
    return (sf << 31) | (0b11 << 29) | (0b100101 << 23) | ((sh // 16) << 21) | (imm << 5) | rd


def _enc_cmp_reg(rn, rm, sf=1):
    return (sf << 31) | (1 << 30) | (1 << 29) | (0b01011 << 24) | (rm << 16) | (rn << 5) | 31


def _enc_bcond(pc, to, cond):
    return (0b01010100 << 24) | ((((to - pc) // 4) & 0x7FFFF) << 5) | cond


def _enc_b(pc, to, link=0):
    return ((0b100101 if link else 0b000101) << 26) | (((to - pc) // 4) & 0x3FFFFFF)


RET = 0xD65F03C0


def _mov64(rd, v):
    out = [_enc_movz(rd, v & 0xFFFF)]
    for sh in (16, 32, 48):
        out.append(_enc_movk(rd, (v >> sh) & 0xFFFF, sh))
    return out


def _fixture(pin_a, pin_b, n1=0x11112222, n2=0x33334444, n3=0x55556666):
    """A synthetic script module: next_node(n1, pin_a) = n2, next_node(n1, pin_b) = n3, otherwise 0;
    execute_node compares cur against n1 and n2; execute_node_<n1> calls PRINTNODE::Execute."""
    base = 0x1000
    code = []

    def here():
        return base + 4 * len(code)

    # next_node(x0 = cur, x1 = pin)
    nn = here()
    code += _mov64(9, n1)
    code.append(_enc_cmp_reg(0, 9))
    patch_ne = len(code)
    code.append(0)                       # b.ne -> zero
    code += _mov64(9, pin_a)
    code.append(_enc_cmp_reg(1, 9))
    patch_a = len(code)
    code.append(0)                       # b.eq -> to n2
    code += _mov64(9, pin_b)
    code.append(_enc_cmp_reg(1, 9))
    patch_b = len(code)
    code.append(0)                       # b.eq -> to n3
    zero = here()
    code += [_enc_movz(0, 0), RET]
    to_n2 = here()
    code += _mov64(0, n2) + [RET]
    to_n3 = here()
    code += _mov64(0, n3) + [RET]
    code[patch_ne] = _enc_bcond(base + 4 * patch_ne, zero, 1)
    code[patch_a] = _enc_bcond(base + 4 * patch_a, to_n2, 0)
    code[patch_b] = _enc_bcond(base + 4 * patch_b, to_n3, 0)
    nn_size = here() - nn
    # execute_node(thread)
    ex = here()
    code += _mov64(9, n1) + [_enc_cmp_reg(0, 9)] + _mov64(9, n2) + [_enc_cmp_reg(0, 9), RET]
    ex_size = here() - ex
    # PRINTNODE::Execute and execute_node_<n1>
    cls = here()
    code.append(RET)
    body = here()
    code.append(_enc_b(body, cls, link=1))
    code.append(RET)
    text = b"".join(struct.pack("<I", w) for w in code)
    syms = [("_ZL9next_nodexx", nn, nn_size), ("_ZL12execute_nodeR16EXECUTION_THREAD", ex, ex_size),
            ("_ZN9PRINTNODE7ExecuteEv", cls, 4),
            ("_ZL21execute_node_%xR16EXECUTION_THREAD" % n1, body, 8)]
    return _elf(base, text, syms)


def _elf(base, text, syms):
    strtab = b"\0"
    entries = [b"\0" * 24]
    for name, addr, size in syms:
        off = len(strtab)
        strtab += name.encode() + b"\0"
        entries.append(struct.pack("<IBBHQQ", off, 0x02, 0, 1, addr, size))   # STT_FUNC, section 1
    symtab = b"".join(entries)
    shstr = b"\0.text\0.symtab\0.strtab\0.shstrtab\0"
    ehsize, phsize, shsize = 64, 56, 64
    text_off = ehsize + phsize
    sym_off = text_off + len(text)
    str_off = sym_off + len(symtab)
    shs_off = str_off + len(strtab)
    sh_off = (shs_off + len(shstr) + 7) & ~7
    hdr = b"\x7fELF" + bytes([2, 1, 1]) + b"\0" * 9
    hdr += struct.pack("<HHIQQQIHHHHHH", 3, 183, 1, 0, ehsize, sh_off, 0, ehsize, phsize, 1, shsize, 5, 4)
    ph = struct.pack("<IIQQQQQQ", 1, 5, text_off, base, base, len(text), len(text), 0x1000)
    body = hdr + ph + text + symtab + strtab + shstr
    body += b"\0" * (sh_off - len(body))
    shs = [struct.pack("<IIQQQQIIQQ", 0, 0, 0, 0, 0, 0, 0, 0, 0, 0),
           struct.pack("<IIQQQQIIQQ", 1, 1, 6, base, text_off, len(text), 0, 0, 4, 0),
           struct.pack("<IIQQQQIIQQ", 7, 2, 0, 0, sym_off, len(symtab), 3, 1, 8, 24),
           struct.pack("<IIQQQQIIQQ", 15, 3, 0, 0, str_off, len(strtab), 0, 0, 1, 0),
           struct.pack("<IIQQQQIIQQ", 23, 3, 0, 0, shs_off, len(shstr), 0, 0, 1, 0)]
    return body + b"".join(shs)


def self_test():
    failures = []

    def check(name, cond):
        print(("PASS  " if cond else "FAIL  ") + name)
        if not cond:
            failures.append(name)

    # fixed encodings (standard A64, written by hand from the architecture manual's field layout)
    check("decode movz x9, #0x2222", decode(0xD2844449, 0) == ("movz", dict(rd=9, imm=0x2222, sh=0, bits=64)))
    check("decode movk x9, #0x1111, lsl #16", decode(0xF2A22229, 0) == ("movk", dict(rd=9, imm=0x1111, sh=16, bits=64)))
    check("decode cmp x0, x9", decode(0xEB09001F, 0)[0] == "subr" and decode(0xEB09001F, 0)[1]["s"] == 1)
    check("decode cset w8, eq (csinc w8, wzr, wzr, ne)", decode(0x1A9F17E8, 0) == ("csinc", dict(rd=8, rn=31, rm=31, cond=1, bits=32)))
    check("decode ldr x8, [sp, #16]", decode(0xF9400BE8, 0) == ("mem", dict(size=3, opc=1, rt=8, rn=31, off=16, mode="off")))
    check("decode str w8, [sp, #12]", decode(0xB9000FE8, 0) == ("mem", dict(size=2, opc=0, rt=8, rn=31, off=12, mode="off")))
    check("decode tbnz w8, #0, +8", decode(0x37000048, 0x100) == ("tbnz", dict(rt=8, bit=0, to=0x108)))
    check("decode b.ne +16", decode(0x54000081, 0x100) == ("bcond", dict(to=0x110, cond=1)))
    check("decode sub sp, sp, #0x30", decode(0xD100C3FF, 0) == ("subi", dict(rd=31, rn=31, imm=0x30, s=0, bits=64)))
    check("decode mov x1, x2 (orr)", decode(0xAA0203E1, 0)[0] == "logr")
    check("decode ret", decode(RET, 0)[0] == "ret")
    check("decode bl -4", decode(0x97FFFFFF, 0x104) == ("bl", dict(to=0x100)))

    # cset after cmp: evaluates eq / ne the way the architecture defines them
    pa, pb = 0xAAAA0000BBBB0001, 0xCCCC0000DDDD0002
    data = _fixture(pa, pb)
    got = read_module(data)
    check("fixture is a script module", got is not None)
    if got:
        nodes, edges, _ = got
        check("fixture nodes", set(nodes) == {0x11112222, 0x33334444})
        check("fixture class", nodes.get(0x11112222) == "PRINTNODE" and nodes.get(0x33334444) is None)
        check("fixture edges", edges == {(0x11112222, pa, 0x33334444), (0x11112222, pb, 0x55556666)})
    # must-fail mutant: the second compare's pin changed; the reader has to see a different table
    mutant = read_module(_fixture(pa, pb ^ 0x10))
    check("MUSTFAIL mutant pin is detected", mutant is not None and got is not None and mutant[1] != got[1])
    # must-fail mutant: a truncated file is refused, not read as an empty graph
    try:
        read_module(data[:40])
        check("MUSTFAIL truncated ELF is refused", False)
    except (ValueError, struct.error, IndexError):
        check("MUSTFAIL truncated ELF is refused", True)
    print("self-test: %d failure(s)" % len(failures))
    return 1 if failures else 0


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--apk", help="the Quest APK, or a folder holding its lib*.so")
    ap.add_argument("--out", default="quest_graphs.tsv")
    ap.add_argument("--compare", nargs=2, metavar=("A", "B"))
    ap.add_argument("--node-classes", nargs=2, metavar=("NODE_CLASSES_TSV", "DUMP"))
    ap.add_argument("--self-test", action="store_true")
    a = ap.parse_args(argv)
    if a.self_test:
        return self_test()
    if a.compare:
        return compare(*a.compare)
    if a.node_classes:
        return node_classes(*a.node_classes)
    if a.apk:
        if not os.path.exists(a.apk):
            print("NOT-RUN: %s is not there" % a.apk)
            return 2
        return write_dump(a.apk, a.out)
    ap.print_help()
    return 2


if __name__ == "__main__":
    sys.exit(main())
