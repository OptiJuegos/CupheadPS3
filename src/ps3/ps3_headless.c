/* The translated player (work/managed/c) as a headless PC program: the
 * console build's code path without the console. It checks what the XEX
 * would get each frame (the draw list's structure, textures, audio) and
 * logs the player's output.
 *
 *   host_native [--root DIR] [--frames N] [--memory MB] [--audio-out F.wav] [-- player args...]
 *
 * --root (default ".") is mounted as the player's "/"; the player's own
 * arguments follow "--" (default: run --console 1 --data /work/GameData
 * --save /work/managed/save_native). Build: tools/build_console.py --native. */
#include <malloc.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "ch360_host.h"
#include <sys/memory.h>
#include <sys/stat.h>
#include <sys/sys_time.h>
#include <sysutil/sysutil.h>
#include "ps3_audio.h"
#include "ps3_heap_census.h"
#include "ps3_log.h"
#include "ps3_memory.h"
#include "ps3_pad.h"
#include "ps3_render.h"
#include "ps3_textures.h"
#include "ps3_vram.h"

static long frames_left = 1200, frame_no;
static unsigned long draw_items, draw_vertices, views_seen, bad_lists, textures_files, textures_pixels;
static unsigned long audio_frames;
static FILE* wav;
static clock_t started;
static unsigned long loading_frames;   /* frames marked the loading screen (the console's host draws these again during a hold-up) */
static unsigned long ahead_frames;     /* the hourglass's frames recorded ahead (not drawn) */
static int frame_in_play;
static double log_started;   /* seconds on the system's clock */

/* The XMB's "Quit Game": the frame loop ends and main returns, which the system waits for. */
static void on_system_event(u64 status, u64 param, void* user) {
    (void)param;
    (void)user;
    if (status == SYSUTIL_EXIT_GAME) frames_left = 0;
}

/* CH360_TRACE_TEX=<ctex dir>: the textures each frame draws and what they
 * cost the console (their .ctx sizes, runtime ones at 4 bytes a pixel), with
 * how much of that only items wholly off their view draw. A line when a
 * texture is first drawn, and one when the frame's set changes by a MB. */
#define TRACE_IDS 65536
static const char* trace_dir;
static char* tex_key[TRACE_IDS];
static long tex_bytes[TRACE_IDS];          /* -1 not known yet */
static unsigned char tex_seen[TRACE_IDS];  /* drawn before */
static long tex_on_frame[TRACE_IDS], tex_any_frame[TRACE_IDS];
static long trace_last_total = -1;

/* CH360_TRACE_DRAWN=<file>: for tools/texture_cache_sim.py, a line a drawn frame ("F frame loading id id ...":
 * the textures its items sample, once each), each read-ahead ask ("A frame id wanted"), each texture named or
 * given pixels ("K id key", "P id") and the scene read-ahead's marks ("S frame begin"). */
static FILE* drawn_trace;
static unsigned long gc_decommits, gc_commits;   /* the collector's pages given back and taken again (calls) */
static long drawn_mark[TRACE_IDS];
/* The most screen pixels a unit of each texture's u and of its v was drawn across ("D id du dv" lines at the end: over
 * the page's width and height, the screen pixels a texel covered at most; tools/texture_density.py). */
static float drawn_du[TRACE_IDS], drawn_dv[TRACE_IDS];

static void drawn_density(const ch360_frame* f, const ch360_item* it) {
    const ch360_vertex* v = f->vertices + it->first;
    unsigned t, n = it->count / 3;
    if (n > 20) n = 3;   /* a mesh: one transform for all of it */
    for (t = 0; t < n; t++, v += 3) {
        double e1x = v[1].x - v[0].x, e1y = v[1].y - v[0].y, e2x = v[2].x - v[0].x, e2y = v[2].y - v[0].y;
        double d1u = v[1].u - v[0].u, d1v = v[1].v - v[0].v, d2u = v[2].u - v[0].u, d2v = v[2].v - v[0].v;
        double det = d1u * d2v - d1v * d2u, jxu, jyu, jxv, jyv, su, sv;
        if (det > -1e-12 && det < 1e-12) continue;
        jxu = (e1x * d2v - e2x * d1v) / det;
        jyu = (e1y * d2v - e2y * d1v) / det;
        jxv = (e2x * d1u - e1x * d2u) / det;
        jyv = (e2y * d1u - e1y * d2u) / det;
        su = sqrt(jxu * jxu + jyu * jyu);
        sv = sqrt(jxv * jxv + jyv * jyv);
        if (su > drawn_du[it->texture]) drawn_du[it->texture] = (float)su;
        if (sv > drawn_dv[it->texture]) drawn_dv[it->texture] = (float)sv;
    }
}

/* CH360_FRAME_MS=n: each frame takes at least n ms, as on the console (its
 * frame step and audio step follow the clock, so the game runs differently). */
static long frame_ms;
static clock_t frame_start;

static long tex_cost(int id) {
    if (tex_bytes[id] < 0 && tex_key[id] && trace_dir) {
        char path[1024];
        FILE* f;
        snprintf(path, sizeof(path), "%s/%s.ctx", trace_dir, tex_key[id]);
        f = fopen(path, "rb");
        tex_bytes[id] = 0;
        if (f) {
            fseek(f, 0, SEEK_END);
            tex_bytes[id] = ftell(f);
            fclose(f);
        }
    }
    return tex_bytes[id] < 0 ? 0 : tex_bytes[id];
}

static void trace_item(const ch360_item* it, const ch360_view* v) {
    int id = it->texture, on;
    if (id < 0 || id >= TRACE_IDS) return;
    on = !(it->x1 < v->x || it->x0 > v->x + v->w || it->y1 < v->y || it->y0 > v->y + v->h);
    if (on) tex_on_frame[id] = frame_no;
    tex_any_frame[id] = frame_no;
    if (!tex_seen[id]) {
        tex_seen[id] = 1;
        printf("TEX first drawn frame %ld: %s, %ld KB%s\n", frame_no, tex_key[id] ? tex_key[id] : "(runtime)", tex_cost(id) >> 10,
               on ? "" : " (off its view)");
    }
}

static void trace_frame(void) {
    long total = 0, off = 0;
    int id, n = 0, n_off = 0;
    for (id = 0; id < TRACE_IDS; id++) {
        if (tex_any_frame[id] != frame_no || !tex_seen[id]) continue;
        n++;
        total += tex_cost(id);
        if (tex_on_frame[id] != frame_no) {
            n_off++;
            off += tex_cost(id);
        }
    }
    if (trace_last_total < 0 || total > trace_last_total + (1 << 20) || total + (1 << 20) < trace_last_total) {
        printf("TEXSET frame %ld: %d textures, %ld MB; drawn only off view: %d, %ld MB\n", frame_no, n, total >> 20, n_off, off >> 20);
        trace_last_total = total;
    }
}

/* A check of the console's audio carry-on (ch360_mix_extend: its audio thread mixing the last mix's voices on
 * while the game is late): CH360_TEST_CARRY="N,F": every Nth frame, F frames carried on before it, as if
 * that frame had come F frames late. The WAV should run on without a seam (CARRY lines: where). */
static void test_carry(void) {
    static int every = -1, frames = 0;
    if (every < 0) {
        const char* e = getenv("CH360_TEST_CARRY");
        every = 0;
        if (e != NULL && sscanf(e, "%d,%d", &every, &frames) != 2) every = 0;
    }
    if (every > 0 && frame_no > 0 && frame_no % every == 0) {
        unsigned long at = audio_frames;
        int done = 0, n;
        while (done < frames && (n = ch360_mix_extend(frames - done < 256 ? frames - done : 256)) > 0) done += n;
        printf("CARRY frame %ld: %d frames carried on at output frame %lu\n", frame_no, done, at);
    }
}

/* The console's memory each frame (a scene's load peaks between the 300-frame reports): the least user memory left
 * free, the most linear memory held, and every 300 frames those with the process heap's use and the guest's stack. */
static void memory_watch(void) {
    static unsigned least_free_kb = 0xFFFFFFFFu, most_held_kb;
    sys_memory_info_t mem;
    unsigned held = ch360_memory_kb() - ch360_gc_memory(NULL, NULL);
    if (held > most_held_kb) most_held_kb = held;
    if (sys_memory_get_user_memory_size(&mem) == 0 && (unsigned)(mem.available_user_memory >> 10) < least_free_kb)
        least_free_kb = (unsigned)(mem.available_user_memory >> 10);
    if (frame_no > 0 && frame_no % 300 == 0) {
        struct mallinfo heap = mallinfo();
        size_t stack_bytes, stack_peak = ps3_memory_stack_peak(&stack_bytes);
        ps3_log("[host] frame %ld: user memory least free %u KB, linear memory most held %u MB; process heap %u KB in use "
               "of %u KB taken; guest stack peak %u of %u KB\n", frame_no, least_free_kb, most_held_kb >> 10,
               (unsigned)heap.uordblks >> 10, (unsigned)heap.arena >> 10, (unsigned)(stack_peak >> 10),
               (unsigned)(stack_bytes >> 10));
        ps3_heap_census_print(frame_no);
    }
}

/* A play frame the player can feel, and what it was made of: "game" is the rest, the game's own code (the player's
 * HITCH line splits it). */
#define STUTTER_US 40000
static void log_stutter(uint64_t elapsed_us) {
    const ps3_frame_costs* c = &ps3_costs;
    ps3_log("[stutter] frame %ld at %.1f s: %.1f ms = game %.1f + drawing %.1f (RSX wait %.1f, %u pages read %.1f, uploads %.1f); "
            "drive %.1f ms in %u calls; local memory free %u MB%s%s%s%s\n",
            frame_no, sys_time_get_system_time() / 1e6 - log_started, elapsed_us / 1e3, (elapsed_us - c->draw_us) / 1e3,
            c->draw_us / 1e3, c->rsx_us / 1e3, c->pages, c->page_us / 1e3, c->upload_us / 1e3, c->file_us / 1e3, c->file_reads,
            (unsigned)(ps3_vram_free_bytes() >> 20), c->pages ? "; page " : "", c->page, c->file[0] ? "; file " : "", c->file);
}

int ch360_plat_frame_begin(void) {
    static uint64_t last_frame_us;
    static unsigned play_frames, over_33ms, over_50ms;
    uint64_t now = sys_time_get_system_time();
    if (last_frame_us && frame_in_play) {
        uint64_t elapsed = now - last_frame_us;
        ++play_frames;
        over_33ms += elapsed > 33333;
        over_50ms += elapsed > 50000;
        if (elapsed >= STUTTER_US) log_stutter(elapsed);
    }
    if (last_frame_us == 0) ps3_costs_own_thread();
    memset(&ps3_costs, 0, sizeof(ps3_costs));
    last_frame_us = now;
    frame_in_play = 0;
    test_carry();
    if (frame_ms > 0) {
        while ((clock() - frame_start) * 1000 / CLOCKS_PER_SEC < frame_ms) {
        }
        frame_start = clock();
    }
    memory_watch();
    if (frame_no > 0 && frame_no % 300 == 0) {
        unsigned reserved, fails, out = ch360_gc_memory(&reserved, &fails);
        static unsigned least = 0xFFFFFFFFu;
        unsigned held = ch360_memory_kb() - out;
        if (held < least) least = held;
        {
            unsigned fc, fi, ff, fd = ch360_fold_counts(&fc, &fi, &ff);
            ps3_log("[host] frame %ld: effects over nothing: %u views left out, %u passes made clears, %u sprites left out, in %u frames\n",
                   frame_no, fd, fc, fi, ff);
        }
        ps3_log("[host] frame %ld: collector's blocks %u MB, %u MB of linear memory given back: %u of %u MB held (least %u); "
               "%lu decommits, %lu commits, %u failed\n", frame_no, reserved >> 10, out >> 10, held >> 10, ch360_memory_kb() >> 10,
               least >> 10, gc_decommits, gc_commits, fails);
    }
    if (frame_no > 0 && frame_no % 600 == 0) {
        double secs = (double)(clock() - started) / CLOCKS_PER_SEC;
        unsigned am[7];
        ch360_audio_memory(am);
        ps3_log("[host] frame %ld: %.1f fps; last frame %lu views, %lu items, %lu vertices; textures %lu files, %lu runtime; "
               "audio %.1f s; memory %u MB; bad lists %lu; items off the sprite pages %u; loading-screen frames %lu (%lu recorded ahead); "
               "audio memory: %u clips decoded %u KB (peak %u), compressed %u KB open + %u KB kept, stream buffers %u KB, %u decoders\n",
               frame_no, frame_no / (secs > 0 ? secs : 1), views_seen, draw_items, draw_vertices, textures_files,
               textures_pixels, audio_frames / 48000.0, ch360_memory_kb() / 1024, bad_lists, ch360_remap_misses(), loading_frames, ahead_frames,
               am[0], am[1], am[2], am[3], am[4], am[5], am[6]);
        ps3_log("[host] frame %ld: play frames=%u over_33ms=%u over_50ms=%u\n", frame_no, play_frames, over_33ms, over_50ms);
        play_frames = over_33ms = over_50ms = 0;
        fflush(stdout);
    }
    frame_no++;
    sysUtilCheckCallback();
    return frames_left-- > 0;
}

void ch360_plat_host_stats(unsigned* out, int n) {
    /* no GPU here: the frame count only */
    static long frames_seen = 0;
    static unsigned underruns_seen = 0;
    int i;
    for (i = 0; i < n; i++) out[i] = 0;
    if (n > 0) out[0] = (unsigned)(frame_no - frames_seen);
    if (n > 16) out[16] = ps3_audio_underruns() - underruns_seen;
    frames_seen = frame_no;
    underruns_seen = ps3_audio_underruns();
}

/* L3, which the game leaves unused, marks the log where the player felt a stutter. */
#define PAD_MARK 0x0040
int ch360_plat_pad(int index, ch360_pad* out) {
    static int marking;
    int connected = ps3_pad_read(index, out);
    if (index == 0) {
        int pressed = connected && (out->buttons & PAD_MARK) != 0;
        if (pressed && !marking) ps3_log("[mark] frame %ld: the player marked a stutter just before\n", frame_no);
        marking = pressed;
    }
    return connected;
}

/* CH360_DUMP_DRAW=<file>:<n>: every n-th frame's draw list, as u32 frame, u32 length and the bytes:
 * u32 views, items, vertices, then the ch360_view, ch360_item and ch360_vertex records as they are
 * (tools comparing two ways of writing it, such as ConsoleHost's CH360_DRAW=managed). */
static FILE* dump_file;
static FILE* dump_keys;   /* <file>.keys: "id key" for each texture as the platform got it */
static long dump_every;

void ch360_plat_draw(const ch360_frame* f) {
    unsigned v, i;
    if (f->loading & 0x40000000u) {   /* the console keeps these, it doesn't draw them */
        ++ahead_frames;
        return;
    }
    if (f->loading) ++loading_frames;
    frame_in_play = !f->loading;
    {   /* CH360_TRACE_LOADING=1: each change of the loading screen's kind (none, hourglass, black, fading, iris) */
        static int trace_loading = -1;
        static unsigned last_kind = 99;
        unsigned kind = f->loading ? (f->loading >> 28) & 3 : 4;
        if (trace_loading < 0) trace_loading = getenv("CH360_TRACE_LOADING") != NULL;
        if (trace_loading && kind != last_kind) {
            static const char* names[5] = { "the hourglass", "black", "the hourglass fading", "the iris all but closed", "none" };
            printf("[host] loading screen at frame %ld: %s (%u items)\n", frame_no, names[kind], f->item_count);
            last_kind = kind;
        }
    }
    if (drawn_trace) {
        fprintf(drawn_trace, "F %ld %d", frame_no, f->loading ? 1 : 0);
        for (i = 0; i < f->item_count; i++) {
            int id = f->items[i].texture;
            if (id >= 0 && id < TRACE_IDS && !f->loading) drawn_density(f, &f->items[i]);
            if (id < 0 || id >= TRACE_IDS || drawn_mark[id] == frame_no + 1) continue;
            drawn_mark[id] = frame_no + 1;
            fprintf(drawn_trace, " %d", id);
        }
        fputc('\n', drawn_trace);
    }
    views_seen = f->view_count;
    draw_items = draw_vertices = 0;
    if (dump_file && dump_every > 0 && frame_no % dump_every == 0) {
        unsigned head[5];
        head[0] = (unsigned)frame_no;
        head[1] = 12 + f->view_count * (unsigned)sizeof(ch360_view) + f->item_count * (unsigned)sizeof(ch360_item) +
                  f->vertex_count * (unsigned)sizeof(ch360_vertex);
        head[2] = f->view_count;
        head[3] = f->item_count;
        head[4] = f->vertex_count;
        fwrite(head, 4, 5, dump_file);
        fwrite(f->views, sizeof(ch360_view), f->view_count, dump_file);
        fwrite(f->items, sizeof(ch360_item), f->item_count, dump_file);
        fwrite(f->vertices, sizeof(ch360_vertex), f->vertex_count, dump_file);
    }
    for (v = 0; v < f->view_count; v++) {
        const ch360_view* view = &f->views[v];
        if (view->first_item + view->items > f->item_count) { bad_lists++; return; }
        for (i = view->first_item; i < view->first_item + view->items; i++) {
            const ch360_item* it = &f->items[i];
            if (it->count % 3 != 0 || it->first + it->count > f->vertex_count) { bad_lists++; return; }
            if (trace_dir) trace_item(it, view);
            draw_items++;
            draw_vertices += it->count;
        }
    }
    if (trace_dir) trace_frame();
    ps3_render_frame(f);
}

/* CH360_TRACE_PREFETCH=1: each read-ahead asked for, with the frame. */
static int trace_prefetch = -1;
void ch360_plat_texture_prefetch(int id, int wanted) {
    ps3_textures_prefetch(id, wanted ? PS3_TEXTURE_WANTED : PS3_TEXTURE_GUESS);
    if (trace_prefetch < 0) trace_prefetch = getenv("CH360_TRACE_PREFETCH") != NULL;
    if (trace_prefetch && id >= 0 && id < TRACE_IDS)
        printf("PREFETCH frame %ld%s: %s\n", frame_no, wanted ? " wanted" : "", tex_key[id] ? tex_key[id] : "(runtime)");
    if (drawn_trace) fprintf(drawn_trace, "A %ld %d %d\n", frame_no, id, wanted);
}

/* A level's page kept as stored bytes on the console (its fill under the hourglass): traced ("G frame id"). */
/* The collector's pages: decommitted and committed in the linear memory's reservation (VirtualAlloc'd by
 * srt_plat_win32.c), so a touch of a page given back faults here as it would freeze the console. */
#ifdef _WIN32
__declspec(dllimport) void* __stdcall VirtualAlloc(void* p, size_t n, unsigned long type, unsigned long protect);
__declspec(dllimport) int __stdcall VirtualFree(void* p, size_t n, unsigned long type);
int ch360_plat_memory_decommit(void* p, size_t n) {
    ++gc_decommits;
    return VirtualFree(p, n, 0x4000 /* MEM_DECOMMIT */) ? 0 : -1;
}
int ch360_plat_memory_commit(void* p, size_t n) {
    ++gc_commits;
    return VirtualAlloc(p, n, 0x1000 /* MEM_COMMIT */, 0x04 /* PAGE_READWRITE */) != NULL ? 0 : -1;
}
#else
/* The PS3: the collector's 64 KB pages unmapped from the linear memory's mmapper area and mapped again. */
int ch360_plat_memory_decommit(void* p, size_t n) {
    ++gc_decommits;
    return ps3_memory_unmap(p, n) == 0 ? 0 : -1;
}
int ch360_plat_memory_commit(void* p, size_t n) {
    ++gc_commits;
    return ps3_memory_map(p, n) == 0 ? 0 : -1;
}
#endif

int ch360_plat_file_write(const char* path, const void* data, size_t n) {
    FILE* f = getenv("CH360_FILE_WRITE_FAILS") ? NULL : fopen(path, "wb");   /* the env: the fallback, tested */
    int ok;
    if (f == NULL) {
        printf("[host] file write: cannot open %s (left to the game)\n", path);
        return 0;
    }
    ok = n == 0 || fwrite(data, 1, n, f) == n;
    fclose(f);
    printf("[host] file write: %s, %u bytes%s\n", path, (unsigned)n, ok ? "" : " (short: left to the game)");
    return ok;
}

int ch360_plat_texture_tight(void) {
    static int tight = -1;   /* asked every frame: getenv once */
    if (tight < 0) tight = getenv("CH360_TEXTURE_TIGHT") != NULL;
    return tight;
}

void ch360_plat_texture_guess(int id) {
    if (drawn_trace) fprintf(drawn_trace, "G %ld %d\n", frame_no, id);
}

/* The warm start's pages (the scene's learned list, read under the loading screen on the console): traced ("W frame id")
 * and counted. */
static unsigned warm_asked;
void ch360_plat_texture_warm(int id) {
    if (id < 0) {
        if (warm_asked) printf("[host] warm start's pages asked for: %u\n", warm_asked);
        warm_asked = 0;
        return;
    }
    ++warm_asked;
    if (drawn_trace) fprintf(drawn_trace, "W %ld %d\n", frame_no, id);
}

/* The scene's read-ahead age (readahead.txt "age" lines): printed when a scene sets one (the console's renderer uses it). */
void ch360_plat_texture_age(int frames) {
    if (frames > 0) printf("[host] read-ahead age in play: %d frames\n", frames);
}

/* A scene's first seconds' pages, from its learned list. */
#define LOAD_TEXTURE_HOLD_US 4000000
static unsigned first_asked;
static uint64_t first_hold_deadline;
void ch360_plat_texture_first(int id) {
    if (id < 0) {
        ps3_textures_reset_prefetch();
        first_hold_deadline = 0;
        if (first_asked) ps3_log("[host] first seconds' pages asked for: %u\n", first_asked);
        first_asked = 0;
        return;
    }
    ps3_textures_prefetch(id, PS3_TEXTURE_FIRST);
    ++first_asked;
    if (trace_prefetch < 0) trace_prefetch = getenv("CH360_TRACE_PREFETCH") != NULL;
    if (trace_prefetch && id < TRACE_IDS) printf("PREFETCH frame %ld first: %s\n", frame_no, tex_key[id] ? tex_key[id] : "(runtime)");
    if (drawn_trace) fprintf(drawn_trace, "A %ld %d 3\n", frame_no, id);
}

/* The locked 30's frame in between: not drawn here; CH360_TWEEN=1 says yes when asked, 2 for every frame (the bot's
 * scripted runs never ask), and CH360_TRACE_TWEEN=1 tells, every 300 frames, how many items moved and the largest
 * move (a PC check of the matching). */
int ch360_plat_tween(int on) {
    static int allowed = -1;
    if (allowed < 0) allowed = getenv("CH360_TWEEN") != NULL ? atoi(getenv("CH360_TWEEN")) : 0;
    return allowed == 2 || (on && allowed == 1);
}
void ch360_plat_draw_tween(const ch360_frame* f, const float* shifts) {
    static int trace = -1;
    static unsigned frames, items, moved;
    static float most;
    unsigned i;
    if (trace < 0) trace = getenv("CH360_TRACE_TWEEN") != NULL;
    if (!trace) return;
    frames++;
    for (i = 0; i < f->item_count; i++) {
        float dx = shifts[2 * i], dy = shifts[2 * i + 1], d = dx * dx + dy * dy;
        items++;
        if (d > 0.0f) moved++;
        if (d > most) most = d;
    }
    if (frames % 300 == 0) {
        printf("TWEEN frame %ld: %u frames, %u items, %u moved, the largest half-move %.1f px\n", frame_no, frames, items, moved,
               (double)sqrtf(most));
        items = moved = 0;
        most = 0.0f;
    }
}

/* The boot and level holds wait for the load's pages while the game draws the loading screen. */
int ch360_plat_textures_pending(void) {
    int pending = ps3_texture_io_load_pending();
    uint64_t now;
    if (!pending) return 0;
    now = sys_time_get_system_time();
    if (!first_hold_deadline) first_hold_deadline = now + LOAD_TEXTURE_HOLD_US;
    return now < first_hold_deadline ? pending : 0;
}
void ch360_plat_textures_scene(int begin) {
    if (trace_prefetch < 0) trace_prefetch = getenv("CH360_TRACE_PREFETCH") != NULL;
    if (trace_prefetch) printf("PREFETCH frame %ld: scene read-ahead %s\n", frame_no, begin ? "begins" : "ends");
    if (drawn_trace) fprintf(drawn_trace, "S %ld %d\n", frame_no, begin);
}
int ch360_plat_textures_waited(void) { return ch360_plat_textures_pending(); }
/* -1 without an audio port (the WAV takes what is mixed): the player then mixes each frame's time. */
int ch360_plat_audio_queued(void) { return ps3_audio_queued(); }

void ch360_plat_texture_file(int id, const char* key) {
    ps3_textures_file(id, key);
    textures_files++;
    if (drawn_trace) fprintf(drawn_trace, "K %d %s\n", id, key);
    if (dump_keys) {
        fprintf(dump_keys, "%d %s\n", id, key);
        fflush(dump_keys);
    }
    if (id >= 0 && id < TRACE_IDS) {
        free(tex_key[id]);
        tex_key[id] = (char*)malloc(strlen(key) + 1);
        if (tex_key[id]) strcpy(tex_key[id], key);
        tex_bytes[id] = -1;
        tex_seen[id] = 0;
    }
}

void ch360_plat_texture_pixels(int id, int width, int height, const unsigned char* bgra) {
    ps3_textures_pixels(id, width, height, bgra);
    (void)bgra;
    textures_pixels++;
    if (drawn_trace) fprintf(drawn_trace, "P %d\n", id);
    if (id >= 0 && id < TRACE_IDS) {
        free(tex_key[id]);
        tex_key[id] = NULL;
        tex_bytes[id] = (long)width * height * 4;
    }
}

void ch360_plat_audio_native(const float* lr, int frames) {
    /* Native floats are big-endian here, so they skip the little-endian WAV writer. */
    ps3_audio_write_native(lr, frames);
    audio_frames += (unsigned long)frames;
}

void ch360_plat_audio(const unsigned char* f32le, int frames) {
    ps3_audio_write_f32le(f32le, frames);
    audio_frames += (unsigned long)frames;
    if (wav) {
        /* 16-bit for the WAV, rounded half to even as the managed writer did (Math.Round) */
        static short pcm[48000 * 2];
        int i;
        for (i = 0; i < frames * 2; i++) {
            float f;
            unsigned u = (unsigned)f32le[4 * i] | ((unsigned)f32le[4 * i + 1] << 8) | ((unsigned)f32le[4 * i + 2] << 16) |
                         ((unsigned)f32le[4 * i + 3] << 24);
            memcpy(&f, &u, 4);
            f = f < -1.0f ? -1.0f : f > 1.0f ? 1.0f : f;
            pcm[i] = (short)lrintf(f * 32767.0f);
        }
        fwrite(pcm, 4, (size_t)frames, wav);
    }
}

void ch360_plat_log(const char* text, size_t len) {
    ps3_log_write(text, len);
}

static void wav_header(FILE* f, unsigned long frames) {
    unsigned char h[44];
    unsigned long bytes = frames * 4;
    memcpy(h, "RIFF", 4);
    h[4] = (unsigned char)(bytes + 36); h[5] = (unsigned char)((bytes + 36) >> 8);
    h[6] = (unsigned char)((bytes + 36) >> 16); h[7] = (unsigned char)((bytes + 36) >> 24);
    memcpy(h + 8, "WAVEfmt ", 8);
    h[16] = 16; h[17] = h[18] = h[19] = 0;
    h[20] = 1; h[21] = 0; h[22] = 2; h[23] = 0;
    h[24] = 0x80; h[25] = 0xBB; h[26] = 0; h[27] = 0;          /* 48000 */
    h[28] = 0x00; h[29] = 0xEE; h[30] = 0x02; h[31] = 0;       /* 192000 */
    h[32] = 4; h[33] = 0; h[34] = 16; h[35] = 0;
    memcpy(h + 36, "data", 4);
    h[40] = (unsigned char)bytes; h[41] = (unsigned char)(bytes >> 8);
    h[42] = (unsigned char)(bytes >> 16); h[43] = (unsigned char)(bytes >> 24);
    fseek(f, 0, SEEK_SET);
    fwrite(h, 1, 44, f);
}

/* The folder holding the ELF and GameData: the program's own directory (an installed title starts as
 * /dev_hdd0/game/<id>/USRDIR/EBOOT.BIN), or /app_home where that has no GameData (RPCS3's ELF boot, the
 * devkit). */
static const char* app_root(const char* program) {
    static char dir[512];
    char probe[sizeof(dir) + 16];
    struct stat st;
    const char* slash = program != NULL ? strrchr(program, '/') : NULL;
    size_t len = slash != NULL ? (size_t)(slash - program) : 0;
    if (slash == NULL || program[0] != '/' || len == 0 || len >= sizeof(dir)) return "/app_home";
    memcpy(dir, program, len);
    dir[len] = 0;
    snprintf(probe, sizeof(probe), "%s/GameData", dir);
    return stat(probe, &st) == 0 ? dir : "/app_home";
}

/* args.txt next to the ELF: the command line when the loader gives none (RPCS3, the XMB), split at white
 * space: the host's options, then "--" and the player's arguments. Returns the argument count. */
#define ARGS_MAX 64
static int args_from_file(const char* root, char* program, char** out) {
    static char text[2048];
    char path[600];
    int n = 0;
    size_t len;
    char* tok;
    FILE* f;
    snprintf(path, sizeof(path), "%s/args.txt", root);
    f = fopen(path, "r");
    out[n++] = program;
    if (f == NULL) return n;
    len = fread(text, 1, sizeof(text) - 1, f);
    fclose(f);
    text[len] = 0;
    for (tok = strtok(text, " \t\r\n"); tok != NULL && n < ARGS_MAX; tok = strtok(NULL, " \t\r\n")) out[n++] = tok;
    printf("[host] %d arguments from %s\n", n - 1, path);
    return n;
}

int main(int argc, char** argv) {
    static const char* defaults[] = { "cuphead360", "run", "--console", "1", "--data", "/GameData", "--save",
                                      "/save" };
    const char* guest[64];
    int guestc = 0, i, code;
    const char* root = app_root(argc >= 1 ? argv[0] : NULL);
    const char* wav_path = NULL;
    const char* log_name = NULL;
    unsigned memory_mb = 512;   /* address space: pages are mapped only as the linear memory grows */
    static char* file_argv[ARGS_MAX];
    printf("[host] root %s\n", root);
    if (argc <= 1) {
        argc = args_from_file(root, argc == 1 ? argv[0] : "cuphead360", file_argv);
        argv = file_argv;
    }
    for (i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--root") && i + 1 < argc) root = argv[++i];
        else if (!strcmp(argv[i], "--frames") && i + 1 < argc) frames_left = atol(argv[++i]);
        else if (!strcmp(argv[i], "--memory") && i + 1 < argc) memory_mb = (unsigned)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--audio-out") && i + 1 < argc) wav_path = argv[++i];
        else if (!strcmp(argv[i], "--log") && i + 1 < argc) log_name = argv[++i];
        else if (!strcmp(argv[i], "--")) { i++; break; }
        else { fprintf(stderr, "usage: %s [--root DIR] [--frames N] [--memory MB] [--audio-out F] [--log NAME] [-- args]\n", argv[0]); return 2; }
    }
    if (i < argc) {
        guest[guestc++] = "cuphead360";
        for (; i < argc && guestc < 63; i++) guest[guestc++] = argv[i];
    } else {
        for (guestc = 0; guestc < (int)(sizeof(defaults) / sizeof(defaults[0])); guestc++) guest[guestc] = defaults[guestc];
    }
    log_started = sys_time_get_system_time() / 1e6;
    if (log_name && ps3_log_open(root, log_name) != 0) printf("[host] no log file: lines go to the TTY\n");
    ps3_log("[host] build %s %s\n", __DATE__, __TIME__);
    if (wav_path) {
        wav = fopen(wav_path, "wb");
        if (wav) fwrite("\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0", 1, 44, wav);
    }
    trace_dir = getenv("CH360_TRACE_TEX");
    if (getenv("CH360_TRACE_DRAWN")) drawn_trace = fopen(getenv("CH360_TRACE_DRAWN"), "w");
    if (getenv("CH360_GC_DECOMMIT") && atoi(getenv("CH360_GC_DECOMMIT")) == 0) ch360_gc_memory_off = 1;
    if (getenv("CH360_FOLD_EFFECTS") && atoi(getenv("CH360_FOLD_EFFECTS")) == 0) ch360_fold_effects = 0;
    if (getenv("CH360_TRACE_COVER")) ch360_cover_path = getenv("CH360_TRACE_COVER");
    if (getenv("CH360_TRACE_MISSES")) { extern int rm_trace_misses; rm_trace_misses = atoi(getenv("CH360_TRACE_MISSES")); }
    {
        extern int ch360_pcm_whole;
        ch360_pcm_whole = getenv("CH360_PCM_WHOLE") != NULL;
    }
    if (getenv("CH360_DUMP_DRAW")) {
        static char path[1024];
        char* colon;
        strncpy(path, getenv("CH360_DUMP_DRAW"), sizeof(path) - 1);
        colon = strrchr(path, ':');
        if (colon && colon > path + 1) {
            *colon = 0;
            dump_every = atol(colon + 1);
            dump_file = fopen(path, "wb");
            {
                static char kp[1100];
                sprintf(kp, "%s.keys", path);
                dump_keys = fopen(kp, "w");
            }
        }
    }
    frame_ms = getenv("CH360_FRAME_MS") ? atol(getenv("CH360_FRAME_MS")) : 0;
    /* The module's data segments: the C stage's file (work/managed/c, from the repository's root), or
     * CH360_PLAYER_DATA; the console reads <root>/GameData/PLAYER.DAT (stage_console.py puts it there). */
    if (getenv("CH360_PLAYER_DATA")) ch360_player_data_at(getenv("CH360_PLAYER_DATA"));
    for (i = 0; i < TRACE_IDS; i++) tex_bytes[i] = -1;
    setvbuf(stdout, NULL, _IOLBF, 0);   /* the host's lines reach the TTY as written, not when the player flushes */
    if ((code = ps3_render_open(root)) != 0) printf("[host] RSX renderer not started: %d\n", code);
    if ((code = ps3_pad_open()) != 0) printf("[host] cellPadInit failed: 0x%08x\n", (unsigned)code);
    if ((code = ps3_audio_open()) != 0) printf("[host] audio output not opened: 0x%08x\n", (unsigned)code);
    if ((code = sysUtilRegisterCallback(SYSUTIL_EVENT_SLOT0, on_system_event, NULL)) != 0)
        printf("[host] system event callback not registered: 0x%08x\n", (unsigned)code);
    {
        sys_memory_info_t mem;
        if (sys_memory_get_user_memory_size(&mem) == 0)
            ps3_log("[host] user memory: %u MB of %u MB free before the player starts\n",
                   (unsigned)(mem.available_user_memory >> 20), (unsigned)(mem.total_user_memory >> 20));
    }
    started = clock();
    /* 1 MB guest stack: its peak was 24 KB over every boss (memory_watch), and the stack comes out of the title's user memory */
    code = ch360_run(root, guestc, guest, memory_mb, 1, -1);
    ps3_textures_close();
#ifdef CH360_OGG_STREAM_FILES
    ch360_ogg_preload_scene(NULL);
#endif
    if (wav) { wav_header(wav, audio_frames); fclose(wav); }
    if (dump_file) fclose(dump_file);
    ch360_cover_write();
    if (drawn_trace) {
        for (i = 0; i < TRACE_IDS; i++)
            if (drawn_du[i] > 0 || drawn_dv[i] > 0) fprintf(drawn_trace, "D %d %.1f %.1f\n", i, drawn_du[i], drawn_dv[i]);
        fclose(drawn_trace);
    }
    ps3_log("[host] exit %d after %ld frames; linear memory %u MB; bad lists %lu\n", code, frame_no, ch360_memory_kb() / 1024,
           bad_lists);
    ps3_log_close();
    return code;
}
