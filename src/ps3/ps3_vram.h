/* The RSX's local memory left after the display buffers: textures, render targets and the vertex ring. */
#ifndef PS3_VRAM_H
#define PS3_VRAM_H

#include <stdint.h>

/* Takes [base, base + size) as the free memory. */
void ps3_vram_init(void* base, uint32_t size);
/* A block of size bytes at an align-byte boundary (a power of two), or NULL when no free run is large enough. */
void* ps3_vram_alloc(uint32_t size, uint32_t align);
/* Gives back a block ps3_vram_alloc returned (NULL does nothing). */
void ps3_vram_free(void* p);
/* Free bytes in all, and the largest free run. */
uint32_t ps3_vram_free_bytes(void);
uint32_t ps3_vram_largest_free(void);

#endif
