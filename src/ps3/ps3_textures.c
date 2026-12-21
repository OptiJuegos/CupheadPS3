/* Textures in RSX local memory. Converted pages requested ahead of drawing are read
 * on the texture I/O thread. Other pages are read when first drawn. When memory runs
 * out, textures no frame has drawn for the longest go first; a texture this frame
 * has drawn is never let go, since its draws may still be queued. Memory the RSX
 * may still be reading (a texture replaced, a render texture resized) is given
 * back only once the RSX is idle. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <cell/gcm.h>
#include <sys/sys_time.h>
#include "ch360_host.h"
#include "ps3_audio.h"
#include "ps3_gcm.h"
#include "ps3_log.h"
#include "ps3_texture_io.h"
#include "ps3_textures.h"
#include "ps3_vram.h"

#define TEX_ALIGN 128
#define TARGET_ALIGN 4096
#define TARGETS 64

/* CTX1 formats (tools/convert_console.py). */
#define CTX_DXT1 1
#define CTX_DXT5 2
#define CTX_BGRA8 3
#define CTX_HEADER 28
/* Pages are read through main memory, a run of the pack's 256 KB chunks at a time. */
#define READ_CHUNK (1024 * 1024)
#define PREFETCH_RESERVE (8 * 1024 * 1024)
#define PREFETCH_COLD_FRAMES 120
#define PREFETCH_EVICTIONS 2
#define PRELOAD_PAGES 192   /* TOTAL_PAGES in make_preload_profiles.py */
#define INTRO_FRAMES 600
#define PRELOAD_FIRST_ID (-2)
#define LEVEL_FIRST_FRAMES 120
#define LEVEL_AHEAD_FRAMES 120
#define LEVEL_AHEAD_START 30

#define REMAP_BITS                                                                                              \
    ((CELL_GCM_TEXTURE_REMAP_REMAP << 8) | (CELL_GCM_TEXTURE_REMAP_REMAP << 10) | (CELL_GCM_TEXTURE_REMAP_REMAP << 12) | \
     (CELL_GCM_TEXTURE_REMAP_REMAP << 14))
/* A8R8G8B8 read as stored: A, R, G, B by address (render textures). */
#define REMAP_ARGB                                                                                              \
    (REMAP_BITS | (CELL_GCM_TEXTURE_REMAP_FROM_A << 0) | (CELL_GCM_TEXTURE_REMAP_FROM_R << 2) |                \
     (CELL_GCM_TEXTURE_REMAP_FROM_G << 4) | (CELL_GCM_TEXTURE_REMAP_FROM_B << 6))
/* B, G, R, A by address (the converted and run-time pixels) read as A8R8G8B8: each channel from where it lands. */
#define REMAP_BGRA                                                                                              \
    (REMAP_BITS | (CELL_GCM_TEXTURE_REMAP_FROM_B << 0) | (CELL_GCM_TEXTURE_REMAP_FROM_G << 2) |                \
     (CELL_GCM_TEXTURE_REMAP_FROM_R << 4) | (CELL_GCM_TEXTURE_REMAP_FROM_A << 6))

enum { TEX_EMPTY, TEX_LOADED, TEX_MISSING, TEX_DEFERRED };

typedef struct tex_entry {
    char* key;          /* NULL for run-time pixels */
    void* memory;       /* its local memory, NULL when not loaded */
    ps3_texture tex;
    unsigned last_frame;
    unsigned revision;
    unsigned prefetch_at;
    int prefetch_failed;
    int state;
} tex_entry;

typedef struct tex_preload {
    const char* name;
    unsigned limit;
    tex_entry pages[PRELOAD_PAGES];
    char keys[PRELOAD_PAGES][256];
    unsigned due[PRELOAD_PAGES], sizes[PRELOAD_PAGES];
    unsigned count, requested, loaded, used, bytes, misses, evicted;
} tex_preload;

typedef struct target_entry {
    void* memory;
    ps3_target target;
} target_entry;

static char tex_root[256];
static tex_entry* tex_table;
static int tex_capacity;
static target_entry tex_targets[TARGETS];
static unsigned tex_frame = 1;
static unsigned tex_prefetched, tex_sync_reads;
static ps3_texture tex_white;
enum { PRELOAD_INTRO, PRELOAD_LEVELS, PRELOAD_GROUPS };
static tex_preload preloads[PRELOAD_GROUPS] = {
    { .name = "intro", .limit = 12 * 1024 * 1024 },
    { .name = "levels", .limit = 160 * 1024 * 1024 },
};
static pthread_t tex_owner;
static int tex_reader_open, tex_owner_set, level_loading;
static char level_object[32];
static unsigned level_open_frame, level_play_frame, level_used_before;

static int tex_path(char* path, size_t capacity, const tex_entry* e);

static int tex_already_loaded(const char* key) {
    int i;
    for (i = 0; i < tex_capacity; ++i) {
        tex_entry* e = &tex_table[i];
        if (e->state == TEX_LOADED && e->key && strcmp(e->key, key) == 0) {
            e->last_frame = tex_frame;
            return 1;
        }
    }
    return 0;
}

static void tex_preload_queue(unsigned group, unsigned index) {
    tex_preload* preload = &preloads[group];
    tex_entry* page = &preload->pages[index];
    char path[512];
    if (!tex_path(path, sizeof(path), page)) {
        page->state = TEX_MISSING;
        return;
    }
    page->state = TEX_EMPTY;
    ++preload->requested;
    ps3_texture_io_request(PRELOAD_FIRST_ID - (int)(group * PRELOAD_PAGES + index), 0, path, PS3_TEXTURE_PRELOAD);
}

static void tex_preload_request(unsigned group, const char* manifest) {
    static const char key_chars[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_.-";
    tex_preload* preload = &preloads[group];
    char path[512], line[288];
    unsigned initial = 0;
    FILE* list;
    snprintf(path, sizeof(path), "%s/%s", tex_root, manifest);
    list = fopen(path, "r");
    if (list == NULL) return;
    while (preload->count < PRELOAD_PAGES && fgets(line, sizeof(line), list)) {
        size_t length = strcspn(line, "\r\n");
        char* key = line;
        unsigned i, due = 0;
        if (line[length] == '\0' && !feof(list)) {
            int c;
            do { c = fgetc(list); } while (c != '\n' && c != EOF);
            continue;
        }
        line[length] = '\0';
        if (group == PRELOAD_LEVELS) {
            char* space = strchr(line, ' ');
            if (space) {
                unsigned long first;
                if (space == line || strspn(line, "0123456789") != (size_t)(space - line)) continue;
                first = strtoul(line, NULL, 10);
                if (first < LEVEL_FIRST_FRAMES || first > 3600000) continue;
                due = (unsigned)first - LEVEL_AHEAD_FRAMES;
                if (due < LEVEL_AHEAD_START) due = LEVEL_AHEAD_START;
                key = space + 1;
                length = strlen(key);
            }
        }
        if (!length || length >= sizeof(preload->keys[0]) || strspn(key, key_chars) != length) continue;
        if (group == PRELOAD_LEVELS && !due && tex_already_loaded(key)) {
            ps3_log("[tex] frame %u level preload already resident: %s\n", tex_frame, key);
            continue;
        }
        for (i = 0; i < preload->count && strcmp(preload->keys[i], key) != 0; ++i) {}
        if (i != preload->count) continue;
        memcpy(preload->keys[i], key, length + 1);
        preload->pages[i].key = preload->keys[i];
        preload->due[i] = due;
        ++preload->count;
        if (due) preload->pages[i].state = TEX_DEFERRED;
        else {
            tex_preload_queue(group, i);
            ++initial;
        }
    }
    fclose(list);
    ps3_log("[tex] %s: %u pages queued from %s, %u scheduled during play\n", preload->name, initial, manifest,
           preload->count - initial);
}

static int tex_preload_id(const char* key) {
    unsigned group;
    for (group = tex_frame < INTRO_FRAMES ? PRELOAD_INTRO : PRELOAD_LEVELS; group < PRELOAD_GROUPS; ++group) {
        const tex_preload* preload = &preloads[group];
        unsigned i;
        for (i = 0; i < preload->count; ++i)
            if (preload->pages[i].state <= TEX_LOADED && strcmp(preload->keys[i], key) == 0)
                return PRELOAD_FIRST_ID - (int)(group * PRELOAD_PAGES + i);
    }
    return 0;
}

static tex_entry* tex_entry_for(int id) {
    if (id < 0) return NULL;
    if (id >= tex_capacity) {
        int capacity = tex_capacity ? tex_capacity : 4096;
        tex_entry* grown;
        while (capacity <= id) capacity *= 2;
        grown = (tex_entry*)realloc(tex_table, (size_t)capacity * sizeof(tex_entry));
        if (grown == NULL) {
            ps3_log("[tex] no memory for texture id %d\n", id);
            return NULL;
        }
        memset(grown + tex_capacity, 0, (size_t)(capacity - tex_capacity) * sizeof(tex_entry));
        tex_table = grown;
        tex_capacity = capacity;
    }
    return &tex_table[id];
}

/* Gives back an entry's memory, after the RSX is done with every queued draw. */
static void tex_release(int id, tex_entry* e) {
    if (e->key) ps3_texture_io_cancel(id, e->revision);
    if (e->memory) {
        ps3_gcm_wait_idle();
        ps3_vram_free(e->memory);
    }
    e->memory = NULL;
    e->state = TEX_EMPTY;
    ++e->revision;
    e->prefetch_at = 0;
    e->prefetch_failed = 0;
}

/* Lets go of the oldest converted texture that has aged enough to be reused. */
static int tex_evict_one(unsigned min_age) {
    int i, oldest = -1;
    for (i = 0; i < tex_capacity; ++i) {
        tex_entry* e = &tex_table[i];
        if (e->memory && e->key && tex_frame - e->last_frame >= min_age &&
            (oldest < 0 || e->last_frame < tex_table[oldest].last_frame))
            oldest = i;
    }
    if (oldest < 0) return 0;
    ps3_vram_free(tex_table[oldest].memory);
    tex_table[oldest].memory = NULL;
    tex_table[oldest].state = TEX_EMPTY;
    return 1;
}

/* Demand allocations can reclaim any unclaimed page, starting with the levels after the intro. */
static int tex_preload_evict(void) {
    unsigned group = PRELOAD_GROUPS;
    while (group > 0) {
        tex_preload* preload = &preloads[--group];
        unsigned i = preload->count;
        while (i > 0) {
            tex_entry* page = &preload->pages[--i];
            if (!page->memory) continue;
            ps3_vram_free(page->memory);
            page->memory = NULL;
            page->state = TEX_MISSING;
            preload->bytes -= preload->sizes[i];
            preload->sizes[i] = 0;
            ++preload->evicted;
            return 1;
        }
    }
    return 0;
}

/* Local memory for a texture, making room from textures not drawn lately. */
static void* tex_alloc(uint32_t size, uint32_t align) {
    void* p;
    while ((p = ps3_vram_alloc(size, align)) == NULL) {
        if (preloads[PRELOAD_LEVELS].count && tex_frame - level_open_frame < PREFETCH_COLD_FRAMES && tex_evict_one(1))
            continue;
        if (!tex_preload_evict() && !tex_evict_one(1)) return NULL;
    }
    return p;
}

void ps3_textures_open(const char* root) {
    static uint32_t white = 0xffffffffu;
    void* p;
    snprintf(tex_root, sizeof(tex_root), "%s", root);
    p = ps3_vram_alloc(TEX_ALIGN, TEX_ALIGN);
    if (p) memcpy(p, &white, sizeof(white));
    tex_white.offset = p ? ps3_gcm_offset(p) : 0;
    tex_white.pitch = 4;
    tex_white.remap = REMAP_ARGB;
    tex_white.width = tex_white.height = 1;
    tex_white.format = CELL_GCM_TEXTURE_A8R8G8B8 | CELL_GCM_TEXTURE_LN | CELL_GCM_TEXTURE_NR;
    tex_reader_open = ps3_texture_io_open(root);
    if (tex_reader_open) tex_preload_request(PRELOAD_INTRO, "intro-textures.txt");
    else ps3_log("[tex] no read-ahead thread; textures load on draw\n");
}

const ps3_texture* ps3_textures_white(void) { return &tex_white; }

void ps3_textures_close(void) {
    unsigned group;
    tex_reader_open = 0;
    ps3_texture_io_close();
    ps3_log("[tex] %u pages read ahead, %u read on draw\n", tex_prefetched, tex_sync_reads);
    for (group = 0; group < PRELOAD_GROUPS; ++group) {
        const tex_preload* preload = &preloads[group];
        if (preload->requested)
            ps3_log("[tex] %s: %u/%u pages uploaded, %u used, %u evicted, %u fell back on draw\n",
                   preload->name, preload->loaded, preload->requested, preload->used, preload->evicted, preload->misses);
    }
}

void ps3_textures_reset_prefetch(void) { ps3_texture_io_reset(); }

void ps3_textures_file(int id, const char* key) {
    tex_entry* e = tex_entry_for(id);
    if (e == NULL) return;
    tex_release(id, e);
    free(e->key);
    e->key = (char*)malloc(strlen(key) + 1);
    if (e->key) strcpy(e->key, key);
}

void ps3_textures_pixels(int id, int width, int height, const unsigned char* bgra) {
    tex_entry* e = tex_entry_for(id);
    uint32_t size = (uint32_t)width * (uint32_t)height * 4;
    if (e == NULL || width <= 0 || height <= 0) return;
    tex_release(id, e);
    free(e->key);
    e->key = NULL;
    e->memory = tex_alloc(size, TEX_ALIGN);
    if (e->memory == NULL) {
        ps3_log("[tex] no local memory for run-time texture %d (%dx%d)\n", id, width, height);
        return;
    }
    memcpy(e->memory, bgra, size);
    e->tex.offset = ps3_gcm_offset(e->memory);
    e->tex.pitch = (uint32_t)width * 4;
    e->tex.remap = REMAP_BGRA;
    e->tex.width = (uint16_t)width;
    e->tex.height = (uint16_t)height;
    e->tex.format = CELL_GCM_TEXTURE_A8R8G8B8 | CELL_GCM_TEXTURE_LN | CELL_GCM_TEXTURE_NR;
    e->state = TEX_LOADED;
}

/* A converted page being read: out of the CTEX packs, or its loose file. */
typedef struct tex_source {
    FILE* file;
    ch360_pack_entry entry;
    unsigned at;
} tex_source;

static int tex_source_open(tex_source* s, const tex_entry* e, const char* path) {
    s->at = 0;
    s->file = NULL;
    if (ch360_ctex_pack >= 0) return ch360_pack_find(ch360_ctex_pack, e->key, strlen(e->key), &s->entry);
    s->file = fopen(path, "rb");
    return s->file != NULL;
}

/* The next bytes of the page, up to READ_CHUNK of them: how many (0 at its end or on an error). */
static unsigned tex_source_read(tex_source* s, unsigned char* dst) {
    unsigned n;
    if (s->file) return (unsigned)fread(dst, 1, READ_CHUNK, s->file);
    n = s->entry.size - s->at < READ_CHUNK ? s->entry.size - s->at : READ_CHUNK;
    if (ch360_pack_read(&s->entry, s->at, dst, n) != 0) return 0;
    s->at += n;
    return n;
}

static void tex_source_close(tex_source* s) {
    if (s->file) fclose(s->file);
}

static int tex_path(char* path, size_t capacity, const tex_entry* e) {
    int length = snprintf(path, capacity, "%s/GameData/ctex/%s.ctx", tex_root, e->key);
    return length >= 0 && (size_t)length < capacity;
}

static void tex_describe(tex_entry* e, const unsigned char* head) {
    unsigned kind = ch360_u32(head + 4);
    unsigned width = ch360_u32(head + 8);
    unsigned height = ch360_u32(head + 12);
    e->tex.offset = ps3_gcm_offset(e->memory);
    e->tex.width = (uint16_t)width;
    e->tex.height = (uint16_t)height;
    e->tex.remap = kind == CTX_BGRA8 ? REMAP_BGRA : REMAP_ARGB;
    switch (kind) {
    case CTX_DXT1:
        e->tex.format = CELL_GCM_TEXTURE_COMPRESSED_DXT1;
        e->tex.pitch = (width + 3) / 4 * 8;
        break;
    case CTX_DXT5:
        e->tex.format = CELL_GCM_TEXTURE_COMPRESSED_DXT45;
        e->tex.pitch = (width + 3) / 4 * 16;
        break;
    default:
        e->tex.format = CELL_GCM_TEXTURE_A8R8G8B8;
        e->tex.pitch = width * 4;
        break;
    }
    e->tex.format |= CELL_GCM_TEXTURE_LN | CELL_GCM_TEXTURE_NR;
    e->state = TEX_LOADED;
}

/* Reads the entry's page into local memory. */
static int tex_load(int id, tex_entry* e) {
    static unsigned char chunk[READ_CHUNK];
    char path[512];
    unsigned char head[CTX_HEADER];
    unsigned bytes, done, got;
    tex_source source;
    if (!tex_path(path, sizeof(path), e)) return 0;
    ps3_texture_io_cancel(id, e->revision);
    ++tex_sync_reads;
    if (!tex_source_open(&source, e, path)) {
        ps3_log("[tex] %d: %s not found\n", id, path);
        return 0;
    }
    got = tex_source_read(&source, chunk);
    if (got < CTX_HEADER || memcmp(chunk, "CTX1", 4) != 0) {
        ps3_log("[tex] %d: %s is not a CTX1 file\n", id, path);
        tex_source_close(&source);
        return 0;
    }
    memcpy(head, chunk, CTX_HEADER);
    bytes = ch360_u32(head + 24);
    e->memory = tex_alloc(bytes, TEX_ALIGN);
    if (e->memory == NULL) {
        ps3_log("[tex] %d: no local memory for %ux%u (%u KB)\n", id, ch360_u32(head + 8), ch360_u32(head + 12), bytes >> 10);
        tex_source_close(&source);
        return 0;
    }
    done = got - CTX_HEADER < bytes ? got - CTX_HEADER : bytes;
    memcpy(e->memory, chunk + CTX_HEADER, done);
    while (done < bytes && (got = tex_source_read(&source, chunk)) > 0) {
        if (got > bytes - done) got = bytes - done;
        memcpy((unsigned char*)e->memory + done, chunk, got);
        done += got;
    }
    tex_source_close(&source);
    if (done < bytes) {
        ps3_log("[tex] %d: %s is short\n", id, path);
        ps3_vram_free(e->memory);
        e->memory = NULL;
        return 0;
    }
    tex_describe(e, head);
    return 1;
}

void ps3_textures_prefetch(int id, ps3_texture_priority priority) {
    char path[512];
    tex_entry* e;
    if (id < 0 || id >= tex_capacity) return;
    e = &tex_table[id];
    if (e->state == TEX_EMPTY && e->key && !e->prefetch_failed && tex_frame >= e->prefetch_at &&
        !tex_preload_id(e->key) && tex_path(path, sizeof(path), e))
        ps3_texture_io_request(id, e->revision, path, priority);
}

/* Speculation can replace cold pages, within the frame's eviction budget and with room left for draws. */
static void* tex_prefetch_alloc(unsigned bytes, unsigned eviction_limit, unsigned min_age) {
    unsigned evicted;
    for (evicted = 0; ; ++evicted) {
        if (ps3_vram_free_bytes() >= bytes + PREFETCH_RESERVE) {
            void* p = ps3_vram_alloc(bytes, TEX_ALIGN);
            if (p) return p;
        }
        if (evicted == eviction_limit || !tex_evict_one(min_age)) return NULL;
    }
}

static void tex_prefetch_upload(int id) {
    ps3_texture_read read;
    tex_preload* preload = NULL;
    tex_entry* e;
    unsigned page_index = 0;
    uint64_t before;
    if (!ps3_texture_io_take(id, &read)) return;
    before = sys_time_get_system_time();
    if (read.id <= PRELOAD_FIRST_ID) {
        unsigned slot = (unsigned)(PRELOAD_FIRST_ID - read.id);
        preload = &preloads[slot / PRELOAD_PAGES];
        page_index = slot % PRELOAD_PAGES;
        e = &preload->pages[page_index];
    } else e = &tex_table[read.id];
    if (e->revision == read.revision && e->state == TEX_EMPTY) {
        unsigned bytes = 0;
        if (read.size >= CTX_HEADER && memcmp(read.data, "CTX1", 4) == 0)
            bytes = ch360_u32(read.data + 24);
        if (bytes == 0 || bytes > read.size - CTX_HEADER) {
            e->prefetch_failed = 1;
        } else {
            if (preload) {
                if (bytes <= preload->limit - preload->bytes) {
                    unsigned limit = preload != &preloads[PRELOAD_LEVELS] ? 0
                                   : preload->due[page_index] ? PREFETCH_EVICTIONS : (unsigned)tex_capacity;
                    e->memory = tex_prefetch_alloc(bytes, limit, PREFETCH_COLD_FRAMES);
                    if (!e->memory && limit && level_loading) {
                        ps3_gcm_wait_idle();
                        e->memory = tex_prefetch_alloc(bytes, limit, 1);
                    }
                }
            } else {
                unsigned limit = read.priority == PS3_TEXTURE_GUESS ? 0 : PREFETCH_EVICTIONS;
                e->memory = id == -1 ? tex_prefetch_alloc(bytes, limit, PREFETCH_COLD_FRAMES) : tex_alloc(bytes, TEX_ALIGN);
            }
            if (e->memory) {
                memcpy(e->memory, read.data + CTX_HEADER, bytes);
                tex_describe(e, read.data);
                e->last_frame = tex_frame - 1;
                ++tex_prefetched;
                if (preload) {
                    ++preload->loaded;
                    preload->bytes += bytes;
                    preload->sizes[page_index] = bytes;
                }
            } else if (!preload && read.priority != PS3_TEXTURE_GUESS) {
                e->prefetch_at = tex_frame + PREFETCH_COLD_FRAMES;
            }
        }
        if (preload && e->state != TEX_LOADED) e->state = TEX_MISSING;
    }
    ps3_texture_io_release();
    ps3_costs.upload_us += (uint32_t)(sys_time_get_system_time() - before);
}

/* Object files open on the player's thread before its first draw. Feed the reader even during a long scene build. */
void ps3_textures_object_open(const char* path) {
    static const char objects[] = "/GameData/objects/";
    tex_preload* preload = &preloads[PRELOAD_LEVELS];
    const char* name;
    size_t digits;
    if (!tex_reader_open || !tex_owner_set || !pthread_equal(pthread_self(), tex_owner)) return;
    name = strstr(path, objects);
    if (!name) return;
    name += sizeof(objects) - 1;
    digits = strncmp(name, "level", 5) == 0 ? strspn(name + 5, "0123456789") : 0;
    if (digits && digits < sizeof(level_object) - 10 && strcmp(name + 5 + digits, ".chob") == 0 &&
        strcmp(level_object, name) != 0) {
        char manifest[48];
        unsigned i;
        for (i = 0; i < preload->count; ++i) {
            tex_entry* page = &preload->pages[i];
            ps3_texture_io_cancel(PRELOAD_FIRST_ID - (int)(PRELOAD_LEVELS * PRELOAD_PAGES + i), 0);
            if (page->memory) ps3_vram_free(page->memory);
            memset(page, 0, sizeof(*page));
            preload->sizes[i] = 0;
        }
        preload->count = 0;
        preload->bytes = 0;
        level_open_frame = tex_frame;
        level_play_frame = 0;
        level_used_before = preload->used;
        strcpy(level_object, name);
        snprintf(manifest, sizeof(manifest), "%.*s-textures.txt", (int)(5 + digits), name);
        tex_preload_request(PRELOAD_LEVELS, manifest);
        level_loading = preload->count != 0;
#ifdef CH360_OGG_STREAM_FILES
        ch360_ogg_preload_scene(name);
#endif
    }
    if (level_loading) tex_prefetch_upload(-1);
}

void ps3_textures_frame(int loading) {
    unsigned i;
    if (!tex_owner_set) {
        tex_owner = pthread_self();
        tex_owner_set = 1;
    }
    ++tex_frame;
    if (tex_frame == INTRO_FRAMES) {
        tex_preload* preload = &preloads[PRELOAD_INTRO];
        for (i = 0; i < preload->count; ++i) {
            tex_entry* page = &preload->pages[i];
            ps3_texture_io_cancel(PRELOAD_FIRST_ID - (int)i, 0);
            if (page->memory) ps3_vram_free(page->memory);
            page->memory = NULL;
            page->state = TEX_MISSING;
            preload->sizes[i] = 0;
        }
        preload->bytes = 0;
    }
    if (!loading && preloads[PRELOAD_LEVELS].count) {
        tex_preload* preload = &preloads[PRELOAD_LEVELS];
        if (++level_play_frame == 1) {
            unsigned ready = 0;
            for (i = 0; i < preload->count; ++i) ready += preload->pages[i].state == TEX_LOADED;
            ps3_log("[tex] %s starts to play: %u of its %u pages used so far, %u ready, %u still queued, %u MB of local memory free\n",
                    level_object, preload->used - level_used_before, preload->count, ready, ps3_texture_io_load_pending(),
                    (unsigned)(ps3_vram_free_bytes() >> 20));
        }
        for (i = 0; i < preload->count; ++i) {
            if (preload->pages[i].state != TEX_DEFERRED || preload->due[i] > level_play_frame) continue;
            if (tex_already_loaded(preload->keys[i])) preload->pages[i].state = TEX_MISSING;
            else tex_preload_queue(PRELOAD_LEVELS, i);
            break;
        }
    }
    tex_prefetch_upload(-1);
}

const ps3_texture* ps3_textures_get(int id) {
    tex_entry* e;
    int preload_id;
    if (id >= CH360_RT_BASE) {
        unsigned n = (unsigned)(id - CH360_RT_BASE);
        return n < TARGETS && tex_targets[n].memory ? &tex_targets[n].target.tex : NULL;
    }
    e = tex_entry_for(id);
    if (e == NULL || e->state == TEX_MISSING) return NULL;
    preload_id = e->state == TEX_EMPTY && e->key ? tex_preload_id(e->key) : 0;
    if (preload_id) {
        unsigned slot = (unsigned)(PRELOAD_FIRST_ID - preload_id);
        tex_preload* preload = &preloads[slot / PRELOAD_PAGES];
        unsigned index = slot % PRELOAD_PAGES;
        tex_entry* page = &preload->pages[index];
        tex_prefetch_upload(preload_id);
        if (preload == &preloads[PRELOAD_LEVELS]) level_loading = 0;
        if (page->state == TEX_LOADED) {
            e->memory = page->memory;
            e->tex = page->tex;
            e->state = TEX_LOADED;
            page->memory = NULL;
            preload->bytes -= preload->sizes[index];
            preload->sizes[index] = 0;
            ++preload->used;
            if (preload == &preloads[PRELOAD_LEVELS])
                ps3_log("[tex] frame %u level %s used: %s\n", tex_frame, preload->due[index] ? "read-ahead" : "preload", page->key);
        } else {
            ps3_texture_io_cancel(preload_id, 0);
            ++preload->misses;
        }
        page->state = TEX_MISSING;
    }
    if (e->state == TEX_EMPTY && e->key) tex_prefetch_upload(id);
    if (e->state == TEX_EMPTY) {
        uint64_t before = sys_time_get_system_time();
        int loaded = e->key && tex_load(id, e);
        uint64_t elapsed = sys_time_get_system_time() - before;
        if (e->key) {
            ps3_costs.page_us += (uint32_t)elapsed;
            ++ps3_costs.pages;
            ps3_costs_name(ps3_costs.page, e->key);
            ps3_log("[tex] frame %u demand_us=%llu: %s\n", tex_frame, (unsigned long long)elapsed, e->key);
        }
        if (!loaded) {
            e->state = TEX_MISSING;
            return NULL;
        }
    }
    e->last_frame = tex_frame;
    return &e->tex;
}

ps3_target* ps3_textures_target(unsigned target, unsigned width, unsigned height) {
    target_entry* t;
    uint32_t pitch = (width * 4 + 63) & ~63u;
    if (target >= TARGETS) {
        ps3_log("[tex] render texture %u is past the %d kept\n", target, TARGETS);
        return NULL;
    }
    t = &tex_targets[target];
    if (t->memory && t->target.tex.width == width && t->target.tex.height == height) return &t->target;
    if (t->memory) {
        ps3_gcm_wait_idle();
        ps3_vram_free(t->memory);
    }
    t->memory = tex_alloc(pitch * height, TARGET_ALIGN);
    if (t->memory == NULL) {
        ps3_log("[tex] no local memory for render texture %u (%ux%u)\n", target, width, height);
        return NULL;
    }
    t->target.tex.offset = ps3_gcm_offset(t->memory);
    t->target.tex.pitch = pitch;
    t->target.tex.remap = REMAP_ARGB;
    t->target.tex.width = (uint16_t)width;
    t->target.tex.height = (uint16_t)height;
    t->target.tex.format = CELL_GCM_TEXTURE_A8R8G8B8 | CELL_GCM_TEXTURE_LN | CELL_GCM_TEXTURE_NR;
    t->target.drawn = 0;
    return &t->target;
}
