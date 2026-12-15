/* The game's draw lists (ch360_frame) on the RSX. */
#ifndef PS3_RENDER_H
#define PS3_RENDER_H

#include "ch360_host.h"

/* Starts the RSX, the programs and the texture store; root is the folder holding GameData. 0 on success. */
int ps3_render_open(const char* root);
/* Draws the frame and shows it at the next vblank. */
void ps3_render_frame(const ch360_frame* frame);

#endif
