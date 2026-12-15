/* The PS3 controllers (cellPad) as the player's XInput-shaped pads. */
#ifndef PS3_PAD_H
#define PS3_PAD_H

#include "ch360_host.h"

/* Starts cellPad for up to four controllers; 0 on success, else the cellPad error. */
int ps3_pad_open(void);
/* Fills *out for port index 0..3 in XInput terms; 0 if that controller is not connected. */
int ps3_pad_read(int index, ch360_pad* out);

#endif
