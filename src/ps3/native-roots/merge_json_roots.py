"""Extend a manifest from exact Unity JsonUtility type arguments and field metadata.

Uses the same visibility/publicizer and serializability rules as the CHOB audit.
JSON conversion walks fields of Unity value types too (unlike binary decoding),
and FromJson accepts deeper input than the writer's depth limit. Do not follow
Unity Object references, which are encoded as instance IDs. No subtype guesses.
"""
import argparse
import json
from collections import defaultdict
from pathlib import Path

from scene_serialization_audit import Metadata, label, named
from generate_serialization_roots import generate, PRIORITY


def merge(base, evidence, meta):
    roots = {label(named(e['assembly'], e['type'])) for e in evidence['evidence']}
    if not roots:
        raise ValueError('no exact JSON type arguments')
    seen, edges = set(), set()
    schema = defaultdict(set)

    def walk(t, depth=0):
        key = label(t)
        if key in seen:
            return
        if depth > 32 or len(seen) >= 4096:
            raise ValueError('JSON field graph budget exceeded')
        if not meta.definition(t):
            raise ValueError('unresolved JSON payload: ' + key)
        seen.add(key)
        schema['inline'].add(key)
        # Depth zero here is intentional: the reader accepts all serialized
        # fields, even if the writer omitted some at its depth cutoff.
        for field, ft, cat in meta.fields(t, 0):
            edges.add((key, field, label(ft), cat))
            schema[cat].add(label(ft))
            if cat in ('array', 'list'):
                et = ft['element'] if cat == 'array' else ft['args'][0]
                ec = meta.category(et)
                if not ec:
                    raise ValueError('unresolved collection element: ' + label(et))
                schema[ec].add(label(et))
                if ec in ('inline', 'special'):
                    walk(et, depth+1)
            elif cat in ('inline', 'special'):
                walk(ft, depth+1)

    for root in sorted(roots):
        assembly, name = root.split(':', 1)
        t = named(assembly, name)
        if meta.category(t) not in ('inline', 'special'):
            raise ValueError('unsupported JSON root: ' + root)
        walk(t)
    # Missing metadata is not proof of an unsupported/nonserialized type.
    if meta.missing:
        raise ValueError('unresolved field metadata: ' + repr(meta.missing))

    union = dict(new_scripts=[], new_builtins=[], schema={k: sorted(schema[k])
                 for k in ('inline', 'enum', 'special', 'uobject', 'array', 'list')})
    rows = generate('', union, list(meta.catalog.values()))
    original = [tuple(line.split('\t')) for line in base.splitlines()
                if line.strip() and not line.lstrip().startswith('#')]
    existing = set(original)
    strength = dict(PRIORITY, xml=5)
    strongest = defaultdict(lambda: -1)
    for a, n, mode in original:
        if mode in strength:
            strongest[a, n] = max(strongest[a, n], strength[mode])
    delta = []
    for a, n, mode in rows:
        if (a, n, mode) in existing or (mode == 'list' and (a, n, 'list-xml') in existing):
            continue
        if mode in strength and strongest[a, n] >= strength[mode]:
            continue
        delta.append((a, n, mode))
    # Conservative bound on physical rows; actual compiler budget is unique types.
    if len(original) + len(delta) > 4096:
        raise ValueError('manifest budget exceeded')
    return original + sorted(delta), dict(roots=sorted(roots), visited=sorted(seen),
        edges=sorted(edges), delta=sorted(delta), unresolved=evidence['unresolved'])


def main():
    p = argparse.ArgumentParser(description=__doc__)
    for n in ('base', 'evidence', 'metadata', 'output', 'report'):
        p.add_argument(n, type=Path)
    a = p.parse_args()
    rows, report = merge(a.base.read_text(encoding='utf-8-sig'),
        json.loads(a.evidence.read_text(encoding='utf-8-sig')), Metadata(a.metadata))
    with a.output.open('x', encoding='utf8', newline='\n') as f:
        f.write('# Prior roots preserved; exact JSON payload field graph from IL calls.\n')
        f.writelines('\t'.join(r)+'\n' for r in rows)
    with a.report.open('x', encoding='utf8') as f:
        json.dump(report, f, indent=2)
    print('physical', len(rows), 'roots',len(report['roots']), 'field types',len(report['visited']),
          'edges',len(report['edges']), 'delta',len(report['delta']), 'unresolved calls',len(report['unresolved']))


if __name__ == '__main__':
    main()
