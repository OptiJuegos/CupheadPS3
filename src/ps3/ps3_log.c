/* The diagnostic log and the frame's costs (ps3_log.h). */
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "ps3_log.h"

#define LOG_BYTES (128 * 1024)
#define LOG_FILES 999
#define LOG_WRITE_US (1000 * 1000)

static FILE* log_file;
static pthread_t log_thread;
static pthread_mutex_t log_lock = PTHREAD_MUTEX_INITIALIZER;
static char log_buffers[2][LOG_BYTES];
static unsigned log_current;   /* the buffer lines go to; the other is being written */
static size_t log_size, log_dropped;
static int log_closing;

ps3_frame_costs ps3_costs;
static pthread_t costs_thread;
static int costs_thread_set;

static void* log_main(void* arg) {
    int closing;
    (void)arg;
    do {
        const char* text;
        size_t size, dropped;
        usleep(LOG_WRITE_US);
        pthread_mutex_lock(&log_lock);
        text = log_buffers[log_current];
        size = log_size;
        dropped = log_dropped;
        closing = log_closing;
        log_current ^= 1;
        log_size = log_dropped = 0;
        pthread_mutex_unlock(&log_lock);
        if (size > 0) fwrite(text, 1, size, log_file);
        if (dropped > 0) fprintf(log_file, "[log] %u bytes of lines left out\n", (unsigned)dropped);
        if (size > 0 || dropped > 0) fflush(log_file);
    } while (!closing);
    return NULL;
}

int ps3_log_open(const char* root, const char* name) {
    char path[600];
    unsigned i;
    for (i = 1; i <= LOG_FILES; ++i) {
        FILE* taken;
        snprintf(path, sizeof(path), "%s/%s-%03u.log", root, name, i);
        taken = fopen(path, "rb");
        if (taken == NULL) break;
        fclose(taken);
    }
    if (i > LOG_FILES || (log_file = fopen(path, "wb")) == NULL) return -1;
    if (pthread_create(&log_thread, NULL, log_main, NULL) != 0) {
        fclose(log_file);
        log_file = NULL;
        return -1;
    }
    return 0;
}

void ps3_log_close(void) {
    if (log_file == NULL) return;
    pthread_mutex_lock(&log_lock);
    log_closing = 1;
    pthread_mutex_unlock(&log_lock);
    pthread_join(log_thread, NULL);
    fclose(log_file);
    log_file = NULL;
}

void ps3_log_write(const char* text, size_t len) {
    if (log_file == NULL) {
        fwrite(text, 1, len, stdout);
        fflush(stdout);
        return;
    }
    pthread_mutex_lock(&log_lock);
    if (len <= LOG_BYTES - log_size) {
        memcpy(log_buffers[log_current] + log_size, text, len);
        log_size += len;
    } else {
        log_dropped += len;
    }
    pthread_mutex_unlock(&log_lock);
}

void ps3_log(const char* format, ...) {
    char line[1024];
    va_list args;
    int n;
    va_start(args, format);
    n = vsnprintf(line, sizeof(line), format, args);
    va_end(args);
    if (n > 0) ps3_log_write(line, (size_t)n < sizeof(line) ? (size_t)n : sizeof(line) - 1);
}

void ps3_costs_name(char dst[96], const char* name) {
    size_t len = strlen(name);
    snprintf(dst, 96, "%s", len > 95 ? name + len - 95 : name);
}

void ps3_costs_own_thread(void) {
    costs_thread = pthread_self();
    costs_thread_set = 1;
}

int ps3_costs_is_own_thread(void) {
    return costs_thread_set && pthread_equal(pthread_self(), costs_thread);
}
