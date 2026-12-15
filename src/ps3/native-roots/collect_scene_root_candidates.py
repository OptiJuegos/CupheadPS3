"""Resolve explicit CHOB pointers from selected scenes and Resources prefabs.

This is a conservative candidate census: opaque MonoBehaviour _raw bytes are
scanned for anything that resolves as a pointer. Dynamically loaded resources need
additional roots.
"""
import argparse
from collections import Counter, deque
import json
from pathlib import Path
import struct
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'cuphead360' / 'tools'))
from chob import PPtr, load


def pointers(tree):
    if isinstance(tree, PPtr):
        yield tree
    elif isinstance(tree, dict):
        for value in tree.values():
            yield from pointers(value)
    elif isinstance(tree, list):
        for value in tree:
            yield from pointers(value)


def raw_pointers(raw, source):
    """Every aligned (int32 file, int64 path) in opaque script data that could be a PPtr."""
    for offset in range(0, len(raw) - 11, 4):
        file, path = struct.unpack_from('<iq', raw, offset)
        if path and 0 <= file <= len(source.externals):
            yield PPtr(file, path)


def collect(objects, scenes, resources):
    paths = {}
    for path in sorted(objects.rglob('*.chob')):
        if path.stem in paths:
            raise ValueError(f'duplicate converted filename {path.stem}')
        paths[path.stem] = path
    files, missing, guesses = {}, Counter(), Counter()

    def file(name):
        if name not in paths:
            return None
        if name not in files:
            files[name] = load(paths[name])
        return files[name]

    def target(name, ptr, unresolved=missing):
        if not ptr.path:
            return None
        source = file(name)
        if ptr.file < 0 or ptr.file > len(source.externals):
            raise ValueError(f'bad external {name}: {ptr}')
        dest = source.externals[ptr.file - 1].replace('\\', '/').rsplit('/', 1)[-1] if ptr.file else name
        obj = file(dest)
        if obj is None or ptr.path not in obj.objects:
            unresolved[(dest, ptr.path)] += 1
            return None
        return dest, ptr.path

    ggm = file('globalgamemanagers')
    entries = {}
    for _, kind, tree in ggm.objects.values():
        if kind == 'ResourceManager':
            for p, ptr in tree['m_Container']:
                # AssetDb.ResourcePaths retains the first object for a path.
                entries.setdefault(p.casefold(), ptr)
    queue = deque()
    for scene in scenes:
        source = file(scene)
        if source is None:
            raise ValueError(f'missing scene {scene}')
        queue.extend((scene, pid) for pid, (_, kind, _) in source.objects.items() if kind == 'GameObject')
    for resource in resources:
        ptr = entries[resource.casefold()]
        ref = target('globalgamemanagers', ptr)
        if ref is None:
            raise ValueError(f'missing resource {resource}')
        queue.append(ref)
    visited, scripts, kinds = set(), Counter(), Counter()
    while queue:
        ref = queue.popleft()
        if ref in visited:
            continue
        visited.add(ref)
        name, pid = ref
        _, kind, tree = file(name).objects[pid]
        if kind == 'MonoScript':
            continue
        kinds[kind] += 1
        if kind == 'MonoBehaviour':
            script = target(name, tree['m_Script'])
            if script:
                _, skind, st = file(script[0]).objects[script[1]]
                if skind != 'MonoScript':
                    raise ValueError(f'not a MonoScript: {script}')
                assembly = st['m_AssemblyName'].removesuffix('.dll')
                cls = st['m_ClassName']
                ns = st['m_Namespace']
                scripts[(assembly, f'{ns}.{cls}' if ns else cls)] += 1
        for ptr in pointers(tree):
            child = target(name, ptr)
            if child and child not in visited:
                queue.append(child)
        if kind == 'MonoBehaviour':
            # A guess that resolves to nothing is not a broken reference: it stays out of `unresolved`.
            for ptr in raw_pointers(tree.get('_raw', b''), file(name)):
                child = target(name, ptr, guesses)
                if child and child not in visited:
                    queue.append(child)
    return dict(scenes=scenes, resources=resources, files=len(files), objects=len(visited),
                scripts=[dict(assembly=a, name=n, count=c) for (a,n),c in sorted(scripts.items())],
                classes=dict(sorted(kinds.items())),
                unresolved=[dict(file=f, path=p, count=c) for (f,p),c in sorted(missing.items())])


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('game_data', type=Path)
    p.add_argument('output', type=Path)
    p.add_argument('--scene', action='append', default=[])
    p.add_argument('--resource', action='append', default=[])
    args = p.parse_args()
    if not args.scene and not args.resource:
        p.error('select a scene or resource')
    result = collect(args.game_data / 'objects', args.scene, args.resource)
    with args.output.open('x', encoding='utf8') as out:
        json.dump(result, out, indent=2, ensure_ascii=True)
    print(f"{result['objects']} objects in {result['files']} files; {len(result['scripts'])} scripts, {len(result['classes'])} classes, {len(result['unresolved'])} unresolved pointers")


if __name__ == '__main__':
    main()
