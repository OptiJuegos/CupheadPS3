/* The loading screen kept moving while the game is held up (an activation's Awakes, a full collection): its frames
 * are kept as the game draws them, and a thread draws them again when no frame comes (the Xbox 360 host's replay). */
#ifndef PS3_LOADING_H
#define PS3_LOADING_H

#include "ch360_host.h"

/* Starts the thread; after ps3_render_open (root: the folder holding GameData). */
void ps3_loading_open(const char* root);
/* Every frame the game hands over, shown or recorded ahead (ps3_gcm_lock held). */
void ps3_loading_frame(const ch360_frame* f);

#endif
