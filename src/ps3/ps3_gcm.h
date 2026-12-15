/* The RSX: its command context, the 1280x720 display buffers, the shared depth and stencil buffer, and the
 * frame's end (flip at the vblank). */
#ifndef PS3_GCM_H
#define PS3_GCM_H

#include <stdint.h>
#include <cell/gcm.h>

#define PS3_GCM_WIDTH 1280
#define PS3_GCM_HEIGHT 720

/* Starts the RSX and the 720p output; the local memory left over goes to ps3_vram. 0 on success. */
int ps3_gcm_open(void);
CellGcmContextData* ps3_gcm_context(void);
/* The display buffer the frame being built draws into (an RSX local offset), and its pitch. */
uint32_t ps3_gcm_back_offset(void);
uint32_t ps3_gcm_back_pitch(void);
/* The depth and stencil buffer (Z24S8, PS3_GCM_WIDTH x PS3_GCM_HEIGHT): offset and pitch. */
uint32_t ps3_gcm_depth_offset(void);
uint32_t ps3_gcm_depth_pitch(void);
/* Waits until the RSX has finished every frame submitted: memory it reads may be written again after this. */
void ps3_gcm_wait_idle(void);
/* Writes the frame built since the last present (once the RSX has drawn it) to path as a binary PPM. */
int ps3_gcm_save_back(const char* path);
/* Submits the frame built since the last call and flips to it at the next vblank. */
void ps3_gcm_present(void);
/* An RSX local offset for a pointer into local memory. */
uint32_t ps3_gcm_offset(const void* p);

#endif
