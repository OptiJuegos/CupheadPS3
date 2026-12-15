/* The process heap's large blocks by caller (ps3_heap_census.h). Linked with -Wl,--wrap=malloc and the rest, every
 * block of CENSUS_MIN bytes or more is noted with its caller's address until it is freed; smaller ones are left to
 * mallinfo's totals. Calls the C library makes inside itself are not seen. */
#include <malloc.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "ps3_heap_census.h"

#define CENSUS_MIN (64u * 1024)
#define CENSUS_BLOCKS 2048
#define CENSUS_TOP 12

/* weak: an ELF linked without the wrapping leaves them unresolved, and nothing calls the __wrap_ functions there */
void* __real_malloc(size_t n) __attribute__((weak));
void* __real_calloc(size_t count, size_t n) __attribute__((weak));
void* __real_realloc(void* p, size_t n) __attribute__((weak));
void __real_free(void* p) __attribute__((weak));

typedef struct {
    void* p;
    size_t n;
    void* caller;
} census_block;

static census_block census[CENSUS_BLOCKS];
static unsigned census_lost;   /* large blocks not noted: the table was full */
static int census_linked;
static pthread_mutex_t census_lock = PTHREAD_MUTEX_INITIALIZER;

static void census_note(void* p, size_t n, void* caller) {
    unsigned i;
    if (p == NULL || n < CENSUS_MIN) return;
    pthread_mutex_lock(&census_lock);
    census_linked = 1;
    for (i = 0; i < CENSUS_BLOCKS && census[i].p != NULL; i++) {}
    if (i < CENSUS_BLOCKS) {
        census[i].p = p;
        census[i].n = n;
        census[i].caller = caller;
    } else {
        census_lost++;
    }
    pthread_mutex_unlock(&census_lock);
}

static void census_forget(void* p) {
    unsigned i;
    if (p == NULL || malloc_usable_size(p) < CENSUS_MIN) return;
    pthread_mutex_lock(&census_lock);
    for (i = 0; i < CENSUS_BLOCKS; i++)
        if (census[i].p == p) {
            census[i].p = NULL;
            break;
        }
    pthread_mutex_unlock(&census_lock);
}

void* __wrap_malloc(size_t n) {
    void* p = __real_malloc(n);
    census_note(p, n, __builtin_return_address(0));
    return p;
}

void* __wrap_calloc(size_t count, size_t n) {
    void* p = __real_calloc(count, n);
    census_note(p, count * n, __builtin_return_address(0));
    return p;
}

void* __wrap_realloc(void* p, size_t n) {
    void* q;
    census_forget(p);
    q = __real_realloc(p, n);
    census_note(q, n, __builtin_return_address(0));
    return q;
}

void __wrap_free(void* p) {
    census_forget(p);
    __real_free(p);
}

void ps3_heap_census_print(long frame) {
    static struct { void* caller; size_t bytes; unsigned blocks; } top[CENSUS_BLOCKS];
    unsigned i, k, callers = 0;
    size_t all = 0;
    if (!census_linked) return;
    pthread_mutex_lock(&census_lock);
    for (i = 0; i < CENSUS_BLOCKS; i++) {
        if (census[i].p == NULL) continue;
        for (k = 0; k < callers && top[k].caller != census[i].caller; k++) {}
        if (k == callers) {
            top[k].caller = census[i].caller;
            top[k].bytes = 0;
            top[k].blocks = 0;
            callers++;
        }
        top[k].bytes += census[i].n;
        top[k].blocks++;
        all += census[i].n;
    }
    pthread_mutex_unlock(&census_lock);
    printf("[heap] frame %ld: %u KB in large blocks from %u callers (%u not noted)\n", frame, (unsigned)(all >> 10),
           callers, census_lost);
    for (i = 0; i < CENSUS_TOP && i < callers; i++) {
        unsigned best = i;
        for (k = i + 1; k < callers; k++)
            if (top[k].bytes > top[best].bytes) best = k;
        if (best != i) {
            void* c = top[i].caller;
            size_t b = top[i].bytes;
            unsigned n = top[i].blocks;
            top[i] = top[best];
            top[best].caller = c;
            top[best].bytes = b;
            top[best].blocks = n;
        }
        printf("[heap]   %p: %u KB in %u blocks\n", top[i].caller, (unsigned)(top[i].bytes >> 10), top[i].blocks);
    }
}
