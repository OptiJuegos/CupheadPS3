/* gcc -pthread -I.. -I../../cuphead360/console -I../../spire360/runtime/include ps3_texture_io_test.c ../ps3_texture_io.c
 *     ../../cuphead360/console/ch360_pack.c ../../spire360/runtime/src/srt_plat_win32.c -o ps3_texture_io_test
 *
 *     ps3_texture_io_test FILE            loose files, through a scratch FILE
 *     ps3_texture_io_test ROOT KEY PAGE   KEY out of ROOT/GameData/CTEX0.PAK, against its loose PAGE */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#endif
#include "ps3_texture_io.h"

static int wait_for_read(int id, ps3_texture_read* read) {
    int attempt;
    for (attempt = 0; attempt < 500; ++attempt) {
        if (ps3_texture_io_take(id, read)) return 1;
#ifdef _WIN32
        Sleep(2);
#else
        usleep(2000);
#endif
    }
    return 0;
}

void ch360_plat_log(const char* text, size_t len) { fwrite(text, 1, len, stdout); }

static int check_packed(const char* root, const char* key, const char* page) {
    static unsigned char expected[4 * 1024 * 1024 + 28];
    char path[512];
    ps3_texture_read read;
    FILE* file = fopen(page, "rb");
    size_t size;
    assert(file);
    size = fread(expected, 1, sizeof(expected), file);
    fclose(file);
    snprintf(path, sizeof(path), "%s/GameData/ctex/%s.ctx", root, key);
    assert(ps3_texture_io_open(root));
    ps3_texture_io_request(1, 0, path, PS3_TEXTURE_PRELOAD);
    assert(ps3_texture_io_load_pending() == 1);
    assert(wait_for_read(1, &read));
    assert(read.size == size && memcmp(read.data, expected, size) == 0);
    ps3_texture_io_release();
    assert(ps3_texture_io_load_pending() == 0);
    ps3_texture_io_request(2, 0, "no such page.ctx", PS3_TEXTURE_WANTED);
    assert(wait_for_read(2, &read));
    assert(read.size == 0);
    ps3_texture_io_release();
    ps3_texture_io_close();
    puts("ps3_texture_io_test: pack ok");
    return 0;
}

int main(int argc, char** argv) {
    static const unsigned char payload[] = { 0, 8, 255, 3 };
    ps3_texture_read read;
    FILE* file;
    int i;
    if (argc == 4) return check_packed(argv[1], argv[2], argv[3]);
    assert(argc == 2);
    assert(ps3_texture_io_open("."));
    file = fopen(argv[1], "wb");
    assert(file);
    assert(fwrite(payload, 1, sizeof(payload), file) == sizeof(payload));
    assert(fclose(file) == 0);

    ps3_texture_io_request(4, 1, argv[1], PS3_TEXTURE_WANTED);
    ps3_texture_io_request(4, 1, argv[1], PS3_TEXTURE_FIRST);
    assert(wait_for_read(4, &read));
    assert(read.id == 4 && read.revision == 1 && read.size == sizeof(payload));
    assert(read.priority == PS3_TEXTURE_FIRST);
    assert(memcmp(payload, read.data, read.size) == 0);
    for (i = 10; i < 42; ++i) ps3_texture_io_request(i, 1, argv[1], PS3_TEXTURE_WANTED);
    ps3_texture_io_request(5, 1, argv[1], PS3_TEXTURE_FIRST);
    ps3_texture_io_request(11, 1, argv[1], PS3_TEXTURE_FIRST);
    ps3_texture_io_request(11, 1, argv[1], PS3_TEXTURE_GUESS);
    for (i = 100; i < 196; ++i) ps3_texture_io_request(i, 1, argv[1], PS3_TEXTURE_FIRST);
    assert(ps3_texture_io_load_pending() == 99);
    ps3_texture_io_release();
    assert(wait_for_read(-1, &read));
    assert(read.id == 11 && read.priority == PS3_TEXTURE_FIRST);
    ps3_texture_io_cancel(5, 1);
    assert(ps3_texture_io_load_pending() == 97);
    ps3_texture_io_release();
    assert(ps3_texture_io_load_pending() == 96);

    ps3_texture_io_request(5, 2, argv[1], PS3_TEXTURE_FIRST);
    ps3_texture_io_reset();
    assert(ps3_texture_io_load_pending() == 0);

    ps3_texture_io_request(4, 2, argv[1], PS3_TEXTURE_WANTED);
    assert(wait_for_read(-1, &read));
    assert(read.id == 4 && read.revision == 2 && read.size == sizeof(payload));
    ps3_texture_io_release();

    ps3_texture_io_request(-2, 0, argv[1], PS3_TEXTURE_PRELOAD);
    assert(wait_for_read(-2, &read));
    assert(read.id == -2 && read.priority == PS3_TEXTURE_PRELOAD);
    ps3_texture_io_request(-26, 0, argv[1], PS3_TEXTURE_PRELOAD);
    ps3_texture_io_request(7, 1, argv[1], PS3_TEXTURE_FIRST);
    ps3_texture_io_reset();
    assert(ps3_texture_io_load_pending() == 2);
    assert(!ps3_texture_io_take(-26, &read));
    assert(ps3_texture_io_take(-2, &read));
    ps3_texture_io_release();
    assert(wait_for_read(-26, &read));
    assert(read.id == -26 && read.priority == PS3_TEXTURE_PRELOAD);
    ps3_texture_io_release();
    assert(remove(argv[1]) == 0);

    ps3_texture_io_request(6, 1, argv[1], PS3_TEXTURE_FIRST);
    assert(wait_for_read(6, &read));
    assert(read.size == 0);
    ps3_texture_io_release();
    ps3_texture_io_close();
    puts("ps3_texture_io_test: ok");
    return 0;
}
