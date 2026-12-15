/* The game's save files (Platform.FileWriter -> ch360_plat_file_write) written whole by a thread of their own, as the
 * Xbox 360 host does (xsdk/main.cpp): a save comes at every death, win and map event, and its open, write and close
 * on the drive were part of the frame the player died in. */
#ifndef PS3_SAVE_H
#define PS3_SAVE_H

#include <stddef.h>

/* Queues a copy of the file (a newer save of a file still waiting takes its place): 1 if taken, 0 if the game is to
 * write it itself (an earlier write here failed). */
int ps3_save_write(const char* path, const void* data, size_t n);
/* Every queued save on the drive (nothing queued: no wait). */
void ps3_save_drain(void);
/* Whether a path is under the port's save folder (.../save/...): its open waits for the queue first. */
int ps3_save_path(const char* path);

#endif
