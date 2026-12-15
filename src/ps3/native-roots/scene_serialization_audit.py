"""Bounded CHOB/metadata audit mirroring Query.Serialization and FieldDecoder.

Use scene_serialization_metadata.cs to export metadata; no game code executes.
Only exact-length raw decodes contribute trusted pointer edges. Failed prefixes
are reported separately and never used to expand the trusted closure.
"""
import argparse
from collections import Counter, defaultdict, deque
import json
from pathlib import Path
import struct
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'cuphead360' / 'tools'))
from chob import load, PPtr

PRIMITIVES = dict(Boolean=1, Byte=1, SByte=1, Int16=2, UInt16=2, Char=2,
                  Int32=4, UInt32=4, Single=4, Int64=8, UInt64=8, Double=8)
SPECIAL = dict(Vector2=8, Vector3=12, Vector4=16, Quaternion=16, Color=16,
               Color32=4, Rect=16, Bounds=24, LayerMask=4, Vector2Int=8,
               Vector3Int=12, Matrix4x4=64, Gradient=168, RectOffset=16)
STOP = {'UnityEngine.MonoBehaviour', 'UnityEngine.ScriptableObject', 'System.Object'}

def named(asm, name):
    return dict(kind='named', asm=asm, name=name)

def label(t):
    k = t['kind']
    if k == 'named': return t['asm'] + ':' + t['name']
    if k == 'array': return label(t['element']) + '[' + ',' * (t['rank'] - 1) + ']'
    if k == 'generic': return label(t['element']) + '<' + ','.join(map(label, t['args'])) + '>'
    return t['name']

def subst(t, args):
    if t['kind'] == 'parameter': return args[t['position']] if t['position'] < len(args) else t
    if t['kind'] == 'array': return dict(t, element=subst(t['element'], args))
    if t['kind'] == 'generic': return dict(t, args=[subst(x, args) for x in t['args']])
    return t

class Metadata:
    def __init__(self, path):
        self.catalog = {(t['asm'], t['name']): t for t in json.loads(path.read_text(encoding='utf-8-sig'))}
        self.missing = Counter()
        self.schema = defaultdict(set)
        self.edges = set()
        self.scanned = set()

    def definition(self, t):
        e = t['element'] if t['kind'] == 'generic' else t
        if e['kind'] != 'named': return None
        return self.catalog.get((e['asm'], e['name']))

    def inherits(self, t, names):
        for _ in range(64):
            if t['kind'] == 'named' and t['name'] in names: return True
            d = self.definition(t)
            if not d or not d['base']: return False
            t = subst(d['base'], t.get('args', []))
        raise ValueError('base chain budget')

    def category(self, t):
        k = t['kind']
        if k == 'array': return 'array' if t['rank'] == 1 and self.category(t['element']) in ('scalar','enum','uobject','special','inline') else None
        if k == 'generic':
            if t['element']['name'] == 'System.Collections.Generic.List`1':
                return 'list' if self.category(t['args'][0]) in ('scalar','enum','uobject','special','inline') else None
            return None
        if k != 'named': return None
        n = t['name']
        if n.startswith('System.') and n[7:] in (*PRIMITIVES, 'String'): return 'scalar'
        if n in ('System.Object','System.IntPtr','System.UIntPtr'): return None
        d = self.definition(t)
        if not d:
            self.missing[label(t)] += 1
            return None
        if d['enum']: return 'enum'
        if self.inherits(t, {'UnityEngine.Object'}): return 'uobject'
        if self.inherits(t, {'System.Delegate','System.MulticastDelegate'}): return None
        if n.startswith('UnityEngine.') and n[12:] in (*SPECIAL, 'AnimationCurve'): return 'special'
        if d['generic'] or d['abstract'] or d['interface']: return None
        if d['serializable'] or (d['value'] and n.rpartition('.')[0] == 'UnityEngine'): return 'inline'
        return None

    def fields(self, t, depth):
        chain = []
        for _ in range(64):
            if t['kind'] == 'named' and t['name'] in STOP: break
            d = self.definition(t)
            if not d:
                if t.get('name') == 'System.ValueType': break
                raise ValueError('unresolved base ' + label(t))
            chain.append((d, t.get('args', [])))
            if not d['base']: break
            t = subst(d['base'], t.get('args', []))
        else: raise ValueError('base chain budget')
        for d, args in reversed(chain):
            for f in d['fields']:
                if not f['visible']: continue
                ft = subst(f['type'], args)
                cat = self.category(ft)
                if not cat: continue
                e = ft['element'] if cat == 'array' else ft['args'][0] if cat == 'list' else ft
                ec = self.category(e)
                if depth > 7 and ec not in ('scalar','enum','uobject'):
                    ed = self.definition(e)
                    if not (ed and ed['value'] and ed['name'].rpartition('.')[0] == 'UnityEngine'): continue
                yield d['asm'] + ':' + d['name'] + '::' + f['name'], ft, cat

    def schema_walk(self, t, depth=0):
        key = label(t), depth
        if key in self.scanned: return
        self.scanned.add(key)
        if len(self.scanned) > 20000 or depth > 12: raise ValueError('schema budget')
        for field, ft, cat in self.fields(t, depth):
            self.edges.add((label(t), field, label(ft), cat, depth))
            self.schema[cat].add(label(ft))
            if cat in ('array','list'):
                et = ft['element'] if cat == 'array' else ft['args'][0]
                ec = self.category(et)
                self.schema[ec].add(label(et))
                if ec == 'inline': self.schema_walk(et, depth + 2)
            elif cat == 'inline': self.schema_walk(ft, depth + 1)

class Raw:
    def __init__(self, meta, data):
        self.m, self.d, self.p = meta, data, 0
        self.refs, self.types = [], defaultdict(set)
        self.steps = 0

    def skip(self, n):
        if n < 0 or self.p + n > len(self.d): raise ValueError(f'bad length {n} at {self.p}')
        self.p += n

    def read(self, fmt):
        p = self.p; self.skip(struct.calcsize(fmt)); return struct.unpack_from(fmt, self.d, p)[0]

    def align(self): self.skip((-self.p) % 4)

    def count(self):
        n = self.read('<i')
        if not 0 <= n <= 100000: raise ValueError(f'element budget/count {n}')
        return n

    def fields(self, t, depth):
        for field, ft, cat in self.m.fields(t, depth): self.value(ft, cat, depth, True, field)

    def value(self, t, cat, depth, aligned, field):
        self.steps += 1
        if self.steps > 200000 or depth > 12: raise ValueError('raw step/depth budget')
        self.types[cat].add(label(t))
        if cat == 'scalar':
            n = t['name'][7:]
            if n == 'String': self.skip(self.read('<i')); self.align()
            else:
                self.skip(PRIMITIVES[n])
                if aligned and PRIMITIVES[n] < 4: self.align()
        elif cat == 'enum':
            d = self.m.definition(t)
            underlying = next(f['type'] for f in d['fields'] if f['name'] == 'value__')
            self.value(underlying, 'scalar', depth, aligned, field)
        elif cat == 'uobject':
            at = self.p; f = self.read('<i'); pid = self.read('<q')
            if pid: self.refs.append((PPtr(f, pid), field, label(t), at))
        elif cat in ('list','array'):
            et = t['element'] if cat == 'array' else t['args'][0]
            ec = self.m.category(et)
            for _ in range(self.count()): self.value(et, ec, depth + 1, False, field)
            self.align()
        elif cat == 'special':
            n = t['name'][12:]
            if n == 'AnimationCurve': self.skip(self.count() * 16 + 12)
            else: self.skip(SPECIAL[n])
        elif cat == 'inline': self.fields(t, depth + 1)
        else: raise ValueError('unsupported ' + label(t))

def pointers(t):
    if isinstance(t, PPtr): yield t
    elif isinstance(t, dict):
        for x in t.values(): yield from pointers(x)
    elif isinstance(t, list):
        for x in t: yield from pointers(x)

def audit(meta, objects, census, max_files=64, max_objects=20000):
    paths = {}
    for p in sorted(objects.rglob('*.chob')):
        if p.stem in paths: raise ValueError('duplicate converted filename ' + p.stem)
        paths[p.stem] = p
    files = {}; visited = set(); scripts = Counter(); kinds = Counter(); failures = Counter()
    unresolved = Counter(); raw_targets = Counter(); raw_scripts = Counter(); raw_types = defaultdict(set)
    raw_edges = []; prefixes = []; decoded_objects = []; decoded = 0; raw_count = 0
    def get(name):
        if name not in paths: return None
        if name not in files:
            if len(files) >= max_files: raise ValueError('file budget')
            files[name] = load(paths[name])
        return files[name]
    def target(name, ptr):
        if not ptr.path: return None
        src = get(name)
        if not 0 <= ptr.file <= len(src.externals): return None
        dst = src.externals[ptr.file-1].replace('\\','/').rsplit('/',1)[-1] if ptr.file else name
        f = get(dst)
        return (dst, ptr.path) if f and ptr.path in f.objects else None
    def script(name, tree):
        ref = target(name, tree['m_Script'])
        if not ref: raise ValueError('unresolved MonoScript')
        _, kind, st = get(ref[0]).objects[ref[1]]
        if kind != 'MonoScript': raise ValueError('not MonoScript')
        return named(st['m_AssemblyName'].removesuffix('.dll'), '.'.join(x for x in (st['m_Namespace'],st['m_ClassName']) if x))
    q = deque()
    for scene in census['scenes']:
        q.extend((scene,pid) for pid, (_,k,_) in get(scene).objects.items() if k == 'GameObject')
    entries = {p.casefold(): ptr for _,k,t in get('globalgamemanagers').objects.values() if k == 'ResourceManager' for p,ptr in t['m_Container']}
    for res in census['resources']: q.append(target('globalgamemanagers', entries[res.casefold()]))
    while q:
        ref = q.popleft()
        if not ref or ref in visited: continue
        if len(visited) >= max_objects: raise ValueError('object budget')
        visited.add(ref); name,pid = ref
        _,kind,tree = get(name).objects[pid]
        if kind == 'MonoScript': continue
        kinds[kind] += 1
        for p in pointers(tree):
            if not p.path: continue
            dst = target(name,p)
            if dst: q.append(dst)
            else: unresolved[(name,p.file,p.path)] += 1
        if kind != 'MonoBehaviour': continue
        t = script(name, tree); key = label(t); scripts[key] += 1
        meta.schema_walk(t)
        if not isinstance(tree.get('_raw'), bytes): continue
        raw_count += 1; r = Raw(meta,tree['_raw'])
        try:
            r.fields(t,0)
            if r.p != len(r.d): raise ValueError(f'consumed {r.p}/{len(r.d)}')
        except (ValueError,KeyError,IndexError) as exc:
            failures[(key,str(exc))] += 1
            prefixes.append(dict(source=ref, script=key, consumed=r.p, size=len(r.d), pointers=len(r.refs)))
            continue
        decoded += 1
        decoded_objects.append(dict(source=ref, script=key, size=len(r.d)))
        for cat, ts in r.types.items(): raw_types[cat].update(ts)
        for p,field,decl,offset in r.refs:
            dst = target(name,p)
            if not dst: unresolved[(name,p.file,p.path)] += 1; continue
            _,dk,dt = get(dst[0]).objects[dst[1]]
            raw_targets[dk] += 1
            actual = label(script(dst[0],dt)) if dk == 'MonoBehaviour' else dk
            if dk == 'MonoBehaviour': raw_scripts[actual] += 1
            raw_edges.append(dict(source=ref, script=key, field=field, declared=decl, offset=offset, target=dst, actual=actual))
            q.append(dst)
    return dict(visited=len(visited), files=sorted(files), scripts=dict(scripts), classes=dict(kinds), raw_count=raw_count, decoded=decoded, decoded_objects=decoded_objects,
                failed=[dict(script=k[0],error=k[1],count=v) for k,v in failures.items()], failed_prefixes=prefixes,
                raw_targets=dict(raw_targets), raw_scripts=dict(raw_scripts), raw_types={k:sorted(v) for k,v in raw_types.items()}, raw_edges=raw_edges,
                unresolved=[dict(file=k[0],external=k[1],path=k[2],count=v) for k,v in unresolved.items()])

def main():
    p=argparse.ArgumentParser(description=__doc__); p.add_argument('metadata',type=Path); p.add_argument('objects',type=Path); p.add_argument('census',type=Path); p.add_argument('output',type=Path)
    p.add_argument('--max-files',type=int,default=64); p.add_argument('--max-objects',type=int,default=20000)  # boot defaults; raise for whole-game censuses
    a=p.parse_args(); m=Metadata(a.metadata); c=json.loads(a.census.read_text(encoding='utf-8-sig')); r=audit(m,a.objects,c,a.max_files,a.max_objects)
    r.update(schema={k:sorted(v) for k,v in m.schema.items()}, fields=sorted(m.edges), unresolved_metadata=dict(m.missing))
    with a.output.open('x',encoding='utf8') as f: json.dump(r,f,indent=2)
    print(f"{r['visited']} visited, {len(r['scripts'])} scripts, {r['decoded']}/{r['raw_count']} exact raw, {len(r['raw_edges'])} raw edges, schema { {k:len(v) for k,v in r['schema'].items()} }")

if __name__ == '__main__': main()
