"""Experimental, fail-closed conversion of LLVM 18 PPC64 ELFv1 objects to PS3 SDK descriptors.

This is deliberately not wired into the compiler. Only proven indirect calls,
recognized LLVM EH encodings and recognized relative jump tables are accepted. Never use a
successful relocatable link as evidence of a valid final PPU image.
"""

from bisect import bisect_left
from dataclasses import dataclass
import argparse
import hashlib
import json
from pathlib import Path
import struct
import sys


SH = struct.Struct('>IIQQQQIIQQ')
SYM = struct.Struct('>IBBHQQ')
RELA = struct.Struct('>QQq')
ADDR32, ADDR64, TOC = 1, 38, 51
NOP, BCTRL = 0x60000000, 0x4e800421
RESTORE_TOC = 0xe8410028  # ld r2,40(r1), ELFv1 caller save slot


class Rejected(ValueError):
    pass


def require(test, message):
    if not test:
        raise Rejected(message)


def align(value, boundary):
    require(boundary > 0 and boundary & (boundary - 1) == 0, 'non-power-of-two alignment')
    return (value + boundary - 1) & -boundary


def signed(value, bits):
    return (value ^ (1 << (bits - 1))) - (1 << (bits - 1))


def cstring(data, offset):
    require(0 <= offset < len(data), 'bad string table index')
    end = data.find(b'\0', offset)
    require(end >= 0, 'unterminated ELF string')
    return bytes(data[offset:end]).decode('ascii', errors='strict')


@dataclass
class Section:
    index: int
    name: str
    h: list
    data: bytearray


@dataclass
class Relocation:
    offset: int
    symbol: int
    kind: int
    addend: int

    def pack(self):
        return RELA.pack(self.offset, (self.symbol << 32) | self.kind, self.addend)


class Elf:
    def __init__(self, data):
        require(len(data) >= 64 and data[:7] == b'\x7fELF\x02\x02\x01', 'expected ELF64 BE v1')
        require(struct.unpack_from('>HHI', data, 16) == (1, 21, 1), 'expected ET_REL EM_PPC64')
        require(struct.unpack_from('>Q', data, 32)[0] == 0, 'program headers unsupported')
        require(struct.unpack_from('>I', data, 48)[0] == 0, 'unexpected PPC64 ELF ABI flags')
        shoff = struct.unpack_from('>Q', data, 40)[0]
        ehsize, _, phnum, shsize, count, names_index = struct.unpack_from('>6H', data, 52)
        require(ehsize == 64 and phnum == 0 and shsize == SH.size, 'unsupported ELF header layout')
        require(0 < count < 0xff00 and 0 < names_index < count, 'extended section numbering unsupported')
        require(64 <= shoff and shoff + count * SH.size <= len(data), 'section header bounds')
        headers = [list(SH.unpack_from(data, shoff + i * SH.size)) for i in range(count)]
        require(headers[0] == [0] * 10, 'nonzero NULL section')
        intervals = [(0, 64), (shoff, shoff+count*SH.size)]
        for h in headers[1:]:
            require(not h[2] & 0x800 and h[1] not in (9, 18, 19), 'compressed or unsupported relocation/index section')
            if h[1] != 8 and h[5]:
                intervals.append((h[4], h[4]+h[5]))
        intervals.sort()
        require(all(a[1] <= b[0] for a, b in zip(intervals, intervals[1:])), 'overlapping ELF sections or headers')
        def contents(h):
            if h[1] == 8:  # SHT_NOBITS
                return bytearray()
            require(h[4] + h[5] <= len(data), 'section content bounds')
            return bytearray(data[h[4]:h[4] + h[5]])
        names = contents(headers[names_index])
        self.sections = [Section(i, cstring(names, h[0]), h, contents(h)) for i, h in enumerate(headers)]
        self.header = bytearray(data[:64])
        self.opd = self.one('.opd')
        self.symtab = self.one('.symtab')
        require(self.symtab.h[1] == 2 and self.symtab.h[9] == SYM.size, 'unsupported symbol table')
        require(len(self.symtab.data) % SYM.size == 0, 'truncated symbol table')
        self.strtab = self.sections[self.symtab.h[6]]
        require(self.strtab.h[1] == 3, 'bad symbol string table')
        self.symbols = [list(SYM.unpack_from(self.symtab.data, p)) for p in range(0, len(self.symtab.data), SYM.size)]
        require(all(s[3] != 0xffff for s in self.symbols), 'extended symbol indices unsupported')
        self.relocs = {}
        self.relocs_by_target = {}
        for s in self.sections:
            require(s.h[1] != 9, 'SHT_REL unsupported')
            if s.h[1] != 4:
                continue
            require(s.h[6] == self.symtab.index and s.h[9] == RELA.size and len(s.data) % RELA.size == 0,
                    f'{s.name}: unsupported RELA layout')
            require(0 < s.h[7] < count, f'{s.name}: invalid relocation target')
            entries = []
            for p in range(0, len(s.data), RELA.size):
                off, info, addend = RELA.unpack_from(s.data, p)
                r = Relocation(off, info >> 32, info & 0xffffffff, addend)
                require(r.symbol < len(self.symbols), f'{s.name}: invalid relocation symbol')
                require(off < self.sections[s.h[7]].h[5], f'{s.name}: relocation outside target')
                entries.append(r)
            self.relocs[s.index] = entries

    def one(self, name):
        matches = [s for s in self.sections if s.name == name]
        require(len(matches) == 1, f'expected one {name} section')
        return matches[0]

    def symbol_name(self, i):
        return cstring(self.strtab.data, self.symbols[i][0])

    def relocations_for(self, section):
        if section.index in self.relocs_by_target:
            return self.relocs_by_target[section.index]
        result = {}
        for index, entries in self.relocs.items():
            if self.sections[index].h[7] != section.index:
                continue
            for r in entries:
                require(r.offset not in result, f'{section.name}: overlapping relocations')
                result[r.offset] = r
        self.relocs_by_target[section.index] = result
        return result

    def relocation_target(self, r):
        sym = self.symbols[r.symbol]
        require(0 < sym[3] < len(self.sections), 'relocation target is not a defined section')
        return self.sections[sym[3]], sym[4] + r.addend

    def toc_symbol(self):
        matches = [i for i in range(len(self.symbols)) if self.symbol_name(i) == '.TOC.']
        require(len(matches) <= 1, 'ambiguous .TOC. symbol')
        if matches:
            s = self.symbols[matches[0]]
            require(s[3] == 0 and s[4] == 0 and s[1] == 0x10, 'unexpected .TOC. symbol')
            return matches[0]
        off = len(self.strtab.data)
        self.strtab.data.extend(b'.TOC.\0')
        self.symbols.append([off, 0x10, 0, 0, 0, 0])
        return len(self.symbols) - 1

    def descriptor_plan(self, sdk_setjmp=False):
        opd = self.opd
        require(opd.h[1] == 1 and opd.h[2] == 3 and opd.h[8] == (1 if sdk_setjmp else 8) and opd.h[9] == 0,
                'not an LLVM wide .opd section')
        require(len(opd.data) > 0 and len(opd.data) % 24 == 0 and not any(opd.data),
                'nonzero or non-24-byte descriptors (including environment word)')
        count = len(opd.data) // 24
        rela_sections = [s for s in self.sections if s.h[1] == 4 and s.h[7] == opd.index]
        require(len(rela_sections) == 1, 'expected one .opd relocation section')
        rela = rela_sections[0]
        entries = sorted(self.relocs[rela.index], key=lambda r: r.offset)
        require(len(entries) == 2 * count, 'descriptor relocation cardinality mismatch')
        code_starts = {}
        for i in range(count):
            entry, toc = entries[2*i:2*i+2]
            require((entry.offset, entry.kind) == (24*i, ADDR64), f'descriptor {i}: entry relocation')
            require((toc.offset, toc.kind, toc.symbol, toc.addend) == (24*i+8, TOC, 0, 0),
                    f'descriptor {i}: TOC relocation')
            sym = self.symbols[entry.symbol]
            require(0 < sym[3] < len(self.sections), f'descriptor {i}: undefined entry')
            target = self.sections[sym[3]]
            addr = sym[4] + entry.addend
            require(target.h[2] & 4 and 0 <= addr < len(target.data) and addr % 4 == 0,
                    f'descriptor {i}: entry is not aligned executable code')
            code_starts.setdefault(target.index, set()).add(addr)
        for s in self.symbols:
            if s[3] != opd.index:
                continue
            if s[1] & 15 == 3:  # section symbol
                require(s[4] == 0 and s[5] == 0, 'nonzero .opd section symbol')
            else:
                require((s[1] & 15 == 2 or (sdk_setjmp and s[1] == 0x10 and s[5] == 0))
                        and not s[2] & 0xe0 and s[4] % 24 == 0 and s[4] < len(opd.data),
                        'unexpected symbol inside .opd')
        references = []
        # Relocations referencing a descriptor by its section symbol carry the old byte offset in
        # their explicit addend. Named function symbols move as well, but their code size does not.
        allowed = {1, 10, 26, 38, 44, 47, 48, 49, 50, 63, 64}
        for index, relocs in self.relocs.items():
            if index == rela.index:
                continue
            for r in relocs:
                s = self.symbols[r.symbol]
                if s[3] != opd.index:
                    continue
                require(r.kind in allowed, f'unsupported relocation {r.kind} referencing .opd')
                addr = s[4] + r.addend
                require(addr % 24 == 0 and 0 <= addr < len(opd.data), 'reference inside a descriptor')
                require(s[1] & 15 == 3 or r.addend == 0, 'nonzero named function addend')
                references.append((r, addr // 3 - s[4] // 3))
        return count, rela, entries, references, code_starts

    def apply_descriptors(self, plan):
        count, rela, entries, references, _ = plan
        toc = self.toc_symbol()
        converted = []
        for i in range(count):
            entry = entries[i*2]
            converted.extend((Relocation(i*8, entry.symbol, ADDR32, entry.addend),
                              Relocation(i*8+4, toc, ADDR32, 0)))
        self.relocs[rela.index] = converted
        for r, addend in references:
            r.addend = addend
        for s in self.symbols:
            if s[3] == self.opd.index:
                s[4] //= 3
        self.opd.data = bytearray(count * 8)
        self.opd.h[8] = 4

    def serialize(self):
        self.symtab.data = bytearray(b''.join(SYM.pack(*s) for s in self.symbols))
        for index, entries in self.relocs.items():
            self.sections[index].data = bytearray(b''.join(r.pack() for r in entries))
        output = bytearray(self.header)
        for s in self.sections[1:]:
            pos = align(len(output), max(1, s.h[8]))
            output.extend(bytes(pos - len(output)))
            s.h[4] = pos
            if s.h[1] != 8:
                s.h[5] = len(s.data)
                output.extend(s.data)
        pos = align(len(output), 8)
        output.extend(bytes(pos - len(output)))
        struct.pack_into('>Q', output, 40, pos)
        output.extend(b''.join(SH.pack(*s.h) for s in self.sections))
        return bytes(output)


@dataclass(frozen=True, eq=False)
class Value:
    # Identity comparison is intentional: identical displacements from different register values
    # do not establish that the three loads came from the same function descriptor.
    base: object = None
    displacement: int = 0
    address: int = -1
    relocated: bool = False


def branch_target(word, address):
    op = word >> 26
    if op == 18:
        delta = signed(word & 0x03fffffc, 26)
    elif op == 16:
        delta = signed(word & 0x0000fffc, 16)
    else:
        return None
    return delta if word & 2 else address + delta


def ctr_branch(word):
    return word >> 26 == 19 and (word >> 1) & 1023 == 528


def lr_branch(word):
    return word >> 26 == 19 and (word >> 1) & 1023 == 16


def tar_branch(word):
    return word >> 26 == 19 and (word >> 1) & 1023 == 560


def ld_parts(word):
    if word >> 26 != 58 or word & 3:
        return None
    return (word >> 21) & 31, (word >> 16) & 31, signed(word & 0xfffc, 16)


def leb(data, pos, end, is_signed=False):
    value = shift = 0
    while pos < end and shift < 64:
        byte = data[pos]
        pos += 1
        value |= (byte & 127) << shift
        shift += 7
        if byte & 128 == 0:
            if is_signed and byte & 64:
                value -= 1 << shift
            return value, pos
    raise Rejected('invalid or overflowing LEB128')


def lsda_landing_pads(elf):
    """LLVM 18 .eh_frame zR / zPLR and GCC LSDA with omitted LPStart and ULEB call sites.

    The FDE relocation identifies the code range and the LSDA relocation identifies the
    exact table. No type/action table interpretation is needed to conservatively mark
    every landing-pad target, including paths that only handle specific exceptions.
    """
    lsda_sections = [s for s in elf.sections if s.name.startswith('.gcc_except_table') and s.data]
    lsda_relocations = {s.index: sorted(elf.relocations_for(s)) for s in lsda_sections}
    if not lsda_sections:
        return {}, 0, 0
    frame = elf.one('.eh_frame')
    relocs = elf.relocations_for(frame)
    data = frame.data
    cies = {}
    roots = {}
    lsda_refs = set()
    tables = entries = 0
    pos = 0
    while pos < len(data):
        require(pos+4 <= len(data), 'truncated EH frame record')
        length = struct.unpack_from('>I', data, pos)[0]
        if length == 0:
            require(not any(data[pos:]), 'data after EH frame terminator')
            break
        end = pos+4+length
        require(8 <= length < 0xffffffff and end <= len(data), 'unsupported EH frame record length')
        cie_ref = struct.unpack_from('>I', data, pos+4)[0]
        if cie_ref == 0:
            p = pos+8
            require(data[p] == 1, 'unsupported CIE version')
            p += 1
            name = cstring(data, p)
            require(name in ('zR', 'zPLR'), f'unsupported CIE augmentation {name}')
            p += len(name)+1
            require(p < end, 'CIE augmentation string exceeds record')
            code_align, p = leb(data, p, end)
            data_align, p = leb(data, p, end, True)
            require(code_align == 4 and data_align == -8 and p < end and data[p] == 65,
                    'unexpected PPC64 CIE alignment or return register')
            auglen, p = leb(data, p+1, end)
            require(p+auglen <= end, 'truncated CIE augmentation')
            aug = data[p:p+auglen]
            if name == 'zR':
                require(aug == b'\x1b', 'unsupported FDE pointer encoding')
            else:
                require(auglen == 11 and aug[0] == 0x94 and aug[9:] == b'\x14\x1b',
                        'unsupported personality/LSDA/FDE encodings')
                require(p+1 in relocs and relocs[p+1].kind == 44, 'missing personality REL64 relocation')
            cies[pos] = name
        else:
            cie = pos+4-cie_ref
            require(cie in cies and pos+16 < end, 'FDE does not reference a supported CIE')
            require(pos+8 in relocs and relocs[pos+8].kind == 26, 'missing FDE initial-location REL32')
            code, start = elf.relocation_target(relocs[pos+8])
            span = struct.unpack_from('>I', data, pos+12)[0]
            require(code.h[2] & 4 and start % 4 == 0 and span % 4 == 0 and 0 <= start < start+span <= len(code.data),
                    'FDE code range outside executable section')
            auglen, p = leb(data, pos+16, end)
            require(p+auglen <= end, 'truncated FDE augmentation')
            if cies[cie] == 'zR':
                require(auglen == 0, 'unexpected zR FDE augmentation')
            else:
                require(auglen == 8, 'unexpected zPLR FDE augmentation')
                if p not in relocs:
                    require(not any(data[p:p+8]), 'nonzero unrelocated LSDA pointer')
                    pos = end
                    continue
                r = relocs[p]
                require(r.kind == 44, 'unsupported LSDA relocation')
                lsda, offset = elf.relocation_target(r)
                require(lsda in lsda_sections and 0 <= offset < len(lsda.data), 'invalid LSDA target')
                lsda_refs.add(p)
                ld = lsda.data
                q = offset
                require(q+2 <= len(ld) and ld[q] == 0xff, 'explicit LSDA LPStart unsupported')
                q += 1
                ttype = ld[q]
                q += 1
                type_end = len(ld)
                if ttype != 0xff:
                    require(ttype == 0x94, 'unsupported LSDA type encoding')
                    type_offset, q = leb(ld, q, len(ld))
                    type_end = q+type_offset
                    require(q <= type_end <= len(ld), 'invalid LSDA type table offset')
                require(q < len(ld) and ld[q] == 1, 'non-ULEB LSDA call-site encoding')
                size, q = leb(ld, q+1, len(ld))
                table_end = q+size
                require(table_end <= type_end, 'LSDA call-site table exceeds bounds')
                fixups = lsda_relocations[lsda.index]
                first_fixup = bisect_left(fixups, offset)
                require(first_fixup == len(fixups) or fixups[first_fixup] >= table_end,
                        'relocated LSDA header or call-site entry')
                last_end = 0
                while q < table_end:
                    first, q = leb(ld, q, table_end)
                    count, q = leb(ld, q, table_end)
                    pad, q = leb(ld, q, table_end)
                    _, q = leb(ld, q, table_end)  # action is irrelevant for the union of targets
                    require(first >= last_end and first+count <= span, 'overlapping/out-of-range LSDA call site')
                    last_end = first+count
                    if pad:
                        require(pad % 4 == 0 and pad < span, 'invalid LSDA landing pad')
                        roots.setdefault(code.index, set()).add(start+pad)
                    entries += 1
                require(q == table_end, 'partial LSDA call-site entry')
                tables += 1
        pos = end
    expected = {off for off, r in relocs.items()
                if elf.symbols[r.symbol][3] in {s.index for s in lsda_sections}}
    require(tables > 0 and lsda_refs == expected, 'not all LSDA references were analyzed')
    return roots, tables, entries


def recognize_relative_jump_table(elf, section, words, addr, roots, incoming):
    """Strict LLVM 18 switch lowering: TOC table pointer, lwax relative entry, add, bctr.

    The accepted shape includes the CR self-compare/isync used by the current generated
    code. Other switch shapes deliberately fail rather than guessing a CTR target.
    """
    start = addr-44
    require(start >= 0 and words[addr//4] == 0x4e800420, 'not an unconditional bctr')
    a, scale, byte_load, table_load, compare, indexed, cond_branch, sync, test, add, mtctr, _ = words[start//4:addr//4+1]
    rt = lambda w: (w >> 21) & 31
    ra = lambda w: (w >> 16) & 31
    rb = lambda w: (w >> 11) & 31
    base, index, cond = rt(a), ra(scale), rt(byte_load)
    require(len({base, index, cond, 2}) == 4 and all((base, index, cond)), 'jump table register alias')
    require(a >> 26 == 15 and ra(a) == 2 and a & 0xffff == 0, 'jump table TOC high load')
    require(scale & 0xfc00ffff == 0x78001788, 'jump table index is not scaled by four')
    require(byte_load >> 26 == 34 and ld_parts(table_load) == (base, base, 0), 'jump table pointer load')
    require(compare & 0xfc0007ff == 0x7c000000 and ra(compare) == rb(compare) == cond,
            'jump table CR self compare')
    require(indexed & 0xfc0007ff == 0x7c0002aa and rt(indexed) == index
            and {ra(indexed), rb(indexed)} == {index, base}, 'jump table relative lwax')
    require(cond_branch >> 26 == 16 and not cond_branch & 3 and (cond_branch >> 21) & 4
            and branch_target(cond_branch, start+24) == start+28 and sync == 0x4c00012c,
            'jump table synchronization branch')
    require(test >> 26 == 11 and ra(test) == cond and test & 0xffff == 0, 'jump table CR test')
    require(add & 0xfc0007ff == 0x7c000214 and rt(add) == base and {ra(add), rb(add)} == {index, base},
            'jump table entry is not base plus signed offset')
    require(mtctr & 0xfc1fffff == 0x7c0903a6 and rt(mtctr) == base, 'jump table CTR source')
    for target in range(start+4, addr+4, 4):
        require(target not in roots and all(start <= source < addr for source in incoming.get(target, ())),
                'external entry inside jump table sequence')
    relocs = elf.relocations_for(section)
    high, low = relocs.get(start+2), relocs.get(start+14)
    require(high is not None and low is not None and (high.kind, low.kind) == (50, 64)
            and (high.symbol, high.addend) == (low.symbol, low.addend), 'jump table TOC relocation pair')
    require({p for p in relocs if start <= p <= addr} == {start+2, start+14}, 'unexpected jump table code relocation')
    toc, offset = elf.relocation_target(high)
    require(toc.name == '.toc', 'jump table address is not a TOC entry')
    pointer = elf.relocations_for(toc).get(offset)
    require(pointer is not None and pointer.kind == ADDR64, 'missing jump table pointer relocation')
    table, table_offset = elf.relocation_target(pointer)
    require(table.name.startswith('.rodata') and table_offset % 4 == 0, 'jump table not aligned read-only data')
    rel = elf.relocations_for(table)
    relative = sorted(p for p, r in rel.items() if r.kind == 26)
    require(relative and relative == list(range(table_offset, relative[-1]+4, 4)),
            'unbounded or multiple relative jump tables in section')
    targets = set()
    for p in relative:
        target_section, target = elf.relocation_target(rel[p])
        # R_PPC64_REL32 computes S + A - P; the code adds the TABLE base, not P.
        target -= p-table_offset
        require(target_section.index == section.index and target % 4 == 0 and 0 <= target < len(section.data),
                'jump table target outside executable section')
        require(not start < target <= addr, 'jump table targets its own descriptor sequence')
        targets.add(target)
    return start, targets, table.index, relative


def recognize_stack_switch(elf, section, words, addr, roots, incoming):
    """LLVM -O0 reloads the unsigned switch index from a spill after the bounds check."""
    start = addr - 40
    require(start >= 0 and words[addr//4] == 0x4e800420, 'not a guarded stack switch')
    spill, compare, guard, reload, scale, high_word, low_word, indexed, add, mtctr, _ = words[start//4:addr//4+1]
    index = (compare >> 16) & 31
    base = (high_word >> 21) & 31
    require(index not in (0, 1, 2) and base not in (0, 1, 2, index), 'stack switch register alias')
    require(compare & 0xffe00000 == 0x28000000 and guard & 0xffff0003 == 0x41810000,
            'stack switch unsigned bounds check')
    miss = branch_target(guard, start + 8)
    require(miss is not None and 0 <= miss < len(section.data) and not start <= miss <= addr,
            'stack switch miss target')
    parts = ld_parts(reload)
    require(parts is not None and parts[:2] == (index, 1), 'stack switch index reload')
    saved = (spill >> 21) & 31
    require(spill == (0xf8010000 | saved << 21 | (parts[2] & 0xfffc)), 'stack switch index spill')
    require(start >= 8, 'stack switch missing index definition')
    if saved == index:
        start -= 4
        load = 0x80010000 | index << 21
        if words[start//4] & 0xffff0000 != load:
            # LLVM normalizes sparse i32 cases with a low/high XOR pair. Both
            # immediates leave the upper 32 bits of the preceding lwz zero.
            require(start >= 8, 'stack switch missing XOR index definition')
            start -= 8
            word, xor_low, xor_high = words[start//4:start//4+3]
            regs = index << 21 | index << 16
            require(word & 0xffff0000 == load and xor_low & 0xffff0000 == (0x68000000 | regs)
                    and xor_high & 0xffff0000 == (0x6c000000 | regs),
                    'stack switch index is not a zero-extended word')
    else:
        start -= 8
        move, clear = words[start//4:start//4+2]
        require(move == (0x7c000378 | index << 21 | saved << 16 | index << 11)
                and clear == (0x78000020 | saved << 21 | saved << 16), 'stack switch index zero extension')
    require(scale == (0x78001764 | index << 21 | index << 16), 'stack switch index scale')
    require(high_word == (0x3c020000 | base << 21) and ld_parts(low_word) == (base, base, 0), 'stack switch TOC address')
    require(indexed == (0x7c0002aa | index << 21 | index << 16 | base << 11)
            and add == (0x7c000214 | index << 21 | index << 16 | base << 11)
            and mtctr == (0x7c0903a6 | index << 21), 'stack switch relative target')
    for target in range(start+4, addr+4, 4):
        require(target not in roots and not incoming.get(target),
                f'external entry at {target:#x} inside stack switch sequence')
    relocs = elf.relocations_for(section)
    high_at, low_at = addr - 18, addr - 14
    high, low = relocs.get(high_at), relocs.get(low_at)
    require(high is not None and low is not None and (high.kind, low.kind) == (50, 64)
            and (high.symbol, high.addend) == (low.symbol, low.addend), 'stack switch TOC relocations')
    require({pos for pos in relocs if start <= pos <= addr} == {high_at, low_at}, 'unexpected stack switch relocation')
    toc, offset = elf.relocation_target(high)
    pointer = elf.relocations_for(toc).get(offset)
    require(toc.name == '.toc' and pointer is not None and pointer.kind == ADDR64, 'stack switch table pointer')
    table, offset = elf.relocation_target(pointer)
    count = (compare & 0xffff) + 1
    require(table.name.startswith('.rodata') and offset % 4 == 0 and offset + count*4 <= len(table.data),
            'stack switch table range')
    rel = elf.relocations_for(table)
    targets = set()
    for i in range(count):
        entry = rel.get(offset + 4*i)
        require(entry is not None and entry.kind == 26, 'stack switch entry relocation')
        target_section, raw_target = elf.relocation_target(entry)
        target = raw_target - 4*i
        require(target_section.index == section.index and target % 4 == 0 and 0 <= target < len(section.data)
                and not start < target <= addr, 'stack switch target')
        targets.add(target)
    return start, targets, table.index, range(offset, offset + 4*count, 4)


def recognize_guarded_switch(elf, section, words, addr, roots, incoming):
    """Optimized partition switch: unsigned bound, scaled index, TOC-relative table."""
    start = addr - 32
    require(start >= 0 and words[addr//4] == 0x4e800420, 'not an optimized guarded switch')
    compare, guard, high_word, scale, low_word, indexed, add, mtctr, _ = words[start//4:addr//4+1]
    source = (compare >> 16) & 31
    base = (high_word >> 21) & 31
    index = (scale >> 16) & 31
    require(len({source, base, index, 0, 1, 2}) == 6, 'guarded switch register alias')
    require(compare & 0xffe00000 == 0x28000000 and guard & 0xffff0003 == 0x41810000,
            'guarded switch unsigned bounds check')
    miss = branch_target(guard, start+4)
    require(miss is not None and 0 <= miss < len(section.data) and not start <= miss <= addr,
            'guarded switch miss target')
    require(high_word == (0x3c020000 | base << 21) and ld_parts(low_word) == (base, base, 0),
            'guarded switch TOC address')
    require(scale == (0x78001788 | source << 21 | index << 16), 'guarded switch index scale')
    require(indexed == (0x7c0002aa | index << 21 | index << 16 | base << 11)
            and add == (0x7c000214 | base << 21 | index << 16 | base << 11)
            and mtctr == (0x7c0903a6 | base << 21), 'guarded switch relative target')
    for target in range(start+4, addr+4, 4):
        require(target not in roots and not incoming.get(target),
                f'external entry at {target:#x} inside guarded switch sequence')
    relocs = elf.relocations_for(section)
    high_at, low_at = start+10, start+18
    high, low = relocs.get(high_at), relocs.get(low_at)
    require(high is not None and low is not None and (high.kind, low.kind) == (50, 64)
            and (high.symbol, high.addend) == (low.symbol, low.addend), 'guarded switch TOC relocations')
    require({pos for pos in relocs if start <= pos <= addr} == {high_at, low_at}, 'unexpected guarded switch relocation')
    toc, offset = elf.relocation_target(high)
    pointer = elf.relocations_for(toc).get(offset)
    require(toc.name == '.toc' and pointer is not None and pointer.kind == ADDR64, 'guarded switch table pointer')
    table, offset = elf.relocation_target(pointer)
    count = (compare & 0xffff) + 1
    require(table.name.startswith('.rodata') and offset % 4 == 0 and 0 <= offset and offset+count*4 <= len(table.data),
            'guarded switch table range')
    rel = elf.relocations_for(table)
    targets = set()
    for i in range(count):
        entry = rel.get(offset+4*i)
        require(entry is not None and entry.kind == 26, 'guarded switch entry relocation')
        target_section, raw_target = elf.relocation_target(entry)
        target = raw_target-4*i
        require(target_section.index == section.index and target % 4 == 0 and 0 <= target < len(section.data)
                and not start < target <= addr, 'guarded switch target')
        targets.add(target)
    return start, targets, table.index, range(offset, offset+4*count, 4)


def gpr_writes(word):
    """GPRs an instruction may write, or None when the encoding is not classified."""
    op, rt, ra = word >> 26, (word >> 21) & 31, (word >> 16) & 31
    if op == 4 or op in (10, 11, 36, 38, 44, 48, 50, 52, 54, 59, 63):
        return ()  # vector, compares, stores, FP loads/stores and FP arithmetic
    if op in (7, 8, 12, 13, 14, 15, 32, 34, 40, 42):
        return (rt,)
    if op in (20, 21, 23, 24, 25, 26, 27, 28, 29, 30):
        return (ra,)
    if op in (33, 35, 41, 43):
        return (rt, ra)
    if op in (37, 39, 45, 49, 51, 53, 55):
        return (ra,)
    if op == 58:
        return {0: (rt,), 1: (rt, ra), 2: (rt,)}.get(word & 3)
    if op == 62:
        return {0: (), 1: (ra,)}.get(word & 3)
    xo = (word >> 1) & 1023
    if op == 19:
        return () if xo in (0, 33, 129, 150, 193, 225, 257, 289, 417, 449) else None
    if op != 31:
        return None
    if (word >> 1) & 31 == 15:  # isel
        return (rt,)
    if xo in (0, 32, 144, 467, 598, 854, 278, 246, 1014, 86, 54, 982, 150, 214,
              151, 149, 215, 407, 662, 660, 918, 535, 599, 663, 727, 983):
        return ()
    if xo in (28, 60, 124, 284, 316, 412, 444, 476, 24, 27, 536, 539, 792, 794, 824,
              826, 827, 922, 954, 986, 26, 58):
        return (ra,)
    if xo in (183, 181, 247, 439):
        return (ra,)
    if xo in (23, 21, 87, 279, 343, 341, 534, 532, 790, 339, 19, 371, 20, 84):
        return (rt,)
    if xo in (55, 53, 119, 311, 375, 373):
        return (rt, ra)
    if (word >> 1) & 511 in (266, 40, 8, 136, 10, 138, 202, 234, 200, 232, 104, 235, 233,
                             75, 11, 73, 9, 491, 459, 489, 457):
        return (rt,)
    return None


def gpr_data_reads(word):
    """GPRs an instruction consumes as values (not as addresses), or None when unclassified."""
    op, rt, ra, rb = word >> 26, (word >> 21) & 31, (word >> 16) & 31, (word >> 11) & 31
    if op in (36, 37, 38, 39, 44, 45) or (op == 62 and word & 3 in (0, 1)):
        return (rt,)
    if op in (24, 25, 26, 27, 28, 29, 20, 21, 30):
        return (rt,)
    if op == 23:
        return (rt, rb)
    if op in (7, 8, 10, 11, 12, 13) or (op in (14, 15) and ra):
        return (ra,)
    if op != 31:
        return None
    xo = (word >> 1) & 1023
    if xo in (0, 32):
        return (ra, rb)
    if xo in (28, 60, 124, 284, 316, 412, 444, 476, 24, 27, 536, 539, 792, 794):
        return (rt, rb)
    if xo in (824, 826, 827, 922, 954, 986, 26, 58):
        return (rt,)
    if xo in (151, 149, 215, 407, 183, 181, 247, 439):
        return (rt,)
    if (word >> 1) & 511 in (266, 40, 8, 136, 10, 138, 235, 233, 75, 11, 73, 9, 491, 459, 489, 457):
        return (ra, rb)
    return None


class LocalCalls:
    """Conservative register provenance within one straight-line region.

    Unsupported instructions and all control-flow entries reset provenance. No claim is
    made that adjacent ld instructions identify a descriptor without the CTR/TOC/env uses.
    """
    def __init__(self, words, reloc_words, roots, incoming, jump_tables=(), direct_calls=(), toc_relocs=None):
        self.words, self.reloc_words, self.roots, self.incoming = words, reloc_words, roots, incoming
        self.targets = roots | incoming.keys()
        self.jump_tables = jump_tables
        self.direct_calls = direct_calls
        self.toc_relocs = toc_relocs or {}
        self.reset()

    def is_stack_data_load(self, address):
        """Recognize an r11 value spilled as data, then killed in the same straight-line region."""
        spilled = False
        for pos in range(address+4, min(address+128, len(self.words)*4), 4):
            if pos in self.targets:
                break
            word = self.words[pos//4]
            op, rt, ra = word >> 26, (word >> 21) & 31, (word >> 16) & 31
            if word & 0xfc000003 == 0x48000001:
                return spilled
            if pos in self.reloc_words:
                break
            if op == 62 and word & 3 == 0 and (rt, ra) == (11, 1):
                spilled = True
            elif ld_parts(word) or op in (32, 34):
                if rt == 11:
                    return spilled and ra != 11
                if ra == 11:
                    break
            elif op in (36, 38) or op == 62 and word & 3 == 0:
                if 11 in (rt, ra):
                    break
            elif op == 14 and 11 not in (rt, ra):
                continue
            else:
                break
        return False

    def is_outgoing_argument_load(self, address):
        """Prove that a field loaded into r11 is passed in an ELFv1 stack argument."""
        # The base is the object's register: r3, or r11 itself when an element address was computed there.
        if address in self.reloc_words or ld_parts(self.words[address//4]) not in ((11, 3, 16), (11, 11, 16)):
            return False
        start, end = address + 4, min(address + 128, len(self.words)*4)
        states = {start: (None, True)}
        call = None
        for pos in range(start, end, 4):
            if pos not in states:
                continue
            if pos in self.roots:
                return False
            slot, live = states[pos]
            word = self.words[pos//4]
            if pos in self.direct_calls and word == 0x48000001:
                if slot is None or call is not None:
                    return False
                call = pos
                continue
            if pos in self.reloc_words:
                return False
            op, rt, ra, rb = word >> 26, (word >> 21) & 31, (word >> 16) & 31, (word >> 11) & 31
            successors = (pos+4,)
            if op in (16, 18):
                # Scheduling may move the field load before a forward argument-selection diamond.
                if slot is not None or word & 3 or (op == 16 and not (word >> 21) & 4):
                    return False
                target = branch_target(word, pos)
                if target <= pos:
                    return False
                successors = (pos+4, target) if op == 16 else (target,)
            elif op == 62 and word & 3 == 0 and ra == 1:
                offset = signed(word & 0xfffc, 16)
                # ELFv1's first stack parameter is at 48(r1); bound this proof to ten slots. Past them,
                # another register's store is a local temporary and leaves the argument slot alone.
                if offset % 8 or offset == slot or not (48 <= offset <= 120 or rt != 11 and offset > 120):
                    return False
                if rt == 11 and live:
                    if slot is not None:
                        return False
                    slot = offset
            elif (parts := ld_parts(word)) or op in (32, 34):
                if rt in (1, 2) or ra == 11:
                    return False
                if rt == 11:
                    if slot is None or not parts or ra != 1 or parts[2] < 128:
                        return False
                    live = False
            elif op == 14:
                if rt in (1, 2, 11) or ra == 11:
                    return False
            elif (word & 0xfc00ffff in (0x60000000, 0x78000020)
                    or word & 0xfc0007ff == 0x7c000378 and rt == rb):
                # ori with zero, clrldi by 32 and mr are the observed argument moves.
                if ra in (1, 2, 11) or rt == 11:
                    return False
            elif op == 31 and (word >> 1) & 1023 == 149 and slot is None and 11 not in (rt, ra, rb):
                pass  # stdx before the argument is stored: it cannot overwrite it
            else:
                return False
            for successor in successors:
                state = (slot, live)
                if successor >= end or states.setdefault(successor, state) != state:
                    return False
        return call is not None and all(source in states for pos in states for source in self.incoming.get(pos, ()))

    def is_value_use_load(self, address):
        """The loaded r11 is consumed as a value on some path before any call or redefinition.

        A descriptor environment load only feeds the callee: the caller never stores, moves,
        compares or computes with it. Following direct branches keeps scheduled field copies
        that continue in another block recognizable.
        """
        pending, steps = [address+4], 0
        seen = set()
        while pending:
            pos = pending.pop()
            while 0 <= pos < len(self.words)*4 and pos not in seen:
                steps += 1
                if steps > 256:
                    return False
                seen.add(pos)
                word = self.words[pos//4]
                op = word >> 26
                if op in (16, 18):
                    if word & 1 or pos in self.reloc_words:
                        break
                    if op == 16:
                        pending.append(pos+4)
                    pos = branch_target(word, pos)
                    continue
                if ctr_branch(word) or lr_branch(word) or tar_branch(word):
                    break
                reads = gpr_data_reads(word)
                if reads and 11 in reads:
                    # Stack spills need the dedicated spill or aggregate proof.
                    if (word >> 16) & 31 == 1 and (op in (36, 37, 38, 39, 44, 45, 62)
                            or op == 31 and (word >> 1) & 1023 in (151, 149, 215, 407, 183, 181, 247, 439)):
                        return False
                    return True
                written = gpr_writes(word)
                if written is None:
                    if 11 in ((word >> 21) & 31, (word >> 16) & 31, (word >> 11) & 31):
                        break
                elif 11 in written:
                    break
                pos += 4
        return False

    def is_aggregate_data_load(self, address):
        """Two 32-byte fieldwise copies passed by address to a relocated direct call."""
        end = address + 136
        if end not in self.direct_calls or end >= len(self.words)*4:
            return False
        if any(p in self.targets or p in self.reloc_words for p in range(address+4, end, 4)):
            return False
        if address in self.reloc_words or end in self.targets:
            return False
        words = self.words[address//4:end//4+1]
        # Source fields at 16..47; LLVM loads both aggregates before storing
        # them in reverse register order into disjoint stack temporaries.
        fields = ((58, 0), (58, 8), (32, 16), (34, 20), (34, 21), (34, 22), (34, 23), (58, 24))
        left = (11, 12, 0, 30, 29, 28, 27, 26)
        right = (3, 4, 5, 6, 7, 8, 9, 10)
        def insn(op, reg, base, offset):
            return op << 26 | reg << 21 | base << 16 | offset
        first, second = words[32] & 0xffff, words[33] & 0xffff
        if not (0 < first <= 0x7fe0 and 0 < second <= 0x7fe0 and not (first | second) & 7
                and abs(first-second) >= 32):
            return False
        expected = []
        for regs, base in ((left, 3), (right, 10)):
            expected.extend(insn(op, reg, base, 16+off) for (op, off), reg in zip(fields, regs))
        stores = {58: 62, 32: 36, 34: 38}
        for regs, slot in ((left, first), (right, second)):
            expected.extend(insn(stores[op], reg, 1, slot+off) for (op, off), reg in reversed(list(zip(fields, regs))))
        expected.extend((insn(14, 3, 1, first), insn(14, 4, 1, second), 0x48000001))
        return words == expected

    def reset(self):
        self.regs = [Value() for _ in range(32)]
        self.used = set()
        self.ctr = None
        self.saved_toc = None

    def read(self, reg):
        value = self.regs[reg]
        self.used.add(value)
        return value

    def fresh(self, dst, *src):
        for reg in src:
            self.read(reg)
        self.regs[dst] = Value()

    def step(self, word, addr):
        op, rt, ra, rb = word >> 26, (word >> 21) & 31, (word >> 16) & 31, (word >> 11) & 31
        if word == NOP:
            return
        # fmr FRT,FRB (Rc=0, reserved FRA=0) touches only FPRs.
        # LLVM -Oz schedules argument moves between descriptor loads and bctrl.
        if word & 0xfc1f07ff == 0xfc000090 and addr not in self.reloc_words:
            return
        parts = ld_parts(word)
        if parts:
            dst, base, offset = parts
            self.regs[dst] = Value(self.read(base) if base else None, offset, addr, addr in self.reloc_words)
            return
        if word & 0xfc1fffff == 0x7c0903a6:  # mtctr RS
            self.ctr = self.read(rt)
            return
        if word == 0xf8410028:  # std r2,40(r1)
            self.saved_toc = self.read(2)
            self.read(1)
            return
        if op == 31:
            xo = (word >> 1) & 1023
            if xo == 444 and rt == rb:  # mr
                self.regs[ra] = self.read(rt)
                return
            if xo in (28, 60, 124, 284, 316, 412, 444, 476):
                self.fresh(ra, rt, rb)
                return
            if xo in (0, 32):  # cmp, cmpl
                self.read(ra); self.read(rb)
                return
            if xo in (922, 954, 986):  # exts[bhw]
                self.fresh(ra, rt)
                return
            if xo in (40, 266):  # subf, add
                self.fresh(rt, ra, rb)
                return
        if op in (14, 15):  # addi/addis, RA=0 means zero, not r0
            if op == 14 and word & 0xffff == 0 and ra and addr not in self.reloc_words:
                self.regs[rt] = self.read(ra)
            else:
                self.fresh(rt, *([ra] if ra else []))
            return
        if op in (24, 25, 26, 27, 28, 29):  # logical immediate
            if op == 24 and word & 0xffff == 0 and addr not in self.reloc_words:
                self.regs[ra] = self.read(rt)
            else:
                self.fresh(ra, rt)
            return
        if op in (20, 21, 23, 30):  # rotate/mask; conservatively include all possible GPR inputs
            self.fresh(ra, rt, ra, rb)
            return
        if op in (10, 11):  # cmpi, cmpli
            self.read(ra)
            return
        if op in (32, 34, 40, 42) or (op == 58 and word & 3 == 2):
            self.fresh(rt, *([ra] if ra else []))
            return
        if op in (36, 38, 44) or (op == 62 and word & 3 == 0):
            self.read(rt)
            if ra: self.read(ra)
            return
        if op in (48, 50, 52, 54):  # floating loads/stores, only RA is a GPR
            if ra: self.read(ra)
            return
        # Unknown implicit effects (including vector, update and indexed instructions) are not
        # guessed. A later complete descriptor sequence can still start a new proven region.
        self.reset()

    def check_call(self, addr):
        entry, toc, env = self.ctr, self.regs[2], self.regs[11]
        require(entry is not None and entry.base is not None and entry.base is toc.base is env.base,
                'CTR, r2 and r11 lack a common proven descriptor base')
        require((entry.displacement, toc.displacement, env.displacement) == (0, 8, 16),
                'unexpected descriptor load offsets')
        require(not any(v.relocated for v in (entry, toc, env)), 'relocation overlaps a descriptor load')
        require(env not in self.used, 'environment word used before call')
        # The stack save may be hoisted across several calls. Its placement is an LLVM
        # responsibility; the rewrite only changes the descriptor representation and
        # leaves the caller's save/restore exactly where LLVM emitted it.
        require(self.saved_toc is not toc, 'caller saved callee TOC instead of caller TOC')
        require(addr + 4 < len(self.words)*4 and self.words[addr//4+1] == RESTORE_TOC,
                'caller TOC restore not found')
        require(ld_parts(self.words[env.address//4])[0] == 11, 'environment load not directly into r11')
        patches = {}
        for value, offset in ((entry, 0), (toc, 4)):
            old = self.words[value.address//4]
            dst, base, _ = ld_parts(old)
            patches[value.address] = (32 << 26) | (dst << 21) | (base << 16) | offset
        patches[env.address] = NOP
        require(len(patches) == 3, 'overlapping descriptor loads')
        return patches

    def clone(self):
        other = object.__new__(LocalCalls)
        other.__dict__ = self.__dict__.copy()
        other.regs = self.regs.copy()
        other.used = self.used.copy()
        return other

    def prove_forward_region(self, start, call):
        # All possible entries in the interior must be from within the region. Arbitrary
        # register values at its start are fine: the three actual loads establish identity.
        for target in range(start+4, call+4, 4):
            require(target not in self.roots, 'external entry inside descriptor region')
            require(all(start <= source < call for source in self.incoming.get(target, ())),
                    'branch into descriptor region from outside')
        state = self.clone()
        state.reset()
        pending = [(start, state)]
        result = None
        steps = paths = 0
        while pending:
            addr, state = pending.pop()
            while addr < call:
                steps += 1
                require(steps <= 512, 'descriptor region exceeds path budget')
                word = self.words[addr//4]
                op = word >> 26
                if op in (16, 18):
                    require(addr not in self.reloc_words and not word & 3, 'relocated or linked branch in region')
                    target = branch_target(word, addr)
                    require(addr < target <= call, 'nonforward or escaping branch in region')
                    if op == 16:
                        # A CR-only conditional branch cannot clobber the saved CTR value.
                        require((word >> 21) & 4, 'CTR-decrement branch in region')
                        pending.append((addr+4, state.clone()))
                    addr = target
                else:
                    require(not ctr_branch(word) and not lr_branch(word) and not tar_branch(word),
                            'indirect control transfer in region')
                    state.step(word, addr)
                    addr += 4
            require(addr == call, 'region path did not reach call')
            patches = state.check_call(call)
            require(result is None or patches == result, 'paths disagree about descriptor loads')
            result = patches
            paths += 1
            require(paths <= 16, 'descriptor region exceeds branch budget')
        return result

    def prove_scheduled_call(self, call):
        # Bound the expensive search, and never extend through an indirect branch, call or
        # unresolved control-flow edge. Only a common set of three loads on every path wins.
        for start in range(call-4, max(-4, call-256), -4):
            parts = ld_parts(self.words[start//4])
            if not parts or parts[2] not in (0, 8, 16):
                continue
            try:
                return self.prove_forward_region(start, call)
            except Rejected:
                continue
        raise Rejected('no bounded forward region proves the scheduled descriptor loads')

    def prove_cached_calls(self, call):
        """Prove a descriptor cached in nonvolatile GPRs across guarded calls."""
        start = call - 36
        require(start >= 0, 'missing cached descriptor loads')
        loads = [ld_parts(word) for word in self.words[start//4:start//4+3]]
        require(all(loads), 'missing cached descriptor loads')
        by_offset = {offset: (dst, base, start + 4*i) for i, (dst, base, offset) in enumerate(loads)}
        require(set(by_offset) == {0, 8, 16}, 'cached descriptor load offsets')
        (entry, base, entry_at), (toc, toc_base, toc_at), (env, env_base, env_at) = (by_offset[i] for i in (0, 8, 16))
        require(base == toc_base == env_base and base not in (0, 1, 2, entry, toc, env)
                and len({entry, toc, env}) == 3 and min(entry, toc, env) >= 14,
                'cached descriptor register provenance')
        require(not any(pos in self.reloc_words for pos in (entry_at, toc_at, env_at)),
                'relocated cached descriptor load')
        ctr = 0x7c0903a6 | entry << 21
        tocr = 0x7c000378 | toc << 21 | 2 << 16 | toc << 11
        envr = 0x7c000378 | env << 21 | 11 << 16 | env << 11

        def matches_call(at):
            first = at - 24
            words = self.words[first//4:at//4+2]
            if len(words) != 8 or words[:2] != [0x3c620000, 0xf8410028] or words[4:] != [tocr, envr, BCTRL, RESTORE_TOC]:
                return False
            if set(words[2:4]) != {0x38630000, ctr}:
                return False
            low = first + 4*words.index(0x38630000)
            return (self.toc_relocs.get(first) == 50 and self.toc_relocs.get(low) == 48
                    and not any(pos in self.reloc_words for pos in range(first+4, at+8, 4) if pos != low))

        require(matches_call(call), 'cached descriptor call sequence')
        calls, entries = {call}, {}
        guard = call + 8
        while matches_call(guard + 52):
            words = self.words[guard//4:guard//4+7]
            if (len(words) != 7 or words[0] & 0xffe0ffff != 0x80600000 or (words[0] >> 16) & 31 < 14
                    or words[1:] != [0x28030002, 0x7fa31800, 0x40de0004, 0x4c00012c, 0x41820008, 0x48000001]
                    or self.toc_relocs.get(guard) != 48 or guard+24 not in self.direct_calls
                    or any(pos in self.reloc_words for pos in range(guard+4, guard+24, 4))):
                break
            entries[guard+16] = {guard+12}
            entries[guard+28] = {guard+20}
            call = guard + 52
            calls.add(call)
            guard = call + 8
        for pos in range(start+4, call+8, 4):
            require(pos not in self.roots and self.incoming.get(pos, set()) == entries.get(pos, set()),
                    'external entry inside cached descriptor region')
        # Compact descriptors omit the LLVM environment word, which was always zero.
        return calls, {entry_at: 0x80000000 | entry << 21 | base << 16,
                       toc_at: 0x80000004 | toc << 21 | base << 16,
                       env_at: 0x38000000 | env << 21}

    def scan(self):
        patches, failures, calls = {}, [], 0
        cached_calls = set()
        for i, word in enumerate(self.words):
            addr = i * 4
            if addr in self.targets:
                self.reset()
            if ctr_branch(word):
                if word == BCTRL:
                    calls += 1
                    if addr in cached_calls:
                        self.reset()
                        continue
                    try:
                        cached = ()
                        try:
                            new = self.check_call(addr)
                        except Rejected:
                            try:
                                new = self.prove_scheduled_call(addr)
                            except Rejected as failure:
                                try:
                                    cached, new = self.prove_cached_calls(addr)
                                except Rejected:
                                    raise failure from None
                        require(not patches.keys() & new.keys(), 'descriptor loads shared between calls')
                        cached_calls.update(cached)
                        patches.update(new)
                    except Rejected as e:
                        failures.append((addr, str(e)))
                elif addr not in self.jump_tables:
                    failures.append((addr, 'unclassified CTR branch (jump table, tail call or conditional call)'))
                self.reset()
            elif lr_branch(word):
                if word & 1:
                    failures.append((addr, 'unclassified indirect LR call'))
                self.reset()
            elif tar_branch(word):
                failures.append((addr, 'unclassified TAR branch'))
                self.reset()
            elif word >> 26 in (16, 18):
                self.reset()
            else:
                self.step(word, addr)
        # LLVM 18 ELFv1 uses a direct load into r11 for the environment field. A
        # leftover candidate could be an orphaned/scheduled descriptor access. Until
        # there is a proof that it is ordinary data, reject rather than leave a wide
        # read from a now-compact descriptor (or rewrite an unrelated field access).
        for i, word in enumerate(self.words):
            parts = ld_parts(word)
            if (parts and parts[0] == 11 and parts[2] == 16 and i*4 not in patches
                    and not self.is_stack_data_load(i*4) and not self.is_aggregate_data_load(i*4)
                    and not self.is_outgoing_argument_load(i*4) and not self.is_value_use_load(i*4)):
                failures.append((i*4, 'unmatched r11 environment-load candidate'))
        return calls, patches, failures


def analyze_calls(elf, code_starts, landing_pads):
    results, all_patches, failures = [], [], []
    # Index the same inputs once, rather than walking every symbol and RELA
    # entry for each executable partition. Keep raw relocation order: repeated
    # relative-data keys retain the last target, and overlap checks remain lazy
    # in relocations_for(), just as during the per-section scan.
    inputs = {}
    for s in elf.sections:
        if not s.h[2] & 4 or not s.data:
            continue
        roots = set(code_starts.get(s.index, ())) | set(landing_pads.get(s.index, ()))
        inputs[s.index] = (roots, set(), set(), {}, {})
    # Include all symbol and relocation targets in executable sections, not only
    # apparent direct branch targets. An entry invalidates descriptor provenance.
    for sym in elf.symbols:
        bucket = inputs.get(sym[3])
        if bucket is not None and sym[4] < len(elf.sections[sym[3]].data):
            bucket[0].add(sym[4] & ~3)
    for index, relocs in elf.relocs.items():
        destination = elf.sections[elf.sections[index].h[7]]
        dest_bucket = inputs.get(destination.index)
        relative_data = destination.name.startswith('.rodata')
        for r in relocs:
            sym = elf.symbols[r.symbol]
            bucket = inputs.get(sym[3])
            if bucket is not None and 0 <= sym[4] + r.addend < len(elf.sections[sym[3]].data):
                target = (sym[4] + r.addend) & ~3
                if r.kind == 26 and relative_data:
                    bucket[3][destination.index, r.offset] = target
                else:
                    bucket[0].add(target)
            if dest_bucket is not None:
                word_at = r.offset & ~3
                if word_at in dest_bucket[1]:
                    dest_bucket[4].pop(word_at, None)
                    dest_bucket[2].discard(word_at)
                else:
                    if r.kind in (48, 50) and r.offset % 4 == 2:
                        dest_bucket[4][word_at] = r.kind
                    if r.kind == 10 and r.offset % 4 == 0 and sym[3] < len(elf.sections) and elf.sections[sym[3]].name == '.opd':
                        dest_bucket[2].add(word_at)
                dest_bucket[1].add(word_at)
    for s in elf.sections:
        if s.index not in inputs:
            continue
        require(len(s.data) % 4 == 0, f'{s.name}: executable section has partial instruction')
        words = [x[0] for x in struct.iter_unpack('>I', s.data)]
        roots, reloc_words, direct_calls, relative_data_roots, toc_relocs = inputs.pop(s.index)
        incoming = {}
        for i, word in enumerate(words):
            if i*4 not in reloc_words:
                target = branch_target(word, i*4)
                if target is not None and 0 <= target < len(s.data):
                    incoming.setdefault(target, set()).add(i*4)
        jump_tables = {}
        jump_failures = {}
        table_relocations = set()
        for i, word in enumerate(words):
            if not ctr_branch(word) or word == BCTRL:
                continue
            addr = i*4
            try:
                reasons = []
                for recognizer in (recognize_relative_jump_table, recognize_stack_switch, recognize_guarded_switch):
                    try:
                        start, targets, table, entries = recognizer(elf, s, words, addr, roots, incoming)
                        break
                    except Rejected as e:
                        reasons.append(str(e))
                else:
                    raise Rejected('; '.join(reasons))
                roots.update(targets)
                table_relocations.update((table, entry) for entry in entries)
                jump_tables[addr] = (start, len(entries))
            except Rejected as e:
                jump_failures[addr] = str(e)
        # A table entry's relocation addend includes its distance from the table base.
        # The recognized tables already supplied the exact branch targets above.
        roots.update(target for entry, target in relative_data_roots.items() if entry not in table_relocations)
        for addr, (start, _) in list(jump_tables.items()):
            if any(target in roots for target in range(start+4, addr+4, 4)):
                del jump_tables[addr]
                jump_failures[addr] = 'jump table target enters another jump table sequence'
        calls, patches, blocked = LocalCalls(words, reloc_words, roots, incoming, jump_tables, direct_calls, toc_relocs).scan()
        blocked = [(addr, jump_failures.get(addr, reason)) for addr, reason in blocked]
        proven = calls - sum(words[addr//4] == BCTRL for addr, _ in blocked)
        results.append({'section': s.name, 'bctrl': calls, 'proven': proven, 'blocked': len(blocked),
                        'jump_tables': len(jump_tables), 'jump_table_entries': sum(count for _, count in jump_tables.values())})
        all_patches.append((s, patches))
        failures.extend({'section': s.name, 'offset': f'0x{addr:x}', 'reason': reason} for addr, reason in blocked)
    return results, all_patches, failures


def convert(data, audit=False, sdk_setjmp=False):
    if sdk_setjmp:
        require(hashlib.sha256(data).hexdigest() == '63cb24cc784e9f4dc8632861eaaefe40c9f81e9fc9dee8b1d6942f6ea82bc349',
                'unrecognized PS3 SDK v0.34.0 LP64 a-setjmp.o; audit a new version before accepting it')
    elf = Elf(data)
    plan = elf.descriptor_plan(sdk_setjmp)
    try:
        landing_pads, lsda_tables, lsda_entries = lsda_landing_pads(elf)
        eh_failure = []
    except Rejected as e:
        landing_pads, lsda_tables, lsda_entries = {}, 0, 0
        eh_failure = [{'reason': f'LSDA coverage: {e}'}]
    counts, patches, failures = analyze_calls(elf, plan[-1], landing_pads)
    failures.extend(eh_failure)
    if sdk_setjmp:
        require(plan[0] == 2 and not any(changes for _, changes in patches),
                'SDK setjmp conversion must change only descriptors')
    report = {'sha256_input': hashlib.sha256(data).hexdigest(), 'descriptors': plan[0],
              'descriptor_references': len(plan[3]), 'calls': counts, 'lsda_tables': lsda_tables,
              'lsda_entries': lsda_entries, 'landing_pads': sum(map(len, landing_pads.values())), 'failures': failures}
    if failures or audit:
        return None, report
    for section, changes in patches:
        for off, word in changes.items():
            struct.pack_into('>I', section.data, off, word)
    elf.apply_descriptors(plan)
    output = elf.serialize()
    report['sha256_output'] = hashlib.sha256(output).hexdigest()
    return output, report


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('source', type=Path)
    parser.add_argument('output', type=Path, nargs='?')
    parser.add_argument('--audit', action='store_true')
    parser.add_argument('--sdk-setjmp', action='store_true', help='accept only the audited v0.34.0 LP64 libc.a member a-setjmp.o')
    args = parser.parse_args()
    if not args.audit and (args.output is None or args.output.exists()):
        parser.error('choose a new output file (the source is never overwritten)')
    try:
        output, report = convert(args.source.read_bytes(), args.audit, args.sdk_setjmp)
        print(json.dumps(report, indent=2))
        if output is not None:
            with args.output.open('xb') as stream:
                stream.write(output)
        return 1 if report['failures'] else 0
    except (Rejected, UnicodeError, struct.error, IndexError) as e:
        print(f'REJECTED: {e}', file=sys.stderr)
        return 1


if __name__ == '__main__':
    sys.exit(main())
