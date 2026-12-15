#include "ps3_gc_memory.h"

#if defined(CSHARPC_TARGET_PS3)

#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <sys/memory.h>

#define PS3_GC_PAGE_SIZE ((size_t)64 * 1024)
#define PS3_GC_AREA_SIZE CSRT_PS3_GC_AREA_SIZE
#define PS3_GC_PAGE_COUNT (PS3_GC_AREA_SIZE / PS3_GC_PAGE_SIZE)

static sys_addr_t s_area;
static uint8_t s_owned[PS3_GC_PAGE_COUNT];  /* address space handed out, mapped or not */
static uint8_t s_pages[PS3_GC_PAGE_COUNT];
static sys_memory_t s_page_memory[PS3_GC_PAGE_COUNT];
static bool s_initialized;

static void write_hex(uint32_t value)
{
    static const char digits[] = "0123456789abcdef";
    char text[8];
    for (int i = 7; i >= 0; i--) {
        text[i] = digits[value & 15];
        value >>= 4;
    }
    (void)write(2, text, sizeof text);
}

static void write_hex64(uint64_t value)
{
    static const char digits[] = "0123456789abcdef";
    char text[16];
    for (int i = 15; i >= 0; i--) {
        text[i] = digits[value & 15];
        value >>= 4;
    }
    (void)write(2, text, sizeof text);
}

#if defined(CSRT_PS3_GC_TESTING)
static size_t test_free_bytes_override = SIZE_MAX;

void csrt_ps3_gc_set_test_free_bytes(size_t free_bytes)
{
    test_free_bytes_override = free_bytes;
}
#endif

size_t csrt_ps3_gc_user_memory_free_bytes(void)
{
#if defined(CSRT_PS3_GC_TESTING)
    if (test_free_bytes_override != SIZE_MAX) return test_free_bytes_override;
#endif
    sys_memory_info_t info;
    if (sys_memory_get_user_memory_size(&info) != 0) return SIZE_MAX;
    return (size_t)info.available_user_memory;
}

void csrt_ps3_gc_report_metadata_failure(size_t old_bytes, size_t new_bytes, uintptr_t caller)
{
    size_t mapped, reserved;
    csrt_ps3_gc_page_stats(&mapped, &reserved);
    (void)write(2, "csrt gc: metadata grow old=0x", 29);
    write_hex64(old_bytes);
    (void)write(2, " new=0x", 7);
    write_hex64(new_bytes);
    (void)write(2, " caller=0x", 10);
    write_hex64(caller);
    (void)write(2, " mapped=0x", 10);
    write_hex64(mapped);
    (void)write(2, " reserved=0x", 12);
    write_hex64(reserved);
    (void)write(2, "\n", 1);
}

static void report_error(const char* operation, int error)
{
    (void)write(2, "csrt gc: PPU mmapper ", 21);
    (void)write(2, operation, strlen(operation));
    (void)write(2, " failed (0x", 11);
    write_hex((uint32_t)error);
    (void)write(2, ")\n", 2);
    size_t free_bytes = csrt_ps3_gc_user_memory_free_bytes();
    if (free_bytes != SIZE_MAX) {
        static const char prefix[] = "csrt gc: user memory free bytes 0x";
        (void)write(2, prefix, sizeof prefix - 1);
        write_hex((uint32_t)free_bytes);
        (void)write(2, "\n", 1);
    }
}

static bool map_pages(size_t offset, size_t size)
{
    if (!size) return true;
    if ((offset & (PS3_GC_PAGE_SIZE - 1)) || (size & (PS3_GC_PAGE_SIZE - 1)) ||
        offset > PS3_GC_AREA_SIZE || size > PS3_GC_AREA_SIZE - offset)
        return false;

    for (size_t at = offset; at < offset + size; at += PS3_GC_PAGE_SIZE) {
        size_t index = at / PS3_GC_PAGE_SIZE;
        if (s_pages[index] == 1) continue;
        if (s_pages[index] == 2) {
            int rc = sys_mmapper_free_memory(s_page_memory[index]);
            if (rc != 0) {
                report_error("retry free_memory", rc);
                return false;
            }
            s_page_memory[index] = 0;
            s_pages[index] = 0;
        }

        sys_memory_t memory = 0;
        int rc = sys_mmapper_allocate_memory((uint32_t)PS3_GC_PAGE_SIZE,
            SYS_MEMORY_PAGE_SIZE_64K, &memory);
        if (rc != 0) {
            report_error("allocate_memory", rc);
            return false;
        }

        sys_addr_t address = (sys_addr_t)(s_area + at);
        rc = sys_mmapper_map_memory(address, memory, SYS_MEMORY_PROT_READ_WRITE);
        if (rc != 0) {
            report_error("map_memory", rc);
            int free_rc = sys_mmapper_free_memory(memory);
            if (free_rc != 0) {
                report_error("free unmapped memory", free_rc);
                s_page_memory[index] = memory;
                s_pages[index] = 2;
            }
            return false;
        }

        memset((void*)(uintptr_t)address, 0, PS3_GC_PAGE_SIZE);
        s_page_memory[index] = memory;
        s_pages[index] = 1;
    }
    return true;
}

static bool unmap_pages(size_t offset, size_t size)
{
    if (!size) return true;
    if ((offset & (PS3_GC_PAGE_SIZE - 1)) || (size & (PS3_GC_PAGE_SIZE - 1)) ||
        offset > PS3_GC_AREA_SIZE || size > PS3_GC_AREA_SIZE - offset)
        return false;

    for (size_t at = offset; at < offset + size; at += PS3_GC_PAGE_SIZE) {
        size_t index = at / PS3_GC_PAGE_SIZE;
        if (!s_pages[index]) continue;

        if (s_pages[index] == 1) {
            sys_memory_t memory = 0;
            int rc = sys_mmapper_unmap_memory((sys_addr_t)(s_area + at), &memory);
            if (rc != 0) {
                report_error("unmap_memory", rc);
                return false;
            }
            s_page_memory[index] = memory;
            s_pages[index] = 2;
        }
        int rc = sys_mmapper_free_memory(s_page_memory[index]);
        if (rc != 0) {
            report_error("free_memory", rc);
            return false;
        }
        s_page_memory[index] = 0;
        s_pages[index] = 0;
    }
    return true;
}

static bool locate_range(void* address, size_t size, size_t* offset, size_t* rounded_size)
{
    uintptr_t base = (uintptr_t)s_area;
    uintptr_t value = (uintptr_t)address;
    if (!s_initialized || value < base || value - base > PS3_GC_AREA_SIZE) return false;
    if (!size) {
        *offset = 0;
        *rounded_size = 0;
        return true;
    }
    if (value - base == PS3_GC_AREA_SIZE || size > PS3_GC_AREA_SIZE - (value - base)) return false;

    size_t begin = (size_t)(value - base) & ~(PS3_GC_PAGE_SIZE - 1);
    size_t end = (size_t)(value - base) + size;
    end = (end + PS3_GC_PAGE_SIZE - 1) & ~(PS3_GC_PAGE_SIZE - 1);
    if (end > PS3_GC_AREA_SIZE) return false;
    *offset = begin;
    *rounded_size = end - begin;
    return true;
}

bool csrt_ps3_gc_memory_init(void)
{
    if (s_initialized) return true;

    int rc = sys_mmapper_allocate_address((uint32_t)PS3_GC_AREA_SIZE,
        SYS_MEMORY_PAGE_SIZE_64K | SYS_MEMORY_ACCESS_RIGHT_ANY,
        (uint32_t)PS3_GC_AREA_SIZE, &s_area);
    if (rc != 0) {
        report_error("allocate_address", rc);
        return false;
    }
    if (!s_area || (uint64_t)s_area + (uint64_t)PS3_GC_AREA_SIZE > (uint64_t)UINT32_MAX + 1u) {
        report_error("allocate_address range", -1);
        if (s_area) {
            int free_rc = sys_mmapper_free_address(s_area);
            if (free_rc != 0) report_error("free invalid address", free_rc);
        }
        s_area = 0;
        return false;
    }

    memset(s_owned, 0, sizeof s_owned);
    memset(s_pages, 0, sizeof s_pages);
    memset(s_page_memory, 0, sizeof s_page_memory);
    s_initialized = true;
    return true;
}

/* First fit: `count` pages nobody owns, starting at a multiple of `align` pages. */
static bool claim_pages(size_t count, size_t align, size_t* first)
{
    size_t start = 0;
    while (start + count <= PS3_GC_PAGE_COUNT) {
        size_t free_run = 0;
        while (free_run < count && !s_owned[start + free_run]) free_run++;
        if (free_run == count) {
            memset(s_owned + start, 1, count);
            *first = start;
            return true;
        }
        start = (start + free_run + align) / align * align;  /* the next aligned start past the owned page */
    }
    return false;
}

void* csrt_ps3_gc_mmap(size_t size, size_t alignment)
{
    if (!s_initialized || !size) return NULL;
    if (alignment < PS3_GC_PAGE_SIZE) alignment = PS3_GC_PAGE_SIZE;
    if ((alignment & (alignment - 1)) != 0 || alignment > PS3_GC_AREA_SIZE) return NULL;
    if (size > PS3_GC_AREA_SIZE) return NULL;
    size_t mapped = (size + PS3_GC_PAGE_SIZE - 1) & ~(PS3_GC_PAGE_SIZE - 1);

    size_t first;
    if (!claim_pages(mapped / PS3_GC_PAGE_SIZE, alignment / PS3_GC_PAGE_SIZE, &first)) return NULL;
    size_t offset = first * PS3_GC_PAGE_SIZE;
    if (!map_pages(offset, mapped)) {
        if (unmap_pages(offset, mapped)) memset(s_owned + first, 0, mapped / PS3_GC_PAGE_SIZE);
        return NULL;
    }
    return (void*)(uintptr_t)(s_area + offset);
}

bool csrt_ps3_gc_munmap(void* address, size_t size)
{
    size_t offset, mapped;
    if (!locate_range(address, size, &offset, &mapped) || !unmap_pages(offset, mapped)) return false;
    memset(s_owned + offset / PS3_GC_PAGE_SIZE, 0, mapped / PS3_GC_PAGE_SIZE);
    return true;
}

bool csrt_ps3_gc_commit(void* address, size_t size)
{
    size_t offset, mapped;
    return locate_range(address, size, &offset, &mapped) && map_pages(offset, mapped);
}

bool csrt_ps3_gc_decommit(void* address, size_t size)
{
    size_t offset, mapped;
    return locate_range(address, size, &offset, &mapped) && unmap_pages(offset, mapped);
}

uintptr_t csrt_ps3_gc_area_base(void) { return (uintptr_t)s_area; }

bool csrt_ps3_gc_contains(const void* address)
{
    uintptr_t value = (uintptr_t)address, base = (uintptr_t)s_area;
    return s_initialized && value >= base && value - base < PS3_GC_AREA_SIZE;
}

/* The GC lock serializes reservations, mappings and this snapshot. */
void csrt_ps3_gc_page_stats(size_t* mapped, size_t* reserved)
{
    size_t m = 0, r = 0;
    for (size_t i = 0; i < PS3_GC_PAGE_COUNT; i++) {
        m += s_pages[i] == 1;
        r += s_owned[i] != 0;
    }
    *mapped = m * PS3_GC_PAGE_SIZE;
    *reserved = r * PS3_GC_PAGE_SIZE;
}

#if defined(CSRT_PS3_GC_DIAGNOSTICS)
/* Caller holds the GC lock, which serializes all page ownership and mapping changes. */
void csrt_ps3_gc_range_stats(const void* address, size_t size, size_t* mapped, size_t* reserved)
{
    size_t m = 0, r = 0;
    uintptr_t base = (uintptr_t)s_area, value = (uintptr_t)address;
    if (s_initialized && size && value >= base && value - base < PS3_GC_AREA_SIZE) {
        size_t offset = (size_t)(value - base);
        if (size <= PS3_GC_AREA_SIZE - offset) {
            size_t first = offset / PS3_GC_PAGE_SIZE;
            size_t end = (offset + size - 1) / PS3_GC_PAGE_SIZE + 1;
            for (size_t i = first; i < end; i++) {
                m += s_pages[i] == 1;
                r += s_owned[i] != 0;
            }
        }
    }
    *mapped = m * PS3_GC_PAGE_SIZE;
    *reserved = r * PS3_GC_PAGE_SIZE;
}
#endif

#endif
