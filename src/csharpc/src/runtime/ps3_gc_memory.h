#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define CSRT_PS3_GC_AREA_SIZE ((size_t)256 * 1024 * 1024)  // one range of addresses for the whole GC heap

#ifndef CSRT_PS3_GC_PRESSURE_FREE_BYTES
#define CSRT_PS3_GC_PRESSURE_FREE_BYTES ((size_t)8 * 1024 * 1024)
#endif
#ifndef CSRT_PS3_GC_PRESSURE_ALLOC_BYTES
#define CSRT_PS3_GC_PRESSURE_ALLOC_BYTES ((size_t)1 * 1024 * 1024)
#endif
#ifndef CSRT_PS3_GC_PRESSURE_REARM_BYTES
#define CSRT_PS3_GC_PRESSURE_REARM_BYTES ((size_t)16 * 1024 * 1024)
#endif

static inline int csrt_ps3_gc_pressure_should_collect(size_t free_bytes, size_t allocated_since_gc) {
    return free_bytes < CSRT_PS3_GC_PRESSURE_FREE_BYTES &&
           allocated_since_gc >= CSRT_PS3_GC_PRESSURE_ALLOC_BYTES;
}

static inline int csrt_ps3_gc_pressure_should_rearm(size_t free_bytes) {
    return free_bytes != SIZE_MAX && free_bytes >= CSRT_PS3_GC_PRESSURE_REARM_BYTES;
}

#if defined(CSHARPC_TARGET_PS3)
bool csrt_ps3_gc_memory_init(void);
void* csrt_ps3_gc_mmap(size_t size, size_t alignment);
bool csrt_ps3_gc_munmap(void* address, size_t size);
bool csrt_ps3_gc_commit(void* address, size_t size);
bool csrt_ps3_gc_decommit(void* address, size_t size);
bool csrt_ps3_gc_contains(const void* address);
uintptr_t csrt_ps3_gc_area_base(void);
void csrt_ps3_gc_page_stats(size_t* mapped, size_t* reserved);
// Returns SIZE_MAX if the LV2 user-memory query fails.
size_t csrt_ps3_gc_user_memory_free_bytes(void);
#if defined(CSRT_PS3_GC_TESTING)
void csrt_ps3_gc_set_test_free_bytes(size_t free_bytes);
#endif
#if defined(CSRT_PS3_GC_DIAGNOSTICS)
void csrt_ps3_gc_range_stats(const void* address, size_t size, size_t* mapped, size_t* reserved);
#endif
void csrt_ps3_gc_report_metadata_failure(size_t old_bytes, size_t new_bytes, uintptr_t caller);
#endif
