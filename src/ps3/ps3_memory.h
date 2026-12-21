/* Physical pages of the linear memory's mmapper area (ps3_posix.c), mapped and given back in 64 KB pages, and the
 * guest thread's stack peak. */
#ifndef PS3_MEMORY_H
#define PS3_MEMORY_H

#include <stddef.h>

#define PS3_MEMORY_PAGE (64u * 1024)

/* Maps zeroed pages over [p, p + n) (page aligned, none mapped yet); 0 on success. On failure the pages mapped
 * by this call are given back. */
int ps3_memory_map(void* p, size_t n);
/* Gives back the pages over [p, p + n) (page aligned, all mapped); 0 on success. On failure none are left out. */
int ps3_memory_unmap(void* p, size_t n);

/* Deepest the largest-stacked srt thread (the guest's) has gone so far, in bytes (the 16 KB nearest its entry counted as used);
 * *stack_bytes gets its stack size. 0 before such a thread starts. */
size_t ps3_memory_stack_peak(size_t* stack_bytes);

/* Pages of their own for a large buffer, outside the process heap; NULL without memory. */
void* ps3_memory_alloc_pages(size_t n);
void ps3_memory_free_pages(void* p);

#endif
