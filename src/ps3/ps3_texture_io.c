/* Reads CTX files into a single bounded PPU buffer. The renderer owns all RSX memory. */
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include "ch360_host.h"
#include "ps3_texture_io.h"

#define READ_QUEUE 256
#define PLAY_QUEUE 32
#define READ_BYTES (4 * 1024 * 1024 + 28)
#define READ_STACK (64 * 1024)

typedef struct texture_request {
    int id;
    unsigned revision;
    ps3_texture_priority priority;
    char path[512];
} texture_request;

static pthread_t reader;
static pthread_mutex_t read_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t read_changed = PTHREAD_COND_INITIALIZER;
static texture_request requests[READ_QUEUE], active;
static unsigned request_count, scene, active_scene;
static int reader_open, stopping, reading, ready, cancelled;
static unsigned char buffer[READ_BYTES];
static size_t bytes_read;
static int pack = -1;   /* this thread's own set of the packs' file handles */
static ch360_pack_reader* pack_reader;

static void remove_request(unsigned i) {
    --request_count;
    memmove(requests + i, requests + i + 1, (request_count - i) * sizeof(*requests));
}

/* A page out of the pack: its key is the file name without ".ctx". Its size, or 0 when the pack can't give it. */
static size_t read_packed(const char* path) {
    const char* slash = strrchr(path, '/');
    const char* key = slash ? slash + 1 : path;
    size_t length = strlen(key);
    ch360_pack_entry entry;
    if (length > 4 && strcmp(key + length - 4, ".ctx") == 0) length -= 4;
    if (!ch360_pack_find(pack, key, length, &entry) || entry.size > sizeof(buffer) ||
        ch360_pack_read_with(pack_reader, &entry, 0, buffer, entry.size) != 0)
        return 0;
    return entry.size;
}

static size_t read_file(const char* path) {
    size_t size = 0;
    FILE* file = fopen(path, "rb");
    if (file) {
        long length = fseek(file, 0, SEEK_END) == 0 ? ftell(file) : -1;
        if (length > 0 && (size_t)length <= sizeof(buffer) && fseek(file, 0, SEEK_SET) == 0 &&
            fread(buffer, 1, (size_t)length, file) == (size_t)length)
            size = (size_t)length;
        fclose(file);
    }
    return size;
}

static void* read_main(void* arg) {
    (void)arg;
    pthread_mutex_lock(&read_lock);
    while (!stopping) {
        size_t size;
        unsigned i, next = 0;
        if (ready || request_count == 0) {
            pthread_cond_wait(&read_changed, &read_lock);
            continue;
        }
        for (i = 1; i < request_count; ++i)
            if (requests[i].priority > requests[next].priority) next = i;
        active = requests[next];
        remove_request(next);
        active_scene = scene;
        reading = 1;
        cancelled = 0;
        pthread_mutex_unlock(&read_lock);

        size = pack >= 0 ? read_packed(active.path) : read_file(active.path);

        pthread_mutex_lock(&read_lock);
        reading = 0;
        if (!cancelled && scene == active_scene) {
            bytes_read = size;
            ready = 1;
        }
    }
    pthread_mutex_unlock(&read_lock);
    return NULL;
}

int ps3_texture_io_open(const char* root) {
    if (!reader_open) {
        pthread_attr_t attr;
        if (pack < 0) pack = ch360_pack_open(root, "CTEX");
        if (pack >= 0 && pack_reader == NULL && (pack_reader = ch360_pack_reader_new()) == NULL) return 0;
        if (pthread_attr_init(&attr) != 0) return 0;
        stopping = 0;
        if (pthread_attr_setstacksize(&attr, READ_STACK) == 0)
            reader_open = pthread_create(&reader, &attr, read_main, NULL) == 0;
        pthread_attr_destroy(&attr);
    }
    return reader_open;
}

void ps3_texture_io_close(void) {
    if (!reader_open) return;
    pthread_mutex_lock(&read_lock);
    stopping = 1;
    pthread_cond_signal(&read_changed);
    pthread_mutex_unlock(&read_lock);
    pthread_join(reader, NULL);
    request_count = 0;
    ready = 0;
    reader_open = 0;
}

void ps3_texture_io_request(int id, unsigned revision, const char* path, ps3_texture_priority priority) {
    unsigned i, play_count = 0;
    int replace = -1;
    texture_request* request;
    size_t length = strlen(path);
    if (!reader_open || length >= sizeof(active.path)) return;
    pthread_mutex_lock(&read_lock);
    if ((reading || ready) && !cancelled && active_scene == scene && active.id == id && active.revision == revision) {
        if (priority > active.priority) active.priority = priority;
        goto done;
    }
    for (i = 0; i < request_count; ++i) {
        request = &requests[i];
        if (request->id == id && request->revision == revision) {
            if (priority > request->priority) request->priority = priority;
            goto done;
        }
        play_count += request->priority <= PS3_TEXTURE_WANTED;
        if (request->priority < priority && (replace < 0 || request->priority <= requests[replace].priority))
            replace = (int)i;
    }
    if (request_count == READ_QUEUE || (priority <= PS3_TEXTURE_WANTED && play_count == PLAY_QUEUE)) {
        if (replace < 0) goto done;
        remove_request((unsigned)replace);
    }
    request = &requests[request_count];
    request->id = id;
    request->revision = revision;
    request->priority = priority;
    memcpy(request->path, path, length + 1);
    ++request_count;
    pthread_cond_signal(&read_changed);
done:
    pthread_mutex_unlock(&read_lock);
}

int ps3_texture_io_load_pending(void) {
    unsigned i;
    int pending;
    if (!reader_open) return 0;
    pthread_mutex_lock(&read_lock);
    pending = (reading || ready) && !cancelled && active_scene == scene && active.priority >= PS3_TEXTURE_PRELOAD;
    for (i = 0; i < request_count; ++i)
        pending += requests[i].priority >= PS3_TEXTURE_PRELOAD;
    pthread_mutex_unlock(&read_lock);
    return pending;
}

void ps3_texture_io_cancel(int id, unsigned revision) {
    unsigned i;
    if (!reader_open) return;
    pthread_mutex_lock(&read_lock);
    for (i = 0; i < request_count; ++i) {
        const texture_request* request = &requests[i];
        if (request->id == id && request->revision == revision) {
            remove_request(i);
            break;
        }
    }
    if (active_scene == scene && active.id == id && active.revision == revision) {
        cancelled = 1;
        ready = 0;
        pthread_cond_signal(&read_changed);
    }
    pthread_mutex_unlock(&read_lock);
}

int ps3_texture_io_take(int id, ps3_texture_read* read) {
    int found;
    if (!reader_open) return 0;
    pthread_mutex_lock(&read_lock);
    found = ready && (id == -1 || active.id == id);
    if (found) {
        read->id = active.id;
        read->revision = active.revision;
        read->priority = active.priority;
        read->size = bytes_read;
        read->data = buffer;
    }
    pthread_mutex_unlock(&read_lock);
    return found;
}

void ps3_texture_io_release(void) {
    pthread_mutex_lock(&read_lock);
    ready = 0;
    pthread_cond_signal(&read_changed);
    pthread_mutex_unlock(&read_lock);
}

void ps3_texture_io_reset(void) {
    unsigned i, kept = 0;
    pthread_mutex_lock(&read_lock);
    if (active_scene == scene && active.priority == PS3_TEXTURE_PRELOAD && !cancelled)
        active_scene = scene + 1;
    else
        ready = 0;
    ++scene;
    for (i = 0; i < request_count; ++i)
        if (requests[i].priority == PS3_TEXTURE_PRELOAD) requests[kept++] = requests[i];
    request_count = kept;
    pthread_cond_signal(&read_changed);
    pthread_mutex_unlock(&read_lock);
}
