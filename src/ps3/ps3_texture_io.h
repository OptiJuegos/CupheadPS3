#ifndef PS3_TEXTURE_IO_H
#define PS3_TEXTURE_IO_H

#include <stddef.h>

typedef enum ps3_texture_priority {
    PS3_TEXTURE_GUESS,
    PS3_TEXTURE_WANTED,
    PS3_TEXTURE_PRELOAD,
    PS3_TEXTURE_FIRST
} ps3_texture_priority;

typedef struct ps3_texture_read {
    int id;
    unsigned revision;
    ps3_texture_priority priority;
    const unsigned char* data;
    size_t size;
} ps3_texture_read;

/* root: the folder holding GameData, whose CTEX packs are read when there are any, else the loose files. */
int ps3_texture_io_open(const char* root);
void ps3_texture_io_close(void);
void ps3_texture_io_request(int id, unsigned revision, const char* path, ps3_texture_priority priority);
/* Pages still to come among those a load holds for (PS3_TEXTURE_PRELOAD and PS3_TEXTURE_FIRST). */
int ps3_texture_io_load_pending(void);
void ps3_texture_io_cancel(int id, unsigned revision);
/* Take a completed read of id (or any for -1), including failed reads with size zero. Release it before resetting. */
int ps3_texture_io_take(int id, ps3_texture_read* read);
void ps3_texture_io_release(void);
void ps3_texture_io_reset(void);

#endif
