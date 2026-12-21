/*
 * srt_plat_posix.c - POSIX backend for srt_plat.h (Linux, macOS; also used
 * for big-endian test runs under qemu-ppc, and on the xSDK console build,
 * whose newlib and POSIX layer take the same calls: there the kernel's
 * reserve and commit hold the linear memory, and threads are placed on
 * their hardware threads).
 */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
/* (newlib's defaults show xsdk's getentropy, which POSIX 2008 hides) */
#if !defined(_POSIX_C_SOURCE) && !defined(__XSDK__)
#define _POSIX_C_SOURCE 200809L
#endif

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <dirent.h>
#include <time.h>
#include <unistd.h>

#include "srt_plat.h"
#include "ps3_log.h"
#include "ps3_memory.h"
#include "ps3_save.h"
#include "ps3_textures.h"
#include <sys/memory.h>

#if defined(__XSDK__)
#include <xsdk/kernel.h> /* NtAllocateVirtualMemory */
#include <xsdk/thread.h> /* xsdk_thread_move */
#endif

struct srt_file {
    int fd;
};

struct srt_dir {
    DIR* dir;
};

static int srt_errno(int e) {
    switch (e) {
    case 0: return SRT_ESUCCESS;
    case E2BIG: return SRT_E2BIG;
    case EACCES: return SRT_EACCES;
    case EAGAIN: return SRT_EAGAIN;
    case EBADF: return SRT_EBADF;
    case EEXIST: return SRT_EEXIST;
    case EFAULT: return SRT_EFAULT;
    case EINVAL: return SRT_EINVAL;
    case EISDIR: return SRT_EISDIR;
    case ELOOP: return SRT_ELOOP;
    case EMFILE: return SRT_EMFILE;
    case ENAMETOOLONG: return SRT_ENAMETOOLONG;
    case ENOENT: return SRT_ENOENT;
    case ENOMEM: return SRT_ENOMEM;
    case ENOSPC: return SRT_ENOSPC;
    case ENOSYS: return SRT_ENOSYS;
    case ENOTDIR: return SRT_ENOTDIR;
    case ENOTEMPTY: return SRT_ENOTEMPTY;
    case EPERM: return SRT_EPERM;
    case ESPIPE: return SRT_ESPIPE;
    default: return SRT_EIO;
    }
}

/* The game thread's time in the drive goes to its frame's costs. */
static void file_cost(srt_u64 before) {
    ps3_costs.file_us += (uint32_t)((srt_plat_time_monotonic_ns() - before) / 1000);
    ++ps3_costs.file_reads;
}

int srt_plat_open(const char* path, int flags, srt_file** out) {
    int oflags = 0;
    int fd;
    srt_file* f;
    if ((flags & SRT_OPEN_READ) && (flags & SRT_OPEN_WRITE)) {
        oflags = O_RDWR;
    } else if (flags & SRT_OPEN_WRITE) {
        oflags = O_WRONLY;
    } else {
        oflags = O_RDONLY;
    }
    if (flags & SRT_OPEN_CREATE) oflags |= O_CREAT;
    if (flags & SRT_OPEN_TRUNC) oflags |= O_TRUNC;
    if (flags & SRT_OPEN_EXCL) oflags |= O_EXCL;
    if (flags & SRT_OPEN_APPEND) oflags |= O_APPEND;
    if (ps3_save_path(path)) ps3_save_drain();   /* what the game saved last is what it reads */
    if (ps3_costs_is_own_thread()) {
        srt_u64 before = srt_plat_time_monotonic_ns();
        fd = open(path, oflags, 0644);
        file_cost(before);
        ps3_costs_name(ps3_costs.file, path);
    } else {
        fd = open(path, oflags, 0644);
    }
    if (fd < 0) {
        return srt_errno(errno);
    }
    f = (srt_file*)malloc(sizeof(*f));
    if (f == NULL) {
        close(fd);
        return SRT_ENOMEM;
    }
    f->fd = fd;
    *out = f;
    if (oflags == O_RDONLY) ps3_textures_object_open(path);
    return 0;
}

int srt_plat_close(srt_file* f) {
    int r = close(f->fd);
    free(f);
    return r == 0 ? 0 : srt_errno(errno);
}

int srt_plat_read(srt_file* f, void* buf, size_t len, size_t* done) {
    int counted = ps3_costs_is_own_thread();
    srt_u64 before = counted ? srt_plat_time_monotonic_ns() : 0;
    ssize_t r = read(f->fd, buf, len);
    if (counted) file_cost(before);
    if (r < 0) {
        *done = 0;
        return srt_errno(errno);
    }
    *done = (size_t)r;
    return 0;
}

int srt_plat_write(srt_file* f, const void* buf, size_t len, size_t* done) {
    ssize_t r = write(f->fd, buf, len);
    if (r < 0) {
        *done = 0;
        return srt_errno(errno);
    }
    *done = (size_t)r;
    return 0;
}

int srt_plat_seek(srt_file* f, srt_i64 offset, int whence, srt_u64* newpos) {
    int w = whence == SRT_SEEK_SET ? SEEK_SET : (whence == SRT_SEEK_CUR ? SEEK_CUR : SEEK_END);
    off_t r = lseek(f->fd, (off_t)offset, w);
    if (r == (off_t)-1) {
        return srt_errno(errno);
    }
    *newpos = (srt_u64)r;
    return 0;
}

static void srt_fill_stat(const struct stat* s, srt_stat* st) {
    if (S_ISDIR(s->st_mode)) {
        st->type = SRT_FT_DIRECTORY;
    } else if (S_ISREG(s->st_mode)) {
        st->type = SRT_FT_REGULAR;
    } else if (S_ISCHR(s->st_mode)) {
        st->type = SRT_FT_CHARDEV;
    } else {
        st->type = SRT_FT_UNKNOWN;
    }
    st->size = (srt_u64)s->st_size;
    st->mtime_ns = (srt_u64)s->st_mtim.tv_sec * (srt_u64)1000000000;
}

int srt_plat_fstat(srt_file* f, srt_stat* st) {
    struct stat s;
    if (fstat(f->fd, &s) != 0) {
        return srt_errno(errno);
    }
    srt_fill_stat(&s, st);
    return 0;
}

int srt_plat_truncate(srt_file* f, srt_u64 size) {
    return ftruncate(f->fd, (off_t)size) == 0 ? 0 : srt_errno(errno);
}

int srt_plat_sync(srt_file* f) {
    return fsync(f->fd) == 0 ? 0 : srt_errno(errno);
}

int srt_plat_stat(const char* path, srt_stat* st) {
    struct stat s;
    if (stat(path, &s) != 0) {
        return srt_errno(errno);
    }
    srt_fill_stat(&s, st);
    return 0;
}

int srt_plat_mkdir(const char* path) {
    return mkdir(path, 0755) == 0 ? 0 : srt_errno(errno);
}

int srt_plat_rmdir(const char* path) {
#if defined(__XSDK__)
    /* xsdk has no rmdir: its unlink removes an empty folder */
    return unlink(path) == 0 ? 0 : srt_errno(errno);
#else
    return rmdir(path) == 0 ? 0 : srt_errno(errno);
#endif
}

int srt_plat_unlink(const char* path) {
    return unlink(path) == 0 ? 0 : srt_errno(errno);
}

int srt_plat_rename(const char* from, const char* to) {
    if (rename(from, to) == 0) return 0;
    /* cellFs will not replace an existing target; POSIX rename does (the saves write a temp file, then rename). */
    if (remove(to) == 0 && rename(from, to) == 0) return 0;
    return srt_errno(errno);
}

int srt_plat_opendir(const char* path, srt_dir** out) {
    srt_dir* d;
    DIR* dir = opendir(path);
    if (dir == NULL) {
        return srt_errno(errno);
    }
    d = (srt_dir*)malloc(sizeof(*d));
    if (d == NULL) {
        closedir(dir);
        return SRT_ENOMEM;
    }
    d->dir = dir;
    *out = d;
    return 0;
}

int srt_plat_readdir(srt_dir* d, const char** name, srt_u8* type) {
    struct dirent* e;
    for (;;) {
        e = readdir(d->dir);
        if (e == NULL) {
            return SRT_ENOENT;
        }
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) {
            continue;
        }
        break;
    }
    *name = e->d_name;
#ifdef DT_DIR
    if (e->d_type == DT_DIR) {
        *type = SRT_FT_DIRECTORY;
    } else if (e->d_type == DT_REG) {
        *type = SRT_FT_REGULAR;
    } else {
        *type = SRT_FT_UNKNOWN;
    }
#else
    *type = SRT_FT_UNKNOWN;
#endif
    return 0;
}

void srt_plat_closedir(srt_dir* d) {
    closedir(d->dir);
    free(d);
}

srt_u64 srt_plat_time_realtime_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (srt_u64)ts.tv_sec * (srt_u64)1000000000 + (srt_u64)ts.tv_nsec;
}

srt_u64 srt_plat_time_monotonic_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (srt_u64)ts.tv_sec * (srt_u64)1000000000 + (srt_u64)ts.tv_nsec;
}

void srt_plat_sleep_ns(srt_u64 ns) {
    struct timespec ts;
    ts.tv_sec = (time_t)(ns / (srt_u64)1000000000);
    ts.tv_nsec = (long)(ns % (srt_u64)1000000000);
    nanosleep(&ts, NULL);
}

void srt_plat_random(void* buf, size_t len) {
    size_t got = 0;
#if defined(__XSDK__)
    /* no /dev/urandom; getentropy takes 256 bytes a call */
    while (got < len) {
        size_t n = len - got > 256 ? 256 : len - got;
        if (getentropy((unsigned char*)buf + got, n) != 0) {
            break;
        }
        got += n;
    }
#else
    FILE* f = fopen("/dev/urandom", "rb");
    if (f != NULL) {
        got = fread(buf, 1, len, f);
        fclose(f);
    }
#endif
    if (got < len) {
        size_t i;
        unsigned char* p = (unsigned char*)buf;
        srt_u64 x = srt_plat_time_monotonic_ns() | 1;
        for (i = got; i < len; i++) {
            x ^= x << 13;
            x ^= x >> 7;
            x ^= x << 17;
            p[i] = (unsigned char)x;
        }
    }
}

static FILE* srt_log_file = NULL;

void srt_plat_set_log_file(const char* path) {
    if (srt_log_file != NULL) {
        fclose(srt_log_file);
        srt_log_file = NULL;
    }
    if (path != NULL) {
        srt_log_file = fopen(path, "ab");
    }
}

#if defined(__XSDK__)
/* The console: lines held in memory (up to 1 MB; past it they are counted and
 * dropped, never written from here), written to the log file by
 * srt_plat_log_flush. xsdk's stderr and stdout are synchronous writes to
 * default.log, one per call: not echoed (spire360's logic wrote each line
 * twice, flushed, from its own thread as the next room's files loaded). */
#define SRT_LOG_HOLD_MAX ((size_t)1024 * 1024)
static pthread_mutex_t srt_log_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t srt_log_write_lock = PTHREAD_MUTEX_INITIALIZER;
static char* srt_log_held;
static size_t srt_log_len, srt_log_cap, srt_log_dropped;

void srt_plat_log(int stream, const char* text, size_t len) {
    (void)stream;
    pthread_mutex_lock(&srt_log_lock);
    if (srt_log_len + len > srt_log_cap && srt_log_len + len <= SRT_LOG_HOLD_MAX) {
        size_t cap = srt_log_cap ? srt_log_cap : 64 * 1024;
        char* grown;
        while (cap < srt_log_len + len) cap *= 2;
        if (cap > SRT_LOG_HOLD_MAX) cap = SRT_LOG_HOLD_MAX;
        grown = (char*)realloc(srt_log_held, cap);
        if (grown != NULL) {
            srt_log_held = grown;
            srt_log_cap = cap;
        }
    }
    if (srt_log_len + len <= srt_log_cap) {
        memcpy(srt_log_held + srt_log_len, text, len);
        srt_log_len += len;
    } else {
        srt_log_dropped += len;
    }
    pthread_mutex_unlock(&srt_log_lock);
}

/* The held lines taken under the lock (a new buffer starts with the next
 * line), written outside it: the logic never waits for the drive. */
static void srt_log_write_out(void) {
    char* lines;
    size_t len, dropped;
    pthread_mutex_lock(&srt_log_lock);
    lines = srt_log_held;
    len = srt_log_len;
    dropped = srt_log_dropped;
    srt_log_held = NULL;
    srt_log_len = srt_log_cap = srt_log_dropped = 0;
    pthread_mutex_unlock(&srt_log_lock);
    if (srt_log_file != NULL && len > 0) {
        fwrite(lines, 1, len, srt_log_file);
    }
    if (srt_log_file != NULL && dropped > 0) {
        fprintf(srt_log_file, "[srt] log: %lu bytes of lines left out (more than 1 MB held)\n", (unsigned long)dropped);
    }
    if (srt_log_file != NULL && (len > 0 || dropped > 0)) {
        fflush(srt_log_file);
    }
    free(lines);
}

void srt_plat_log_flush(void) {
    pthread_mutex_lock(&srt_log_write_lock);
    srt_log_write_out();
    pthread_mutex_unlock(&srt_log_write_lock);
}

int srt_plat_log_flush_try(void) {
    if (pthread_mutex_trylock(&srt_log_write_lock) != 0) {
        return 0;
    }
    if (pthread_mutex_trylock(&srt_log_lock) != 0) {
        pthread_mutex_unlock(&srt_log_write_lock);
        return 0;
    }
    pthread_mutex_unlock(&srt_log_lock);
    srt_log_write_out();
    pthread_mutex_unlock(&srt_log_write_lock);
    return 1;
}

size_t srt_plat_log_held(void) {
    size_t n;
    pthread_mutex_lock(&srt_log_lock);
    n = srt_log_len;
    pthread_mutex_unlock(&srt_log_lock);
    return n;
}
#else
void srt_plat_log(int stream, const char* text, size_t len) {
    FILE* f = stream == 1 ? stdout : stderr;
    fwrite(text, 1, len, f);
    fflush(f);
    if (srt_log_file != NULL) {
        fwrite(text, 1, len, srt_log_file);
        fflush(srt_log_file);
    }
}

void srt_plat_log_flush(void) {}
int srt_plat_log_flush_try(void) { return 1; }
size_t srt_plat_log_held(void) { return 0; }
#endif

/* ---- threads ---- */

struct srt_mutex {
    pthread_mutex_t m;
};

struct srt_cond {
    pthread_cond_t c;
};

struct srt_thread {
    pthread_t t;
    srt_thread_fn fn;
    void* arg;
    int hw_thread;
    size_t stack_bytes;
};

#if !defined(__XSDK__)
/* The deepest stack's peak (ps3_memory_stack_peak): a thread started with PS3_STACK_WATCHED bytes or more has its
 * stack filled with a mark at entry; the lowest word no longer marked is how deep it went. */
#define PS3_STACK_WATCHED (1024u * 1024)
#define PS3_STACK_MARK 0x5AC4D00Du
#define PS3_STACK_SLACK (16u * 1024)   /* left unmarked below the entry frame and above the stack's end */

static const volatile uint32_t* ps3_stack_low;   /* marked words [low, high) */
static uintptr_t ps3_stack_high, ps3_stack_bytes;

static void __attribute__((noinline)) ps3_stack_mark(size_t stack_bytes) {
    char here;
    uintptr_t high = ((uintptr_t)&here - PS3_STACK_SLACK) & ~(uintptr_t)3;
    uintptr_t low = ((uintptr_t)&here - stack_bytes + PS3_STACK_SLACK + 3) & ~(uintptr_t)3;
    volatile uint32_t* w;
    for (w = (volatile uint32_t*)low; (uintptr_t)w < high; w++) {
        *w = PS3_STACK_MARK;
    }
    ps3_stack_high = high;
    ps3_stack_bytes = stack_bytes;
    ps3_stack_low = (const volatile uint32_t*)low;
}

size_t ps3_memory_stack_peak(size_t* stack_bytes) {
    const volatile uint32_t* w = ps3_stack_low;
    if (stack_bytes != NULL) {
        *stack_bytes = ps3_stack_bytes;
    }
    if (w == NULL) {
        return 0;
    }
    while ((uintptr_t)w < ps3_stack_high && *w == PS3_STACK_MARK) {
        w++;
    }
    return ps3_stack_high - (uintptr_t)w + PS3_STACK_SLACK;
}
#endif

srt_mutex* srt_mutex_create(void) {
    srt_mutex* m = (srt_mutex*)malloc(sizeof(*m));
    if (m != NULL) {
        pthread_mutex_init(&m->m, NULL);
    }
    return m;
}

void srt_mutex_destroy(srt_mutex* m) {
    pthread_mutex_destroy(&m->m);
    free(m);
}

void srt_mutex_lock(srt_mutex* m) {
    pthread_mutex_lock(&m->m);
}

void srt_mutex_unlock(srt_mutex* m) {
    pthread_mutex_unlock(&m->m);
}

srt_cond* srt_cond_create(void) {
    srt_cond* c = (srt_cond*)malloc(sizeof(*c));
    if (c != NULL) {
        pthread_cond_init(&c->c, NULL);
    }
    return c;
}

void srt_cond_destroy(srt_cond* c) {
    pthread_cond_destroy(&c->c);
    free(c);
}

void srt_cond_wait(srt_cond* c, srt_mutex* m) {
    pthread_cond_wait(&c->c, &m->m);
}

void srt_cond_broadcast(srt_cond* c) {
    pthread_cond_broadcast(&c->c);
}

static void* srt_thread_main(void* p) {
    srt_thread* t = (srt_thread*)p;
#if defined(__XSDK__)
    /* xsdk starts a thread on its creator's hardware thread */
    if (t->hw_thread >= 0 && t->hw_thread < 6) {
        xsdk_thread_move((uint32_t)t->hw_thread);
    }
#else
    if (t->stack_bytes >= PS3_STACK_WATCHED) {
        ps3_stack_mark(t->stack_bytes);
    }
#endif
    t->fn(t->arg);
    return NULL;
}

srt_thread* srt_thread_start(srt_thread_fn fn, void* arg, size_t stack_bytes, int hw_thread) {
    pthread_attr_t attr;
    srt_thread* t = (srt_thread*)malloc(sizeof(*t));
    if (t == NULL) {
        return NULL;
    }
    t->fn = fn;
    t->arg = arg;
    t->hw_thread = hw_thread;
    t->stack_bytes = stack_bytes;
    pthread_attr_init(&attr);
    if (stack_bytes != 0) {
        pthread_attr_setstacksize(&attr, stack_bytes);
    }
    if (pthread_create(&t->t, &attr, srt_thread_main, t) != 0) {
        pthread_attr_destroy(&attr);
        free(t);
        return NULL;
    }
    pthread_attr_destroy(&attr);
    return t;
}

void srt_thread_join(srt_thread* t) {
    pthread_join(t->t, NULL);
    free(t);
}

#if defined(__XSDK__)
/* The console has no paging: every committed page is physical memory, so
 * the linear memory is reserved whole and committed as it grows, as the
 * XDK build's VirtualAlloc did. Committed pages come zeroed. xsdk's heap
 * reserves the title's free memory at its first growth, so the address
 * space left may hold less than asked: 64 MB less a try, down to 128 MB
 * (the logic uses about 70). */
void* srt_plat_reserve(srt_u64 bytes, srt_u64* got) {
    srt_u64 want = bytes;
    *got = 0;
    if (bytes > (srt_u64)0xFFFFFFFFu) {
        return NULL;
    }
    for (;;) {
        void* p = NULL;
        uint32_t size = (uint32_t)want;
        if (NT_SUCCESS(NtAllocateVirtualMemory(&p, &size, MEM_RESERVE, PAGE_READWRITE, 0))) {
            *got = want;
            return p;
        }
        if (want <= (srt_u64)192 * 1024 * 1024) {
            return NULL;
        }
        want -= (srt_u64)64 * 1024 * 1024;
    }
}

int srt_plat_commit(void* base, srt_u64 from, srt_u64 to) {
    void* p;
    uint32_t size;
    if (to <= from) {
        return 0;
    }
    p = (char*)base + (size_t)from;
    size = (uint32_t)(to - from);
    if (!NT_SUCCESS(NtAllocateVirtualMemory(&p, &size, MEM_COMMIT, PAGE_READWRITE, 0))) {
        return SRT_ENOMEM;
    }
    return 0;
}

void srt_plat_release(void* p) {
    uint32_t size = 0;
    if (p != NULL) {
        NtFreeVirtualMemory(&p, &size, MEM_RELEASE, 0);
    }
}
#else
/* The PS3: address space reserved with the mmapper (256 MB areas) and 64 KB pages of physical memory mapped
 * into it as the linear memory grows, so it takes what the game uses, not what it might, and none of the
 * process heap. The pages are the collector's (GC_PAGE), so the ones it decommits go back to the system
 * (ps3_memory_unmap). One reservation at a time (the runtime's single linear memory). */
#define PS3_AREA (256u * 1024 * 1024)
#define PS3_PAGE PS3_MEMORY_PAGE

static sys_addr_t ps3_area;
static srt_u64 ps3_area_bytes;
static srt_u64 ps3_mapped;   /* bytes grown from the area's start (pages given back inside stay counted) */

int ps3_memory_map(void* p, size_t n) {
    sys_addr_t start = (sys_addr_t)(uintptr_t)p;
    size_t done;
    for (done = 0; done < n; done += PS3_PAGE) {
        sys_memory_t page;
        sys_addr_t at = start + (sys_addr_t)done;
        if (sys_mmapper_allocate_memory(PS3_PAGE, SYS_MEMORY_PAGE_SIZE_64K, &page) != 0) {
            break;
        }
        if (sys_mmapper_map_memory(at, page, SYS_MEMORY_PROT_READ_WRITE) != 0) {
            sys_mmapper_free_memory(page);
            break;
        }
        memset((void*)(uintptr_t)at, 0, PS3_PAGE);   /* grown or committed memory reads as zero */
    }
    if (done < n) {
        ps3_memory_unmap(p, done);
        return SRT_ENOMEM;
    }
    return 0;
}

void* ps3_memory_alloc_pages(size_t n) {
    sys_addr_t p = 0;
    size_t bytes = (n + PS3_PAGE - 1) / PS3_PAGE * PS3_PAGE;
    int rc = sys_memory_allocate((uint32_t)bytes, SYS_MEMORY_PAGE_SIZE_64K, &p);
    if (rc != 0) ps3_log("[host] no pages for %u KB: 0x%08x\n", (unsigned)(bytes >> 10), (unsigned)rc);
    return rc == 0 ? (void*)(uintptr_t)p : NULL;
}

void ps3_memory_free_pages(void* p) {
    if (p != NULL) sys_memory_free((sys_addr_t)(uintptr_t)p);
}

int ps3_memory_unmap(void* p, size_t n) {
    sys_addr_t start = (sys_addr_t)(uintptr_t)p;
    size_t done;
    for (done = 0; done < n; done += PS3_PAGE) {
        sys_memory_t page;
        if (sys_mmapper_unmap_memory(start + (sys_addr_t)done, &page) != 0) {
            break;
        }
        sys_mmapper_free_memory(page);
    }
    if (done < n) {
        /* put back what this call gave away, so the caller's range stays whole */
        if (done > 0 && ps3_memory_map(p, done) != 0) {
            static const char msg[] = "[srt] memory: pages given back could not be mapped again\n";
            srt_plat_log(2, msg, sizeof(msg) - 1);
            abort();
        }
        return SRT_ENOMEM;
    }
    return 0;
}

void* srt_plat_reserve(srt_u64 bytes, srt_u64* got) {
    srt_u64 want = (bytes + PS3_AREA - 1) / PS3_AREA * PS3_AREA;
    *got = 0;
    if (ps3_area != 0 || want == 0 || want > (srt_u64)0xF0000000u) {
        return NULL;
    }
    if (sys_mmapper_allocate_address((uint32_t)want, SYS_MEMORY_PAGE_SIZE_64K | SYS_MEMORY_ACCESS_RIGHT_ANY,
                                     PS3_AREA, &ps3_area) != 0) {
        ps3_area = 0;
        return NULL;
    }
    ps3_area_bytes = want;
    ps3_mapped = 0;
    *got = bytes;
    return (void*)(uintptr_t)ps3_area;
}

int srt_plat_commit(void* base, srt_u64 from, srt_u64 to) {
    (void)from;
    if ((uintptr_t)base != (uintptr_t)ps3_area || to > ps3_area_bytes) {
        return SRT_ENOMEM;
    }
    if (ps3_mapped < to) {
        srt_u64 grown = (to - ps3_mapped + PS3_PAGE - 1) / PS3_PAGE * PS3_PAGE;
        if (ps3_memory_map((void*)(uintptr_t)(ps3_area + (sys_addr_t)ps3_mapped), (size_t)grown) != 0) {
            return SRT_ENOMEM;
        }
        ps3_mapped += grown;
    }
    return 0;
}

void srt_plat_release(void* p) {
    if (p == NULL || (uintptr_t)p != (uintptr_t)ps3_area) {
        return;
    }
    while (ps3_mapped > 0) {
        sys_memory_t page;
        ps3_mapped -= PS3_PAGE;
        if (sys_mmapper_unmap_memory(ps3_area + (sys_addr_t)ps3_mapped, &page) == 0) {
            sys_mmapper_free_memory(page);
        }
    }
    sys_mmapper_free_address(ps3_area);
    ps3_area = 0;
    ps3_area_bytes = 0;
}
#endif
