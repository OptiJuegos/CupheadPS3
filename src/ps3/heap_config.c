#include <sys/heap_config.h>

/* 16 MB: music streams from its files (CH360_OGG_STREAM_FILES); without the tracks the host's heap held about
 * 5 MB in the heap census (2026-12-10). The rest of the title's memory goes to the game's linear memory. */
PS3TC_HEAP_SIZE(UINT64_C(16) * 1024 * 1024);
