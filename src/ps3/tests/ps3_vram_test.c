/* Host check of the VRAM allocator: alignment, splitting, merging and running out.
 *   gcc -I.. ps3_vram_test.c ../ps3_vram.c -o ps3_vram_test && ./ps3_vram_test */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include "ps3_vram.h"

static unsigned char memory[1 << 20];

int main(void) {
    void *a, *b, *c, *d;
    ps3_vram_init(memory, sizeof(memory));
    assert(ps3_vram_free_bytes() == sizeof(memory));

    a = ps3_vram_alloc(1000, 128);
    b = ps3_vram_alloc(4096, 4096);
    c = ps3_vram_alloc(100, 64);
    assert(a && b && c);
    assert((uintptr_t)a % 128 == 0 && (uintptr_t)b % 4096 == 0 && (uintptr_t)c % 64 == 0);
    assert((unsigned char*)b >= (unsigned char*)a + 1000);

    /* everything given back merges into one run again, whatever the order */
    ps3_vram_free(b);
    ps3_vram_free(a);
    ps3_vram_free(c);
    assert(ps3_vram_free_bytes() == sizeof(memory));
    assert(ps3_vram_largest_free() == sizeof(memory));

    /* the whole memory, then nothing more */
    d = ps3_vram_alloc(sizeof(memory), 1);
    assert(d == memory);
    assert(ps3_vram_alloc(1, 1) == NULL);
    ps3_vram_free(d);

    /* a hole is reused first-fit */
    a = ps3_vram_alloc(256 * 1024, 128);
    b = ps3_vram_alloc(256 * 1024, 128);
    ps3_vram_free(a);
    c = ps3_vram_alloc(128 * 1024, 128);
    assert(c == a);
    ps3_vram_free(b);
    ps3_vram_free(c);
    assert(ps3_vram_largest_free() == sizeof(memory));

    printf("ps3_vram_test: ok\n");
    return 0;
}
