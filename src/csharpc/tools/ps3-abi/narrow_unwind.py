"""Opt-in narrowing of managed LLVM PPC64 unwind tables in compact PS3 objects.

Preserve code, CFI, action chains and type identity. Accept only the audited
static-link layout; never overwrite the source or accept an unknown personality.
"""
import argparse
import collections
import hashlib
import json
from pathlib import Path
import struct
import sys

from rewrite import ADDR64, Elf, Relocation, Rejected, require, leb, align, cstring

REL32, REL64 = 26, 44
def uleb(n):
    require(n>=0,'negative unsigned LEB')
    b=bytearray()
    while n>=128:b.append((n&127)|128);n>>=7
    b.append(n);return b
def relkey(r):return (r.symbol,r.kind,r.addend)
def blank(b,p,w):require(p+w<=len(b) and not any(b[p:p+w]),'nonzero or truncated relocation field')
def one_rela(elf,s):
    rows=[i for i in elf.relocs if elf.sections[i].h[7]==s.index]
    require(len(rows)==1,'missing/ambiguous RELA for '+s.name)
    return rows[0]
def section_symbol_only(elf,s):
    for sym in elf.symbols:
        if sym[3]==s.index:
            require(sym[1]==3 and sym[4]==sym[5]==0,'unexpected symbol in '+s.name)
def getrel(rs,p,kind,used):
    require(p in rs and rs[p].kind==kind and p not in used,'missing, wrong or repeated relocation')
    used.add(p);return rs[p]
def parse_frames(elf,compact=False):
    sec=elf.one('.eh_frame');b=sec.data;rs=elf.relocations_for(sec);used=set();cies={};fde=[]
    p=0
    while p<len(b):
        require(p+4<=len(b),'truncated frame')
        n=struct.unpack_from('>I',b,p)[0]
        if n==0:
            require(not any(b[p:]),'nonzero after frame terminator');break
        e=p+4+n;require(8<=n<0xffffffff and e<=len(b) and n%4==0,'bad frame length')
        ref=struct.unpack_from('>I',b,p+4)[0]
        if ref==0:
            q=p+8;require(b[q]==1,'CIE version');q+=1
            name=cstring(b,q);q+=len(name)+1
            require(q<=e,'CIE name outside record')
            require(name in ('zR','zPLR'),'CIE augmentation')
            ca,q=leb(b,q,e);da,q=leb(b,q,e,True);ra,q=leb(b,q,e)
            require((ca,da,ra)==(4,-8,65),'CIE ABI')
            an,q=leb(b,q,e);ae=q+an
            require(ae<=e,'CIE augmentation bounds')
            pr=None;lo=None
            if name=='zR':
                require(b[q:ae]==b'\x1b','CIE FDE encoding')
            else:
                require(an==11 and b[q]==0x94 and b[q+9:ae]==(b'\x1b\x1b' if compact else b'\x14\x1b'),'CIE managed encoding')
                blank(b,q+1,8)
                pr=getrel(rs,q+1,REL64,used)
                target,off=elf.relocation_target(pr)
                require(target.name=='.data.DW.ref.csrt_personality' and off==0,'foreign/unknown personality (leave object unchanged)')
                require(len(target.data)==8 and not any(target.data),'personality slot shape')
                ir=elf.relocations_for(target)
                require(set(ir)=={0} and ir[0].kind==ADDR64 and ir[0].addend==0 and elf.symbol_name(ir[0].symbol)=='csrt_personality','personality initializer')
                lo=q+9
            require(b[ae:e]==b'\x0c\x01\x00','unexpected CIE initial CFI/padding')
            cies[p]=(name,p,e,pr,lo)
        else:
            cp=p+4-ref;require(cp in cies,'bad backward CIE pointer')
            name=cies[cp][0]
            blank(b,p+8,4);code=getrel(rs,p+8,REL32,used)
            target,off=elf.relocation_target(code)
            span=struct.unpack_from('>I',b,p+12)[0]
            require(target.h[2]&4 and off%4==span%4==0 and 0<=off<off+span<=len(target.data),'FDE code range')
            al,q=leb(b,p+16,e);require(q==p+17 and q+al<=e,'FDE augmentation bounds')
            lr=None;ls_off=None
            if name=='zR':require(al==0,'zR augmentation')
            else:
                w=4 if compact else 8
                require(al==w,'zPLR augmentation length')
                blank(b,q,w)
                # A null LSDA stays null; the encoding/width still changes.
                if q in rs:
                    lr=getrel(rs,q,REL32 if compact else REL64,used)
                    t,ls_off=elf.relocation_target(lr)
                    require(t.name=='.gcc_except_table' and 0<=ls_off<len(t.data),'FDE LSDA target')
            fde.append((p,e,cp,code,span,lr,ls_off,q+al))
        p=e
    require(set(rs)==used,'unaccounted frame relocations')
    return cies,fde,p

def parse_slots(elf,ls):
    d=elf.one('.data');section_symbol_only(elf,d)
    require(d.h[1]==1 and d.h[2]==3 and d.h[8]==8 and d.h[9]==0,'unexpected slot section flags')
    require(len(d.data)%8==0 and not any(d.data),'slot section not zeroed or misaligned')
    init=elf.relocations_for(d)
    require(set(init)==set(range(0,len(d.data),8)),'not every slot initialized exactly once')
    for r in init.values():
        require(r.kind==ADDR64,'non-ADDR64 slot initializer')
        sym=elf.symbols[r.symbol]
        if sym[3]==0:
            require(sym[1]==0x10 and sym[2]==0 and sym[4]==sym[5]==0 and r.addend==0
                    and elf.symbol_name(r.symbol).startswith('csrt_MT_'),'ambiguous external slot initializer')
        else:
            t,o=elf.relocation_target(r)
            require(t.name in ('.rodata','.data.rel.ro') and 0<=o<len(t.data),'slot target outside audited metadata sections')
    refs=set()
    for ri,rs in elf.relocs.items():
        for r in rs:
            if elf.symbols[r.symbol][3]==d.index:
                require(elf.sections[ri].h[7]==ls.index and r.kind==REL64,'non-LSDA use of slot section')
                _,o=elf.relocation_target(r)
                require(o in init,'interior/outside slot reference');refs.add(o)
    require(refs==set(init),'unreferenced slot initialization')
    return d,init

def parse_lsdas(elf,frames,slots=None,compact=False):
    ls=elf.one('.gcc_except_table');b=ls.data;rs=elf.relocations_for(ls);used=set()
    ranges=collections.defaultdict(list)
    for f in frames:
        if f[6] is not None:ranges[f[6]].append(f[4])
    offsets=sorted(ranges);require(offsets and offsets[0]==0,'LSDA prefix gap')
    tables=[]
    for i,o in enumerate(offsets):
        e=offsets[i+1] if i+1<len(offsets) else len(b)
        require(o%4==0 and e%4==0 and e>o,'LSDA alignment')
        p=o;require(b[p]==255,'explicit LPStart');p+=1
        enc=b[p];p+=1;ti=None;w=4 if compact else 8
        if enc!=255:
            require(enc==(0x1b if compact else 0x94),'unknown type encoding')
            n,p=leb(b,p,e);ti=p+n;require(ti<=e,'type table bounds')
        csenc=p;require(b[p]==1,'unknown callsite encoding');p+=1
        n,p=leb(b,p,e);end=p+n;require(end<=e,'callsite bounds')
        sites=[];actions={};maxidx=0;last=0
        while p<end:
            start,p=leb(b,p,end);length,p=leb(b,p,end);pad,p=leb(b,p,end);act,p=leb(b,p,end)
            require(start>=last and start+length<=min(ranges[o]) and (not pad or pad%4==0 and pad<min(ranges[o])),'bad callsite range')
            last=start+length;sites.append((start,length,pad,act))
            if act:
                require(pad!=0,'action without landing pad')
                a=end+act-1;seen=set()
                while True:
                    require(end<=a<e and a not in seen,'invalid/cyclic action chain');seen.add(a)
                    ty,q=leb(b,a,e,True);disp,r=leb(b,q,e,True)
                    require(ty>=0,'negative filter is not supported by managed narrowing')
                    maxidx=max(maxidx,ty)
                    actions[a]=(ty,disp,r)
                    if not disp:break
                    a=q+disp
        require(p==end,'partial callsite')
        ae=max((v[2] for v in actions.values()),default=end)
        # Action records may share suffixes, but their bytes must not overlap or hide unknown data.
        prev=end
        for a,(ty,disp,r) in sorted(actions.items()):
            require(a>=prev and not any(b[prev:a]),'overlapping or unaccounted action records');prev=r
        if ti is None:
            require(maxidx==0 and not any(b[ae:e]) and e-ae<4,'untyped table has unknown trailing data')
            entries=()
        else:
            ts=ti-maxidx*w
            require(ae<=ts<=ti and ti==e and ts%4==0 and ts-ae<4 and not any(b[ae:ts]),'type table alignment/unknown padding')
            entries=[]
            for j in range(maxidx):
                at=ts+j*w;blank(b,at,w)
                if at not in rs:
                    entries.append(None);continue
                rr=getrel(rs,at,REL32 if compact else REL64,used)
                if compact:
                    entries.append((rr.symbol,rr.addend))
                else:
                    ds,do=elf.relocation_target(rr)
                    require(ds.name=='.data' and do in slots,'type slot reference')
                    r=slots[do];entries.append((r.symbol,r.addend))
            entries=tuple(entries)
        tables.append((o,e,enc,bytes(b[csenc:ae]),tuple(sites),entries))
    require(set(rs)==used,'unaccounted LSDA relocation')
    return tables

def verify_ownership(elf,frames,ls):
    section_symbol_only(elf,frames)
    for i,s in enumerate(elf.symbols):
        if s[3]!=ls.index:continue
        require((s[1]==3 and s[4]==s[5]==0) or (s[1]==s[2]==s[5]==0 and elf.symbol_name(i).startswith('GCC_except_table') and elf.symbol_name(i)[16:].isdigit()),'unexpected LSDA symbol')
    for ri,rows in elf.relocs.items():
        for r in rows:
            target=elf.symbols[r.symbol][3]
            require(target!=frames.index,'external .eh_frame reference')
            if target==ls.index:
                require(elf.sections[ri].h[7]==frames.index,'external LSDA reference')

def transform(elf, dedup_lsda=False):
    frame=elf.one('.eh_frame');ls=elf.one('.gcc_except_table')
    require(elf.opd.h[1]==1 and elf.opd.h[2]==3 and elf.opd.h[8]==4
            and len(elf.opd.data)%8==0,'expected ABI-converted compact PS3 object')
    require(all(s.h[1]==1 and s.h[2]==2 and s.h[3]==s.h[9]==0 for s in (frame,ls)),
            'unexpected unwind section flags')
    require(not any(s.name.startswith(('.eh_frame.','.gcc_except_table.')) for s in elf.sections),
            'split unwind sections are not supported')
    verify_ownership(elf,frame,ls)
    cies,fs,tail=parse_frames(elf)
    d,slots=parse_slots(elf,ls)
    tables=parse_lsdas(elf,fs,slots)
    newls=bytearray();newlr=[];offsetmap={}
    # LPStart is omitted, so every call-site and landing-pad offset is relative
    # to the individual FDE's function start, not to the shared LSDA address.
    # Only exact ordered payloads and relocation identities may share a table.
    owners=collections.defaultdict(set)
    for f in fs:
        if f[6] is not None:owners[f[6]].add(f[2])
    seen={};dedup_bytes=0;dedup_tables=0
    for o,e,enc,payload,sites,entries in tables:
        key=(frozenset(owners[o]),enc,payload,sites,entries)
        if dedup_lsda and key in seen:
            off,size=seen[key]
            offsetmap[o]=off
            dedup_bytes+=size;dedup_tables+=1
            continue
        off=len(newls);offsetmap[o]=off
        if enc==255:
            newls+=b'\xff\xff'+payload
            newls+=bytes(align(len(newls),4)-len(newls))
        else:
            # Fixed point: offset ULEB changes header width; align type entries.
            n=1
            for _ in range(10):
                delta=align(2+n+len(payload),4)+4*len(entries)-(2+n)
                nxt=len(uleb(delta))
                if nxt==n:break
                n=nxt
            else:raise Rejected('type offset fixed point')
            newls+=b'\xff\x1b'+uleb(delta)+payload
            newls+=bytes(align(len(newls),4)-len(newls))
            for entry in entries:
                if entry is not None:newlr.append(Relocation(len(newls),entry[0],REL32,entry[1]))
                newls+=bytes(4)
            require(len(newls)==off+2+n+delta,'rebuilt LSDA type base')
        if dedup_lsda:seen[key]=(off,len(newls)-off)
    for sym in elf.symbols:
        if sym[3]==ls.index and sym[1]!=3:
            require(sym[4] in offsetmap,'LSDA label does not mark table start')
            sym[4]=offsetmap[sym[4]]
    newf=bytearray();newfr=[];ciemap={}
    events=sorted([(o,'cie',v) for o,v in cies.items()]+[(v[0],'fde',v) for v in fs])
    for old,kind,v in events:
        new=len(newf)
        if kind=='cie':
            name,p,e,pr,lo=v;ciemap[p]=new
            record=bytearray(frame.data[p:e])
            if lo is not None:
                record[lo-p]=0x1b
                newfr.append(Relocation(new+pr.offset-p,pr.symbol,pr.kind,pr.addend))
            newf+=record
        else:
            p,e,cp,code,span,lr,ls_off,cf=v
            name=cies[cp][0]
            record=bytearray(frame.data[p:p+16])
            struct.pack_into('>I',record,4,new+4-ciemap[cp])
            newfr.append(Relocation(new+8,code.symbol,code.kind,code.addend))
            if name=='zR':record+=b'\0'
            else:
                record+=b'\x04'
                if lr is not None:
                    sym=elf.symbols[lr.symbol]
                    newfr.append(Relocation(new+17,lr.symbol,REL32,offsetmap[ls_off]-sym[4]))
                record+=bytes(4)
            record+=frame.data[cf:e]
            require(len(record)%4==0,'rebuilt FDE alignment')
            struct.pack_into('>I',record,0,len(record)-4)
            newf+=record
    newf+=frame.data[tail:]
    # Snapshot semantic manifest before changes.
    old_cfi=[(cies[f[2]][0],relkey(f[3]),f[4],None if f[6] is None else offsetmap[f[6]],bytes(frame.data[f[7]:f[1]])) for f in fs]
    original_tables={o:(enc!=255,payload,sites,entries) for o,e,enc,payload,sites,entries in tables}
    old_tables={}
    for o,semantics in original_tables.items():
        mapped=offsetmap[o]
        require(mapped not in old_tables or old_tables[mapped]==semantics,'unequal LSDA sharing')
        old_tables[mapped]=semantics
    old_sizes=(len(frame.data),len(ls.data),len(d.data))
    for s,new,rs in [(frame,newf,newfr),(ls,newls,newlr),(d,bytearray(),[])]:
        ri=one_rela(elf,s);s.data=new;elf.relocs[ri]=rs
    elf.relocs_by_target.clear()
    # Independent decode of the compact shape and full semantic comparison.
    nc,nf,nt=parse_frames(elf,True)
    ntables=parse_lsdas(elf,nf,compact=True)
    new_cfi=[(nc[f[2]][0],relkey(f[3]),f[4],f[6],bytes(frame.data[f[7]:f[1]])) for f in nf]
    require(old_cfi==new_cfi,'FDE semantics changed')
    decoded_tables={a[0]:(a[2]!=255,a[3],a[4],a[5]) for a in ntables}
    require(decoded_tables==old_tables,'LSDA semantics changed')
    for old,new in zip(fs,nf):
        require(ciemap[old[2]]==new[2] and original_tables.get(old[6])==decoded_tables.get(new[6]),
                'FDE CIE or ordered LSDA semantics changed')
    require(len(nc)==len(cies) and [(v[0],None if v[3] is None else relkey(v[3])) for v in nc.values()]==[(v[0],None if v[3] is None else relkey(v[3])) for v in cies.values()],'CIE/personality changed')
    require(not any(elf.symbols[r.symbol][3]==d.index for rows in elf.relocs.values() for r in rows),'residual slot references')
    return dict(old_sizes=old_sizes,new_sizes=(len(frame.data),len(ls.data),len(d.data)),fde=len(nf),cies=len(nc),lsdas=len(ntables),type_entries=sum(len(t[5]) for t in ntables),type_relocs=len(newlr),call_sites=sum(len(t[4]) for t in ntables),input_lsdas=len(tables),deduplicated_lsdas=dedup_tables,deduplicated_lsda_bytes=dedup_bytes,code_targets_preserved=True,lsda_actions_and_targets_preserved=True)

def convert(data, dedup_lsda=False):
    elf=Elf(data)
    info=transform(elf,dedup_lsda)
    output=elf.serialize();check=Elf(output);c,f,t=parse_frames(check,True);tables=parse_lsdas(check,f,compact=True)
    require(len(f)==info['fde'] and len(tables)==info['lsdas'],'serialized roundtrip')
    info.update(input_sha256=hashlib.sha256(data).hexdigest(),output_sha256=hashlib.sha256(output).hexdigest(),input_size=len(data),output_size=len(output))
    return output,info


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('source',type=Path)
    parser.add_argument('output',type=Path)
    parser.add_argument('--dedup-lsda',action='store_true',help='also share exactly equal managed LSDA tables; default is narrowing only')
    args=parser.parse_args()
    if args.output.exists():
        parser.error('choose a new output file (the source is never overwritten)')
    try:
        output,info=convert(args.source.read_bytes(),args.dedup_lsda)
        with args.output.open('xb') as stream:
            stream.write(output)
        print(json.dumps(info,indent=2))
        return 0
    except (Rejected,UnicodeError,struct.error,IndexError,OverflowError,OSError) as error:
        print(f'REJECTED: {error}',file=sys.stderr)
        return 1


if __name__=='__main__':
    sys.exit(main())
