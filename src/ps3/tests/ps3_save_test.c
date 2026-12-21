/* gcc -pthread -I.. -I<a folder with sys/sys_time.h> ps3_save_test.c ../ps3_save.c -o ps3_save_test
 *
 * What the game saved last is on the drive once the queue is drained, whatever was queued before it. */
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "ps3_log.h"
#include "ps3_save.h"

void ps3_log(const char* format, ...) {
    va_list args;
    va_start(args, format);
    vprintf(format, args);
    va_end(args);
}

static void check_file(const char* path, const char* expected) {
    char text[64] = "";
    FILE* f = fopen(path, "rb");
    assert(f);
    fread(text, 1, sizeof(text) - 1, f);
    fclose(f);
    assert(strcmp(text, expected) == 0);
}

int main(void) {
    char text[64], path[32];
    int i;
    ps3_save_drain();
    for (i = 0; i < 500; ++i) {
        int n = sprintf(text, "save %d", i);
        sprintf(path, "slot%d.sav", i % 12);   /* more files than the queue holds */
        assert(ps3_save_write(path, text, (size_t)n));
        memset(text, 'x', sizeof(text));       /* the copy is the queue's own */
        if (i % 50 == 0) {
            ps3_save_drain();
            sprintf(text, "save %d", i);
            check_file(path, text);
        }
    }
    ps3_save_drain();
    for (i = 488; i < 500; ++i) {
        sprintf(text, "save %d", i);
        sprintf(path, "slot%d.sav", i % 12);
        check_file(path, text);
        remove(path);
    }
    assert(ps3_save_path("/dev_hdd0/game/X/USRDIR/save/a.sav") && !ps3_save_path("/GameData/saved/a"));
    puts("ps3_save_test: ok");
    return 0;
}
