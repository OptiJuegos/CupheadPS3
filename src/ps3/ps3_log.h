/* The diagnostic log (--log NAME): lines held in memory and written to a file once a second on a thread of its own,
 * so the game never waits for the drive; and what each frame's stalls were made of. */
#ifndef PS3_LOG_H
#define PS3_LOG_H

#include <stddef.h>
#include <stdint.h>

/* Starts a new file, <root>/<name>-NNN.log at the first number not taken. 0 on success. */
int ps3_log_open(const char* root, const char* name);
void ps3_log_close(void);
/* To the log, or to the TTY when there is none. */
void ps3_log_write(const char* text, size_t len);
void ps3_log(const char* format, ...) __attribute__((format(printf, 1, 2)));

/* The game thread's costs in the frame, reset as the next one begins. Page reads are also counted as file time. */
typedef struct ps3_frame_costs {
    uint32_t draw_us, rsx_us;          /* the whole of ps3_render_frame, and the wait for the RSX in it */
    uint32_t page_us, pages;           /* textures read because an item drew them */
    uint32_t upload_us;                /* pages read ahead copied to local memory */
    uint32_t file_us, file_reads;
    char page[96], file[96];           /* the last one of each (its name's end) */
} ps3_frame_costs;
extern ps3_frame_costs ps3_costs;

/* Keeps the end of a name, the part that tells pages and files apart. */
void ps3_costs_name(char dst[96], const char* name);
/* The game's thread, whose file reads count (called once by it), and whether this is it. */
void ps3_costs_own_thread(void);
int ps3_costs_is_own_thread(void);

#endif
