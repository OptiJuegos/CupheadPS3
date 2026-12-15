/* First-fit allocator over the RSX's local memory. The memory is described by an
 * address-ordered list of blocks, each free or used, that together cover it; a
 * free block is split on allocation and merged with its free neighbours when
 * given back. The list lives in a fixed table: nothing of it is in the memory
 * it describes, which the PPU reaches only through slow uncached accesses. */
#include <stdio.h>
#include <string.h>
#include "ps3_vram.h"

#define VRAM_BLOCKS 4096

typedef struct vram_block {
    uint32_t start, size;
    int used;
} vram_block;

static vram_block vram_list[VRAM_BLOCKS];
static int vram_count;
static uintptr_t vram_base;

void ps3_vram_init(void* base, uint32_t size) {
    vram_base = (uintptr_t)base;
    vram_list[0].start = 0;
    vram_list[0].size = size;
    vram_list[0].used = 0;
    vram_count = 1;
}

static void vram_insert(int at, uint32_t start, uint32_t size, int used) {
    memmove(&vram_list[at + 1], &vram_list[at], (size_t)(vram_count - at) * sizeof(vram_block));
    vram_list[at].start = start;
    vram_list[at].size = size;
    vram_list[at].used = used;
    ++vram_count;
}

static void vram_remove(int at) {
    memmove(&vram_list[at], &vram_list[at + 1], (size_t)(vram_count - at - 1) * sizeof(vram_block));
    --vram_count;
}

void* ps3_vram_alloc(uint32_t size, uint32_t align) {
    int i;
    if (size == 0) return NULL;
    for (i = 0; i < vram_count; ++i) {
        vram_block* b = &vram_list[i];
        uint32_t start = (uint32_t)(((vram_base + b->start + align - 1) & ~(uintptr_t)(align - 1)) - vram_base);
        uint32_t lead = start - b->start;
        if (b->used || lead > b->size || b->size - lead < size) continue;
        /* A split takes up to two more entries: the lead and the tail stay free blocks of their own. */
        if (vram_count + 2 > VRAM_BLOCKS) {
            printf("[vram] block table full (%d blocks)\n", vram_count);
            return NULL;
        }
        if (lead > 0) {
            vram_insert(i, b->start, lead, 0);
            ++i;
            b = &vram_list[i];
            b->start += lead;
            b->size -= lead;
        }
        if (b->size > size) vram_insert(i + 1, b->start + size, b->size - size, 0);
        b->size = size;
        b->used = 1;
        return (void*)(vram_base + b->start);
    }
    return NULL;
}

void ps3_vram_free(void* p) {
    uint32_t start;
    int lo = 0, hi = vram_count - 1;
    if (p == NULL) return;
    start = (uint32_t)((uintptr_t)p - vram_base);
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (vram_list[mid].start < start) lo = mid + 1;
        else if (vram_list[mid].start > start) hi = mid - 1;
        else {
            if (!vram_list[mid].used) {
                printf("[vram] block at +0x%08x freed twice\n", (unsigned)start);
                return;
            }
            vram_list[mid].used = 0;
            if (mid + 1 < vram_count && !vram_list[mid + 1].used) {
                vram_list[mid].size += vram_list[mid + 1].size;
                vram_remove(mid + 1);
            }
            if (mid > 0 && !vram_list[mid - 1].used) {
                vram_list[mid - 1].size += vram_list[mid].size;
                vram_remove(mid);
            }
            return;
        }
    }
    printf("[vram] free of +0x%08x, which is no block's start\n", (unsigned)start);
}

uint32_t ps3_vram_free_bytes(void) {
    uint32_t n = 0;
    int i;
    for (i = 0; i < vram_count; ++i)
        if (!vram_list[i].used) n += vram_list[i].size;
    return n;
}

uint32_t ps3_vram_largest_free(void) {
    uint32_t n = 0;
    int i;
    for (i = 0; i < vram_count; ++i)
        if (!vram_list[i].used && vram_list[i].size > n) n = vram_list[i].size;
    return n;
}
