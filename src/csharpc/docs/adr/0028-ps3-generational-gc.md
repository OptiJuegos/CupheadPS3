# ADR 0028 — Generational collection on the PS3

- **Status:** Implemented, opt-in: compile with `--gc-nursery` (`build_ps3_native_player.ps1 -GcNursery`) and
  link a runtime built with `-DCSRT_GC_NURSERY_DEFAULT`.

## Context

A full collection marks about 90 MB of live heap in the Cuphead player: a 110 to 180 ms stop, about one a
second of play. .NET's collector avoids most of them with generations. The non-moving nursery of ADR 0004
(young chunks, promoted when they keep a survivor, never allocated into again until a major) does not fit a
console: each minor left every class's current chunk behind, and the player ran out of memory while loading a
level (646 chunks, 128 MB mapped for 58 MB live).

## Decision

On the PS3, generations are **sticky mark bits** with a **card table** (`runtime/gc_cards.h`):

- A survivor keeps its mark bit. Old means marked, young means not yet. There are no young chunks: every free
  slot of every chunk is reused, as without generations.
- A minor collection marks from the roots and from the old objects on marked cards, sweeps every chunk and
  keeps the marks. A major collection clears the marks first.
- The GC area is one 256 MB range, so the card table is flat: one byte per 2 KB (128 KB). The write barrier
  stores one byte.
- A major runs when what survived minors since the last one reaches the allocation budget, when memory runs
  short, or on `GC.Collect`. Only majors compact (ADR 0027).
- The nursery budget is 4 MB (`CSRT_GC_NURSERY_MB`).

Other targets keep the ADR 0004 nursery.

## Related fixes

- Constant data (`.data.rel.ro`, `.opd`, `.got`, about 19 MB) is no longer scanned for roots; a collection's
  root phase fell from 12 ms to 2 ms.
- The PS3 ABI converter accepts an `r11` value loaded from an element address and passed as a stack argument.

## Verification

Samples 650 to 652, 1890 and 1891 pass on the PPU under RPCS3, also with the compaction stress and verify
builds. A 12,000 frame run of five boss levels finished without exceptions.

## Result on the boss tour

Not adopted by the Cuphead player. Fights run at 60 fps with no collections under both collectors; the collections
happen while levels load. Over all 25 bosses the generational build ran out of memory loading the OldMan level,
in the unload pass, where old garbage still waited for a major.

## Consequences

- Heap reference stores cost a call into the runtime.
- Old garbage waits for a major.
- Timings come from RPCS3, not from a console.
