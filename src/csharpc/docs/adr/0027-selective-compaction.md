# ADR 0027 — Selective compaction for the PS3 heap

- **Status:** Accepted. Implemented behind `-DCSRT_GC_COMPACT` (`runtime/gc_compact.h`); off by default.

## Context

The collector is conservative and non-moving (ADR 0004). On the PS3 the Cuphead player keeps about 80 MB
live in about 129 MB of mapped heap: survivors are spread over partly used 256 KiB chunks, and a 64 KiB page
stays mapped while one slot on it is allocated. The game runs out of memory at its last levels.

## Measurement

The diagnostic collector (`CSRT_PS3_GC_DIAGNOSTICS`, `[gccompact]` lines) computes, after each collection, the
pages left if every slot no root names moved into as few pages as possible. Over a 20-level run:

- slot pages could shrink by 16 to 37 MB;
- conservative roots (stacks and static data) name about 3,000 of 500,000 to 700,000 live slots.

The figure is an upper bound: it leaves out the objects the rules below pin for other reasons.

## Decision

Keep roots conservative. Make heap references precise. Move only what nothing conservative names (Bartlett's
mostly-copying, as selective evacuation of sparse chunks into free slots of the same size class).

1. **Reference maps.** csharpc emits, beside the method tables, a table of method table and reference offsets
   for each type whose layout it knows exactly. Arrays of references need no entry
   (`CSRT_MT_REFERENCE_ELEMENTS`). A type without an entry is scanned as today, and everything it names is
   pinned. So missing coverage costs memory, never correctness.
2. **Pinned objects:** named by a stack, register, static or thread-local word; named by an object without a
   map; identity hash taken (the hash is the address); monitor, weak handle, ephemeron, finalizer or GC handle
   entry; large objects.
3. **Collection order:** mark, choose sparse chunks, copy unpinned survivors and leave a forwarding address,
   rewrite every mapped reference and reference array, free the old slots, release pages.

## Verification before anything moves

A check build scans every mapped object conservatively as well, and reports any word that resolves to a heap
object at an offset the map does not list. The game run and the sample suite must report none. After that, a
stress mode moves every movable object at each collection.

## Check build result

`-DCSRT_GC_CHECK_MAPS=1` (`[gcmaps]` lines) over the first boss fights: about 200,000 mapped objects a
collection, ten type and offset pairs whose word resolves to a heap object outside the map. Every one points
into the middle of another object, which a managed reference never does: they are numbers that look like
addresses. Boxed structs, delegates and closure environments have no map yet.

## First results

A stress build (`-DCSRT_GC_COMPACT_STRESS`, `-DCSRT_GC_COMPACT_VERIFY`) ran 3,000 frames clean. Compacting
every collection with at most 96 candidates reached one level further than no compaction before running out of
memory, and the average pause rose from about 94 ms to about 218 ms.

## Policy

A collection compacts only when less user memory is free than one allocation budget (`COMPACT_BELOW_FREE`,
24 MB), and takes up to 512 candidates. With it the OldMan fight loaded directly fits (it ran out of memory
before). The full boss tour still runs out at OldMan, with about 155 ms average pause: what the game retains
from earlier levels is larger than what compaction recovers.

## Consequences

- Compiler change: map emission for classes, array elements and boxed structs.
- A wrong map corrupts memory far from its cause; hence the check build.
- Pauses grow by the copy and the reference rewrite.
