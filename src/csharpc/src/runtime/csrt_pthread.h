// POSIX threads and clocks as csrt uses them. Unix and WASI: the system's <pthread.h> (wasi.c fills
// in wasi-libc's gaps). Windows: the subset csrt needs, over SRW locks, condition variables and
// one-time initialization (win32.c), instead of MinGW's winpthreads. Linking winpthreads statically
// costs every executable ~40 KB: pthread_self, clock_gettime and nanosleep all pull its thread.o,
// which drags in the rest of the library and strsafe. The csrt_ names keep these from ever
// colliding with winpthreads or with the declarations in MinGW's <time.h> and <sched.h>.
//
// Only what csrt uses is declared, so new uses fail to compile on Windows instead of silently
// changing behaviour: threads are always detached (no pthread_join), condition variables wait on
// CLOCK_REALTIME deadlines (no pthread_condattr_setclock; the timer thread waits with relative
// timeouts), and pthread_mutex_timedlock is threads.c's trylock-polling fallback, as on macOS.
#ifndef CSRT_PTHREAD_H
#define CSRT_PTHREAD_H

#ifndef _WIN32
#include <pthread.h>
#if defined(__APPLE__)
// Darwin's pthread_kill takes libpthread's process-wide thread-list lock, which pthread_create and pthread_detach hold too: a
// thread the collector stopped inside one of them (its suspend signal lands there) would hold that lock while the collector,
// signalling the next thread, waits for it (#609). The runtime's own calls go through gc.c's versions, which hold the suspend
// signal back until the call returns.
#define pthread_create csrt_pthread_create
#define pthread_detach csrt_pthread_detach
int pthread_create(pthread_t* thread, const pthread_attr_t* attr, void* (*start)(void*), void* arg);
int pthread_detach(pthread_t thread);
#endif
#if defined(CSHARPC_TARGET_PS3)
// A PPU thread that waits in a native pthread primitive must publish a stable stack snapshot.
// The collector uses these wrappers to distinguish a genuinely blocked mutator from one running managed code.
#include <setjmp.h>
#include <sched.h>
#include <stdarg.h>
#include <stdio.h>
#include <time.h>
void csrt_gc_blocking_begin(jmp_buf* registers, const void* stack_top);
void csrt_gc_blocking_end(void);

static inline int csrt_ps3_pthread_mutex_lock(pthread_mutex_t* mutex)
{
    jmp_buf registers;
    csrt_gc_blocking_begin(&registers, __builtin_frame_address(0));
    int rc = pthread_mutex_lock(mutex);
    csrt_gc_blocking_end();
    return rc;
}

static inline int csrt_ps3_pthread_cond_wait(pthread_cond_t* cond, pthread_mutex_t* mutex)
{
    jmp_buf registers;
    csrt_gc_blocking_begin(&registers, __builtin_frame_address(0));
    int rc = pthread_cond_wait(cond, mutex);
    csrt_gc_blocking_end();
    return rc;
}

static inline int csrt_ps3_pthread_cond_timedwait(pthread_cond_t* cond, pthread_mutex_t* mutex,
                                                   const struct timespec* deadline)
{
    jmp_buf registers;
    csrt_gc_blocking_begin(&registers, __builtin_frame_address(0));
    int rc = pthread_cond_timedwait(cond, mutex, deadline);
    csrt_gc_blocking_end();
    return rc;
}

static inline int csrt_ps3_nanosleep(const struct timespec* request, struct timespec* remaining)
{
    jmp_buf registers;
    csrt_gc_blocking_begin(&registers, __builtin_frame_address(0));
    int rc = nanosleep(request, remaining);
    csrt_gc_blocking_end();
    return rc;
}

static inline int csrt_ps3_pthread_create(pthread_t* thread, const pthread_attr_t* attr,
                                          void* (*start)(void*), void* arg)
{
    jmp_buf registers;
    csrt_gc_blocking_begin(&registers, __builtin_frame_address(0));
    int rc = pthread_create(thread, attr, start, arg);
    csrt_gc_blocking_end();
    return rc;
}

static inline int csrt_ps3_pthread_detach(pthread_t thread)
{
    jmp_buf registers;
    csrt_gc_blocking_begin(&registers, __builtin_frame_address(0));
    int rc = pthread_detach(thread);
    csrt_gc_blocking_end();
    return rc;
}

static inline int csrt_ps3_pthread_once(pthread_once_t* once, void (*init)(void))
{
    jmp_buf registers;
    csrt_gc_blocking_begin(&registers, __builtin_frame_address(0));
    int rc = pthread_once(once, init);
    csrt_gc_blocking_end();
    return rc;
}

static inline int csrt_ps3_sched_yield(void)
{
    jmp_buf registers;
    csrt_gc_blocking_begin(&registers, __builtin_frame_address(0));
    int rc = sched_yield();
    csrt_gc_blocking_end();
    return rc;
}

static inline FILE* csrt_ps3_fopen(const char* path, const char* mode)
{
    jmp_buf registers;
    csrt_gc_blocking_begin(&registers, __builtin_frame_address(0));
    FILE* result = fopen(path, mode);
    csrt_gc_blocking_end();
    return result;
}

static inline int csrt_ps3_fclose(FILE* stream)
{
    jmp_buf registers;
    csrt_gc_blocking_begin(&registers, __builtin_frame_address(0));
    int result = fclose(stream);
    csrt_gc_blocking_end();
    return result;
}

static inline size_t csrt_ps3_fread(void* buffer, size_t size, size_t count, FILE* stream)
{
    jmp_buf registers;
    csrt_gc_blocking_begin(&registers, __builtin_frame_address(0));
    size_t result = fread(buffer, size, count, stream);
    csrt_gc_blocking_end();
    return result;
}

static inline size_t csrt_ps3_fwrite(const void* buffer, size_t size, size_t count, FILE* stream)
{
    jmp_buf registers;
    csrt_gc_blocking_begin(&registers, __builtin_frame_address(0));
    size_t result = fwrite(buffer, size, count, stream);
    csrt_gc_blocking_end();
    return result;
}

static inline int csrt_ps3_fgetc(FILE* stream)
{
    jmp_buf registers;
    csrt_gc_blocking_begin(&registers, __builtin_frame_address(0));
    int result = fgetc(stream);
    csrt_gc_blocking_end();
    return result;
}

static inline int csrt_ps3_getchar(void)
{
    jmp_buf registers;
    csrt_gc_blocking_begin(&registers, __builtin_frame_address(0));
    int result = getchar();
    csrt_gc_blocking_end();
    return result;
}

static inline char* csrt_ps3_fgets(char* buffer, int count, FILE* stream)
{
    jmp_buf registers;
    csrt_gc_blocking_begin(&registers, __builtin_frame_address(0));
    char* result = fgets(buffer, count, stream);
    csrt_gc_blocking_end();
    return result;
}

static inline int csrt_ps3_fputs(const char* text, FILE* stream)
{
    jmp_buf registers;
    csrt_gc_blocking_begin(&registers, __builtin_frame_address(0));
    int result = fputs(text, stream);
    csrt_gc_blocking_end();
    return result;
}

static inline int csrt_ps3_fputc(int character, FILE* stream)
{
    jmp_buf registers;
    csrt_gc_blocking_begin(&registers, __builtin_frame_address(0));
    int result = fputc(character, stream);
    csrt_gc_blocking_end();
    return result;
}

static inline int csrt_ps3_fflush(FILE* stream)
{
    jmp_buf registers;
    csrt_gc_blocking_begin(&registers, __builtin_frame_address(0));
    int result = fflush(stream);
    csrt_gc_blocking_end();
    return result;
}

static inline int csrt_ps3_fprintf(FILE* stream, const char* format, ...)
{
    va_list arguments;
    va_start(arguments, format);
    jmp_buf registers;
    csrt_gc_blocking_begin(&registers, __builtin_frame_address(0));
    int result = vfprintf(stream, format, arguments);
    csrt_gc_blocking_end();
    va_end(arguments);
    return result;
}

static inline int csrt_ps3_fscanf(FILE* stream, const char* format, ...)
{
    va_list arguments;
    va_start(arguments, format);
    jmp_buf registers;
    csrt_gc_blocking_begin(&registers, __builtin_frame_address(0));
    int result = vfscanf(stream, format, arguments);
    csrt_gc_blocking_end();
    va_end(arguments);
    return result;
}

#define pthread_mutex_lock csrt_ps3_pthread_mutex_lock
#define pthread_cond_wait csrt_ps3_pthread_cond_wait
#define pthread_cond_timedwait csrt_ps3_pthread_cond_timedwait
#define nanosleep csrt_ps3_nanosleep
#define pthread_create csrt_ps3_pthread_create
#define pthread_detach csrt_ps3_pthread_detach
#define pthread_once csrt_ps3_pthread_once
#define sched_yield csrt_ps3_sched_yield
#define fopen csrt_ps3_fopen
#define fclose csrt_ps3_fclose
#define fread csrt_ps3_fread
#define fwrite csrt_ps3_fwrite
#define fgetc csrt_ps3_fgetc
#define getchar csrt_ps3_getchar
#define fgets csrt_ps3_fgets
#define fputs csrt_ps3_fputs
#define fputc csrt_ps3_fputc
#define fflush csrt_ps3_fflush
#define fprintf csrt_ps3_fprintf
#define fscanf csrt_ps3_fscanf
#endif
#else
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>  // as <pthread.h> provides it (mode_t, ...)
#include <time.h>  // struct timespec, clockid_t, CLOCK_REALTIME / CLOCK_MONOTONIC

// Layout-compatible with SRWLOCK, CONDITION_VARIABLE and INIT_ONCE (one pointer each, zero = the
// static initializer), so this header needs no <windows.h>.
typedef struct { void* ptr; } pthread_mutex_t;
typedef struct { void* ptr; } pthread_cond_t;
typedef struct { void* ptr; } pthread_once_t;
typedef uintptr_t pthread_t;  // the thread id (GetCurrentThreadId), unique while the thread runs
typedef struct { size_t stack_size; } pthread_attr_t;

#define PTHREAD_MUTEX_INITIALIZER { 0 }
#define PTHREAD_COND_INITIALIZER { 0 }
#define PTHREAD_ONCE_INIT { 0 }
#define PTHREAD_CREATE_DETACHED 1

#define pthread_mutex_init csrt_pthread_mutex_init
#define pthread_mutex_destroy csrt_pthread_mutex_destroy
#define pthread_mutex_lock csrt_pthread_mutex_lock
#define pthread_mutex_trylock csrt_pthread_mutex_trylock
#define pthread_mutex_unlock csrt_pthread_mutex_unlock
#define pthread_cond_init csrt_pthread_cond_init
#define pthread_cond_destroy csrt_pthread_cond_destroy
#define pthread_cond_wait csrt_pthread_cond_wait
#define pthread_cond_timedwait csrt_pthread_cond_timedwait
#define pthread_cond_timedwait_relative_np csrt_pthread_cond_timedwait_relative_np
#define pthread_cond_signal csrt_pthread_cond_signal
#define pthread_cond_broadcast csrt_pthread_cond_broadcast
#define pthread_once csrt_pthread_once
#define pthread_self csrt_pthread_self
#define pthread_equal(a, b) ((a) == (b))
#define pthread_attr_init csrt_pthread_attr_init
#define pthread_attr_destroy csrt_pthread_attr_destroy
#define pthread_attr_setdetachstate csrt_pthread_attr_setdetachstate
#define pthread_attr_setstacksize csrt_pthread_attr_setstacksize
#define pthread_create csrt_pthread_create
#define pthread_num_processors_np csrt_pthread_num_processors_np
#define sched_yield csrt_sched_yield
#define nanosleep csrt_nanosleep
#define clock_gettime csrt_clock_gettime

int pthread_mutex_init(pthread_mutex_t* mutex, const void* attr);
int pthread_mutex_destroy(pthread_mutex_t* mutex);
int pthread_mutex_lock(pthread_mutex_t* mutex);
int pthread_mutex_trylock(pthread_mutex_t* mutex);
int pthread_mutex_unlock(pthread_mutex_t* mutex);
int pthread_cond_init(pthread_cond_t* cond, const void* attr);
int pthread_cond_destroy(pthread_cond_t* cond);
int pthread_cond_wait(pthread_cond_t* cond, pthread_mutex_t* mutex);
int pthread_cond_timedwait(pthread_cond_t* cond, pthread_mutex_t* mutex, const struct timespec* deadline);
int pthread_cond_timedwait_relative_np(pthread_cond_t* cond, pthread_mutex_t* mutex, const struct timespec* timeout);
int pthread_cond_signal(pthread_cond_t* cond);
int pthread_cond_broadcast(pthread_cond_t* cond);
int pthread_once(pthread_once_t* once, void (*init)(void));
pthread_t pthread_self(void);
int pthread_attr_init(pthread_attr_t* attr);
int pthread_attr_destroy(pthread_attr_t* attr);
int pthread_attr_setdetachstate(pthread_attr_t* attr, int state);
int pthread_attr_setstacksize(pthread_attr_t* attr, size_t size);
int pthread_create(pthread_t* thread, const pthread_attr_t* attr, void* (*start)(void*), void* arg);
int pthread_num_processors_np(void);
int sched_yield(void);
int nanosleep(const struct timespec* request, struct timespec* remaining);
int clock_gettime(clockid_t clock, struct timespec* ts);
#endif

#endif
