/* Textures in RSX local memory. A converted texture is read straight from its
 * .ctx file into local memory the first time a frame draws it. When memory runs
 * out, textures no frame has drawn for the longest go first; a texture this frame
 * has drawn is never let go, since its draws may still be queued. Memory the RSX
 * may still be reading (a texture replaced, a render texture resized) is given
 * back only once the RSX is idle. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <cell/gcm.h>
#include "ch360_host.h"
#include "ps3_gcm.h"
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
/* Files are read through main memory: the file system does not write into RSX local memory. */
#define READ_CHUNK (256 * 1024)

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

enum { TEX_EMPTY, TEX_LOADED, TEX_MISSING };

typedef struct tex_entry {
    char* key;          /* NULL for run-time pixels */
    void* memory;       /* its local memory, NULL when not loaded */
    ps3_texture tex;
    unsigned last_frame;
    int state;
} tex_entry;

typedef struct target_entry {
    void* memory;
    ps3_target target;
} target_entry;

static char tex_root[256];
static tex_entry* tex_table;
static int tex_capacity;
static target_entry tex_targets[TARGETS];
static unsigned tex_frame = 1;
static ps3_texture tex_white;

static tex_entry* tex_entry_for(int id) {
    if (id < 0) return NULL;
    if (id >= tex_capacity) {
        int capacity = tex_capacity ? tex_capacity : 4096;
        tex_entry* grown;
        while (capacity <= id) capacity *= 2;
        grown = (tex_entry*)realloc(tex_table, (size_t)capacity * sizeof(tex_entry));
        if (grown == NULL) {
            printf("[tex] no memory for texture id %d\n", id);
            return NULL;
        }
        memset(grown + tex_capacity, 0, (size_t)(capacity - tex_capacity) * sizeof(tex_entry));
        tex_table = grown;
        tex_capacity = capacity;
    }
    return &tex_table[id];
}

/* Gives back an entry's memory, after the RSX is done with every queued draw. */
static void tex_release(tex_entry* e) {
    if (e->memory) {
        ps3_gcm_wait_idle();
        ps3_vram_free(e->memory);
    }
    e->memory = NULL;
    e->state = TEX_EMPTY;
}

/* Lets go of the texture drawn longest ago, if any wasn't drawn this frame; 0 when none can go. */
static int tex_evict_one(void) {
    int i, oldest = -1;
    for (i = 0; i < tex_capacity; ++i) {
        tex_entry* e = &tex_table[i];
        if (e->memory && e->key && e->last_frame < tex_frame && (oldest < 0 || e->last_frame < tex_table[oldest].last_frame))
            oldest = i;
    }
    if (oldest < 0) return 0;
    ps3_vram_free(tex_table[oldest].memory);
    tex_table[oldest].memory = NULL;
    tex_table[oldest].state = TEX_EMPTY;
    return 1;
}

/* Local memory for a texture, making room from textures not drawn lately. */
static void* tex_alloc(uint32_t size, uint32_t align) {
    void* p;
    while ((p = ps3_vram_alloc(size, align)) == NULL)
        if (!tex_evict_one()) return NULL;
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
}

const ps3_texture* ps3_textures_white(void) { return &tex_white; }

void ps3_textures_frame(void) { ++tex_frame; }

void ps3_textures_file(int id, const char* key) {
    tex_entry* e = tex_entry_for(id);
    if (e == NULL) return;
    tex_release(e);
    free(e->key);
    e->key = (char*)malloc(strlen(key) + 1);
    if (e->key) strcpy(e->key, key);
}

void ps3_textures_pixels(int id, int width, int height, const unsigned char* bgra) {
    tex_entry* e = tex_entry_for(id);
    uint32_t size = (uint32_t)width * (uint32_t)height * 4;
    if (e == NULL || width <= 0 || height <= 0) return;
    tex_release(e);
    free(e->key);
    e->key = NULL;
    e->memory = tex_alloc(size, TEX_ALIGN);
    if (e->memory == NULL) {
        printf("[tex] no local memory for run-time texture %d (%dx%d)\n", id, width, height);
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

/* n bytes of f into local memory at dst, a chunk at a time through main memory. 0 if the file is short. */
static int tex_read_local(FILE* f, unsigned char* dst, unsigned n) {
    static unsigned char chunk[READ_CHUNK];
    while (n > 0) {
        unsigned part = n < READ_CHUNK ? n : READ_CHUNK;
        if (fread(chunk, 1, part, f) != part) return 0;
        memcpy(dst, chunk, part);
        dst += part;
        n -= part;
    }
    return 1;
}

/* Reads the entry's .ctx file into local memory. */
static int tex_load(int id, tex_entry* e) {
    char path[512];
    unsigned char head[CTX_HEADER];
    unsigned kind, width, height, bytes;
    FILE* f;
    snprintf(path, sizeof(path), "%s/GameData/ctex/%s.ctx", tex_root, e->key);
    f = fopen(path, "rb");
    if (f == NULL) {
        printf("[tex] %d: %s not found\n", id, path);
        return 0;
    }
    if (fread(head, 1, CTX_HEADER, f) != CTX_HEADER || memcmp(head, "CTX1", 4) != 0) {
        printf("[tex] %d: %s is not a CTX1 file\n", id, path);
        fclose(f);
        return 0;
    }
    kind = ch360_u32(head + 4);
    width = ch360_u32(head + 8);
    height = ch360_u32(head + 12);
    bytes = ch360_u32(head + 24);
    e->memory = tex_alloc(bytes, TEX_ALIGN);
    if (e->memory == NULL) {
        printf("[tex] %d: no local memory for %ux%u (%u KB)\n", id, width, height, bytes >> 10);
        fclose(f);
        return 0;
    }
    if (!tex_read_local(f, (unsigned char*)e->memory, bytes)) {
        printf("[tex] %d: %s is short\n", id, path);
        fclose(f);
        ps3_vram_free(e->memory);
        e->memory = NULL;
        return 0;
    }
    fclose(f);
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
    return 1;
}

const ps3_texture* ps3_textures_get(int id) {
    tex_entry* e;
    if (id >= CH360_RT_BASE) {
        unsigned n = (unsigned)(id - CH360_RT_BASE);
        return n < TARGETS && tex_targets[n].memory ? &tex_targets[n].target.tex : NULL;
    }
    e = tex_entry_for(id);
    if (e == NULL || e->state == TEX_MISSING) return NULL;
    if (e->state == TEX_EMPTY) {
        if (e->key == NULL || !tex_load(id, e)) {
            e->state = TEX_MISSING;
            return NULL;
        }
        e->state = TEX_LOADED;
    }
    e->last_frame = tex_frame;
    return &e->tex;
}

ps3_target* ps3_textures_target(unsigned target, unsigned width, unsigned height) {
    target_entry* t;
    uint32_t pitch = (width * 4 + 63) & ~63u;
    if (target >= TARGETS) {
        printf("[tex] render texture %u is past the %d kept\n", target, TARGETS);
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
        printf("[tex] no local memory for render texture %u (%ux%u)\n", target, width, height);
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
