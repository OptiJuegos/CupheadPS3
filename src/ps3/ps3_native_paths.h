#ifndef PS3_NATIVE_PATHS_H
#define PS3_NATIVE_PATHS_H

#include <stddef.h>
#include <string.h>

/* Legacy console args.txt uses WASI's virtual /GameData, /save and /input.
 * Resolve those against the title root, not against the actual LV2 root.
 * Explicit native absolute paths (e.g. /dev_hdd0 and /app_home) stay native.
 * No WASM offsets or filesystem emulation are involved. */
static int ps3_native_virtual_path(const char* path) {
    static const char* const roots[] = { "/GameData", "/save", "/input", "/work", "/learned" };
    size_t i;
    for (i = 0; i < sizeof(roots) / sizeof(roots[0]); ++i) {
        size_t n = strlen(roots[i]);
        if (!strncmp(path, roots[i], n) && (path[n] == '\0' || path[n] == '/' || path[n] == '\\')) return 1;
    }
    return 0;
}

/* Same component rules as srt_resolve: separators, dot components, and no
 * parent traversal above the virtual root. Caller-owned bounded storage. */
static int ps3_native_join_root(const char* root, const char* path, char* out, size_t cap) {
    size_t base, n;
    if (!root || root[0] != '/' || !path || !out) return 0;
    base = strlen(root);
    while (base > 1 && root[base - 1] == '/') --base;
    if (base >= cap) return 0;
    memcpy(out, root, base);
    n = base;
    while (*path) {
        const char* start;
        size_t len, sep;
        while (*path == '/' || *path == '\\') ++path;
        start = path;
        while (*path && *path != '/' && *path != '\\') ++path;
        len = (size_t)(path - start);
        if (!len || (len == 1 && start[0] == '.')) continue;
        if (len == 2 && start[0] == '.' && start[1] == '.') {
            if (n == base) return 0;
            while (n > base && out[n - 1] != '/') --n;
            if (n > base) --n;
            continue;
        }
        sep = n == 1 && out[0] == '/' ? 0 : 1;
        if (sep >= cap - n || len >= cap - n - sep) return 0;
        if (sep) out[n++] = '/';
        memcpy(out + n, start, len);
        n += len;
    }
    out[n] = '\0';
    return 1;
}

/* Only path-valued options of Program.Run, in its actual key/value order. */
static int ps3_native_map_run_paths(int argc, const char** argv, const char* root, char* storage, size_t cap) {
    int i;
    size_t used = 0;
    if (argc < 2 || strcmp(argv[1], "run")) return 1;
    for (i = 2; i + 1 < argc; i += 2) {
        const char* key = argv[i];
        const char* value = argv[i + 1];
        if (strcmp(key, "--data") && strcmp(key, "--save") && strcmp(key, "--input") &&
            strcmp(key, "--bot") && strcmp(key, "--capture-out") && strcmp(key, "--audio-out")) continue;
        if (!*value) return 0;
        if (value[0] == '/' && !ps3_native_virtual_path(value)) continue;
        if (!ps3_native_join_root(root, value, storage + used, cap - used)) return 0;
        argv[i + 1] = storage + used;
        used += strlen(storage + used) + 1;
    }
    return 1;
}

#endif
