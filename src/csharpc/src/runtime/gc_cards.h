// The PPU's card table (the nursery build on PS3), part of gc.c and included by it once.
//
// The GC area is one range, so a byte per 2 KB of it records where the heap was stored into since the last
// collection, as .NET's card table. A minor collection scans the old (marked) slots those bytes cover, and so
// never a released page, which holds none. Large objects in the newlib arena lie outside the area: they are
// scanned whole when any of them was stored into (g.large_dirty).

#define CARD_SHIFT 11
#define CARD_SIZE ((size_t)1 << CARD_SHIFT)
#define CARD_COUNT (CSRT_PS3_GC_AREA_SIZE >> CARD_SHIFT)

static uint8_t s_cards[CARD_COUNT];
static uintptr_t s_card_base;  // the area's first byte

static void scan_range(const void* from, const void* to);

static inline bool cards_cover(const void* p) { return (uintptr_t)p - s_card_base < CSRT_PS3_GC_AREA_SIZE; }

/// Records a store of a reference at `slot`.
static inline void card_mark(uintptr_t slot) {
    uintptr_t card = (slot - s_card_base) >> CARD_SHIFT;
    if (card < CARD_COUNT) s_cards[card] = 1;
    else if (slot >= g.heap_min && slot < g.heap_max) g.large_dirty = true;
}

static void cards_mark_range(const void* start, size_t bytes) {
    uintptr_t end = (uintptr_t)start + bytes;
    for (uintptr_t p = (uintptr_t)start; p < end; p = (p | (CARD_SIZE - 1)) + 1) card_mark(p);
}

/// Scans the words of an object that lie between lo and hi.
static void cards_scan_object(const uint8_t* start, size_t size, const uint8_t* lo, const uint8_t* hi) {
    const csrt_MethodTable* mt = *(const csrt_MethodTable* const*)start;
    if (!mt || (mt->flags & CSRT_MT_NO_REFERENCES)) return;
    const uint8_t* from = start + sizeof(void*) > lo ? start + sizeof(void*) : lo;
    const uint8_t* to = start + size < hi ? start + size : hi;
    if (from < to) scan_range(from, to);
}

/// The old objects of a chunk that lie on a marked card.
static void cards_scan_chunk(const Chunk* c) {
    const uint8_t* cards = &s_cards[((uintptr_t)c - s_card_base) >> CARD_SHIFT];
    const uint8_t* slots = (const uint8_t*)c + CHUNK_HEADER;
    for (size_t card = 0; card < CHUNK_SIZE >> CARD_SHIFT; card++) {
        if (!cards[card]) continue;
        const uint8_t* lo = (const uint8_t*)c + card * CARD_SIZE;
        const uint8_t* hi = lo + CARD_SIZE;
        size_t index = lo > slots ? (size_t)(lo - slots) / c->object_size : 0;
        for (; index < c->slots && slots + index * c->object_size < hi; index++)
            if (bit_get(c->marked, index)) cards_scan_object(slots + index * c->object_size, c->object_size, lo, hi);
    }
}

/// The marked cards of a large object in the area.
static void cards_scan_large(const uint8_t* start, size_t size) {
    size_t card = ((uintptr_t)start - s_card_base) >> CARD_SHIFT;
    size_t last = ((uintptr_t)start + size - 1 - s_card_base) >> CARD_SHIFT;
    for (; card <= last; card++) {
        if (!s_cards[card]) continue;
        const uint8_t* lo = (const uint8_t*)(s_card_base + card * CARD_SIZE);
        cards_scan_object(start, size, lo, lo + CARD_SIZE);
    }
}

static void cards_clear(void) { memset(s_cards, 0, sizeof s_cards); }
