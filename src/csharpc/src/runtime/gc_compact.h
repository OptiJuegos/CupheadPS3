// Selective compaction (docs/adr/0027-selective-compaction.md), part of gc.c and included by it once.
//
// Before a collection that finds memory short, sparse chunks are chosen as candidates. While marking, every word that is not a mapped
// reference pins the candidate slot it names: stacks, statics, thread-local storage, objects without a map and
// the words of a mapped object outside its map. So a map that misses a field costs a move, never correctness.
// After marking, the other survivors of the candidates move into free slots of chunks of their size class,
// their old slot keeps the new address, the mapped references and the weak table are rewritten, and the sweep
// finds the old slots unmarked.

#define COMPACT_CHUNKS 512                        // candidates a collection can take
#define COMPACT_BITMAP_WORDS ((size_t)32 * 1024)  // their pinned and moved bits, two per slot
#define COMPACT_ARRAY_DATA 16  // { method table, length, data }

extern const uint16_t* const csrt_gc_ref_maps[] __attribute__((weak));

typedef struct {
    Chunk* chunk;
    uint64_t* pinned;
    uint64_t* moved;  // the slot's object left; its first word is its new address
} CompactChunk;

static struct {
    CompactChunk* chunks;      // COMPACT_CHUNKS of them, in pages the roots don't include
    uint64_t* bitmaps;         // COMPACT_BITMAP_WORDS after them
    size_t count;
    Chunk* target[NUM_CLASSES];  // where the class's next free slot is looked for
    size_t moved_objects, moved_bytes;
} s_compact;

static inline size_t compact_used(const Chunk* c) {
    size_t used = 0;
    for (size_t w = 0; w < (c->slots + 63) / 64; w++) used += (size_t)__builtin_popcountll(c->allocated[w]);
    return used;
}

static bool compact_reserve(void) {
    if (s_compact.chunks) return true;
    size_t entries = COMPACT_CHUNKS * sizeof(CompactChunk);
    uint8_t* pages = csrt_ps3_gc_mmap(entries + COMPACT_BITMAP_WORDS * sizeof(uint64_t), 64 * 1024);
    if (!pages) return false;
    s_compact.chunks = (CompactChunk*)pages;
    s_compact.bitmaps = (uint64_t*)(pages + entries);
    return true;
}

/// Chooses the candidates, sparsest first, as long as the rest of each class has room for what they hold.
/// Caller holds g.lock with the world stopped, before the roots are scanned.
static void compact_select(void) {
    s_compact.count = 0;
    s_compact.moved_objects = s_compact.moved_bytes = 0;
#if CSRT_HAS_NURSERY
    if (g.minor) return;  // a minor does not trace old objects, so it cannot rewrite their references
#endif
    if (csrt_ps3_gc_user_memory_free_bytes() > COMPACT_BELOW_FREE || !compact_reserve()) return;
    size_t words_taken = 0;
    static size_t room[NUM_CLASSES], moving[NUM_CLASSES];
    memset(room, 0, sizeof room);
    memset(moving, 0, sizeof moving);
    for (Chunk* c = g.chunks; c; c = c->next)
        if (c->object_size) room[c->size_class] += c->slots - compact_used(c);
    for (size_t eighths = 1; eighths <= COMPACT_MAX_EIGHTHS; eighths++) {
        for (Chunk* c = g.chunks; c && s_compact.count < COMPACT_CHUNKS; c = c->next) {
            if (!c->object_size || c->evacuating) continue;
            size_t used = compact_used(c), free_here = c->slots - used, words = (c->slots + 63) / 64;
            if (words_taken + 2 * words > COMPACT_BITMAP_WORDS) continue;
            if (used * 8 > c->slots * eighths || room[c->size_class] < free_here
                || room[c->size_class] - free_here < moving[c->size_class] + used) continue;
            room[c->size_class] -= free_here;
            moving[c->size_class] += used;
            CompactChunk* entry = &s_compact.chunks[s_compact.count++];
            entry->chunk = c;
            entry->pinned = s_compact.bitmaps + words_taken;
            entry->moved = entry->pinned + words;
            memset(entry->pinned, 0, 2 * words * sizeof(uint64_t));
            words_taken += 2 * words;
            c->evacuating = (uint16_t)s_compact.count;
        }
    }
}

/// A word that is not a mapped reference names slot `index` of candidate chunk `c`: it stays.
static void compact_pin(const Chunk* c, size_t index) {
    bit_set(s_compact.chunks[c->evacuating - 1].pinned, index);
}

/// The chunk and slot `word` points into, when that is a slot of a candidate.
static CompactChunk* compact_entry(uintptr_t word, size_t* index) {
    if (word < g.heap_min || word >= g.heap_max) return NULL;
    uintptr_t base = word & ~(CHUNK_SIZE - 1);
    if (!chunk_set_contains(base)) return NULL;
    const Chunk* c = (const Chunk*)base;
    if (!c->evacuating || word - base < CHUNK_HEADER) return NULL;
    *index = (word - base - CHUNK_HEADER) / c->object_size;
    return *index < c->slots ? &s_compact.chunks[c->evacuating - 1] : NULL;
}

static void compact_pin_address(uintptr_t word) {
    size_t index;
    CompactChunk* entry = compact_entry(word, &index);
    if (entry) bit_set(entry->pinned, index);
}

/// Where `word` points after the moves.
static inline uintptr_t compact_forward(uintptr_t word) {
    size_t index;
    CompactChunk* entry = compact_entry(word, &index);
    if (!entry || !bit_get(entry->moved, index)) return word;
    uintptr_t slot = (uintptr_t)entry->chunk + CHUNK_HEADER + index * entry->chunk->object_size;
    return *(const uintptr_t*)slot + (word - slot);
}

/// A free, unclaimed slot of the class outside the candidates, marked and allocated; NULL when there is none.
static uint8_t* compact_take_slot(uint32_t cls) {
    Chunk* c = s_compact.target[cls] ? s_compact.target[cls] : g.chunks;
    for (; c; c = c->next) {
        if (c->object_size == 0 || c->size_class != cls || c->evacuating) continue;
        for (size_t w = 0; w < (c->slots + 63) / 64; w++) {
            uint64_t free_bits = ~c->allocated[w] & valid_mask(c, w);
            if (!free_bits) continue;
            size_t index = w * 64 + (size_t)__builtin_ctzll(free_bits);
            uint8_t* slot = (uint8_t*)c + CHUNK_HEADER + index * c->object_size;
            if (!csrt_ps3_gc_commit(slot, c->object_size)) return NULL;
            bit_set(c->allocated, index);
            bit_set(c->marked, index);
            s_compact.target[cls] = c;
            return slot;
        }
    }
    s_compact.target[cls] = NULL;
    return NULL;
}

static void compact_move(CompactChunk* entry) {
    Chunk* c = entry->chunk;
    for (size_t i = 0; i < c->slots; i++) {
        if (!bit_get(c->marked, i) || bit_get(entry->pinned, i) || (c->fixed && bit_get(c->fixed, i))) continue;
        uint8_t* from = (uint8_t*)c + CHUNK_HEADER + i * c->object_size;
        // No method table: a claimed slot not handed out yet, not an object.
        if (!*(const csrt_MethodTable* const*)from) continue;
        uint8_t* to = compact_take_slot(c->size_class);
        if (!to) return;
        memcpy(to, from, c->object_size);
        *(uintptr_t*)from = (uintptr_t)to;
        bit_set(entry->moved, i);
        c->marked[i >> 6] &= ~((uint64_t)1 << (i & 63));
        s_compact.moved_objects++;
        s_compact.moved_bytes += c->object_size;
    }
}

static inline void compact_update(uintptr_t* reference) {
    uintptr_t moved = compact_forward(*reference);
    if (moved != *reference) *reference = moved;
}

/// Rewrites the mapped references of one survivor.
static void compact_fix_object(uint8_t* start, size_t size) {
    const csrt_MethodTable* mt = *(const csrt_MethodTable* const*)start;
    if (!mt || (mt->flags & CSRT_MT_NO_REFERENCES)) return;
    if (mt->flags & CSRT_MT_REFERENCE_ELEMENTS) {
        for (size_t offset = COMPACT_ARRAY_DATA; offset + sizeof(uintptr_t) <= size; offset += sizeof(uintptr_t))
            compact_update((uintptr_t*)(start + offset));
        return;
    }
    uint32_t number = mt->flags >> CSRT_MT_REF_MAP_SHIFT;
    if (!number) return;  // its words pinned what they name
    const uint16_t* map = csrt_gc_ref_maps[number - 1];
    if (mt->base != (const csrt_MethodTable*)&csrt_Array_MT) {
        for (size_t i = 1; i <= map[0]; i++) compact_update((uintptr_t*)(start + map[i]));
        return;
    }
    // An array of structs: the map lists one element's references; `reserved` is the element size.
    for (size_t element = COMPACT_ARRAY_DATA; element + mt->reserved <= size; element += mt->reserved)
        for (size_t i = 1; i <= map[0]; i++) compact_update((uintptr_t*)(start + element + map[i]));
}

static void compact_fix_heap(void) {
    for (Chunk* c = g.chunks; c; c = c->next) {
        for (size_t w = 0; w < (c->slots + 63) / 64 && c->object_size; w++) {
            for (uint64_t bits = c->marked[w]; bits; bits &= bits - 1) {
                size_t index = w * 64 + (size_t)__builtin_ctzll(bits);
                compact_fix_object((uint8_t*)c + CHUNK_HEADER + index * c->object_size, c->object_size);
            }
        }
    }
    for (size_t i = 0; i < g.large_count; i++)
        if (g.large[i].marked) compact_fix_object(g.large[i].start, g.large[i].size);
    for (size_t i = 0; weak.any && i < weak.count; i++) {
        WeakSlot* s = &weak.slots[i];
        if (weak_slot_kind(s) == 0) continue;
        s->target = weak_pointer_encode((void*)compact_forward(weak_pointer_decode(s->target)));
        s->value = weak_pointer_encode((void*)compact_forward(weak_pointer_decode(s->value)));
        s->owner = weak_pointer_encode((void*)compact_forward(weak_pointer_decode(s->owner)));
    }
}

#if defined(CSRT_GC_COMPACT_VERIFY)
// Debug build: after the rewrite, no word of the heap or the roots may still name a slot an object left. Each
// kind found is kept here and printed once the world runs.
#define STALE_KINDS 64
static struct { const char* type; size_t offset, seen; } s_stale[STALE_KINDS];

static void compact_check_word(uintptr_t word, const char* type, size_t offset) {
    size_t index;
    CompactChunk* entry = compact_entry(word, &index);
    if (!entry || !bit_get(entry->moved, index)) return;
    size_t i = 0;
    while (i < STALE_KINDS && s_stale[i].type && (s_stale[i].type != type || s_stale[i].offset != offset)) i++;
    if (i == STALE_KINDS) return;
    s_stale[i].type = type;
    s_stale[i].offset = offset;
    s_stale[i].seen++;
}

CSRT_GC_NO_SANITIZE static void compact_check_object(const uint8_t* start, size_t size) {
    const csrt_MethodTable* mt = *(const csrt_MethodTable* const*)start;
    if (!mt || (mt->flags & CSRT_MT_NO_REFERENCES)) return;
    for (size_t offset = sizeof(void*); offset + sizeof(void*) <= size; offset += sizeof(void*))
        compact_check_word(*(const uintptr_t*)(start + offset), mt->name, offset);
}

CSRT_GC_NO_SANITIZE static void compact_verify(void) {
    for (Chunk* c = g.chunks; c; c = c->next)
        for (size_t i = 0; c->object_size && i < c->slots; i++)
            if (bit_get(c->marked, i)) compact_check_object((uint8_t*)c + CHUNK_HEADER + i * c->object_size, c->object_size);
    for (size_t i = 0; i < g.large_count; i++)
        if (g.large[i].marked) compact_check_object(g.large[i].start, g.large[i].size);
    for (size_t i = 0; i < g.segment_count; i++)
        for (const uintptr_t* p = (const uintptr_t*)g.segments[i].lo; p + 1 <= (const uintptr_t*)g.segments[i].hi; p++)
            compact_check_word(*p, "static data", (uintptr_t)p);
}

// Caller holds g.lock and the world runs.
static void compact_print_stale(void) {
    for (size_t i = 0; i < STALE_KINDS && s_stale[i].type; i++)
        printf("[gcstale] %s offset %zu seen %zu\n", s_stale[i].type, s_stale[i].offset, s_stale[i].seen);
    memset(s_stale, 0, sizeof s_stale);
}
#endif

// The slots a thread's allocation word still has to hand out are not objects, though they may still carry a dead
// one's method table: moving one would free it under the cache, to be handed out twice.
static void compact_pin_caches(void) {
    for (csrt_GcThread* t = g.threads; t; t = t->next) {
        if (!t->cache) continue;
        for (size_t cls = 0; cls < NUM_CLASSES; cls++) {
            AllocCache* ac = &((AllocCache*)t->cache)[cls];
            if (!ac->word_base) continue;
            size_t w;
            Chunk* c = cache_word(ac, &w);
            if (!c->evacuating) continue;
            for (uint64_t bits = ac->free_bits; bits; bits &= bits - 1) compact_pin(c, w * 64 + (size_t)__builtin_ctzll(bits));
        }
    }
}

// The forwarding addresses go once nothing needs them: a slot claimed again within its size class keeps its first
// word until the new object's method table is stored, and the collector must read that as a dead object's or none.
static void compact_clear_moved(void) {
    for (size_t i = 0; i < s_compact.count; i++) {
        CompactChunk* entry = &s_compact.chunks[i];
        for (size_t slot = 0; slot < entry->chunk->slots; slot++)
            if (bit_get(entry->moved, slot)) *(uintptr_t*)((uint8_t*)entry->chunk + CHUNK_HEADER + slot * entry->chunk->object_size) = 0;
    }
}

/// Moves and rewrites. Caller holds g.lock with the world stopped, after all marking and before the sweep.
static void compact_run(void) {
    if (!s_compact.count) return;
    // Tables keyed by address, which are not rewritten.
    compact_pin_caches();
    csrt_monitors_each_object(compact_pin_address);
    for (size_t i = 0; fin.table && i < fin.cap; i++)
        if (fin.table[i].obj != FIN_EMPTY && fin.table[i].obj != FIN_DELETED) compact_pin_address(fin.table[i].obj);
    for (size_t i = 0; i < fin.q_len; i++) compact_pin_address(fin.queue[fin.q_head + i].obj);

    memset(s_compact.target, 0, sizeof s_compact.target);
    for (size_t i = 0; i < s_compact.count; i++) compact_move(&s_compact.chunks[i]);
    if (s_compact.moved_objects) compact_fix_heap();
#if defined(CSRT_GC_COMPACT_VERIFY)
    compact_verify();
#endif
    compact_clear_moved();
    for (size_t i = 0; i < s_compact.count; i++) s_compact.chunks[i].chunk->evacuating = 0;
}
