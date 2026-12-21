#include <sys/heap_config.h>

/* 20 MB: a map and a level held about 7 MB of it, and 6 MB more are the short clips kept for their next play
 * (ch360_ogg.c). At 16 MB with 8 of those it filled up: no music, and draw lists that couldn't grow. The music is
 * outside it. The rest of the title's memory goes to the game's linear memory. */
PS3TC_HEAP_SIZE(UINT64_C(20) * 1024 * 1024);
