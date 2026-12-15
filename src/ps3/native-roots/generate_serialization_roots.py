"""Generate bounded explicit boot roots from the verified CHOB/Cecil audit.

No wildcard roots or subclass expansion. Collection rows name one exact element
definition; the compiler creates the real closed List<T> or SZ array table.
"""
import argparse
from collections import Counter
import json
from pathlib import Path
import re

SCALARS = {'System.' + s for s in ('Boolean', 'Byte', 'SByte', 'Char', 'Int16',
           'UInt16', 'Int32', 'UInt32', 'Int64', 'UInt64', 'Single', 'Double', 'String')}
PRIORITY = {'metadata': 0, 'allocation': 1, 'serialized': 2, 'members': 3, 'all': 4}
LIST_PREFIX = 'mscorlib:System.Collections.Generic.List`1<'


def player_aliases(source):
    block = re.search(r'\bplayerClass\s*=\s*new Dictionary<string, string>\s*\{([^{}]*)\}\s*;', source)
    if block is None:
        raise ValueError('cannot locate engine playerClass alias table')
    body = re.sub(r'//[^\n]*', '', block[1])
    aliases = {}
    entry = r'\s*\["([\w]+)"\]\s*=\s*"([\w]+)"\s*(?:,|$)'
    while body.strip():
        match = re.match(entry, body)
        if match is None or match[1] in aliases:
            raise ValueError('unsupported or duplicate playerClass alias entry')
        aliases[match[1]] = match[2]
        body = body[match.end():]
    return aliases


def observed_alias_allocations(classes, aliases, definitions):
    """Resolve observed editor names using AssetDb.UnityType's lookup scope."""
    for original in sorted(classes.keys() & aliases.keys()):
        if classes[original] <= 0:
            continue
        name, seen = original, set()
        while name in aliases:
            if name in seen:
                raise ValueError('asset alias cycle: ' + original)
            seen.add(name)
            name = aliases[name]
        names = {prefix + name for prefix in ('UnityEngine.', 'UnityEngine.Audio.', 'UnityEngine.U2D.')}
        matches = [key for key, t in definitions.items()
                   if t['asm'].startswith('UnityEngine') and t['name'] in names]
        if len(matches) != 1:
            raise ValueError(f'asset alias {original}: expected one player definition, found {matches}')
        key = matches[0]
        t = definitions[key]
        if any(t[k] for k in ('abstract', 'interface', 'generic', 'value')):
            raise ValueError('asset alias requires a concrete player class: ' + key)
        current, seen = key, set()
        while current not in seen:
            seen.add(current)
            d = definitions.get(current)
            if d is None:
                break
            if d['name'] == 'UnityEngine.Object' and d['asm'].startswith('UnityEngine'):
                break
            base = d['base']
            if not base or base['kind'] != 'named':
                break
            current = base['asm'] + ':' + base['name']
        else:
            raise ValueError('asset alias base cycle: ' + key)
        if d is None or d['name'] != 'UnityEngine.Object' or not d['asm'].startswith('UnityEngine'):
            raise ValueError('asset alias is not a verified UnityEngine.Object: ' + key)
        yield key


def generate(base, union, metadata, classes=None, aliases=None):
    definitions = {t['asm'] + ':' + t['name']: t for t in metadata}
    named, collections = {}, set()

    def add(key, mode):
        if key not in definitions:
            raise ValueError('missing exact definition: ' + key)
        if PRIORITY[mode] >= PRIORITY.get(named.get(key), -1):
            named[key] = mode

    for line in base.splitlines():
        if not line.strip() or line.lstrip().startswith('#'):
            continue
        assembly, name, mode = line.split('\t')
        if mode in ('array', 'list'):
            key = assembly + ':' + name.replace('+', '/')
            if not (assembly == '@bcl' and name in SCALARS) and (key not in definitions or definitions[key]['generic']):
                raise ValueError('invalid base collection element: ' + key)
            collections.add((assembly, name, mode))
        else:
            add(assembly + ':' + name.replace('+', '/'), mode)
    for key in union['new_scripts']:
        add(key, 'members')
    for key in union['new_builtins']:
        add(key, 'allocation')
    if classes is not None and aliases is not None:
        for key in observed_alias_allocations(classes, aliases, definitions):
            add(key, 'allocation')
    schema = union['schema']
    for key in schema['inline']:
        add(key, 'serialized')
    for key in set(schema['enum']) | set(schema['special']) | set(schema['uobject']):
        add(key, 'metadata')
    for mode in ('array', 'list'):
        for shape in schema[mode]:
            if mode == 'array' and shape.endswith('[]'):
                key = shape[:-2]
            elif mode == 'list' and shape.startswith(LIST_PREFIX) and shape.endswith('>'):
                key = shape[len(LIST_PREFIX):-1]
            else:
                raise ValueError('unsupported collection shape: ' + shape)
            assembly, name = key.split(':', 1)
            if assembly == 'mscorlib' and name in SCALARS:
                assembly = '@bcl'
            elif key not in definitions:
                raise ValueError('missing exact collection element: ' + key)
            elif definitions[key]['generic']:
                raise ValueError('generic element outside bounded grammar: ' + key)
            collections.add((assembly, name.replace('/', '+'), mode))
    rows = [(key.split(':', 1)[0], key.split(':', 1)[1].replace('/', '+'), mode)
            for key, mode in named.items()] + list(collections)
    if len(rows) > 4096:
        raise ValueError('root budget exceeded')
    return sorted(rows)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    for key in ('base', 'union', 'metadata', 'output'):
        p.add_argument(key, type=Path)
    p.add_argument('--audit', type=Path, help='CHOB audit with observed asset classes')
    p.add_argument('--asset-db', type=Path, help='engine source declaring playerClass aliases')
    a = p.parse_args()
    if (a.audit is None) != (a.asset_db is None):
        p.error('--audit and --asset-db must be supplied together')
    rows = generate(a.base.read_text(encoding='utf-8-sig'),
                    json.loads(a.union.read_text(encoding='utf-8-sig')),
                    json.loads(a.metadata.read_text(encoding='utf-8-sig')),
                    json.loads(a.audit.read_text(encoding='utf-8-sig'))['classes'] if a.audit else None,
                    player_aliases(a.asset_db.read_text(encoding='utf-8-sig')) if a.asset_db else None)
    counts = Counter(row[2] for row in rows)
    with a.output.open('x', encoding='utf-8', newline='\n') as f:
        f.write('# Boot scene CHOB/Cecil roots; excludes dynamic loads.\n')
        f.write('# ' + ', '.join(f'{k}={v}' for k, v in sorted(counts.items())) + '\n')
        for row in rows:
            f.write('\t'.join(row) + '\n')
    print(len(rows), 'rows:', dict(sorted(counts.items())))


if __name__ == '__main__':
    main()
