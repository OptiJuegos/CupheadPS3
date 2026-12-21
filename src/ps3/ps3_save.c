/* The save writer: one thread, a short queue of whole files. The file is on the drive a moment after the game asked,
 * as on the Xbox 360; srt_plat_open (ps3_posix.c) drains the queue before it opens anything under save/, and so does
 * the exit. */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sys_time.h>
#include "ps3_log.h"
#include "ps3_save.h"

#define SAVE_QUEUE 8
#define SAVE_STACK (64 * 1024)

typedef struct save_job {
    char* path;
    unsigned char* data;
    size_t size;
} save_job;

static pthread_mutex_t save_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t save_cond = PTHREAD_COND_INITIALIZER, save_idle = PTHREAD_COND_INITIALIZER;
static save_job queue[SAVE_QUEUE];
static int queued, busy, thread_state;   /* thread_state: 0 not started, 1 running, -1 failed */
static volatile int failed;               /* a write failed: every save after it is left to the game */
static unsigned written;

static void job_free(save_job* j) {
    free(j->path);
    free(j->data);
    memset(j, 0, sizeof(*j));
}

static void save_file(const save_job* j) {
    uint64_t t0 = sys_time_get_system_time();
    FILE* f = getenv("CH360_FILE_WRITE_FAILS") ? NULL : fopen(j->path, "wb");   /* the env: the fallback, tested */
    size_t done;
    if (f == NULL) {
        ps3_log("[host] save: cannot open %s to write: saves go through the game's own writes from now\n", j->path);
        failed = 1;
        return;
    }
    done = j->size == 0 ? 0 : fwrite(j->data, 1, j->size, f);
    fclose(f);
    ++written;
    if (done != j->size) {
        ps3_log("[host] save: %s short, %u of %u bytes written: saves go through the game's own writes from now\n", j->path,
               (unsigned)done, (unsigned)j->size);
        failed = 1;
    } else if (written <= 4) {
        ps3_log("[host] save: %s written off the frame, %u bytes in %.1f ms\n", j->path, (unsigned)done,
               (double)(sys_time_get_system_time() - t0) / 1000.0);
    }
}

static void* save_main(void* arg) {
    (void)arg;
    for (;;) {
        save_job j;
        pthread_mutex_lock(&save_lock);
        while (queued == 0) pthread_cond_wait(&save_cond, &save_lock);
        j = queue[0];
        memmove(&queue[0], &queue[1], sizeof(queue[0]) * (size_t)(queued - 1));
        memset(&queue[--queued], 0, sizeof(queue[0]));
        busy = 1;
        pthread_mutex_unlock(&save_lock);
        save_file(&j);
        job_free(&j);
        pthread_mutex_lock(&save_lock);
        busy = 0;
        if (queued == 0) pthread_cond_broadcast(&save_idle);
        pthread_mutex_unlock(&save_lock);
    }
    return NULL;
}

/* Called with save_lock held. */
static void start_thread(void) {
    pthread_attr_t attr;
    pthread_t thread;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, SAVE_STACK);
    thread_state = pthread_create(&thread, &attr, save_main, NULL) == 0 ? 1 : -1;
    pthread_attr_destroy(&attr);
    if (thread_state < 0) ps3_log("[host] save: no writer thread: saves are written in the frame\n");
}

int ps3_save_write(const char* path, const void* data, size_t n) {
    save_job j;
    int i;
    if (failed) return 0;
    j.path = strdup(path);
    j.data = (unsigned char*)malloc(n ? n : 1);
    j.size = n;
    if (j.path == NULL || j.data == NULL) {   /* no memory for the copy: written here, as it always was */
        job_free(&j);
        return 0;
    }
    memcpy(j.data, data, n);
    pthread_mutex_lock(&save_lock);
    if (thread_state == 0) start_thread();
    for (i = 0; i < queued; i++)
        if (strcmp(queue[i].path, j.path) == 0) {   /* a newer save of a file still waiting: in its place */
            job_free(&queue[i]);
            queue[i] = j;
            break;
        }
    if (i == queued && (thread_state < 0 || queued == SAVE_QUEUE)) {   /* no thread or no room: written here */
        pthread_mutex_unlock(&save_lock);
        ps3_save_drain();
        save_file(&j);
        job_free(&j);
        return failed ? 0 : 1;
    }
    if (i == queued) queue[queued++] = j;
    pthread_cond_signal(&save_cond);
    pthread_mutex_unlock(&save_lock);
    return 1;
}

void ps3_save_drain(void) {
    pthread_mutex_lock(&save_lock);
    while (thread_state > 0 && (queued > 0 || busy)) pthread_cond_wait(&save_idle, &save_lock);
    pthread_mutex_unlock(&save_lock);
}

int ps3_save_path(const char* path) {
    const char* p;
    for (p = path; *p; ++p)
        if (p[0] == '/' && strncmp(p + 1, "save", 4) == 0 && (p[5] == '/' || p[5] == 0)) return 1;
    return 0;
}
