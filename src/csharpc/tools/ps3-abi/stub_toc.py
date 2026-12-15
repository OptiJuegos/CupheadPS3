"""Restore the caller's TOC after PRX import calls routed through ld long-branch stubs.

sprxlinker rewrites the nop after `bl <.sceStub.text entry>` into `ld r2,40(r1)`: the import
stub saves the caller's TOC in that slot and returns with the module's TOC in r2. Once .text
exceeds the 24-bit branch range, ld sends such calls through `b` long-branch stubs, which
sprxlinker does not follow, so the caller would keep running on the module's TOC.

For GNU ld's plt_branch stubs, resolve the exact instruction sequence against the
single compact-descriptor TOC and the import slot in .branch_lt.
Edits the final ELF in place after validating every such import slot.
"""

import argparse
import json
from pathlib import Path
import struct
import sys


EHDR = struct.Struct('>16sHHIQQQIHHHHHH')
SH = struct.Struct('>IIQQQQIIQQ')
SHF_EXECINSTR = 4
NOP = 0x60000000
RESTORE_TOC = 0xe8410028  # ld r2,40(r1), ELFv1 caller save slot
SAVE_TOC = 0xf8410028


class Rejected(ValueError):
    pass


def require(test, message):
    if not test:
        raise Rejected(message)


def branch(word, address):
    """Target of an I-form relative branch, or None. Returns (target, links)."""
    if word >> 26 != 18 or word & 2:
        return None
    displacement = word & 0x03fffffc
    if displacement & 0x02000000:
        displacement -= 0x04000000
    return address + displacement, bool(word & 1)


def sections(data):
    header = EHDR.unpack_from(data)
    require(header[0][:4] == b'\x7fELF' and header[0][4] == 2 and header[0][5] == 2, 'not an ELF64 big-endian image')
    require(header[2] == 21, 'not PPC64')
    shoff, shentsize, shnum, shstrndx = header[6], header[11], header[12], header[13]
    require(shentsize == SH.size and 0 < shstrndx < shnum, 'unsupported section header table')
    headers = [SH.unpack_from(data, shoff + i * SH.size) for i in range(shnum)]
    names = headers[shstrndx]
    result = []
    for h in headers:
        end = data.index(b'\0', names[4] + h[0])
        result.append((data[names[4] + h[0]:end].decode(), h))
    return result


def signed_halfword(word):
    return (word & 0x7fff) - (word & 0x8000)


def patch(data):
    found = sections(data)
    stubs = [h for name, h in found if name == '.sceStub.text']
    require(len(stubs) == 1, 'expected one .sceStub.text section')
    stub_start, stub_end = stubs[0][3], stubs[0][3] + stubs[0][5]
    import_slots = set()
    for name, h in found:
        if name == '.branch_lt':
            require(h[5] % 8 == 0, 'partial .branch_lt entry')
            for i in range(0, h[5], 8):
                entry = struct.unpack_from('>Q', data, h[4] + i)[0]
                if stub_start <= entry < stub_end:
                    require(entry % 4 == 0 and entry + 4 <= stub_end
                            and struct.unpack_from('>I', data, stubs[0][4] + entry - stub_start)[0] == SAVE_TOC,
                            f'.branch_lt entry {entry:#x} is not an import entry point')
                    import_slots.add(h[3] + i)
    if import_slots:
        opd = [h for name, h in found if name == '.opd']
        require(len(opd) == 1 and opd[0][5] > 0 and opd[0][5] % 8 == 0,
                'TOC branch requires compact .opd descriptors')
        h = opd[0]
        tocs = {toc for _, toc in struct.iter_unpack('>II', memoryview(data)[h[4]:h[4]+h[5]])}
        require(len(tocs) == 1 and 0 not in tocs, 'TOC branch requires a single nonzero descriptor TOC')
        toc, = tocs
    code = [h for name, h in found if h[2] & SHF_EXECINSTR and h[1] == 1 and name != '.sceStub.text']

    def word_at(address):
        for h in code:
            if h[3] <= address and address + 4 <= h[3] + h[5]:
                return struct.unpack_from('>I', data, h[4] + address - h[3])[0]
        return None

    direct = 0
    patches = []
    called_slots = set()
    for h in code:
        for offset in range(0, h[5] - 4, 4):
            call = branch(struct.unpack_from('>I', data, h[4] + offset)[0], h[3] + offset)
            if call is None or not call[1]:
                continue
            next_word = struct.unpack_from('>I', data, h[4] + offset + 4)[0]
            if stub_start <= call[0] < stub_end:
                direct += 1
                continue
            hop = word_at(call[0])
            jump = None if hop is None else branch(hop, call[0])
            if jump is None or jump[1] or not stub_start <= jump[0] < stub_end:
                if not import_slots or hop is None or hop & 0xffff0000 != 0x3d820000:  # addis r12,r2,ha
                    continue
                load = word_at(call[0] + 4)
                if load is None or load & 0xffff0003 != 0xe98c0000:  # ld r12,lo(r12)
                    continue
                slot = toc + (signed_halfword(hop) << 16) + signed_halfword(load)
                if slot not in import_slots:
                    continue
                require(word_at(call[0] + 8) == 0x7d8903a6 and word_at(call[0] + 12) == 0x4e800420,
                        f'unrecognized plt_branch for .branch_lt slot {slot:#x}')
                called_slots.add(slot)
            require(next_word in (NOP, RESTORE_TOC), f'call at {h[3] + offset:#x}: no TOC restore slot')
            if next_word == NOP:
                patches.append(h[4] + offset + 4)
    require(called_slots == import_slots, 'unproven import route via .branch_lt')
    for offset in patches:
        struct.pack_into('>I', data, offset, RESTORE_TOC)
    return {'direct_import_calls': direct, 'long_branch_import_calls_patched': len(patches)}


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument('elf', type=Path)
    args = parser.parse_args()
    data = bytearray(args.elf.read_bytes())
    try:
        report = patch(data)
    except Rejected as error:
        print(f'stub_toc: rejected: {error}', file=sys.stderr)
        return 1
    args.elf.write_bytes(data)
    print(json.dumps(report))
    return 0


if __name__ == '__main__':
    sys.exit(main())
