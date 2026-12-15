// Cuphead360 on the open xSDK (xsdk + vulkan4xenon): the console host. The
// player (the user's own game code and the engine, translated to C) runs on a
// guest thread and calls the platform layer below each frame (ch360_host.h):
// the pads, the frame's draw list, textures and the mixed audio.
//
//   game:\default.xex
//   game:\GameData\objects\  converted object files (tools/convert_objects.py)
//   game:\GameData\ctex\     console textures (tools/convert_console.py)
//   game:\GameData\audio\    clips (tools/convert_audio.py)
//   game:\GameData\fonts\    arial.ttf (the PC's own, copied by the staging step)
//   game:\save\              the game's saves and settings
//   game:\cuphead360.txt     log
//   game:\cuphead360_test.xex, cuphead360_test.txt: the 64-bit test build (CH360_TEST64) and its log
//
// Pad: the game's own controls. Back writes the log now; hold Back + Start
// to quit to the dashboard.
#include <fcntl.h>
#include <malloc.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <deque>
#include <map>
#include <new>
#include <string>
#include <vector>

#include <vulkan/vulkan.h>
#include <vulkan4xenon.h>
#include <xsdk/audio.h>
#include <xsdk/kernel.h>
#include <xsdk/present.h>
#include <xsdk/thread.h>

#include "../ch360_host.h"
extern "C" {
#include "ch360_shaders.h"
}

#undef VK_NULL_HANDLE
#define VK_NULL_HANDLE 0

#ifndef CH360_GIT_COMMIT
#define CH360_GIT_COMMIT "unknown"
#endif

namespace {

// ------------------------------------------------------------ log

pthread_mutex_t g_log_lock = PTHREAD_MUTEX_INITIALIZER;
std::string g_log_queue;
FILE* g_log_file = NULL;
volatile bool g_log_thread = false;

// What the guest thread is doing, for the heartbeat: "game" while the
// player's own code runs, otherwise the host call or runtime wait it is in.
volatile const char* g_stage = "start";
// The other threads', for the heartbeat and a stall's report: the replay thread's (the loading screen kept moving),
// the texture loader's (the texture it reads), the clip reader's (ch360_ogg.c).
volatile const char* g_replay_stage = "start";
// The every-600-frames report (ch360_plat_frame_begin takes the game's figures, the log's thread writes it: host_report).
volatile bool g_report_due = false;
unsigned g_report_frames = 0, g_report_slow = 0;
double g_report_logic_ms = 0, g_report_worst_ms = 0;
void host_report();
char g_texload_what[80] = "start";
extern pthread_mutex_t g_gpu_lock;   // the renderer's (below)
volatile unsigned g_frames_seen = 0;
volatile bool g_player_started = false;
// The runtime's file calls (srt_plat_*, wrapped below): counts, bytes, time.
volatile unsigned g_io_opens = 0, g_io_reads = 0, g_io_seeks = 0;
volatile unsigned long long g_io_bytes = 0;
volatile double g_io_ms = 0;

volatile size_t g_texture_bytes = 0;   // the renderer's, for the heartbeat
volatile bool g_log_loading = false;    // the last frame the game drew was the loading screen (record_loading)
unsigned g_log_dropped = 0;             // lines left out past LOG_QUEUE_MAX
// Lines queued at most: past it they are left out (counted) rather than written during play.
const size_t LOG_QUEUE_MAX = 4u << 20;
// The test build (CH360_TEST64: rarely-run code -Os, Test64.cs logging every result, then stopping before the
// saves) keeps its own log beside the play build's, written as each line comes.
#ifdef CH360_TEST64
#define CH360_LOG_PATH "game:/" CH360_TEST_NAME ".txt"
#else
#define CH360_LOG_PATH "game:/cuphead360.txt"
#endif

void flush_log(bool sync = false) {
    std::string lines;
    pthread_mutex_lock(&g_log_lock);
    lines.swap(g_log_queue);
    if (g_log_dropped) {
        char note[80];
        int n = snprintf(note, sizeof(note), "log: %u lines left out (the queue was full during play)\n", g_log_dropped);
        if (n > 0) lines.append(note, (size_t)n);
        g_log_dropped = 0;
    }
    pthread_mutex_unlock(&g_log_lock);
    if (lines.empty()) return;
    if (!g_log_file) g_log_file = fopen(CH360_LOG_PATH, "ab");
    if (g_log_file) {
        fwrite(lines.data(), 1, lines.size(), g_log_file);
        fflush(g_log_file);
        // On the drive even if the console freezes next (no fault handler).
        if (sync) fsync(fileno(g_log_file));
    }
}

void logf(const char* fmt, ...);
double now_ms();
void memory_mb(unsigned* free_mb, unsigned* total_mb);
static unsigned g_gc_decommits, g_gc_commits, g_gc_made_room;
static unsigned fold_cleared_now() {
    unsigned c;
    ch360_fold_counts(&c, NULL, NULL);
    return c;
}
static unsigned fold_items_now() {
    unsigned n;
    ch360_fold_counts(NULL, &n, NULL);
    return n;
}   // the collector's pages: calls, and times textures made room
extern "C" void srt_get_stats(void* out);

// The USB drive is slow per write, and the texture loader and the clip reader read from it: lines queue in
// memory and a thread writes them only while nothing plays: the loading screen up, or no frame finished for
// half a second (a load behind the black, or a hang: what led up to a freeze still reaches the drive), and
// at quit (Back + Start); synced at most every 30 s. Past LOG_QUEUE_MAX queued, lines are left out instead. Written every 2 s whatever the
// game did (and every 100 ms, synced twice a second, before the twenty-second run), each write and sync sat
// in the drive's one queue ahead of the pages and sounds the frames waited for: the logo and play now write
// nothing. Every 2 s for the first two minutes, then every 10 s, it logs a heartbeat: the frame count and
// where the guest thread is, so a stall shows its place, and a log that simply ends means the whole
// console froze.
void* log_writer(void*) {
    xsdk_thread_move(5);
    double start = now_ms(), frame_at = start, synced_at = start;
    unsigned frames_at = 0;
    for (unsigned tick = 1;; ++tick) {
        struct timespec ts = { 0, 100000000 };
        nanosleep(&ts, NULL);
        unsigned s = (unsigned)((now_ms() - start) / 1000.0);
        bool beat = tick % (s < 120 ? 20 : 100) == 0;
        // The player's output during a long frame (otherwise drained at the next frame).
        if (g_player_started) ch360_drain_output();
        if (g_report_due) host_report();
        if (beat) {
            struct { unsigned long long memory, capacity, stdout_bytes, wasi_calls; } st;
            srt_get_stats(&st);
            unsigned free_mb, total_mb;
            memory_mb(&free_mb, &total_mb);
            logf("alive %u s: frame %u, %s; %u MB free, player %u MB, textures %u MB; wasi calls %u; files: %u opens, %u reads, "
                 "%u MB in %u ms, %u seeks; replay: %s; texture loader: %s; clip reader: %s",
                 s, g_frames_seen, (const char*)g_stage, free_mb, ch360_memory_kb() / 1024, (unsigned)(g_texture_bytes >> 20),
                 (unsigned)st.wasi_calls, g_io_opens, g_io_reads, (unsigned)(g_io_bytes >> 20), (unsigned)g_io_ms, g_io_seeks,
                 (const char*)g_replay_stage, g_texload_what, (const char*)ch360_clip_reader_stage);
        }
#ifdef CH360_TEST64
        // A test build ends itself: one stuck in a probe before its first frame (a heap walk that never ended,
        // hw33) left the console to be switched off, Back + Start being read only between frames.
        if (s >= 20) {
            logf("test build: still running after 20 s, quitting");
            flush_log(true);
            _exit(0);
        }
#endif
        double now = now_ms();
        if (g_frames_seen != frames_at) {
            frames_at = g_frames_seen;
            frame_at = now;
        }
        bool idle = g_log_loading || now - frame_at > 500;
        // No frame for 2 s: where every thread is, every 2 s until frames come again (the thirty-seventh run
        // locked up on the way to the map and its log ended with nothing after the load's start).
        bool stalled = now - frame_at > 2000;
        if (tick % 20 == 0 && stalled) {
            unsigned free_mb, total_mb;
            memory_mb(&free_mb, &total_mb);
            bool gpu_free = pthread_mutex_trylock(&g_gpu_lock) == 0;
            if (gpu_free) pthread_mutex_unlock(&g_gpu_lock);
            logf("STALL: no frame for %u ms (frame %u); game thread: %s; replay thread: %s; texture loader: %s; clip reader: %s; "
                 "renderer lock %s; %u MB free", (unsigned)(now - frame_at), g_frames_seen, (const char*)g_stage,
                 (const char*)g_replay_stage, g_texload_what, (const char*)ch360_clip_reader_stage, gpu_free ? "free" : "held",
                 free_mb);
        }
        if (tick % 20 == 0 && idle) {
            // Synced every 2 s while loading or stalled: written but not synced, the lines before a lock-up were lost
            // with the power (30 s between syncs before); in play nothing is written.
            bool sync = now - synced_at > ((stalled || g_log_loading) ? 1900 : 30000);
            if (sync) synced_at = now;
            flush_log(sync);
        }
    }
    return NULL;
}

struct Stage {
    const char* prev;
    explicit Stage(const char* s) : prev((const char*)g_stage) { g_stage = s; }
    ~Stage() { g_stage = prev; }
};

void log_text(const char* text, size_t len) {
    if (ch360_nolog) return;
    pthread_mutex_lock(&g_log_lock);
    if (g_log_queue.size() + len > LOG_QUEUE_MAX) ++g_log_dropped;
    else g_log_queue.append(text, len);
    pthread_mutex_unlock(&g_log_lock);
    if (!g_log_thread) flush_log();
}

void logf(const char* fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf) - 2, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if (n > (int)sizeof(buf) - 2) n = sizeof(buf) - 2;
    buf[n++] = '\n';
    log_text(buf, (size_t)n);
}

double now_ms() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

void memory_mb(unsigned* free_mb, unsigned* total_mb) {
    MM_QUERY_STATISTICS_RESULT st;
    memset(&st, 0, sizeof(st));
    st.size = sizeof(st);
    if (!NT_SUCCESS(MmQueryStatistics(&st))) {
        *free_mb = *total_mb = 0;
        return;
    }
    *free_mb = (unsigned)(((unsigned long long)st.title.available_pages * 4096) >> 20);
    *total_mb = (unsigned)(((unsigned long long)st.total_physical_pages * 4096) >> 20);
}

// ------------------------------------------------------------ renderer

// GCC turns small copies into 8-byte stores, which fault in the GPU's
// write-combined memory unless aligned; xsdk's memcpy keeps to what that
// memory takes (Spire360's lesson), so call it, never inline it.
void* (*volatile g_memcpy)(void*, const void*, size_t) = memcpy;

const int W = 1280, H = 720, FRAMES = 2;
const VkFormat TARGET_FORMAT = VK_FORMAT_B8G8R8A8_UNORM;
// Half-float render textures (PostProcessing's bloom and depth-of-field buffers): Xenos's 16_16_16_16_FLOAT,
// sampled without filtering and drawn without blending (vulkan4xenon's SUPPORT.md).
const VkFormat HDR_FORMAT = VK_FORMAT_R16G16B16A16_SFLOAT;
// Vertices a frame (two frames in flight): 174,000 at 24 bytes; frames draw up to
// ~16,000 since hidden UI is skipped (8 MB a frame held 12 MB more than needed), but Hilda Berg's
// night sky (Stars_Night: a mesh of ~14,000 triangles round each star layer's stars) drew ~150,000,
// and the 87,000 of a 2 MB ring left out everything after it (the twenty-second run: only the sky
// and the clouds). The glue also drops the off-screen triangles of meshes that large.
const VkDeviceSize VERTEX_RING = 4 * 1024 * 1024;
// Evict least recently used textures above this: the XEX image is ~100 MB and
// the player's linear memory reaches ~220 MB in a level, of 512 MB. A new
// texture first makes room from textures not drawn lately, so the set stays
// near the budget across a scene change (the map's first frame draws 68 MB
// while the title's and slot select's 53 MB are still loaded). With sprites at
// full size the map draws ~91 MB; memory (MEMORY_FLOOR_MB) was what held the
// set lower in the twelfth run, so the budget is only a little above that.
// Raised to 144 MB once the player's memory stopped creeping (the scenes' scratch lists and the asset table
// let go of what they held): free memory above the floor is the limit again, not this cap, which the
// twenty-fifth run's levels sat at (111 MB) while their pages came on demand. 192 MB since the XEX image
// gave back ~18 MB (the module's data segments read from GameData/PLAYER.DAT, the memory base loaded once a
// function): the room goes to the textures, whose pages read again in play were the run and gun levels'
// hitches (Forest Follies 248 on the thirtieth run, at 122 MB with 25 free), and the cap would have taken it.
// 256 MB since the collector's unused pages go back to the console (ch360_imports.c, "the collector's memory": 36 MB
// of the player's 119 in Hilda Berg's fight on the PC): free memory above the floor is the limit, as before.
const size_t TEXTURE_BUDGET = 256u << 20;
// Uploads go through one staging buffer, run (submitted and waited) when it
// fills: one buffer per texture until the frame ended doubled a scene's first
// frame in memory, and the fifth run froze there.
const size_t STAGING_RING = 8u << 20;
// Free memory kept for the player's linear memory (it grows during scene
// loads), the kernel and the driver: textures are not loaded into it.
const unsigned MEMORY_FLOOR_MB = 24;
// Free memory the player's own commits leave (the collector's pages, a growth of its linear memory): textures not
// drawn lately go only under this, so the 12 MB between the two floors takes the collector's ups and downs in play
// without a texture let go for them or read into what it gave back for a moment.
const unsigned PLAYER_FLOOR_MB = 12;
// Read-ahead makes room from textures not drawn for this many frames (behind the camera, a phase gone by),
// never from what the screen showed lately; a sprite page is 4 MB at most (tools/cluster_console.py).
const unsigned AHEAD_AGE = 180;
// Frames younger a texture counts for each time it was read again, up to RELOAD_CAP times (Renderer::release_unused).
// Six before the thirty-ninth run: a page read again twice counted 24 s younger than it was, and in Forest Follies
// (305 read again) the pages behind the camera stayed too young to make room for the read-ahead, which waited in
// 3,954 frames while the frames' own loads took the memory. Within reach a page is asked for again every 30 game
// frames (RenderList.Ahead), which keeps it young without the credit.
const unsigned RELOAD_CREDIT = 240;
const unsigned RELOAD_CAP = 2;
const size_t PAGE_MAX = 4u << 20;
// Pages' stored bytes (LZ4, a fifth to a quarter of their size) kept in memory: a page evicted and drawn
// again, or read ahead, decodes without the drive (USB reads ran at 9 MB/s: 50-80 ms a page, from memory
// ~24 ms a 4 MB page). Off. Each a malloc of its own, newlib's heap never gave back what it grew to (the
// twenty-second and twenty-third runs: ~35 MB more of the console's memory not counted anywhere, textures
// squeezed to 41 MB and refused). From 2 MB slabs given back whole when empty (the twenty-seventh run),
// the copies kept longest (of pages let go) pinned nearly every slab: 15 MB of copies held 60 MB of slabs,
// the textures fell to 54-69 MB (the map after Hilda Berg at 37 fps, pages refused and drawn without: the
// smoke puffs flickered, the Frogs' bouncing balls went missing). Back only with copies that can move.
// Back since the fortieth run in one block made at start (STORED_ARENA: its own free list, nothing outside it
// fragmented by them, and nothing given back to the console by letting them go). A level's every page is asked for
// under the hourglass (RenderList.FillAhead: texture_guess), read into it and kept through the level (scene_kept),
// and every page read from the drive leaves its copy there too while there is room (least recently used go).
// The thirty-ninth run's fights waited on pages first drawn with no read-ahead (Hilda Berg 107 loaded on demand,
// 250 read again; 63 of her 76 hitches); tools/texture_cache_sim.py over a PC trace of her fight: hitches 66 -> 35
// with 32 MB of the room here (Forest Follies' at the locked 30 12 -> 1, Treetop's 10 -> 0).
// Off (0) since tools/texture_cache_sim.py over the PC traces: the fill's pages were too far from what the fights draw,
// and its room taken from the decoded pages cost more waits than it saved (Forest Follies 21 -> 45 frames late at
// the console's room, Hilda Berg 71 -> 112); the code stays for a fill that knows what a level draws.
const size_t STORED_ARENA = 0;
// The loader's buffers (a job's decoded texture until it's copied to staging) come from one block made at
// start, not malloc: a malloc of up to 4 MB a texture load left newlib's heap at its highest.
const size_t LOAD_ARENA = 12u << 20;


enum { MODE_SPRITE, MODE_SCREEN, MODE_MULTIPLY, MODE_OVERLAY, MODE_SDF, MODE_COLOROVERLAY, MODE_LIGHTRAY,
       MODE_KNIGHT, MODE_DARK, MODE_BLURSPRITE, MODE_COPY, MODE_DOWN4, MODE_BLUR7, MODE_BLUR7G, MODE_TWOSTRIP, MODE_BW,
       MODE_GRAIN, MODE_BLUR7A, MODE_BLOOM_PRE, MODE_BLOOM_DOWN, MODE_BLOOM_UP, MODE_DOF_COC, MODE_DOF_PRE,
       MODE_BOKEH_M, MODE_BOKEH_L, MODE_DOF_POST, MODE_UBER, MODE_BOKEH_S, MODE_BOKEH_XL, MODES };
// The effects (items' modes 8-17, Cuphead360.Engine's Effects): a second
// texture and twelve floats; the blits (from MODE_COPY) replace their target.
const int FIRST_FX = MODE_KNIGHT, FIRST_BLIT = MODE_COPY;
// Items' modes 46-56 (Effects.cs: PostProcessing v1's bloom, depth of field and uber blits), from MODE_BLOOM_PRE on.
const int FIRST_POSTFX_MODE = 46, LAST_POSTFX_MODE = 56;
// An item's mode -> its pipeline's (7, the sprite masks, has pipelines of its own).
const signed char PIPE_MODE[20] = { MODE_SPRITE, MODE_SCREEN, MODE_MULTIPLY, MODE_OVERLAY, MODE_SPRITE, MODE_SDF,
                                    MODE_LIGHTRAY, MODE_SPRITE, MODE_KNIGHT, MODE_DARK, MODE_BLURSPRITE, MODE_COPY,
                                    MODE_DOWN4, MODE_BLUR7, MODE_BLUR7G, MODE_TWOSTRIP, MODE_BW, MODE_GRAIN, MODE_BLUR7A,
                                    MODE_COLOROVERLAY };
// Sprite masks (ch360_item.stencil): a pipeline per mode for drawing where the
// stencil is 1 or more (inside) or 0 (outside); the masks' own two (add, remove).
enum { STENCIL_NONE, STENCIL_INSIDE, STENCIL_OUTSIDE, STENCIL_TESTS, STENCIL_ADD = STENCIL_TESTS, STENCIL_REMOVE,
       STENCIL_WRITE, STENCIL_EQUAL, STENCIL_GREATER };   // the game's stencil masks: write a value / draw where it is
                                                          // that value / under it
// Blend states (Unity's factors and ops) of the game's blend and mask shaders' passes.
enum { BLEND_PREMUL, BLEND_REPLACE, BLEND_MASK_WRITE, BLEND_MASKED0, BLEND_MASKED1, BLEND_REV_DA, BLEND_ADD_DA,
       BLEND_REV_IDA, BLEND_ADD_IDA, BLEND_NO_COLOR, BLEND_MUL, BLEND_ADD_LIT, BLEND_REV_SUB, BLEND_MULTIPLY,
       BLEND_SCREEN, BLEND_SCREEN_RGB };
// Their passes' fragment programs.
enum { PF_SPRITE, PF_INV, PF_STRAIGHT, PF_SQ, PF_A, PF_CLEAR, PF_SCREEN, PF_STENCIL, PF_BLENDK, PF_BLENDM, PF_BLENDN,
       PF_MONO, PF_BAND, PF_CAPPED, PF_HONEY, PF_ICE, PF_GRABOVL, PF_IGNORE, PF_MULFB, PF_KITCHEN, PF_TMP, PF_CHALICE,
       PASS_FRAGS };
struct FxPass {
    signed char frag, blend, stencil;
    unsigned char ref;
    float lo, hi;   // the pass's own p2.xy (an alpha band, a cap) when not both 0
};
struct FxPasses {
    int n;
    FxPass p[6];
};
// Items' modes 20-45 (Effects.cs): each drawn in its passes, as Unity draws
// every pass of a sprite's shader (StencilMaskedMultiReversed's last pass
// draws nothing and is left out).
const int FIRST_PASS_MODE = 20, LAST_PASS_MODE = 45;
const FxPasses PASSES[LAST_PASS_MODE - FIRST_PASS_MODE + 1] = {
    { 1, { { PF_INV, BLEND_MASK_WRITE, STENCIL_NONE, 0 } } },                                                  // 20 AlphaMask
    { 2, { { PF_INV, BLEND_MASKED0, STENCIL_NONE, 0 }, { PF_STRAIGHT, BLEND_MASKED1, STENCIL_NONE, 0 } } },    // 21 AlphaMasked
    { 2, { { PF_SQ, BLEND_REV_IDA, STENCIL_NONE, 0 }, { PF_SPRITE, BLEND_ADD_IDA, STENCIL_NONE, 0 } } },       // 22 ..NonDestructive
    { 2, { { PF_SQ, BLEND_REV_DA, STENCIL_NONE, 0 }, { PF_SPRITE, BLEND_ADD_DA, STENCIL_NONE, 0 } } },         // 23 ..Reversed
    { 2, { { PF_SQ, BLEND_REV_IDA, STENCIL_NONE, 0 }, { PF_SCREEN, BLEND_ADD_IDA, STENCIL_NONE, 0 } } },       // 24 ..Screen
    { 2, { { PF_SQ, BLEND_REV_DA, STENCIL_NONE, 0 }, { PF_SCREEN, BLEND_ADD_DA, STENCIL_NONE, 0 } } },         // 25 ..ReversedScreen
    { 2, { { PF_A, BLEND_REV_DA, STENCIL_NONE, 0 }, { PF_SPRITE, BLEND_ADD_DA, STENCIL_NONE, 0 } } },          // 26 ..ReversedGlyphs
    { 1, { { PF_CLEAR, BLEND_MASK_WRITE, STENCIL_NONE, 0 } } },                                                // 27 AlphaMaskClearer
    { 1, { { PF_STENCIL, BLEND_NO_COLOR, STENCIL_WRITE, 5 } } },                                               // 28 StencilMask
    { 1, { { PF_SPRITE, BLEND_PREMUL, STENCIL_EQUAL, 5 } } },                                                  // 29 StencilMasked
    { 6, { { PF_BAND, BLEND_NO_COLOR, STENCIL_WRITE, 9, 0.4f, 0.5f }, { PF_BAND, BLEND_NO_COLOR, STENCIL_WRITE, 10, 0.5f, 0.6f },
           { PF_BAND, BLEND_NO_COLOR, STENCIL_WRITE, 11, 0.6f, 0.7f }, { PF_BAND, BLEND_NO_COLOR, STENCIL_WRITE, 12, 0.7f, 0.8f },
           { PF_BAND, BLEND_NO_COLOR, STENCIL_WRITE, 13, 0.8f, 0.9f },
           { PF_BAND, BLEND_NO_COLOR, STENCIL_WRITE, 14, 0.8999f, 2.0f } } },                                    // 30 StencilMaskMulti
    { 6, { { PF_CAPPED, BLEND_PREMUL, STENCIL_GREATER, 9, 1.0f, 0 }, { PF_CAPPED, BLEND_PREMUL, STENCIL_EQUAL, 9, 0.5f, 0 },
           { PF_CAPPED, BLEND_PREMUL, STENCIL_EQUAL, 10, 0.4f, 0 }, { PF_CAPPED, BLEND_PREMUL, STENCIL_EQUAL, 11, 0.3f, 0 },
           { PF_CAPPED, BLEND_PREMUL, STENCIL_EQUAL, 12, 0.2f, 0 },
           { PF_CAPPED, BLEND_PREMUL, STENCIL_EQUAL, 13, 0.1f, 0 } } },                                          // 31 ..MaskedMultiReversed
    { 1, { { PF_BAND, BLEND_NO_COLOR, STENCIL_WRITE, 0, -1.0f, 2.0f } } },                                     // 32 StencilMaskMultiClearer
    { 2, { { PF_BLENDK, BLEND_MUL, STENCIL_NONE, 0 }, { PF_BLENDM, BLEND_ADD_LIT, STENCIL_NONE, 0 } } },       // 33 Blend Modes/Screen
    { 3, { { PF_BLENDK, BLEND_MUL, STENCIL_NONE, 0 }, { PF_BLENDM, BLEND_ADD_LIT, STENCIL_NONE, 0 },
           { PF_BLENDN, BLEND_REV_SUB, STENCIL_NONE, 0 } } },                                                  // 34 Hard Light
    { 1, { { PF_MONO, BLEND_PREMUL, STENCIL_NONE, 0 } } },                                                     // 35 MonochromeNoBlack
    { 1, { { PF_HONEY, BLEND_REPLACE, STENCIL_NONE, 0 } } },                                                   // 36 Honey
    { 1, { { PF_ICE, BLEND_PREMUL, STENCIL_NONE, 0 } } },                                                      // 37 IceCubes
    { 1, { { PF_GRABOVL, BLEND_PREMUL, STENCIL_NONE, 0 } } },                                                  // 38 Blend Modes/Overlay
    { 1, { { PF_IGNORE, BLEND_PREMUL, STENCIL_NONE, 0 } } },                                                   // 39 ScreenIgnoreColor
    { 1, { { PF_MULFB, BLEND_MULTIPLY, STENCIL_NONE, 0 } } },                                                  // 40 Sprites/MultiplyBlend
    { 1, { { PF_SPRITE, BLEND_SCREEN, STENCIL_NONE, 0 } } },                                                   // 41 Sprites/ScreenBlend
    { 1, { { PF_SPRITE, BLEND_SCREEN_RGB, STENCIL_NONE, 0 } } },                                               // 42 Particles/Additive (Soft)
    { 1, { { PF_KITCHEN, BLEND_PREMUL, STENCIL_NONE, 0 } } },                                                  // 43 KitchenBasementPlayer
    { 1, { { PF_TMP, BLEND_PREMUL, STENCIL_NONE, 0 } } },                                                      // 44 TMP distance-field text
    { 1, { { PF_CHALICE, BLEND_PREMUL, STENCIL_NONE, 0 } } },                                                  // 45 ChaliceRecolor
};
const VkFormat DEPTH_FORMAT = VK_FORMAT_D24_UNORM_S8_UINT;

// ------------------------------------------------------------ the texture loader thread
// Reading and decoding a texture from the pack took 8 ms (median) to 478 ms on the frame that first drew
// it: most of the fifteenth run's slow frames. The loader thread (hardware thread 2) does that part; the
// game thread asks (load_packed), and at the next frames' start takes what is done (take_loads): the image,
// staging, the copy. Until then the texture's items draw without it. The loader allocates nothing (newlib's
// malloc isn't known to be thread safe here): the game thread makes each job and its buffer, sized from the
// pack's table, and the jobs pass through fixed rings; it has its own pack reader (ch360_pack_reader_new);
// it reads only the texture pack, whose file nothing else reads after start-up.
struct LoadJob {
    int id;
    std::string key;
    ch360_pack_entry e;
    unsigned char* data;   // the texture's bytes after the 28-byte header (NULL: its stored bytes only)
    unsigned char* stored; // the entry's stored bytes: the texture's own copy, or read into here (fresh)
    bool fresh;            // stored is this job's to read (and the texture's to keep after)
    unsigned n, fmt, w, h;
    size_t bytes;          // the job's buffers
    int state;             // 0 read, 1 bad header, 2 bad read
    bool pre;              // a prefetch (nothing drew it yet)
    double queued, read_ms;
};
const unsigned LOAD_RING = 64;

// The loader's arena: free ranges by offset, first fit, merged when given back (main thread only).
unsigned char* g_arena = NULL;
std::vector<std::pair<size_t, size_t> > g_arena_free;   // (offset, size), by offset

unsigned char* arena_take(size_t n) {
    n = (n + 127) & ~(size_t)127;
    for (size_t i = 0; i < g_arena_free.size(); ++i)
        if (g_arena_free[i].second >= n) {
            unsigned char* p = g_arena + g_arena_free[i].first;
            g_arena_free[i].first += n;
            g_arena_free[i].second -= n;
            if (g_arena_free[i].second == 0) g_arena_free.erase(g_arena_free.begin() + (long)i);
            return p;
        }
    return NULL;
}

// A buffer back to the arena, or free() when it came from malloc (none fitted).
// The stored bytes' block (STORED_ARENA), made once at start: first fit by offset, neighbours joined when given back.
unsigned char* g_stored_base = NULL;
std::vector<std::pair<size_t, size_t> > g_stored_free;   // (offset, size), by offset
unsigned char* stored_take(size_t n) {
    if (!g_stored_base) return NULL;
    n = (n + 127) & ~(size_t)127;
    for (size_t i = 0; i < g_stored_free.size(); ++i)
        if (g_stored_free[i].second >= n) {
            unsigned char* p = g_stored_base + g_stored_free[i].first;
            g_stored_free[i].first += n;
            g_stored_free[i].second -= n;
            if (g_stored_free[i].second == 0) g_stored_free.erase(g_stored_free.begin() + (long)i);
            return p;
        }
    return NULL;
}
void stored_give(unsigned char* p, size_t n) {
    if (!p || !g_stored_base || p < g_stored_base || p >= g_stored_base + STORED_ARENA) return;
    n = (n + 127) & ~(size_t)127;
    size_t off = (size_t)(p - g_stored_base), i = 0;
    while (i < g_stored_free.size() && g_stored_free[i].first < off) ++i;
    g_stored_free.insert(g_stored_free.begin() + (long)i, std::make_pair(off, n));
    if (i + 1 < g_stored_free.size() && g_stored_free[i].first + g_stored_free[i].second == g_stored_free[i + 1].first) {
        g_stored_free[i].second += g_stored_free[i + 1].second;
        g_stored_free.erase(g_stored_free.begin() + (long)i + 1);
    }
    if (i > 0 && g_stored_free[i - 1].first + g_stored_free[i - 1].second == g_stored_free[i].first) {
        g_stored_free[i - 1].second += g_stored_free[i].second;
        g_stored_free.erase(g_stored_free.begin() + (long)i);
    }
}

void arena_give(unsigned char* p, size_t n) {
    if (!p) return;
    if (!g_arena || p < g_arena || p >= g_arena + LOAD_ARENA) {
        free(p);
        return;
    }
    n = (n + 127) & ~(size_t)127;
    size_t off = (size_t)(p - g_arena), i = 0;
    while (i < g_arena_free.size() && g_arena_free[i].first < off) ++i;
    g_arena_free.insert(g_arena_free.begin() + (long)i, std::make_pair(off, n));
    if (i + 1 < g_arena_free.size() && g_arena_free[i].first + g_arena_free[i].second == g_arena_free[i + 1].first) {
        g_arena_free[i].second += g_arena_free[i + 1].second;
        g_arena_free.erase(g_arena_free.begin() + (long)i + 1);
    }
    if (i > 0 && g_arena_free[i - 1].first + g_arena_free[i - 1].second == g_arena_free[i].first) {
        g_arena_free[i - 1].second += g_arena_free[i].second;
        g_arena_free.erase(g_arena_free.begin() + (long)i);
    }
}
LoadJob* g_load_in[LOAD_RING];    // textures items draw this frame
LoadJob* g_pre_in[LOAD_RING];     // prefetches (read only when no drawn one waits)
LoadJob* g_load_out[LOAD_RING];
unsigned g_load_in_head, g_load_in_tail, g_pre_in_head, g_pre_in_tail, g_load_out_head, g_load_out_tail;   // under g_load_lock
pthread_mutex_t g_load_lock = PTHREAD_MUTEX_INITIALIZER;
pthread_cond_t g_load_cond = PTHREAD_COND_INITIALIZER;   // a job queued
pthread_cond_t g_done_cond = PTHREAD_COND_INITIALIZER;   // a job done
ch360_pack_reader* g_load_reader = NULL;
bool g_loader = false;

double now_ms();

void* texture_loader(void*) {
    xsdk_thread_move(2);
    for (;;) {
        pthread_mutex_lock(&g_load_lock);
        snprintf(g_texload_what, sizeof(g_texload_what), "waiting for a job");
        while (g_load_in_head == g_load_in_tail && g_pre_in_head == g_pre_in_tail) pthread_cond_wait(&g_load_cond, &g_load_lock);
        LoadJob* j;
        if (g_load_in_head != g_load_in_tail) j = g_load_in[g_load_in_head++ % LOAD_RING];
        else j = g_pre_in[g_pre_in_head++ % LOAD_RING];
        pthread_mutex_unlock(&g_load_lock);
        if (!j) continue;   // a prefetch moved to the drawn ring
        snprintf(g_texload_what, sizeof(g_texload_what), "reading %.64s", j->key.c_str());
        double t0 = now_ms();
        unsigned char head[28];
        j->state = 1;
        if (j->stored && j->fresh && ch360_pack_read_stored(&j->e, j->stored) != 0) j->state = 2;
        else if (j->stored && !j->data) j->state = 0;   // its stored bytes only
        else if (j->stored ? ch360_pack_decode_stored(g_load_reader, &j->e, j->stored, 0, head, sizeof(head)) == 0
                           : ch360_pack_read_with(g_load_reader, &j->e, 0, head, sizeof(head)) == 0) {
            if (ch360_u32(head) == 0x31585443u) {
                j->fmt = ch360_u32(head + 4);
                j->w = ch360_u32(head + 8);
                j->h = ch360_u32(head + 12);
                unsigned n = ch360_u32(head + 24);
                if (j->w && j->h && j->w <= 8192 && j->h <= 8192 && n == j->n)
                    j->state = (j->stored ? ch360_pack_decode_stored(g_load_reader, &j->e, j->stored, 28, j->data, j->n)
                                          : ch360_pack_read_with(g_load_reader, &j->e, 28, j->data, j->n)) == 0 ? 0 : 2;
            }
        }
        j->read_ms = now_ms() - t0;
        pthread_mutex_lock(&g_load_lock);
        g_load_out[g_load_out_tail % LOAD_RING] = j;   // never fuller than the in rings: at most LOAD_RING jobs exist
        ++g_load_out_tail;
        pthread_cond_signal(&g_done_cond);
        pthread_mutex_unlock(&g_load_lock);
    }
    return NULL;
}

struct Tex {
    VkImage image;
    VkDeviceMemory mem;
    VkImageView view;
    VkDescriptorSet set;
    int w, h;
    VkFormat format;
    size_t bytes;
    unsigned last_used;
    unsigned retry_at;   // after running out of memory: the frame to try loading again
    std::string key;     // a converted texture (loaded on first use); empty: run-time pixels
    bool failed;
    bool pinned;         // kept through evictions (the film grain's frames)
    bool loading;        // a job for it is with the loader thread
    bool prefetching;    // that job is a prefetch
    bool pre_wanted;     // waiting in the prefetch backlog
    bool unused_pre;     // prefetched and not drawn yet: the first to make room
    bool soft_wanted;    // waiting in the guessed read-ahead's backlog
    bool evicted;        // let go for room since its last load
    unsigned char reloads;   // loads after being let go (release_unused keeps the often reloaded longer)
    unsigned char* stored;   // the pack entry's stored bytes, kept (STORED_ARENA)
    unsigned stored_n, stored_used;
    bool scene_kept;         // the scene's own (asked for by its load): its stored bytes never let go for another page's
    unsigned waited_frame;   // the last frame that waited for it (each wait counted once: WaitCauses)
    bool first_wanted;       // one of the scene's first seconds' pages (Renderer::first), not drawn yet
    bool without_logged;     // drawn without its texture: logged once (Renderer::draw_without)
    bool drawn_since_load;   // drawn since it was last loaded (a reload counts towards its credit only then)
    bool evicted_drawn;      // let go after being drawn (evicted and drawn_since_load when let go)
    bool warm;               // read by the warm start (Renderer::warm) and not drawn yet: the first to give way
    unsigned warm_rank;      // its place in the scene's learned list (the later, the sooner it gives way)
    unsigned warm_gen;       // the scene whose warm start asked for it (Renderer::warm_gen_): its room never comes from these
    unsigned asked_frame;    // the last frame the read-ahead asked for it (prefetch): the lead a wait had (TEXWAIT lines)
    unsigned drawn_frame;    // the last frame that drew it (last_used also counts asks and its load)
    unsigned raw;            // its pixels' bytes as stored in the pack (bytes: the GPU's size of its image)
    Tex() : image(VK_NULL_HANDLE), mem(VK_NULL_HANDLE), view(VK_NULL_HANDLE), set(VK_NULL_HANDLE), w(0), h(0),
            format(VK_FORMAT_UNDEFINED), bytes(0), last_used(0), retry_at(0), failed(false), pinned(false), loading(false), prefetching(false),
            pre_wanted(false), unused_pre(false), soft_wanted(false), evicted(false), reloads(0), stored(NULL), stored_n(0), stored_used(0),
            scene_kept(false), waited_frame(0), first_wanted(false), without_logged(false), drawn_since_load(false),
            evicted_drawn(false), warm(false), warm_rank(0), warm_gen(0), asked_frame(0), drawn_frame(0), raw(0) {}
};
static unsigned long long give_way(const Tex& t, unsigned when);

struct Garbage {
    VkImage image;
    VkDeviceMemory mem;
    VkImageView view;
    VkDescriptorSet set;
    VkFramebuffer fb;   // a render texture's
};

// GPU time stamps: slot 0 as the frame's work starts, then one as each run of
// passes of one kind ends (vulkan4xenon writes the GPU clock once the GPU is idle).
const unsigned QSLOTS = 16;
enum { GPU_RT, GPU_FX, GPU_SCREEN, GPU_KINDS };

struct Frame {
    VkCommandBuffer cmd;
    VkFence fence;
    VkSemaphore acquired, rendered;
    std::vector<Garbage> dead;
    VkQueryPool queries;   // its own pool: resetting a pool waits for the submission that last wrote it
    unsigned query_count;
    unsigned char query_kind[QSLOTS];
};

// The host's side of frames since the player last asked (ch360_plat_host_stats):
// times in ms, fill in screens of pixels.
struct HostStats {
    double frames, gpu_frames, gpu_ms, gpu_kind[GPU_KINDS], fence_ms, present_ms, host_ms, loads_ms, uploads_ms;
    double textures, fill_screen, fill_offscreen, draws, passes, slow, demand, again;
};

class Renderer {
public:
    bool init();
    void frame(const ch360_frame* f);
    void texture_file(int id, const char* key);
    void texture_pixels(int id, int w, int h, const unsigned char* bgra);
    size_t texture_bytes() const { return texture_bytes_; }
    // Frees textures not drawn lately for the player's memory (the commit wrap).
    size_t stored_bytes() const { return stored_bytes_; }
    // The player's memory grows: textures not drawn lately go (the stored bytes' block gives the console nothing back).
    size_t make_room(size_t bytes) { return release_unused(bytes); }
    double gpu_wait_ms, present_ms;
    double host_ms_[8];
    HostStats stats_;
    // Why frames waited for textures since the last scene summary (logged beside it: ch360_plat_host_stats): each
    // texture a frame waited for, by what the read-ahead had done about it; and the frames the read-ahead couldn't
    // make room (memory) with the least free memory then.
    struct WaitCauses { unsigned never, queued, reading, let_go, held_frames, held_low_mb, from_memory, from_drive; } waits_;
    std::vector<std::pair<int, char> > wait_info_;   // this frame's waits and their causes (finish_waits' TEXWAIT line)
    unsigned waits_logged_;                          // TEXWAIT lines this scene
    void wait_report(double ms);
    void room_report();
    unsigned held_frame_;
    double host_gpu_[GPU_KINDS + 1], host_fill_[2];   // the HOST line's window: GPU ms by kind and in all, fill
    unsigned host_gpu_frames_, host_passes_, host_slow_, host_slow_logged_;
    double ts_period_ms_;
    unsigned host_draws_, host_items_;
    unsigned long long host_vertices_;
    unsigned dense_verts_, dense_frame_;   // the window's frame with the most vertices (over 15,000)
    char dense_top_[320];                  // and the textures drawing most of them
    unsigned uploads, evictions;

private:
    bool vk(VkResult r, const char* what) {
        if (r == VK_SUCCESS) return true;
        logf("vk: %s failed (%d)", what, (int)r);
        return false;
    }
    uint32_t memory_type(uint32_t bits, VkMemoryPropertyFlags want);
    bool make_buffer(VkBuffer* buf, VkDeviceMemory* mem, void** map, VkDeviceSize size, VkBufferUsageFlags usage);
    VkShaderModule module(const uint32_t* code, unsigned bytes);
    VkPipeline make_pipeline(VkShaderModule frag, VkPipelineLayout layout, int stencil, int blend = BLEND_PREMUL, int ref = 1,
                             VkRenderPass rp = VK_NULL_HANDLE);
    VkPipeline pass_pipeline(const FxPass& p);
    VkPipeline pipeline(int mode, int stencil, bool hdr = false);
    bool make_image(Tex& t, VkFormat format, int w, int h,
                    VkImageUsageFlags usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
    unsigned char* staging(size_t bytes, VkBuffer* buf, VkDeviceSize* off);
    void record_copy(Tex& t, VkBuffer buf, VkDeviceSize off);
    void flush_uploads();
    bool upload(Tex& t, VkFormat format, int w, int h, const unsigned char* data, size_t bytes);
    void destroy(Tex& t, bool now);
    void load(int id, Tex& t);
    void load_packed(int id, Tex& t);
    void take_loads(bool all = false);
    void finish_waits();
    bool queue_load(int id, Tex& t, bool pre, bool stored_only = false);
    void feed_prefetch();
    size_t release_stored(size_t want);
    unsigned char* stored_room(size_t n);
    void forget_stored(Tex& t);
    unsigned fill_asked_, fill_kept_, fill_dropped_;   // a level's fill (Renderer::fill): pages asked, kept, left without room
    bool fill_open_;
    std::deque<int> pre_backlog_;   // prefetches asked for, queued as the loader and memory have room
    std::deque<int> soft_backlog_;  // guessed read-ahead: stored bytes only, while there is room
    size_t stored_bytes_;           // the textures' kept stored bytes
    std::vector<LoadJob*> taken_;   // done jobs past this frame's upload budget
    std::vector<int> waiting_;      // textures this frame's items draw that the loader still has
    unsigned last_waited_;          // how many there were, the last frame
    unsigned load_jobs_;            // jobs made and not yet taken back
    size_t load_bytes_, pre_bytes_; // their buffers', the prefetches' of them
    double wait_ms_;
    bool hold_feed_;                // a scene's read-ahead being asked for: the backlog fed at its end
    // A scene's first seconds' pages (Renderer::first): their backlog, fed before every other ask; all asked for this
    // scene; the frame after which what's left is dropped; and the counts its report gives.
    std::deque<int> first_backlog_;
    std::vector<int> first_ids_;
    unsigned first_until_, first_asked_, first_read_, first_room_pages_;
    size_t first_bytes_;
    bool first_open_;
    // The warm start (Renderer::warm): the scene's learned pages, in their order, read under the loading screen into the
    // room the scene before's pages leave; their places in the list; the scene's number (Tex::warm_gen); the counts its
    // report gives; closed once reported (asks after it in the same scene are not taken).
    std::deque<std::pair<int, unsigned> > warm_backlog_;
    unsigned warm_rank_next_, warm_asked_, warm_read_, warm_gen_, warm_room_pages_;
    unsigned scene_begin_frame_;   // the frame the last scene's read-ahead began (scene_read_ahead): older is the scene before's
    bool scene_report_due_;        // memory_report at the scene's first frame of play
    size_t warm_bytes_;
    bool warm_open_, warm_closed_;
    void warm_report(const char* why);
    size_t release_for_first(size_t want);
    size_t release_for_warm(size_t want);
    void memory_report();
    // Items drawn without their texture (not loaded when the frame drew: retried later, failed, or no room for its
    // load), since the last HOST line; each texture named once in the log.
    unsigned without_items_, without_named_;
    void draw_without(int id, Tex* t);
public:
    void start_loader();
    void prefetch(int id, bool wanted);
    void first(int id);
    void warm(int id);
    void fill(int id);
    void scene_read_ahead(bool begin);
    void take_asks();
    // The read-ahead waited for memory within the last ten seconds.
    bool ahead_tight() const { return held_frame_ != 0 && frame_no_ - held_frame_ < 600; }
    void held_ahead(unsigned free_mb) {
        if (held_frame_ == frame_no_) return;
        held_frame_ = frame_no_;
        ++waits_.held_frames;
        if (waits_.held_low_mb == 0 || free_mb < waits_.held_low_mb) waits_.held_low_mb = free_mb;
    }
    // A level's fill counts: its load waits for it too (up to its eight seconds).
    int pending() const { return (int)(load_jobs_ + first_backlog_.size() + pre_backlog_.size() + soft_backlog_.size() + warm_backlog_.size()); }
    // Textures the last frame drew and waited for (the level hold ends when a frame waits for none).
    int waited() const { return (int)last_waited_; }
private:
    void evict();
    size_t release_unused(size_t want);
    size_t release_aged(size_t want, unsigned age);
    Tex* tex(int id);
    void load_for(int id);

    // Render textures: what a camera or a blit draws this frame (a render
    // pass of its own, resolved out of eDRAM into the image), sampled by
    // later passes. By the engine's number; freed when not drawn for 300
    // frames.
    struct Target {
        Tex tex;
        VkFramebuffer fb;
        unsigned last_used;
        bool hdr;     // half floats (HDR_FORMAT, its own render passes)
        bool drawn;   // drawn since made: what a pass that keeps the target's pixels loads
        Target() : fb(VK_NULL_HANDLE), last_used(0), hdr(false), drawn(false) {}
    };
    struct DepthBuf {
        VkImage image;
        VkDeviceMemory mem;
        VkImageView view;
    };
    Target* target(unsigned id, int w, int h, bool hdr);
    Tex* sampled(int id);
    VkImageView depth_for(int w, int h);
    void destroy_target(Target& t);
    void free_targets();

    VkInstance instance_;
    VkPhysicalDevice phys_;
    VkPhysicalDeviceMemoryProperties mem_props_;
    VkDevice dev_;
    VkQueue queue_;
    uint32_t family_;
    VkSurfaceKHR surface_;
    VkSwapchainKHR swapchain_;
    std::vector<VkImage> images_;
    std::vector<VkImageView> views_;
    std::vector<VkFramebuffer> fbs_;
    VkRenderPass pass_;
    VkRenderPass pass_load_;   // the screen again after a render texture's pass (kept, not cleared)
    VkRenderPass rt_pass_;     // a render texture: cleared, then sampled
    VkRenderPass rt_pass_load_;   // a render texture gone on in after a grab's copy (what it held drawn back in)
    VkRenderPass rt_hdr_pass_, rt_hdr_pass_load_;   // the same two for half-float render textures
    std::map<unsigned, Target> targets_;
    std::map<std::pair<int, int>, DepthBuf> depths_;   // render textures' depth and stencil by size but the screen's
    VkCommandPool pool_;
    VkCommandBuffer upload_cmd_;
    VkFence upload_fence_;
    VkDescriptorSetLayout set_layout_;
    VkDescriptorPool desc_pool_;
    VkPipelineLayout pipe_layout_;
    VkPipelineLayout ray_layout_;   // the light ray: three textures, its floats for the fragment stage
    VkPipelineLayout fx_layout_;    // the effects: two textures, twelve floats for the fragment stage
    VkPipelineLayout fx3_layout_;   // the uber blit: three textures, twelve floats
    VkShaderModule vert_;
    VkShaderModule frags_[MODES], mask_frag_, pass_frags_[PASS_FRAGS];
    std::map<unsigned, VkPipeline> pass_pipes_;   // by fragment program, blend, stencil and reference
    VkPipeline pipes_[MODES][STENCIL_TESTS];   // made on first use but STENCIL_NONE's
    VkPipeline hdr_pipes_[MODES];              // the blits' into half-float targets, made on first use
    VkPipeline mask_pipes_[2];
    VkImage depth_image_;
    VkDeviceMemory depth_mem_;
    VkImageView depth_view_;
    VkSampler sampler_;
    VkSampler nearest_;   // half floats' (Xenos filters no float texture)
    VkBuffer vbuf_;
    VkDeviceMemory vmem_;
    unsigned char* vmap_;
    Frame frames_[FRAMES];
    int frame_;
    unsigned frame_no_;
    std::vector<Tex> textures_;
    Tex white_;
    size_t texture_bytes_;
    bool upload_open_;
    VkBuffer ring_buf_;
    VkDeviceMemory ring_mem_;
    unsigned char* ring_map_;
    size_t ring_used_;
    std::vector<std::pair<VkBuffer, VkDeviceMemory> > staging_;   // uploads larger than the ring
    std::vector<unsigned char> bounce_;                            // file reads, copied on into staging
    bool staging_cached_;                                          // staging in the CPU's cached memory
    std::vector<unsigned char> on_view_;                           // per item of the frame's list
    bool overflow_logged_;
public:
    unsigned ring_drops;   // items left out for the vertex ring
private:
    unsigned loads_logged_;
};

uint32_t Renderer::memory_type(uint32_t bits, VkMemoryPropertyFlags want) {
    for (uint32_t i = 0; i < mem_props_.memoryTypeCount; ++i)
        if ((bits & (1u << i)) && (mem_props_.memoryTypes[i].propertyFlags & want) == want) return i;
    for (uint32_t i = 0; i < mem_props_.memoryTypeCount; ++i)
        if (bits & (1u << i)) return i;
    return 0;
}

bool Renderer::make_buffer(VkBuffer* buf, VkDeviceMemory* mem, void** map, VkDeviceSize size, VkBufferUsageFlags usage) {
    VkBufferCreateInfo ci;
    memset(&ci, 0, sizeof(ci));
    ci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    ci.size = size;
    ci.usage = usage;
    ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (!vk(vkCreateBuffer(dev_, &ci, NULL, buf), "vkCreateBuffer")) return false;
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(dev_, *buf, &req);
    VkMemoryAllocateInfo ai;
    memset(&ai, 0, sizeof(ai));
    ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    ai.allocationSize = req.size;
    // Buffers only copied from (staging) take the CPU's cached memory where
    // there is one: vulkan4xenon copies DXT data into images on the CPU, and
    // reading the GPU's write-combined memory back ran at 18.5 MB/s
    // (vulkan4xenon's transfer.c), ~220 ms of every 4 MB atlas in the eighth run.
    const VkMemoryPropertyFlags visible = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    bool cached = false;
    ai.memoryTypeIndex = memory_type(req.memoryTypeBits, visible);
    if (usage == VK_BUFFER_USAGE_TRANSFER_SRC_BIT)
        for (uint32_t i = 0; i < mem_props_.memoryTypeCount; ++i)
            if ((req.memoryTypeBits & (1u << i)) &&
                (mem_props_.memoryTypes[i].propertyFlags & (visible | VK_MEMORY_PROPERTY_HOST_CACHED_BIT)) ==
                    (visible | VK_MEMORY_PROPERTY_HOST_CACHED_BIT)) {
                ai.memoryTypeIndex = i;
                cached = true;
                break;
            }
    if (usage == VK_BUFFER_USAGE_TRANSFER_SRC_BIT) staging_cached_ = cached;
    if (!vk(vkAllocateMemory(dev_, &ai, NULL, mem), "vkAllocateMemory (buffer)")) {
        vkDestroyBuffer(dev_, *buf, NULL);
        return false;
    }
    vkBindBufferMemory(dev_, *buf, *mem, 0);
    return vk(vkMapMemory(dev_, *mem, 0, VK_WHOLE_SIZE, 0, map), "vkMapMemory");
}

VkShaderModule Renderer::module(const uint32_t* code, unsigned bytes) {
    VkShaderModuleCreateInfo ci;
    memset(&ci, 0, sizeof(ci));
    ci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    ci.codeSize = bytes;
    ci.pCode = code;
    VkShaderModule m = VK_NULL_HANDLE;
    vk(vkCreateShaderModule(dev_, &ci, NULL, &m), "vkCreateShaderModule");
    return m;
}

bool Renderer::init() {
    gpu_wait_ms = present_ms = 0;
    memset(&stats_, 0, sizeof(stats_));
    memset(host_gpu_, 0, sizeof(host_gpu_));
    memset(host_fill_, 0, sizeof(host_fill_));
    host_gpu_frames_ = host_passes_ = host_slow_ = host_slow_logged_ = 0;
    ts_period_ms_ = 0;
    uploads = evictions = 0;
    frame_ = 0;
    frame_no_ = 0;
    texture_bytes_ = 0;
    upload_open_ = false;
    overflow_logged_ = false;
    ring_drops = 0;
    loads_logged_ = 0;
    const char* iexts[2] = { VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_DISPLAY_EXTENSION_NAME };
    VkApplicationInfo app;
    memset(&app, 0, sizeof(app));
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.pApplicationName = "cuphead360";
    app.apiVersion = VK_API_VERSION_1_0;
    VkInstanceCreateInfo ici;
    memset(&ici, 0, sizeof(ici));
    ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ici.pApplicationInfo = &app;
    ici.enabledExtensionCount = 2;
    ici.ppEnabledExtensionNames = iexts;
    if (!vk(vkCreateInstance(&ici, NULL, &instance_), "vkCreateInstance")) return false;
    uint32_t n = 1;
    if (vkEnumeratePhysicalDevices(instance_, &n, &phys_) < 0 || n == 0) {
        logf("vk: no device");
        return false;
    }
    vkGetPhysicalDeviceMemoryProperties(phys_, &mem_props_);
    uint32_t qn = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(phys_, &qn, NULL);
    std::vector<VkQueueFamilyProperties> qf(qn ? qn : 1);
    if (qn) vkGetPhysicalDeviceQueueFamilyProperties(phys_, &qn, &qf[0]);
    family_ = 0;
    for (uint32_t i = 0; i < qn; ++i)
        if (qf[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
            family_ = i;
            break;
        }
    float prio = 1.0f;
    VkDeviceQueueCreateInfo qi;
    memset(&qi, 0, sizeof(qi));
    qi.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    qi.queueFamilyIndex = family_;
    qi.queueCount = 1;
    qi.pQueuePriorities = &prio;
    const char* dexts[1] = { VK_KHR_SWAPCHAIN_EXTENSION_NAME };
    VkDeviceCreateInfo dci;
    memset(&dci, 0, sizeof(dci));
    dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qi;
    dci.enabledExtensionCount = 1;
    dci.ppEnabledExtensionNames = dexts;
    if (!vk(vkCreateDevice(phys_, &dci, NULL, &dev_), "vkCreateDevice")) return false;
    vkGetDeviceQueue(dev_, family_, 0, &queue_);

    // The display plane's swapchain at 1280x720, FIFO (vsync).
    uint32_t dn = 0;
    if (vkGetPhysicalDeviceDisplayPropertiesKHR(phys_, &dn, NULL) != VK_SUCCESS || !dn) return false;
    std::vector<VkDisplayPropertiesKHR> displays(dn);
    vkGetPhysicalDeviceDisplayPropertiesKHR(phys_, &dn, &displays[0]);
    uint32_t mn = 0;
    vkGetDisplayModePropertiesKHR(phys_, displays[0].display, &mn, NULL);
    if (!mn) return false;
    std::vector<VkDisplayModePropertiesKHR> modes(mn);
    vkGetDisplayModePropertiesKHR(phys_, displays[0].display, &mn, &modes[0]);
    VkDisplaySurfaceCreateInfoKHR sci;
    memset(&sci, 0, sizeof(sci));
    sci.sType = VK_STRUCTURE_TYPE_DISPLAY_SURFACE_CREATE_INFO_KHR;
    sci.displayMode = modes[0].displayMode;
    sci.transform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    sci.globalAlpha = 1.0f;
    sci.alphaMode = VK_DISPLAY_PLANE_ALPHA_OPAQUE_BIT_KHR;
    sci.imageExtent = modes[0].parameters.visibleRegion;
    if (!vk(vkCreateDisplayPlaneSurfaceKHR(instance_, &sci, NULL, &surface_), "vkCreateDisplayPlaneSurfaceKHR")) return false;
    VkSurfaceCapabilitiesKHR caps;
    vkGetPhysicalDeviceSurfaceCapabilitiesKHR(phys_, surface_, &caps);
    VkSwapchainCreateInfoKHR swci;
    memset(&swci, 0, sizeof(swci));
    swci.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
    swci.surface = surface_;
    swci.minImageCount = caps.minImageCount > 2 ? caps.minImageCount : 2;
    swci.imageFormat = TARGET_FORMAT;
    swci.imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    swci.imageExtent.width = W;
    swci.imageExtent.height = H;
    swci.imageArrayLayers = 1;
    swci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    swci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    swci.preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    swci.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    swci.presentMode = VK_PRESENT_MODE_FIFO_KHR;
    swci.clipped = VK_TRUE;
    if (!vk(vkCreateSwapchainKHR(dev_, &swci, NULL, &swapchain_), "vkCreateSwapchainKHR")) return false;
    uint32_t count = 0;
    vkGetSwapchainImagesKHR(dev_, swapchain_, &count, NULL);
    images_.resize(count);
    vkGetSwapchainImagesKHR(dev_, swapchain_, &count, &images_[0]);

    // The sprite masks' stencil: a D24S8 target beside the colour (vulkan4xenon
    // keeps it in eDRAM, where both fit at 1280x720 and one sample).
    VkImageCreateInfo dii;
    memset(&dii, 0, sizeof(dii));
    dii.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    dii.imageType = VK_IMAGE_TYPE_2D;
    dii.format = DEPTH_FORMAT;
    dii.extent.width = W;
    dii.extent.height = H;
    dii.extent.depth = 1;
    dii.mipLevels = 1;
    dii.arrayLayers = 1;
    dii.samples = VK_SAMPLE_COUNT_1_BIT;
    dii.tiling = VK_IMAGE_TILING_OPTIMAL;
    dii.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    dii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (!vk(vkCreateImage(dev_, &dii, NULL, &depth_image_), "vkCreateImage (stencil)")) return false;
    VkMemoryRequirements dreq;
    vkGetImageMemoryRequirements(dev_, depth_image_, &dreq);
    VkMemoryAllocateInfo dai;
    memset(&dai, 0, sizeof(dai));
    dai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    dai.allocationSize = dreq.size;
    dai.memoryTypeIndex = memory_type(dreq.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (!vk(vkAllocateMemory(dev_, &dai, NULL, &depth_mem_), "vkAllocateMemory (stencil)")) return false;
    vkBindImageMemory(dev_, depth_image_, depth_mem_, 0);
    VkImageViewCreateInfo dvi;
    memset(&dvi, 0, sizeof(dvi));
    dvi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    dvi.image = depth_image_;
    dvi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    dvi.format = DEPTH_FORMAT;
    dvi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
    dvi.subresourceRange.levelCount = 1;
    dvi.subresourceRange.layerCount = 1;
    if (!vk(vkCreateImageView(dev_, &dvi, NULL, &depth_view_), "vkCreateImageView (stencil)")) return false;

    // One render pass: the swapchain image, cleared, then presented; the
    // stencil cleared with it and not kept.
    VkAttachmentDescription att[2];
    memset(att, 0, sizeof(att));
    VkAttachmentDescription& a = att[0];
    a.format = TARGET_FORMAT;
    a.samples = VK_SAMPLE_COUNT_1_BIT;
    a.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    a.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    a.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    a.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    a.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    a.finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    att[1].format = DEPTH_FORMAT;
    att[1].samples = VK_SAMPLE_COUNT_1_BIT;
    att[1].loadOp = att[1].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    att[1].storeOp = att[1].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    att[1].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    att[1].finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    VkAttachmentReference ref = { 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
    VkAttachmentReference dref = { 1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL };
    VkSubpassDescription sub;
    memset(&sub, 0, sizeof(sub));
    sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sub.colorAttachmentCount = 1;
    sub.pColorAttachments = &ref;
    sub.pDepthStencilAttachment = &dref;
    VkRenderPassCreateInfo rpi;
    memset(&rpi, 0, sizeof(rpi));
    rpi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
    rpi.attachmentCount = 2;
    rpi.pAttachments = att;
    rpi.subpassCount = 1;
    rpi.pSubpasses = &sub;
    if (!vk(vkCreateRenderPass(dev_, &rpi, NULL, &pass_), "vkCreateRenderPass")) return false;
    // The screen once more after a render texture's pass: what it held drawn back in.
    a.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    a.initialLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    if (!vk(vkCreateRenderPass(dev_, &rpi, NULL, &pass_load_), "vkCreateRenderPass (screen again)")) return false;
    // A render texture: the same attachments (every pipeline works in both),
    // cleared, then read by the passes after it.
    a.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    a.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    a.finalLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    VkSubpassDependency dep[2];
    memset(dep, 0, sizeof(dep));
    dep[0].srcSubpass = VK_SUBPASS_EXTERNAL;
    dep[0].dstSubpass = 0;
    dep[0].srcStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
    dep[0].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dep[0].srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
    dep[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    dep[1].srcSubpass = 0;
    dep[1].dstSubpass = VK_SUBPASS_EXTERNAL;
    dep[1].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dep[1].dstStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
    dep[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    dep[1].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    rpi.dependencyCount = 2;
    rpi.pDependencies = dep;
    if (!vk(vkCreateRenderPass(dev_, &rpi, NULL, &rt_pass_), "vkCreateRenderPass (render texture)")) return false;
    a.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    a.initialLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    if (!vk(vkCreateRenderPass(dev_, &rpi, NULL, &rt_pass_load_), "vkCreateRenderPass (render texture again)")) return false;
    // Half-float render textures: the same two in HDR_FORMAT.
    a.format = HDR_FORMAT;
    a.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    a.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (!vk(vkCreateRenderPass(dev_, &rpi, NULL, &rt_hdr_pass_), "vkCreateRenderPass (half-float render texture)")) return false;
    a.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    a.initialLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    if (!vk(vkCreateRenderPass(dev_, &rpi, NULL, &rt_hdr_pass_load_), "vkCreateRenderPass (half-float render texture again)"))
        return false;
    a.format = TARGET_FORMAT;
    views_.resize(count);
    fbs_.resize(count);
    for (uint32_t i = 0; i < count; ++i) {
        VkImageViewCreateInfo vi;
        memset(&vi, 0, sizeof(vi));
        vi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        vi.image = images_[i];
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vi.format = TARGET_FORMAT;
        vi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        vi.subresourceRange.levelCount = 1;
        vi.subresourceRange.layerCount = 1;
        if (!vk(vkCreateImageView(dev_, &vi, NULL, &views_[i]), "vkCreateImageView")) return false;
        VkImageView fbv[2] = { views_[i], depth_view_ };
        VkFramebufferCreateInfo fi;
        memset(&fi, 0, sizeof(fi));
        fi.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
        fi.renderPass = pass_;
        fi.attachmentCount = 2;
        fi.pAttachments = fbv;
        fi.width = W;
        fi.height = H;
        fi.layers = 1;
        if (!vk(vkCreateFramebuffer(dev_, &fi, NULL, &fbs_[i]), "vkCreateFramebuffer")) return false;
    }

    VkCommandPoolCreateInfo pci;
    memset(&pci, 0, sizeof(pci));
    pci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pci.queueFamilyIndex = family_;
    if (!vk(vkCreateCommandPool(dev_, &pci, NULL, &pool_), "vkCreateCommandPool")) return false;
    VkCommandBufferAllocateInfo cai;
    memset(&cai, 0, sizeof(cai));
    cai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cai.commandPool = pool_;
    cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cai.commandBufferCount = 1;
    VkFenceCreateInfo fci;
    memset(&fci, 0, sizeof(fci));
    fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    fci.flags = VK_FENCE_CREATE_SIGNALED_BIT;
    VkSemaphoreCreateInfo semi;
    memset(&semi, 0, sizeof(semi));
    semi.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
    for (int i = 0; i < FRAMES; ++i) {
        if (!vk(vkAllocateCommandBuffers(dev_, &cai, &frames_[i].cmd), "vkAllocateCommandBuffers")) return false;
        vkCreateFence(dev_, &fci, NULL, &frames_[i].fence);
        vkCreateSemaphore(dev_, &semi, NULL, &frames_[i].acquired);
        vkCreateSemaphore(dev_, &semi, NULL, &frames_[i].rendered);
        VkQueryPoolCreateInfo qci;
        memset(&qci, 0, sizeof(qci));
        qci.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
        qci.queryType = VK_QUERY_TYPE_TIMESTAMP;
        qci.queryCount = QSLOTS;
        frames_[i].queries = VK_NULL_HANDLE;
        frames_[i].query_count = 0;
        if (vkCreateQueryPool(dev_, &qci, NULL, &frames_[i].queries) != VK_SUCCESS) frames_[i].queries = VK_NULL_HANDLE;
    }
    if (!vk(vkAllocateCommandBuffers(dev_, &cai, &upload_cmd_), "vkAllocateCommandBuffers")) return false;
    fci.flags = 0;
    vkCreateFence(dev_, &fci, NULL, &upload_fence_);

    VkDescriptorSetLayoutBinding b;
    memset(&b, 0, sizeof(b));
    b.binding = 0;
    b.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    b.descriptorCount = 1;
    b.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    VkDescriptorSetLayoutCreateInfo li;
    memset(&li, 0, sizeof(li));
    li.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    li.bindingCount = 1;
    li.pBindings = &b;
    if (!vk(vkCreateDescriptorSetLayout(dev_, &li, NULL, &set_layout_), "vkCreateDescriptorSetLayout")) return false;
    VkPushConstantRange push;
    push.stageFlags = VK_SHADER_STAGE_VERTEX_BIT;
    push.offset = 0;
    push.size = 16;
    VkPipelineLayoutCreateInfo pli;
    memset(&pli, 0, sizeof(pli));
    pli.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    pli.setLayoutCount = 1;
    pli.pSetLayouts = &set_layout_;
    pli.pushConstantRangeCount = 1;
    pli.pPushConstantRanges = &push;
    if (!vk(vkCreatePipelineLayout(dev_, &pli, NULL, &pipe_layout_), "vkCreatePipelineLayout")) return false;
    VkDescriptorSetLayout three[3] = { set_layout_, set_layout_, set_layout_ };
    VkPushConstantRange ray_push[2];
    ray_push[0] = push;
    ray_push[1].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    ray_push[1].offset = 16;
    ray_push[1].size = 16;
    pli.setLayoutCount = 3;
    pli.pSetLayouts = three;
    pli.pushConstantRangeCount = 2;
    pli.pPushConstantRanges = ray_push;
    if (!vk(vkCreatePipelineLayout(dev_, &pli, NULL, &ray_layout_), "vkCreatePipelineLayout (light ray)")) return false;
    ray_push[1].size = 48;
    pli.setLayoutCount = 2;
    if (!vk(vkCreatePipelineLayout(dev_, &pli, NULL, &fx_layout_), "vkCreatePipelineLayout (effects)")) return false;
    pli.setLayoutCount = 3;
    if (!vk(vkCreatePipelineLayout(dev_, &pli, NULL, &fx3_layout_), "vkCreatePipelineLayout (uber)")) return false;
    VkDescriptorPoolSize ps;
    ps.type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    ps.descriptorCount = 4096;
    VkDescriptorPoolCreateInfo dpi;
    memset(&dpi, 0, sizeof(dpi));
    dpi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    dpi.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
    dpi.maxSets = 4096;
    dpi.poolSizeCount = 1;
    dpi.pPoolSizes = &ps;
    if (!vk(vkCreateDescriptorPool(dev_, &dpi, NULL, &desc_pool_), "vkCreateDescriptorPool")) return false;
    VkSamplerCreateInfo smi;
    memset(&smi, 0, sizeof(smi));
    smi.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    smi.magFilter = smi.minFilter = VK_FILTER_LINEAR;
    smi.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    smi.addressModeU = smi.addressModeV = smi.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    if (!vk(vkCreateSampler(dev_, &smi, NULL, &sampler_), "vkCreateSampler")) return false;
    smi.magFilter = smi.minFilter = VK_FILTER_NEAREST;
    if (!vk(vkCreateSampler(dev_, &smi, NULL, &nearest_), "vkCreateSampler (nearest)")) return false;

    VkShaderModule vert = module(ch360_vert_spirv, CH360_VERT_SPIRV_BYTES);
    frags_[MODE_SPRITE] = module(sprite_frag_spirv, SPRITE_FRAG_SPIRV_BYTES);
    frags_[MODE_SCREEN] = module(screen_frag_spirv, SCREEN_FRAG_SPIRV_BYTES);
    frags_[MODE_MULTIPLY] = module(multiply_frag_spirv, MULTIPLY_FRAG_SPIRV_BYTES);
    frags_[MODE_OVERLAY] = module(overlay_frag_spirv, OVERLAY_FRAG_SPIRV_BYTES);
    frags_[MODE_SDF] = module(sdf_frag_spirv, SDF_FRAG_SPIRV_BYTES);
    frags_[MODE_COLOROVERLAY] = module(coloroverlay_frag_spirv, COLOROVERLAY_FRAG_SPIRV_BYTES);
    frags_[MODE_LIGHTRAY] = module(lightray_frag_spirv, LIGHTRAY_FRAG_SPIRV_BYTES);
    frags_[MODE_KNIGHT] = module(knightglow_frag_spirv, KNIGHTGLOW_FRAG_SPIRV_BYTES);
    frags_[MODE_DARK] = module(darkness_frag_spirv, DARKNESS_FRAG_SPIRV_BYTES);
    frags_[MODE_BLURSPRITE] = module(blursprite_frag_spirv, BLURSPRITE_FRAG_SPIRV_BYTES);
    frags_[MODE_COPY] = module(copy_frag_spirv, COPY_FRAG_SPIRV_BYTES);
    frags_[MODE_DOWN4] = module(down4_frag_spirv, DOWN4_FRAG_SPIRV_BYTES);
    frags_[MODE_BLUR7] = module(blur7_frag_spirv, BLUR7_FRAG_SPIRV_BYTES);
    frags_[MODE_BLUR7G] = module(blur7g_frag_spirv, BLUR7G_FRAG_SPIRV_BYTES);
    frags_[MODE_TWOSTRIP] = module(twostrip_frag_spirv, TWOSTRIP_FRAG_SPIRV_BYTES);
    frags_[MODE_BW] = module(bw_frag_spirv, BW_FRAG_SPIRV_BYTES);
    frags_[MODE_GRAIN] = module(filmgrain_frag_spirv, FILMGRAIN_FRAG_SPIRV_BYTES);
    frags_[MODE_BLUR7A] = module(blur7a_frag_spirv, BLUR7A_FRAG_SPIRV_BYTES);
    frags_[MODE_BLOOM_PRE] = module(bloom_pre_frag_spirv, BLOOM_PRE_FRAG_SPIRV_BYTES);
    frags_[MODE_BLOOM_DOWN] = module(bloom_down_frag_spirv, BLOOM_DOWN_FRAG_SPIRV_BYTES);
    frags_[MODE_BLOOM_UP] = module(bloom_up_frag_spirv, BLOOM_UP_FRAG_SPIRV_BYTES);
    frags_[MODE_DOF_COC] = module(dof_coc_frag_spirv, DOF_COC_FRAG_SPIRV_BYTES);
    frags_[MODE_DOF_PRE] = module(dof_pre_frag_spirv, DOF_PRE_FRAG_SPIRV_BYTES);
    frags_[MODE_BOKEH_M] = module(bokeh_m_frag_spirv, BOKEH_M_FRAG_SPIRV_BYTES);
    frags_[MODE_BOKEH_L] = module(bokeh_l_frag_spirv, BOKEH_L_FRAG_SPIRV_BYTES);
    frags_[MODE_DOF_POST] = module(dof_post_frag_spirv, DOF_POST_FRAG_SPIRV_BYTES);
    frags_[MODE_UBER] = module(uber_frag_spirv, UBER_FRAG_SPIRV_BYTES);
    frags_[MODE_BOKEH_S] = module(bokeh_s_frag_spirv, BOKEH_S_FRAG_SPIRV_BYTES);
    frags_[MODE_BOKEH_XL] = module(bokeh_xl_frag_spirv, BOKEH_XL_FRAG_SPIRV_BYTES);
    pass_frags_[PF_SPRITE] = frags_[MODE_SPRITE];
    pass_frags_[PF_INV] = module(am_inv_frag_spirv, AM_INV_FRAG_SPIRV_BYTES);
    pass_frags_[PF_STRAIGHT] = module(am_straight_frag_spirv, AM_STRAIGHT_FRAG_SPIRV_BYTES);
    pass_frags_[PF_SQ] = module(am_sq_frag_spirv, AM_SQ_FRAG_SPIRV_BYTES);
    pass_frags_[PF_A] = module(am_a_frag_spirv, AM_A_FRAG_SPIRV_BYTES);
    pass_frags_[PF_CLEAR] = module(am_clear_frag_spirv, AM_CLEAR_FRAG_SPIRV_BYTES);
    pass_frags_[PF_SCREEN] = module(am_screen_frag_spirv, AM_SCREEN_FRAG_SPIRV_BYTES);
    pass_frags_[PF_STENCIL] = module(stencilmask_frag_spirv, STENCILMASK_FRAG_SPIRV_BYTES);
    pass_frags_[PF_BLENDK] = module(blendk_frag_spirv, BLENDK_FRAG_SPIRV_BYTES);
    pass_frags_[PF_BLENDM] = module(blendm_frag_spirv, BLENDM_FRAG_SPIRV_BYTES);
    pass_frags_[PF_BLENDN] = module(blendn_frag_spirv, BLENDN_FRAG_SPIRV_BYTES);
    pass_frags_[PF_MONO] = module(mono_frag_spirv, MONO_FRAG_SPIRV_BYTES);
    pass_frags_[PF_BAND] = module(band_frag_spirv, BAND_FRAG_SPIRV_BYTES);
    pass_frags_[PF_CAPPED] = module(capped_frag_spirv, CAPPED_FRAG_SPIRV_BYTES);
    pass_frags_[PF_HONEY] = module(honey_frag_spirv, HONEY_FRAG_SPIRV_BYTES);
    pass_frags_[PF_ICE] = module(ice_frag_spirv, ICE_FRAG_SPIRV_BYTES);
    pass_frags_[PF_GRABOVL] = module(grabovl_frag_spirv, GRABOVL_FRAG_SPIRV_BYTES);
    pass_frags_[PF_IGNORE] = module(ignore_frag_spirv, IGNORE_FRAG_SPIRV_BYTES);
    pass_frags_[PF_MULFB] = module(mulfb_frag_spirv, MULFB_FRAG_SPIRV_BYTES);
    pass_frags_[PF_KITCHEN] = module(kitchen_frag_spirv, KITCHEN_FRAG_SPIRV_BYTES);
    pass_frags_[PF_TMP] = module(tmp_frag_spirv, TMP_FRAG_SPIRV_BYTES);
    pass_frags_[PF_CHALICE] = module(chalice_frag_spirv, CHALICE_FRAG_SPIRV_BYTES);
    mask_frag_ = module(mask_frag_spirv, MASK_FRAG_SPIRV_BYTES);
    vert_ = vert;
    memset(pipes_, 0, sizeof(pipes_));
    memset(hdr_pipes_, 0, sizeof(hdr_pipes_));
    // The sprites' pipelines now; the effects' when first drawn.
    for (int i = 0; i < FIRST_FX; ++i)
        if (!pipeline(i, STENCIL_NONE)) return false;
    for (int s = 0; s < 2; ++s)
        if (!(mask_pipes_[s] = make_pipeline(mask_frag_, pipe_layout_, STENCIL_ADD + s))) return false;
    void* vm = NULL;
    if (!make_buffer(&vbuf_, &vmem_, &vm, VERTEX_RING * FRAMES, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT)) return false;
    vmap_ = (unsigned char*)vm;
    void* rm = NULL;
    if (!make_buffer(&ring_buf_, &ring_mem_, &rm, STAGING_RING, VK_BUFFER_USAGE_TRANSFER_SRC_BIT)) return false;
    ring_map_ = (unsigned char*)rm;
    ring_used_ = 0;
    logf("vk: staging in %s memory", staging_cached_ ? "cached" : "write-combined");
    bounce_.resize(256 * 1024);
    unsigned char px[4] = { 255, 255, 255, 255 };
    if (!upload(white_, TARGET_FORMAT, 1, 1, px, 4)) return false;
    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(phys_, &props);
    logf("vk: %s, %dx%d, %u swapchain images", props.deviceName, W, H, count);
    ts_period_ms_ = props.limits.timestampPeriod * 1e-6;
    logf("vk: GPU time stamps %s (%.3f ns a tick, every 4th frame)", frames_[0].queries ? "on" : "unavailable", props.limits.timestampPeriod);
    return true;
}

// A mode's pipeline with a stencil test, made the first time a frame asks for it; into a half-float target (hdr), the
// blits' alone, unstenciled (Xenos's float targets don't blend; nothing else draws into one).
VkPipeline Renderer::pipeline(int mode, int stencil, bool hdr) {
    VkPipelineLayout layout = mode == MODE_LIGHTRAY ? ray_layout_ : mode == MODE_UBER ? fx3_layout_
                            : mode >= FIRST_FX ? fx_layout_ : pipe_layout_;
    if (hdr) {
        if (mode < FIRST_BLIT || stencil != STENCIL_NONE) return VK_NULL_HANDLE;
        if (!hdr_pipes_[mode]) hdr_pipes_[mode] = make_pipeline(frags_[mode], layout, STENCIL_NONE, BLEND_REPLACE, 1, rt_hdr_pass_);
        return hdr_pipes_[mode];
    }
    if (!pipes_[mode][stencil])
        pipes_[mode][stencil] = make_pipeline(frags_[mode], layout, stencil, mode >= FIRST_BLIT ? BLEND_REPLACE : BLEND_PREMUL);
    return pipes_[mode][stencil];
}

// A pass of the game's blend and mask shaders: its pipeline, made on first use
// (the effects' layout: their programs read one texture and at most p0).
VkPipeline Renderer::pass_pipeline(const FxPass& p) {
    unsigned key = (unsigned)p.frag | ((unsigned)p.blend << 8) | ((unsigned)p.stencil << 16) | ((unsigned)p.ref << 24);
    std::map<unsigned, VkPipeline>::iterator i = pass_pipes_.find(key);
    if (i != pass_pipes_.end()) return i->second;
    VkPipeline pipe = make_pipeline(pass_frags_[p.frag], fx_layout_, p.stencil, p.blend, p.ref);
    pass_pipes_[key] = pipe;
    return pipe;
}

// stencil: STENCIL_NONE; STENCIL_INSIDE/OUTSIDE draw where the stencil is 1 or
// more / 0 (Unity's sprite mask interaction: reference 1, LessEqual / Greater);
// STENCIL_ADD/REMOVE add or take away one where the shader keeps the pixel,
// writing no colour (Unity's sprite mask: IncrSat / DecrSat); STENCIL_WRITE
// writes ref, STENCIL_EQUAL draws where the stencil is ref (the game's stencil
// masks). blend: premultiplied over, a blit's replace (Unity's Blend One
// Zero), or one of the game's blend and mask shaders' states.
VkPipeline Renderer::make_pipeline(VkShaderModule frag, VkPipelineLayout layout, int stencil, int blend, int ref, VkRenderPass rp) {
    VkPipelineShaderStageCreateInfo st[2];
    memset(st, 0, sizeof(st));
    st[0].sType = st[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    st[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    st[0].module = vert_;
    st[0].pName = "main";
    st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    st[1].module = frag;
    st[1].pName = "main";
    // ch360_vertex: position and uv as floats, the colour and blend colour 8 bits each by address.
    VkVertexInputBindingDescription vb = { 0, (uint32_t)sizeof(ch360_vertex), VK_VERTEX_INPUT_RATE_VERTEX };
    VkVertexInputAttributeDescription va[4] = { { 0, 0, VK_FORMAT_R32G32_SFLOAT, 0 },
                                                { 1, 0, VK_FORMAT_R8G8B8A8_UNORM, 16 },
                                                { 2, 0, VK_FORMAT_R32G32_SFLOAT, 8 },
                                                { 3, 0, VK_FORMAT_R8G8B8A8_UNORM, 20 } };
    VkPipelineVertexInputStateCreateInfo vi;
    memset(&vi, 0, sizeof(vi));
    vi.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
    vi.vertexBindingDescriptionCount = 1;
    vi.pVertexBindingDescriptions = &vb;
    vi.vertexAttributeDescriptionCount = 4;
    vi.pVertexAttributeDescriptions = va;
    VkPipelineInputAssemblyStateCreateInfo ia;
    memset(&ia, 0, sizeof(ia));
    ia.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo vps;
    memset(&vps, 0, sizeof(vps));
    vps.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    vps.viewportCount = 1;
    vps.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo rs;
    memset(&rs, 0, sizeof(rs));
    rs.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = VK_CULL_MODE_NONE;
    rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    rs.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo ms;
    memset(&ms, 0, sizeof(ms));
    ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    // Premultiplied alpha over: the shaders output colour * alpha.
    VkPipelineColorBlendAttachmentState ba;
    memset(&ba, 0, sizeof(ba));
    ba.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    ba.blendEnable = VK_TRUE;
    ba.colorBlendOp = ba.alphaBlendOp = VK_BLEND_OP_ADD;
    ba.srcColorBlendFactor = ba.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
    ba.dstColorBlendFactor = ba.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    const VkBlendFactor ZERO = VK_BLEND_FACTOR_ZERO, ONE = VK_BLEND_FACTOR_ONE, DA = VK_BLEND_FACTOR_DST_ALPHA,
                        IDA = VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
    switch (blend) {
    case BLEND_REPLACE: ba.blendEnable = VK_FALSE; break;
    // Alpha alone, replaced (AlphaMask, AlphaMaskClearer), or worn away (AlphaMasked's first pass).
    case BLEND_MASK_WRITE: ba.srcColorBlendFactor = ZERO; ba.dstColorBlendFactor = ONE; ba.srcAlphaBlendFactor = ONE; ba.dstAlphaBlendFactor = ZERO; break;
    case BLEND_MASKED0: ba.srcColorBlendFactor = ZERO; ba.dstColorBlendFactor = ONE; ba.srcAlphaBlendFactor = IDA; ba.dstAlphaBlendFactor = ONE; break;
    // Colour by the target's alpha, alpha kept.
    case BLEND_MASKED1: ba.srcColorBlendFactor = IDA; ba.dstColorBlendFactor = DA; ba.srcAlphaBlendFactor = ZERO; ba.dstAlphaBlendFactor = ONE; break;
    case BLEND_REV_DA: case BLEND_ADD_DA: case BLEND_REV_IDA: case BLEND_ADD_IDA:
        ba.srcColorBlendFactor = blend == BLEND_REV_DA || blend == BLEND_ADD_DA ? DA : IDA;
        ba.dstColorBlendFactor = ONE;
        ba.colorBlendOp = blend == BLEND_REV_DA || blend == BLEND_REV_IDA ? VK_BLEND_OP_REVERSE_SUBTRACT : VK_BLEND_OP_ADD;
        ba.srcAlphaBlendFactor = ZERO;
        ba.dstAlphaBlendFactor = ONE;
        break;
    case BLEND_NO_COLOR: ba.colorWriteMask = 0; break;
    // The target times the colour; plus it (alpha as Unity's SrcAlpha blend); less it.
    case BLEND_MUL: ba.srcColorBlendFactor = ZERO; ba.dstColorBlendFactor = VK_BLEND_FACTOR_SRC_COLOR; ba.srcAlphaBlendFactor = ZERO; ba.dstAlphaBlendFactor = ONE; break;
    case BLEND_ADD_LIT: ba.srcColorBlendFactor = ONE; ba.dstColorBlendFactor = ONE; ba.srcAlphaBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA; break;
    case BLEND_REV_SUB:
        ba.srcColorBlendFactor = ONE; ba.dstColorBlendFactor = ONE; ba.colorBlendOp = VK_BLEND_OP_REVERSE_SUBTRACT;
        ba.srcAlphaBlendFactor = ZERO; ba.dstAlphaBlendFactor = ONE;
        break;
    // Unity's Blend Zero SrcColor (the target times the colour, alpha times alpha); Blend One OneMinusSrcColor
    // (screen: the colour plus the target times one less it), with the target's alpha kept (ColorMask RGB).
    case BLEND_MULTIPLY: ba.srcColorBlendFactor = ba.srcAlphaBlendFactor = ZERO; ba.dstColorBlendFactor = VK_BLEND_FACTOR_SRC_COLOR; ba.dstAlphaBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA; break;
    case BLEND_SCREEN: ba.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR; break;
    case BLEND_SCREEN_RGB: ba.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR; ba.srcAlphaBlendFactor = ZERO; ba.dstAlphaBlendFactor = ONE; break;
    default: break;
    }
    VkPipelineColorBlendStateCreateInfo cb;
    memset(&cb, 0, sizeof(cb));
    cb.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    cb.attachmentCount = 1;
    cb.pAttachments = &ba;
    if (stencil == STENCIL_ADD || stencil == STENCIL_REMOVE) ba.colorWriteMask = 0;
    VkPipelineDepthStencilStateCreateInfo dss;
    memset(&dss, 0, sizeof(dss));
    dss.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
    dss.depthCompareOp = VK_COMPARE_OP_ALWAYS;
    if (stencil != STENCIL_NONE) {
        VkStencilOpState so;
        memset(&so, 0, sizeof(so));
        so.failOp = so.depthFailOp = VK_STENCIL_OP_KEEP;
        so.passOp = stencil == STENCIL_ADD ? VK_STENCIL_OP_INCREMENT_AND_CLAMP
                  : stencil == STENCIL_REMOVE ? VK_STENCIL_OP_DECREMENT_AND_CLAMP
                  : stencil == STENCIL_WRITE ? VK_STENCIL_OP_REPLACE : VK_STENCIL_OP_KEEP;
        so.compareOp = stencil == STENCIL_INSIDE ? VK_COMPARE_OP_LESS_OR_EQUAL
                     : stencil == STENCIL_OUTSIDE || stencil == STENCIL_GREATER ? VK_COMPARE_OP_GREATER
                     : stencil == STENCIL_EQUAL ? VK_COMPARE_OP_EQUAL : VK_COMPARE_OP_ALWAYS;
        so.compareMask = 0xFF;
        so.writeMask = stencil == STENCIL_ADD || stencil == STENCIL_REMOVE || stencil == STENCIL_WRITE ? 0xFF : 0;
        so.reference = (uint32_t)ref;
        dss.stencilTestEnable = VK_TRUE;
        dss.front = dss.back = so;
    }
    VkDynamicState dyn[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
    VkPipelineDynamicStateCreateInfo ds;
    memset(&ds, 0, sizeof(ds));
    ds.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
    ds.dynamicStateCount = 2;
    ds.pDynamicStates = dyn;
    VkGraphicsPipelineCreateInfo ci;
    memset(&ci, 0, sizeof(ci));
    ci.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    ci.stageCount = 2;
    ci.pStages = st;
    ci.pVertexInputState = &vi;
    ci.pInputAssemblyState = &ia;
    ci.pViewportState = &vps;
    ci.pRasterizationState = &rs;
    ci.pMultisampleState = &ms;
    ci.pColorBlendState = &cb;
    ci.pDepthStencilState = &dss;
    ci.pDynamicState = &ds;
    ci.layout = layout;
    ci.renderPass = rp ? rp : pass_;
    VkPipeline p = VK_NULL_HANDLE;
    vk(vkCreateGraphicsPipelines(dev_, VK_NULL_HANDLE, 1, &ci, NULL, &p), "vkCreateGraphicsPipelines");
    return p;
}

// A texture's image, memory, view and descriptor set. Room comes first from
// textures not drawn lately: down to the budget, then above the memory floor,
// then once more if the allocation still fails.
bool Renderer::make_image(Tex& t, VkFormat format, int w, int h, VkImageUsageFlags usage) {
    // In use from now: making room below must not take this texture's own
    // image (never drawn, it was the oldest; the sixth run crashed so).
    t.last_used = frame_no_;
    VkImageCreateInfo ci;
    memset(&ci, 0, sizeof(ci));
    ci.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = format;
    ci.extent.width = (uint32_t)w;
    ci.extent.height = (uint32_t)h;
    ci.extent.depth = 1;
    ci.mipLevels = 1;
    ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = usage;
    ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (!vk(vkCreateImage(dev_, &ci, NULL, &t.image), "vkCreateImage")) {
        t.image = VK_NULL_HANDLE;
        return false;
    }
    VkMemoryRequirements req;
    vkGetImageMemoryRequirements(dev_, t.image, &req);
    size_t size = (size_t)req.size;
    if (texture_bytes_ + size > TEXTURE_BUDGET) release_unused(texture_bytes_ + size - TEXTURE_BUDGET);
    unsigned free_mb, total_mb;
    memory_mb(&free_mb, &total_mb);
    unsigned need_mb = MEMORY_FLOOR_MB + (unsigned)(size >> 20) + 1;
    if (free_mb < need_mb) {
        size_t want = (size_t)(need_mb - free_mb) << 20;
        release_unused(want);
        memory_mb(&free_mb, &total_mb);
    }
    VkResult r = VK_ERROR_OUT_OF_DEVICE_MEMORY;
    if (free_mb >= need_mb) {
        VkMemoryAllocateInfo ai;
        memset(&ai, 0, sizeof(ai));
        ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        ai.allocationSize = req.size;
        ai.memoryTypeIndex = memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        r = vkAllocateMemory(dev_, &ai, NULL, &t.mem);
        if (r != VK_SUCCESS && release_unused(size * 2) > 0) r = vkAllocateMemory(dev_, &ai, NULL, &t.mem);
    }
    if (r != VK_SUCCESS) {
        logf("vk: no memory for a %dx%d texture (%u KB): %u MB free, textures %u MB", w, h, (unsigned)(size >> 10), free_mb,
             (unsigned)(texture_bytes_ >> 20));
        vkDestroyImage(dev_, t.image, NULL);
        t.image = VK_NULL_HANDLE;
        t.mem = VK_NULL_HANDLE;
        return false;
    }
    vkBindImageMemory(dev_, t.image, t.mem, 0);
    VkImageViewCreateInfo vi;
    memset(&vi, 0, sizeof(vi));
    vi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    vi.image = t.image;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = format;
    vi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    vi.subresourceRange.levelCount = 1;
    vi.subresourceRange.layerCount = 1;
    if (!vk(vkCreateImageView(dev_, &vi, NULL, &t.view), "vkCreateImageView")) {
        vkDestroyImage(dev_, t.image, NULL);
        vkFreeMemory(dev_, t.mem, NULL);
        t.image = VK_NULL_HANDLE;
        t.mem = VK_NULL_HANDLE;
        t.view = VK_NULL_HANDLE;
        return false;
    }
    VkDescriptorSetAllocateInfo sai;
    memset(&sai, 0, sizeof(sai));
    sai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    sai.descriptorPool = desc_pool_;
    sai.descriptorSetCount = 1;
    sai.pSetLayouts = &set_layout_;
    if (!vk(vkAllocateDescriptorSets(dev_, &sai, &t.set), "vkAllocateDescriptorSets")) {
        vkDestroyImageView(dev_, t.view, NULL);
        vkDestroyImage(dev_, t.image, NULL);
        vkFreeMemory(dev_, t.mem, NULL);
        t.image = VK_NULL_HANDLE;
        t.mem = VK_NULL_HANDLE;
        t.view = VK_NULL_HANDLE;
        t.set = VK_NULL_HANDLE;
        return false;
    }
    VkDescriptorImageInfo ii;
    ii.sampler = format == HDR_FORMAT ? nearest_ : sampler_;
    ii.imageView = t.view;
    ii.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    VkWriteDescriptorSet wd;
    memset(&wd, 0, sizeof(wd));
    wd.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    wd.dstSet = t.set;
    wd.descriptorCount = 1;
    wd.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    wd.pImageInfo = &ii;
    vkUpdateDescriptorSets(dev_, 1, &wd, 0, NULL);
    t.w = w;
    t.h = h;
    t.format = format;
    t.bytes = size;
    texture_bytes_ += t.bytes;
    // A reload earns credit only if the page had been drawn before it was let go: the read-ahead's and the warm start's
    // pages let go before anyone drew them earned it too, and kept themselves over pages in use (tools/readahead_sim.py, p6
    // against p0 over 51 levels' traces: 18 better, 3 a hitch worse with no more waiting).
    if (t.evicted && t.evicted_drawn && t.reloads < 255) ++t.reloads;
    t.evicted = false;
    t.evicted_drawn = false;
    t.drawn_since_load = false;
    return true;
}

// Uploads are recorded into one command buffer that runs before the frame's
// (the frame submits it and waits: scene loads, never the steady state), or
// sooner when the staging ring is full.
void Renderer::flush_uploads() {
    if (!upload_open_) return;
    Stage marker("vk: uploading textures");
    vkEndCommandBuffer(upload_cmd_);
    VkSubmitInfo si;
    memset(&si, 0, sizeof(si));
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &upload_cmd_;
    vkQueueSubmit(queue_, 1, &si, upload_fence_);
    vkWaitForFences(dev_, 1, &upload_fence_, VK_TRUE, ~(uint64_t)0);
    vkResetFences(dev_, 1, &upload_fence_);
    upload_open_ = false;
    for (size_t i = 0; i < staging_.size(); ++i) {
        vkDestroyBuffer(dev_, staging_[i].first, NULL);
        vkFreeMemory(dev_, staging_[i].second, NULL);
    }
    staging_.clear();
    ring_used_ = 0;
}

// Room for bytes of upload data: in the ring (run what it holds first if it
// is full), or a buffer of its own for data larger than the ring.
unsigned char* Renderer::staging(size_t bytes, VkBuffer* buf, VkDeviceSize* off) {
    size_t need = (bytes + 4095) & ~(size_t)4095;
    if (need <= STAGING_RING) {
        if (ring_used_ + need > STAGING_RING) flush_uploads();
        *buf = ring_buf_;
        *off = ring_used_;
        ring_used_ += need;
        return ring_map_ + *off;
    }
    flush_uploads();
    VkBuffer sb;
    VkDeviceMemory sm;
    void* map = NULL;
    if (!make_buffer(&sb, &sm, &map, bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT) &&
        (release_unused(bytes) == 0 || !make_buffer(&sb, &sm, &map, bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT)))
        return NULL;
    staging_.push_back(std::make_pair(sb, sm));
    *buf = sb;
    *off = 0;
    return (unsigned char*)map;
}

void Renderer::record_copy(Tex& t, VkBuffer buf, VkDeviceSize off) {
    if (!upload_open_) {
        VkCommandBufferBeginInfo bi;
        memset(&bi, 0, sizeof(bi));
        bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        vkResetCommandBuffer(upload_cmd_, 0);
        vkBeginCommandBuffer(upload_cmd_, &bi);
        upload_open_ = true;
    }
    VkImageMemoryBarrier bar;
    memset(&bar, 0, sizeof(bar));
    bar.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    bar.srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
    bar.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    bar.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    bar.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    bar.srcQueueFamilyIndex = bar.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bar.image = t.image;
    bar.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    bar.subresourceRange.levelCount = 1;
    bar.subresourceRange.layerCount = 1;
    vkCmdPipelineBarrier(upload_cmd_, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &bar);
    VkBufferImageCopy region;
    memset(&region, 0, sizeof(region));
    region.bufferOffset = off;
    region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    region.imageSubresource.layerCount = 1;
    region.imageExtent.width = (uint32_t)t.w;
    region.imageExtent.height = (uint32_t)t.h;
    region.imageExtent.depth = 1;
    vkCmdCopyBufferToImage(upload_cmd_, buf, t.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    bar.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    bar.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    bar.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    bar.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    vkCmdPipelineBarrier(upload_cmd_, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, NULL, 0,
                         NULL, 1, &bar);
    ++uploads;
}

bool Renderer::upload(Tex& t, VkFormat format, int w, int h, const unsigned char* data, size_t bytes) {
    if (t.image && (t.w != w || t.h != h || t.format != format)) destroy(t, false);
    if (!t.image && !make_image(t, format, w, h)) return false;
    VkBuffer buf;
    VkDeviceSize off;
    unsigned char* dst = staging(bytes, &buf, &off);
    if (!dst) return false;
    g_memcpy(dst, data, bytes);
    record_copy(t, buf, off);
    return true;
}

void Renderer::destroy(Tex& t, bool now) {
    if (!t.image) return;
    Garbage g = { t.image, t.mem, t.view, t.set, VK_NULL_HANDLE };
    if (now) {
        vkFreeDescriptorSets(dev_, desc_pool_, 1, &g.set);
        vkDestroyImageView(dev_, g.view, NULL);
        vkDestroyImage(dev_, g.image, NULL);
        vkFreeMemory(dev_, g.mem, NULL);
    } else {
        frames_[frame_].dead.push_back(g);
    }
    texture_bytes_ -= t.bytes;
    t.image = VK_NULL_HANDLE;
    t.mem = VK_NULL_HANDLE;
    t.view = VK_NULL_HANDLE;
    t.set = VK_NULL_HANDLE;
    t.bytes = 0;
}

Tex* Renderer::tex(int id) {
    if (id < 0 || id > 65535) return NULL;
    if ((size_t)id >= textures_.size()) textures_.resize((size_t)id + 1);
    return &textures_[(size_t)id];
}

// Pass 1: a texture an item draws, loaded (render textures are drawn this frame).
void Renderer::load_for(int id) {
    if (id < 0 || id >= CH360_RT_BASE) return;
    Tex* t = tex(id);
    if (t) {
        if (g_loader && !t->image && !t->failed && !t->key.empty() && t->waited_frame != frame_no_ && frame_no_ >= t->retry_at) {
            t->waited_frame = frame_no_;
            char why = t->loading ? 'r' : t->pre_wanted ? 'q' : t->evicted ? 'l' : 'n';
            if (t->loading) ++waits_.reading;          // asked ahead (or by an earlier frame), still being read
            else if (t->pre_wanted) ++waits_.queued;   // asked ahead, held back (no room or the rings full)
            else if (t->evicted) ++waits_.let_go;      // let go for room since it was last loaded
            else ++waits_.never;
            if (wait_info_.size() < 256) wait_info_.push_back(std::make_pair(id, why));
        }
        load(id, *t);
        t->last_used = frame_no_;
        t->drawn_frame = frame_no_;
        t->unused_pre = false;
        t->first_wanted = false;   // drawn: an ordinary page from here
        t->warm = false;
        if (t->image) t->drawn_since_load = true;
        // Drawn this frame: waited for (finish_waits) rather than drawn without it (the sixteenth run's
        // flicker: the logo, transitions, the onion's new pages); also when the in-flight cap kept it back.
        if (g_loader && (t->loading || (!t->image && !t->failed && !t->key.empty() && frame_no_ >= t->retry_at))) waiting_.push_back(id);
    }
}

// The texture an item samples: a converted or run-time one, or a render
// texture (NULL until something drew it).
Tex* Renderer::sampled(int id) {
    if (id < CH360_RT_BASE) return tex(id);
    std::map<unsigned, Target>::iterator i = targets_.find((unsigned)(id - CH360_RT_BASE));
    if (i == targets_.end() || !i->second.tex.image) return NULL;
    i->second.last_used = frame_no_;
    return &i->second.tex;
}

// Depth and stencil for a render texture's pass (eDRAM only; vulkan4xenon
// resolves no depth out): the screen's at its size, else one per size.
VkImageView Renderer::depth_for(int w, int h) {
    if (w == W && h == H) return depth_view_;
    std::map<std::pair<int, int>, DepthBuf>::iterator i = depths_.find(std::make_pair(w, h));
    if (i != depths_.end()) return i->second.view;
    DepthBuf d;
    memset(&d, 0, sizeof(d));
    VkImageCreateInfo ci;
    memset(&ci, 0, sizeof(ci));
    ci.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = DEPTH_FORMAT;
    ci.extent.width = (uint32_t)w;
    ci.extent.height = (uint32_t)h;
    ci.extent.depth = 1;
    ci.mipLevels = 1;
    ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (!vk(vkCreateImage(dev_, &ci, NULL, &d.image), "vkCreateImage (render texture stencil)")) return VK_NULL_HANDLE;
    VkMemoryRequirements req;
    vkGetImageMemoryRequirements(dev_, d.image, &req);
    VkMemoryAllocateInfo ai;
    memset(&ai, 0, sizeof(ai));
    ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (!vk(vkAllocateMemory(dev_, &ai, NULL, &d.mem), "vkAllocateMemory (render texture stencil)")) {
        vkDestroyImage(dev_, d.image, NULL);
        return VK_NULL_HANDLE;
    }
    vkBindImageMemory(dev_, d.image, d.mem, 0);
    VkImageViewCreateInfo vi;
    memset(&vi, 0, sizeof(vi));
    vi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    vi.image = d.image;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = DEPTH_FORMAT;
    vi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
    vi.subresourceRange.levelCount = 1;
    vi.subresourceRange.layerCount = 1;
    if (!vk(vkCreateImageView(dev_, &vi, NULL, &d.view), "vkCreateImageView (render texture stencil)")) {
        vkDestroyImage(dev_, d.image, NULL);
        vkFreeMemory(dev_, d.mem, NULL);
        return VK_NULL_HANDLE;
    }
    depths_[std::make_pair(w, h)] = d;
    return d.view;
}

// A render texture to draw into, made (or remade at a new size) on first use.
// Its memory counts against the texture budget.
Renderer::Target* Renderer::target(unsigned id, int w, int h, bool hdr) {
    if (w <= 0 || h <= 0 || w > 2048 || h > 2048) return NULL;
    Target& t = targets_[id];
    t.last_used = frame_no_;
    if (t.tex.image && (t.tex.w != w || t.tex.h != h || t.hdr != hdr)) destroy_target(t);
    if (t.tex.image) return &t;
    if (frame_no_ < t.tex.retry_at) return NULL;
    t.hdr = hdr;
    t.drawn = false;
    VkImageView depth = depth_for(w, h);
    if (!depth || !make_image(t.tex, hdr ? HDR_FORMAT : TARGET_FORMAT, w, h, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT)) {
        t.tex.retry_at = frame_no_ + 120;
        logf("vk: no memory for render texture %u (%dx%d)", id, w, h);
        return NULL;
    }
    VkImageView fbv[2] = { t.tex.view, depth };
    VkFramebufferCreateInfo fi;
    memset(&fi, 0, sizeof(fi));
    fi.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
    fi.renderPass = hdr ? rt_hdr_pass_ : rt_pass_;
    fi.attachmentCount = 2;
    fi.pAttachments = fbv;
    fi.width = (uint32_t)w;
    fi.height = (uint32_t)h;
    fi.layers = 1;
    if (!vk(vkCreateFramebuffer(dev_, &fi, NULL, &t.fb), "vkCreateFramebuffer (render texture)")) {
        destroy(t.tex, true);
        t.fb = VK_NULL_HANDLE;
        t.tex.retry_at = frame_no_ + 120;
        return NULL;
    }
    unsigned free_mb, total_mb;
    memory_mb(&free_mb, &total_mb);
    logf("vk: render texture %u, %dx%d%s; %u MB free, textures %u MB", id, w, h, hdr ? " (half floats)" : "", free_mb,
         (unsigned)(texture_bytes_ >> 20));
    return &t;
}

void Renderer::destroy_target(Target& t) {
    if (t.fb) {
        Garbage g = { VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE, t.fb };
        frames_[frame_].dead.push_back(g);
        t.fb = VK_NULL_HANDLE;
    }
    destroy(t.tex, false);
}

// Render textures not drawn or sampled for 300 frames (a scene left behind).
void Renderer::free_targets() {
    for (std::map<unsigned, Target>::iterator i = targets_.begin(); i != targets_.end();) {
        if (frame_no_ - i->second.last_used > 300) {
            destroy_target(i->second);
            targets_.erase(i++);
        } else {
            ++i;
        }
    }
}

void Renderer::texture_file(int id, const char* key) {
    Tex* t = tex(id);
    if (t) {
        if (t->key != key && !t->loading) forget_stored(*t);
        t->key = key;
        t->failed = false;
        // The film grain shows its 64 frames in turn, each every two seconds: evicted as the least
        // recently used, each came back from the USB drive a second later (the fifteenth run's map: texture
        // loads 4-8 ms a frame, 586 grain loads). Its 8 MB stay.
        t->pinned = strncmp(key, "bundles_tex_screen_fx_", 22) == 0;
    }
}

void Renderer::texture_pixels(int id, int w, int h, const unsigned char* bgra) {
    Tex* t = tex(id);
    if (t) {
        t->key.clear();
        upload(*t, TARGET_FORMAT, w, h, bgra, (size_t)w * h * 4);
    }
}

// A converted texture (tools/convert_console.py's .ctx, or a full-size
// sprite page of tools/cluster_console.py) on first use, from the texture
// pack (CTEX*.PAK, LZ4) decoded straight into staging when that is cached
// memory, else in pieces through a bounce buffer (the kernel's copies into
// the GPU's write-combined memory aren't safe: g_memcpy is). Without a pack,
// the loose ctex/XX/YYYYYYYY.CTX files. Out of memory, it is drawn without
// and tried again two seconds later.
void Renderer::load(int id, Tex& t) {
    if (t.image || t.failed || t.loading || t.key.empty() || frame_no_ < t.retry_at) return;
    if (ch360_ctex_pack >= 0) {
        load_packed(id, t);
        return;
    }
    char staged[12];
    ch360_staged_name(t.key.c_str(), t.key.size(), staged);
    std::string path = std::string("game:/GameData/ctex/") + staged + ".CTX";
    double t0 = now_ms();
    unsigned char head[28];
    int fd = open(path.c_str(), O_RDONLY);
    bool ok = fd >= 0 && read(fd, head, sizeof(head)) == (ssize_t)sizeof(head) && ch360_u32(head) == 0x31585443u;
    unsigned fmt = ok ? ch360_u32(head + 4) : 0, w = ok ? ch360_u32(head + 8) : 0, h = ok ? ch360_u32(head + 12) : 0,
             n = ok ? ch360_u32(head + 24) : 0;
    if (!ok || w == 0 || h == 0 || w > 8192 || h > 8192 || n == 0) {
        if (fd >= 0) close(fd);
        logf("texture %s (%s): missing or unreadable (run tools/convert_console.py, stage_console.py)", t.key.c_str(), path.c_str());
        t.failed = true;
        return;
    }
    VkFormat f = fmt == 1 ? VK_FORMAT_BC1_RGBA_UNORM_BLOCK : fmt == 2 ? VK_FORMAT_BC3_UNORM_BLOCK : TARGET_FORMAT;
    VkBuffer buf;
    VkDeviceSize off;
    unsigned char* dst = NULL;
    if (make_image(t, f, (int)w, (int)h)) {
        dst = staging(n, &buf, &off);
        if (!dst) destroy(t, true);
    }
    if (!dst) {
        close(fd);
        t.retry_at = frame_no_ + 120;
        logf("texture %s: no memory, drawn without it for now", t.key.c_str());
        return;
    }
    size_t got = 0;
    while (got < n) {
        size_t want = n - got < bounce_.size() ? n - got : bounce_.size();
        if (staging_cached_) want = n - got < (4u << 20) ? n - got : (4u << 20);
        ssize_t r = read(fd, staging_cached_ ? dst + got : &bounce_[0], want);
        if (r <= 0) break;
        if (!staging_cached_) g_memcpy(dst + got, &bounce_[0], (size_t)r);
        got += (size_t)r;
    }
    close(fd);
    if (got != n) {
        destroy(t, true);
        logf("texture %s: short file (%u of %u bytes)", path.c_str(), (unsigned)got, n);
        t.failed = true;
        return;
    }
    record_copy(t, buf, off);
    g_texture_bytes = texture_bytes_;
    if (loads_logged_ < 400) {
        ++loads_logged_;
        unsigned free_mb, total_mb;
        memory_mb(&free_mb, &total_mb);
        logf("texture %s: format %u, %ux%u, %u KB in %u ms; %u MB free, textures %u MB", t.key.c_str(), fmt, w, h, n >> 10,
             (unsigned)(now_ms() - t0), free_mb, (unsigned)(texture_bytes_ >> 20));
    }
}

void Renderer::start_loader() {
    load_jobs_ = 0;
    load_bytes_ = pre_bytes_ = 0;
    stored_bytes_ = 0;
    wait_ms_ = 0;
    hold_feed_ = false;
    memset(&waits_, 0, sizeof(waits_));
    waits_logged_ = 0;
    held_frame_ = 0;
    first_until_ = first_asked_ = first_read_ = first_room_pages_ = 0;
    first_bytes_ = 0;
    first_open_ = false;
    warm_rank_next_ = warm_asked_ = warm_read_ = warm_room_pages_ = 0;
    warm_gen_ = 1;
    scene_begin_frame_ = 0;
    scene_report_due_ = false;
    warm_bytes_ = 0;
    warm_open_ = warm_closed_ = false;
    without_items_ = without_named_ = 0;
    if (ch360_ctex_pack < 0) return;
    g_arena = (unsigned char*)malloc(LOAD_ARENA);
    if (g_arena) g_arena_free.push_back(std::make_pair((size_t)0, LOAD_ARENA));
    fill_asked_ = fill_kept_ = fill_dropped_ = 0;
    fill_open_ = false;
    g_stored_base = STORED_ARENA ? (unsigned char*)malloc(STORED_ARENA) : NULL;
    if (g_stored_base) {
        g_stored_free.push_back(std::make_pair((size_t)0, STORED_ARENA));
        logf("textures: %u MB kept for pages' stored bytes", (unsigned)(STORED_ARENA >> 20));
    }
    g_load_reader = ch360_pack_reader_new();
    if (!g_load_reader) return;
    ch360_pack_clock = now_ms;   // the loader's drive and decode times, per scene (HOST texture waits)
    pthread_t th;
    g_loader = pthread_create(&th, NULL, texture_loader, NULL) == 0;
    logf("textures: %s", g_loader ? "read and decoded on hardware thread 2" : "loader thread failed: loaded on the game thread");
}

// The frame's start: textures the loader has read become images, copied into staging, within an upload
// budget a frame (the copies are the game thread's part).
void Renderer::take_loads(bool all) {
    if (!g_loader) return;
    pthread_mutex_lock(&g_load_lock);
    while (g_load_out_head != g_load_out_tail) {
        taken_.push_back(g_load_out[g_load_out_head % LOAD_RING]);
        ++g_load_out_head;
    }
    pthread_mutex_unlock(&g_load_lock);
    size_t budget = 6u << 20, used = 0;
    size_t k = 0;
    for (; k < taken_.size() && (all || used == 0 || used + taken_[k]->n <= budget); ++k) {
        LoadJob* j = taken_[k];
        used += j->n;
        Tex* t = tex(j->id);
        bool ours = t && t->key == j->key && t->loading && !t->image;
        if (j->fresh) {
            // The stored bytes read: the texture's to keep (if still its key and the read was good).
            if (t && t->key == j->key && j->state == 0 && !t->stored) {
                t->stored = j->stored;
                t->stored_n = j->e.stored;
                t->stored_used = frame_no_;
                if (t->scene_kept && !j->data) ++fill_kept_;
            } else {
                stored_give(j->stored, j->e.stored);
                stored_bytes_ -= j->e.stored;
            }
        }
        if (ours && !j->data) {   // stored bytes only
            t->loading = false;
            t->prefetching = false;
            if (j->state != 0) t->retry_at = frame_no_ + 600;
        } else if (ours) {
            t->loading = false;
            t->prefetching = false;
            if (j->state != 0) {
                logf("texture %s: %s", j->key.c_str(), j->state == 1 ? "missing from the pack or unreadable (run tools/stage_console.py)" : "bad read from the pack");
                t->failed = true;
            } else {
                VkFormat f = j->fmt == 1 ? VK_FORMAT_BC1_RGBA_UNORM_BLOCK : j->fmt == 2 ? VK_FORMAT_BC3_UNORM_BLOCK : TARGET_FORMAT;
                VkBuffer buf;
                VkDeviceSize off;
                unsigned char* dst = NULL;
                if (make_image(*t, f, (int)j->w, (int)j->h)) {
                    dst = staging(j->n, &buf, &off);
                    if (!dst) destroy(*t, true);
                }
                if (!dst) {
                    // A prefetch is simply dropped (read again when drawn); a drawn one waits two seconds.
                    if (!j->pre) {
                        t->retry_at = frame_no_ + 120;
                        logf("texture %s: no memory, drawn without it for now", j->key.c_str());
                    }
                } else {
                    if (staging_cached_) memcpy(dst, j->data, j->n);
                    else g_memcpy(dst, j->data, j->n);
                    record_copy(*t, buf, off);
                    t->raw = j->n;
                    if (j->stored && !j->fresh) ++waits_.from_memory;
                    else ++waits_.from_drive;
                    t->unused_pre = j->pre;
                    g_texture_bytes = texture_bytes_;
                    if (!j->pre) stats_.demand += 1;
                    if (t->reloads > 0) stats_.again += 1;
                    if (loads_logged_ < 1500 && ch360_verbose) {
                        ++loads_logged_;
                        unsigned free_mb, total_mb;
                        memory_mb(&free_mb, &total_mb);
                        logf("texture %s: format %u, %ux%u, %u KB (%u KB stored), %s %u ms on the loader, %s %u ms after the ask; "
                             "%u MB free, textures %u MB", j->key.c_str(), j->fmt, j->w, j->h, j->n >> 10, j->e.stored >> 10,
                             j->stored && !j->fresh ? "decoded from memory in" : "read and decode", (unsigned)j->read_ms,
                             j->pre ? "prefetched, ready" : "ready", (unsigned)(now_ms() - j->queued), free_mb,
                             (unsigned)(texture_bytes_ >> 20));
                    }
                }
            }
        } else if (t) {
            // Given another texture (or pixels) meanwhile: free to load what it is now.
            t->loading = false;
            t->prefetching = false;
        }
        if (j->pre) pre_bytes_ -= j->bytes;
        load_bytes_ -= j->bytes;
        --load_jobs_;
        arena_give(j->data, j->n ? j->n : 1);
        delete j;
    }
    taken_.erase(taken_.begin(), taken_.begin() + (long)k);
}

// The frame's textures still with the loader: the frame waits for them (the loader reads them meanwhile,
// several in a row); those the in-flight cap kept back are queued as room comes.
// The frame waits for what it draws, but never past WAIT_GIVE_UP_MS: a load that never ends drew the frame without
// its texture (logged), where it held the renderer's lock forever and froze the console.
const double WAIT_GIVE_UP_MS = 3000;
void Renderer::finish_waits() {
    last_waited_ = (unsigned)waiting_.size();
    if (waiting_.empty()) {
        wait_info_.clear();
        return;
    }
    double t0 = now_ms();
    for (;;) {
        take_loads(true);
        bool pending = false, held = false;
        for (size_t k = 0; k < waiting_.size(); ++k) {
            Tex* t = tex(waiting_[k]);
            if (!t || t->image || t->failed || t->key.empty() || frame_no_ < t->retry_at) continue;
            // kept back by the cap, or a prefetch: ahead now
            if ((!t->loading || t->prefetching) && !queue_load(waiting_[k], *t, false) && !t->failed && frame_no_ >= t->retry_at) held = true;
            if (t->loading) pending = true;
        }
        if (!pending && !(held && load_jobs_ > 0)) break;
        if (now_ms() - t0 > WAIT_GIVE_UP_MS) {
            for (size_t k = 0; k < waiting_.size(); ++k) {
                Tex* t = tex(waiting_[k]);
                if (t && !t->image && !t->failed)
                    logf("texture wait: %s still not loaded after %u ms (loading %d, prefetching %d, queued ahead %d; %u jobs; "
                         "texture loader: %s), drawn without it", t->key.c_str(), (unsigned)(now_ms() - t0), (int)t->loading,
                         (int)t->prefetching, (int)t->pre_wanted, load_jobs_, g_texload_what);
            }
            break;
        }
        // a job done, or 1 ms (the give-up's clock)
        pthread_mutex_lock(&g_load_lock);
        bool done = g_load_out_head != g_load_out_tail;
        pthread_mutex_unlock(&g_load_lock);
        if (!done) {
            struct timespec ts = { 0, 1000000 };
            nanosleep(&ts, NULL);
        }
    }
    waiting_.clear();
    double waited = now_ms() - t0;
    wait_ms_ += waited;
    if (waited > 33 && waits_logged_ < 400) wait_report(waited);
    wait_info_.clear();
}

// A frame that waited over 33 ms for its textures (a hitch): the atlases it waited for, how many pages and why (r: asked
// ahead and still being read, q: asked and held back, l: let go for room since read, n: never asked for), and the
// shortest lead an ask had (frames before this one). The fifty-first run's log said only how many waits of each kind a
// fight had: which attacks they were for, and whether their asks came late or their pages were let go, was guesswork.
void Renderer::wait_report(double ms) {
    struct Row { char name[48]; unsigned n, r, q, l, nv, lead; } rows[6];
    unsigned nrows = 0, other = 0;
    for (size_t k = 0; k < wait_info_.size(); ++k) {
        Tex* t = tex(wait_info_[k].first);
        if (!t) continue;
        const std::string& key = t->key;
        size_t a = key.find("atlas_"), e = key.find("_CAB-");
        std::string name = a != std::string::npos && e != std::string::npos && e > a + 6 ? key.substr(a + 6, e - a - 6) : key.substr(0, 24);
        if (name.size() > 47) name.resize(47);
        unsigned i = 0;
        while (i < nrows && strcmp(rows[i].name, name.c_str()) != 0) ++i;
        if (i == nrows) {
            if (nrows == 6) {
                ++other;
                continue;
            }
            memset(&rows[i], 0, sizeof(rows[i]));
            strcpy(rows[i].name, name.c_str());
            rows[i].lead = 0xFFFFFFFFu;
            ++nrows;
        }
        Row& r = rows[i];
        ++r.n;
        char why = wait_info_[k].second;
        if (why == 'r') ++r.r; else if (why == 'q') ++r.q; else if (why == 'l') ++r.l; else ++r.nv;
        if (t->asked_frame && frame_no_ - t->asked_frame < r.lead) r.lead = frame_no_ - t->asked_frame;
    }
    char line[480];
    int n = snprintf(line, sizeof(line), "TEXWAIT frame %u: %u ms for %u pages:", frame_no_, (unsigned)ms, (unsigned)wait_info_.size());
    for (unsigned i = 0; i < nrows && n > 0 && n < (int)sizeof(line) - 1; ++i) {
        const Row& r = rows[i];
        n += snprintf(line + n, sizeof(line) - (size_t)n, "%s %s %u (", i ? "," : "", r.name, r.n);
        const char* sep = "";
        if (n < (int)sizeof(line) - 1 && r.r) { n += snprintf(line + n, sizeof(line) - (size_t)n, "%sr%u", sep, r.r); sep = " "; }
        if (n < (int)sizeof(line) - 1 && r.q) { n += snprintf(line + n, sizeof(line) - (size_t)n, "%sq%u", sep, r.q); sep = " "; }
        if (n < (int)sizeof(line) - 1 && r.l) { n += snprintf(line + n, sizeof(line) - (size_t)n, "%sl%u", sep, r.l); sep = " "; }
        if (n < (int)sizeof(line) - 1 && r.nv) { n += snprintf(line + n, sizeof(line) - (size_t)n, "%sn%u", sep, r.nv); sep = " "; }
        if (n < (int)sizeof(line) - 1 && r.lead != 0xFFFFFFFFu) n += snprintf(line + n, sizeof(line) - (size_t)n, "%slead %u", sep, r.lead);
        if (n < (int)sizeof(line) - 1) n += snprintf(line + n, sizeof(line) - (size_t)n, ")");
    }
    if (other && n > 0 && n < (int)sizeof(line) - 1) n += snprintf(line + n, sizeof(line) - (size_t)n, ", %u more", other);
    ++waits_logged_;
    logf("%s", line);
}

static bool player_art(const std::string& key);

// Every 600 frames: what the textures hold (the drawn lately against what was read and not drawn since: the read-ahead's
// guesses), and their bytes as the pack stores the pixels against the GPU's sizes of their images (texture_bytes_ counts
// those; tools/readahead_sim.py counts the pack's).
void Renderer::room_report() {
    size_t recent = 0, undrawn = 0, undrawn_warm = 0, undrawn_player = 0, older = 0, raw = 0, gpu = 0;
    unsigned pages = 0;
    for (size_t i = 0; i < textures_.size(); ++i) {
        const Tex& t = textures_[i];
        if (!t.image || t.key.empty()) continue;
        ++pages;
        gpu += t.bytes;
        raw += t.raw;
        if (!t.drawn_since_load) {
            undrawn += t.bytes;
            if (t.warm) undrawn_warm += t.bytes;
            else if (player_art(t.key)) undrawn_player += t.bytes;
        } else if (frame_no_ - t.drawn_frame <= 600) recent += t.bytes;
        else older += t.bytes;
    }
    unsigned free_mb, total_mb;
    memory_mb(&free_mb, &total_mb);
    logf("HOST room at frame %u: %u pages, %u MB (%u MB of pixels as the pack stores them): drawn in the last 10 s %u, read and "
         "not drawn since %u (the warm start's %u, the player's art %u), drawn before that %u; %u MB free", frame_no_, pages,
         (unsigned)(gpu >> 20), (unsigned)(raw >> 20), (unsigned)(recent >> 20), (unsigned)(undrawn >> 20),
         (unsigned)(undrawn_warm >> 20), (unsigned)(undrawn_player >> 20), (unsigned)(older >> 20), free_mb);
}

// A texture the glue expects to draw soon: the pages of an atlas the game loaded (Unity's atlas load
// uploads its textures: the logo's 48 MB of pages were read one by one as its first frames reached them),
// the other animations' pages of an atlas page just drawn. Read ahead, behind every texture a frame waits
// for, while memory has room: the backlog feeds the loader as it does.
void Renderer::prefetch(int id, bool wanted) {
    if (!g_loader || ch360_ctex_pack < 0) return;
    Tex* t = tex(id);
    // A guess (an atlas the game loaded, a drawn page's siblings) isn't read: in play its reads held up the loader
    // the frames' pages need (a level's own come through fill, under the hourglass).
    if (!wanted) return;
    if (t) t->asked_frame = frame_no_;
    if (t && hold_feed_) t->scene_kept = true;   // asked for by the scene's load: its stored bytes kept through it
    if (t && t->image && frame_no_ - t->last_used > 3) {
        // Loaded and wanted soon (a sprite near the camera, the clip it plays): kept as if drawn lately,
        // so making room takes older textures first (but not as drawn: the GPU isn't using it).
        t->last_used = frame_no_ - 3;
        t->unused_pre = false;
    }
    if (!t || t->image || t->loading || t->failed || t->key.empty() || t->pre_wanted || frame_no_ < t->retry_at) return;
    if (pre_backlog_.size() >= 1024) return;
    t->pre_wanted = true;
    pre_backlog_.push_back(id);
    if (!hold_feed_) feed_prefetch();
}

// A page the scene's plays drew in their first seconds (its learned list: ch360_imports.c learn_begin, as the scene
// activates, before its hold). Read ahead of every other ask, under the hold; room comes from any page the last frames
// didn't draw that isn't one of these (release_for_first). The load's own asks had filled the room, and the read-ahead,
// which makes room only from pages not drawn for AHEAD_AGE frames, waited behind them: Glumstone's hold ended with
// 170-410 pages still coming on the forty-fourth run, and its first two seconds were slow (frames of 50-100 ms).
// FIRST_ROOM of them at most; what's left FIRST_FRAMES frames after the scene began is dropped, and they stop being
// kept from the read-ahead's room (the play goes on with the ordinary read-ahead). -1: a new scene.
const size_t FIRST_ROOM = 96u << 20;
const unsigned FIRST_FRAMES = 600;
void Renderer::first(int id) {
    if (id < 0) {
        for (size_t i = 0; i < first_ids_.size(); ++i) {
            Tex* t = tex(first_ids_[i]);
            if (t) t->first_wanted = false;
        }
        first_ids_.clear();
        first_backlog_.clear();
        first_bytes_ = 0;
        first_asked_ = first_read_ = first_room_pages_ = 0;
        first_until_ = frame_no_ + FIRST_FRAMES;
        first_open_ = false;
        return;
    }
    if (!g_loader || ch360_ctex_pack < 0) return;
    Tex* t = tex(id);
    if (!t || t->key.empty() || t->failed || t->first_wanted || first_ids_.size() >= 2048) return;
    t->first_wanted = true;
    first_ids_.push_back(id);
    ++first_asked_;
    first_open_ = true;
    if (t->image) {
        first_bytes_ += t->bytes;
        if (frame_no_ - t->last_used > 3) t->last_used = frame_no_ - 3;   // kept as if drawn lately
        return;
    }
    if (t->loading) return;
    first_backlog_.push_back(id);
    if (!hold_feed_) feed_prefetch();
}

// The warm start: a page of the scene's learned list (its own art, in the order its plays first drew it: ch360_imports.c
// learn_begin, for the levels GameData/readahead.txt names), read under the loading screen, the level's hold waiting for
// it (pending). Its room comes only from the scene before's pages (release_for_warm), WARM_RESERVE left free. Not drawn
// yet, it gives way before any other page, the latest in the list first (give_way). The read-ahead's asks come a median
// 0-4 frames before their page is first drawn, too late for a 60-250 ms read; tools/readahead_sim.py over 51 levels'
// traces with the console's learned lists: 1,253 frames over 8 ms late at 190 MB of room -> 959 (p5; the levels it
// didn't help everywhere left out). The forty-eighth run read nothing: it took free room only, and the scene before's
// pages always filled the console's memory (25-30 MB free, the floor 24); the simulation had begun each level empty.
// -1: a new scene. The asks come in one go (learn_begin); the next frame's feed takes them.
const size_t WARM_RESERVE = 16u << 20;
// The scene's read-ahead age in play (ch360_plat_texture_age, readahead.txt "age <scene> <frames>"); 0: AHEAD_AGE. The
// heaviest levels' recent pages were all drawn within AHEAD_AGE: the read-ahead had asked in time and waited, held back
// (the forty-ninth run: 484 of Glumstone's waits, 341 of Saltbaker's), until the frame read the page itself.
// tools/readahead_sim.py, age 30, at 170 / 190 / 210 MB: Glumstone 51 / 32 / 18 -> 38 / 23 / 13, Saltbaker (its warm start
// at the console's 40 MB) 129 / 88 / 70 -> 95 / 78 / 70, the Devil 203 / 111 / 74 -> 166 / 83 / 59, Djimmi unchanged.
// Under the loading screen it stays AHEAD_AGE: the scene's own asks wait there for frames to draw them.
volatile unsigned g_ahead_age = 0;
void Renderer::warm(int id) {
    if (id < 0) {
        if (warm_open_) warm_report("a new scene");
        warm_backlog_.clear();
        warm_rank_next_ = warm_asked_ = warm_read_ = warm_room_pages_ = 0;
        warm_bytes_ = 0;
        warm_open_ = warm_closed_ = false;
        ++warm_gen_;
        return;
    }
    Tex* t = tex(id);
    if (!t || t->key.empty() || t->failed || warm_closed_) return;
    t->warm_gen = warm_gen_;   // this scene's: no room is made from it for another of its pages
    unsigned rank = warm_rank_next_++;
    ++warm_asked_;
    warm_open_ = true;
    if (t->image || t->loading) return;
    warm_backlog_.push_back(std::make_pair(id, rank));
}

void Renderer::warm_report(const char* why) {
    if (!warm_open_) return;
    warm_open_ = false;
    warm_closed_ = true;
    logf("HOST warm start: %u of the scene's %u learned pages read (%u MB), %u left (%s); room made from %u of the scene "
         "before's pages", warm_read_, warm_asked_, (unsigned)(warm_bytes_ >> 20), (unsigned)warm_backlog_.size(), why,
         warm_room_pages_);
}

// The player's art (the player, chalice and weapon atlases): drawn again in the next level by the same player.
static bool player_art(const std::string& key) {
    return key.find("bundles_atlas_player") != std::string::npos || key.find("bundles_atlas_chalice") != std::string::npos
        || key.find("bundles_atlas_weapon") != std::string::npos;
}

// What the textures hold at a scene's first frame of play, by why each page is there (once a scene): the forty-ninth
// run's warm starts got 23-64 MB of a level's ~190, and the log didn't say what held the rest.
void Renderer::memory_report() {
    size_t first = 0, warm = 0, mine = 0, mine_player = 0, old_player = 0, old = 0, kept = 0;
    for (size_t i = 0; i < textures_.size(); ++i) {
        const Tex& t = textures_[i];
        if (!t.image) continue;
        if (t.pinned || t.key.empty()) kept += t.bytes;
        else if (t.first_wanted && frame_no_ <= first_until_) first += t.bytes;
        else if (t.warm_gen == warm_gen_) warm += t.bytes;
        else if (t.last_used + 3 >= scene_begin_frame_) (player_art(t.key) ? mine_player : mine) += t.bytes;
        else (player_art(t.key) ? old_player : old) += t.bytes;
    }
    unsigned free_mb, total_mb;
    memory_mb(&free_mb, &total_mb);
    logf("HOST textures at the scene's start: %u MB: first seconds' %u, warm start's %u, its other asks %u and the player's "
         "%u, the scene before's player art %u and other pages %u, kept or made at run time %u; %u MB free",
         (unsigned)(texture_bytes_ >> 20), (unsigned)(first >> 20), (unsigned)(warm >> 20), (unsigned)(mine >> 20),
         (unsigned)(mine_player >> 20), (unsigned)(old_player >> 20), (unsigned)(old >> 20), (unsigned)(kept >> 20), free_mb);
}

// Room for the warm start: the scene before's pages only, those this scene hasn't asked for or drawn: scene_read_ahead
// made every page the last frames didn't draw old as the load's read-ahead began, and the new scene's asks made its own
// recent again (however long the hold, a page used since that frame is never taken), the oldest first; the player's art
// last (until the forty-ninth run never: the warm start then had 23-64 MB; the read-ahead keeping the player's art
// was worse in the simulation, p8/p9). Never this scene's warm or first seconds' pages, nor its asks (its player's kit).
size_t Renderer::release_for_warm(size_t want) {
    std::vector<std::pair<unsigned long long, size_t> > order;
    for (size_t i = 0; i < textures_.size(); ++i) {
        const Tex& t = textures_[i];
        unsigned credit = (t.reloads < RELOAD_CAP ? t.reloads : RELOAD_CAP) * RELOAD_CREDIT;
        if (t.image && !t.key.empty() && !t.pinned && t.warm_gen != warm_gen_ && t.last_used + AHEAD_AGE + credit < scene_begin_frame_
            && !(t.first_wanted && frame_no_ <= first_until_))
            order.push_back(std::make_pair(give_way(t, t.last_used + credit) + (player_art(t.key) ? (1ull << 40) : 0), i));
    }
    std::sort(order.begin(), order.end());
    size_t freed = 0;
    for (size_t k = 0; k < order.size() && freed < want; ++k) {
        Tex& t = textures_[order[k].second];
        freed += t.bytes;
        t.evicted_drawn = t.drawn_since_load;
        destroy(t, true);
        t.evicted = true;
        ++evictions;
        ++warm_room_pages_;
    }
    return freed;
}

// Room for a first seconds' page: textures the last frames didn't draw that aren't among them, least recently drawn
// first (the scene before's, then the load's asks for later in the scene).
size_t Renderer::release_for_first(size_t want) {
    std::vector<std::pair<unsigned long long, size_t> > order;
    for (size_t i = 0; i < textures_.size(); ++i) {
        const Tex& t = textures_[i];
        if (t.image && !t.key.empty() && !t.pinned && !t.first_wanted && frame_no_ - t.last_used > 3)
            order.push_back(std::make_pair(give_way(t, t.last_used), i));
    }
    std::sort(order.begin(), order.end());
    size_t freed = 0;
    for (size_t k = 0; k < order.size() && freed < want; ++k) {
        Tex& t = textures_[order[k].second];
        freed += t.bytes;
        t.evicted_drawn = t.drawn_since_load;
        destroy(t, true);
        t.evicted = true;
        ++evictions;
        ++first_room_pages_;
    }
    return freed;
}

// An item drawn without its texture (not loaded when its frame drew): counted for the HOST line, each texture named
// once (the first 64), with why. Glumstone's gnomes vanished when killed on the forty-fourth run (no puff, hat or
// shoes) while the PC drew them, from pages that load: this says whether the console drew them without.
void Renderer::draw_without(int id, Tex* t) {
    ++without_items_;
    if (!t || t->without_logged || without_named_ >= 64 || t->key.empty()) return;
    t->without_logged = true;
    ++without_named_;
    unsigned free_mb, total_mb;
    memory_mb(&free_mb, &total_mb);
    logf("texture %s (%d): drawn without it (frame %u: %s%s%s%s; %u MB free, textures %u MB)", t->key.c_str(), id, frame_no_,
         t->failed ? "failed" : t->loading ? "still being read" : frame_no_ < t->retry_at ? "no room for its load, tried again later" : "not asked for",
         t->evicted ? ", let go before" : "", t->pre_wanted ? ", queued ahead" : "", t->first_wanted ? ", a first seconds' page" : "",
         free_mb, (unsigned)(texture_bytes_ >> 20));
}

// A new scene's read-ahead (the load's last stage under the hourglass: RenderList.ReadAheadLoad) begins or
// ends. At its beginning the textures not drawn in the last frames (the scene going away: the loading screen
// draws its kept frames) count as not drawn for long. A restart or a return to the map found the textures the
// scene before had drawn lately, none old enough to make room from (the thirty-sixth run's Forest Follies
// restart: 64 pages still coming as its read-ahead ended, 92 as its hold did), and its first frames read them.
// The new scene's asks then mark what it wants as drawn lately (prefetch), and the backlog is fed only at the
// end, so room never comes from a texture the new scene wants too.
// A level's page (RenderList.FillAhead, under the hourglass): its stored bytes read into the block and kept through
// the level. Behind the read-ahead's pages (feed_prefetch), and not making room from the level's own.
void Renderer::fill(int id) {
    Tex* t = tex(id);
    if (!g_loader || !g_stored_base || ch360_ctex_pack < 0 || !t || t->key.empty() || t->failed) return;
    ++fill_asked_;
    fill_open_ = true;
    t->scene_kept = true;
    if (t->stored) {
        t->stored_used = frame_no_;
        ++fill_kept_;
        return;
    }
    if (t->loading || t->soft_wanted || soft_backlog_.size() >= 4096) return;
    t->soft_wanted = true;
    soft_backlog_.push_back(id);
    if (!hold_feed_) feed_prefetch();
}

void Renderer::scene_read_ahead(bool begin) {
    if (begin) {
        scene_begin_frame_ = frame_no_;
        scene_report_due_ = true;
        waits_logged_ = 0;
        // the scene before's pages are no longer kept for it (least recently used go first as the new one fills)
        for (size_t i = 0; i < textures_.size(); ++i) textures_[i].scene_kept = false;
        fill_asked_ = fill_kept_ = fill_dropped_ = 0;
        const unsigned old = AHEAD_AGE + RELOAD_CAP * RELOAD_CREDIT + 4;
        for (size_t i = 0; i < textures_.size(); ++i) {
            Tex& t = textures_[i];
            if (!t.image || t.key.empty() || t.pinned || frame_no_ - t.last_used <= 3) continue;
            t.last_used = t.last_used > old ? t.last_used - old : 0;
        }
        hold_feed_ = true;
        return;
    }
    hold_feed_ = false;
    feed_prefetch();
}

void Renderer::feed_prefetch() {
    if (first_backlog_.empty() && pre_backlog_.empty() && soft_backlog_.empty() && warm_backlog_.empty() && !fill_open_ && !first_open_) return;
    unsigned free_mb, total_mb;
    memory_mb(&free_mb, &total_mb);   // once: the jobs queued below count through load_bytes_
    // the read-ahead's age: the scene's in play (readahead.txt), AHEAD_AGE under the loading screen
    const unsigned pre_age = (g_log_loading || hold_feed_ || !g_ahead_age) ? AHEAD_AGE : g_ahead_age;
    if (!first_backlog_.empty() && frame_no_ > first_until_) {
        logf("HOST first seconds' pages: %u of %u still not read %u frames into the scene: left to the read-ahead",
             (unsigned)first_backlog_.size(), first_asked_, FIRST_FRAMES);
        first_backlog_.clear();
    }
    // The scene's first seconds' pages, before every other ask (Renderer::first).
    while (!first_backlog_.empty()) {
        int id = first_backlog_.front();
        Tex* t = tex(id);
        if (!t || t->image || t->loading || t->failed || t->key.empty() || !t->first_wanted || frame_no_ < t->retry_at ||
            first_bytes_ >= FIRST_ROOM) {
            first_backlog_.pop_front();
            continue;
        }
        if (pre_bytes_ > (8u << 20)) goto fill;
        size_t want = texture_bytes_ + load_bytes_ + PAGE_MAX;
        if (want > TEXTURE_BUDGET && (release_for_first(want - TEXTURE_BUDGET), texture_bytes_ + load_bytes_ + PAGE_MAX > TEXTURE_BUDGET)) goto fill;
        unsigned need_mb = MEMORY_FLOOR_MB + (unsigned)(load_bytes_ >> 20) + (unsigned)(PAGE_MAX >> 20);
        if (free_mb < need_mb) {
            if (!release_for_first((size_t)(need_mb - free_mb) << 20)) goto fill;
            memory_mb(&free_mb, &total_mb);
            if (free_mb < need_mb) goto fill;
        }
        size_t before = load_bytes_;
        if (!queue_load(id, *t, true) && !t->failed) goto fill;   // the rings or the in-flight cap: next frame
        first_bytes_ += load_bytes_ - before;
        ++first_read_;
        first_backlog_.pop_front();
    }
    if (first_open_ && load_jobs_ == 0) {
        first_open_ = false;
        logf("HOST first seconds' pages: %u asked, %u read (%u MB in all with those already in), room made from %u pages",
             first_asked_, first_read_, (unsigned)(first_bytes_ >> 20), first_room_pages_);
    }
    while (!pre_backlog_.empty()) {
        Tex* t = tex(pre_backlog_.front());
        if (!t || t->image || t->loading || t->failed || t->key.empty() || frame_no_ < t->retry_at) {
            if (t) t->pre_wanted = false;
            pre_backlog_.pop_front();
            continue;
        }
        if (pre_bytes_ > (8u << 20)) goto fill;
        // Room from textures not drawn for a while (AHEAD_AGE frames, or the scene's age in play: readahead.txt's "age"
        // lines); none, and the read-ahead waits. (It needed 48 MB free
        // above the floor and the set under 3/4 of the budget: in the levels, 37-43 MB free, it never ran,
        // and every page coming into view was read while its frame waited: the twentieth run's hitches.)
        size_t want = texture_bytes_ + load_bytes_ + PAGE_MAX;
        if (want > TEXTURE_BUDGET && (release_aged(want - TEXTURE_BUDGET, pre_age), texture_bytes_ + load_bytes_ + PAGE_MAX > TEXTURE_BUDGET)) goto fill;
        // As much free memory as a drawn texture's load leaves (make_image: the floor and its page), what is being
        // read counted in. 8 MB more before the thirty-eighth run: free sat at 29-38 MB in the levels, the read-ahead
        // waited at 36 while the frames' own loads took the same memory, and those were the hitches (FF 64 textures
        // on demand and 122 read again, Hilda 66 and 91).
        unsigned need_mb = MEMORY_FLOOR_MB + (unsigned)(load_bytes_ >> 20) + (unsigned)(PAGE_MAX >> 20);
        if (free_mb < need_mb) {
            if (!release_aged((size_t)(need_mb - free_mb) << 20, pre_age)) {
                held_ahead(free_mb);
                goto fill;
            }
            memory_mb(&free_mb, &total_mb);
            if (free_mb < need_mb) {
                held_ahead(free_mb);
                goto fill;
            }
        }
        if (!queue_load(pre_backlog_.front(), *t, true) && !t->failed) goto fill;   // the rings or the in-flight cap: next frame
        t->pre_wanted = false;
        pre_backlog_.pop_front();
    }
    // The warm start, behind every other ask: only under the loading screen (it stops when the scene begins to play),
    // its room from the scene before's pages only (release_for_warm), WARM_RESERVE left free.
    if (!warm_backlog_.empty()) {
        if (!(g_log_loading || hold_feed_)) {
            warm_report("the scene began");
            warm_backlog_.clear();
        }
        while (!warm_backlog_.empty()) {
            int id = warm_backlog_.front().first;
            Tex* t = tex(id);
            if (!t || t->image || t->loading || t->failed || t->key.empty() || frame_no_ < t->retry_at) {
                warm_backlog_.pop_front();
                continue;
            }
            if (pre_bytes_ > (8u << 20)) goto fill;
            size_t want = texture_bytes_ + load_bytes_ + PAGE_MAX + WARM_RESERVE;
            if (want > TEXTURE_BUDGET && (release_for_warm(want - TEXTURE_BUDGET),
                                          texture_bytes_ + load_bytes_ + PAGE_MAX + WARM_RESERVE > TEXTURE_BUDGET)) {
                warm_report("no more room");
                warm_backlog_.clear();
                break;
            }
            unsigned need_mb = MEMORY_FLOOR_MB + (unsigned)(load_bytes_ >> 20) + (unsigned)((PAGE_MAX + WARM_RESERVE) >> 20);
            if (free_mb < need_mb) {
                memory_mb(&free_mb, &total_mb);
                if (free_mb < need_mb) {
                    release_for_warm((size_t)(need_mb - free_mb) << 20);
                    memory_mb(&free_mb, &total_mb);
                }
                if (free_mb < need_mb) {
                    warm_report("no more room");
                    warm_backlog_.clear();
                    break;
                }
            }
            size_t before = load_bytes_;
            if (!queue_load(id, *t, true) && !t->failed) goto fill;   // the rings or the in-flight cap: next frame
            t->warm = true;
            t->warm_rank = warm_backlog_.front().second;
            warm_bytes_ += load_bytes_ - before;
            ++warm_read_;
            warm_backlog_.pop_front();
        }
        if (warm_backlog_.empty() && warm_open_) warm_report("all read");
    }
fill:   // a level's fill reads into its own block: not held back with the read-ahead
    while (!soft_backlog_.empty()) {
        Tex* t = tex(soft_backlog_.front());
        if (!t || t->stored || t->loading || t->failed || t->key.empty() || frame_no_ < t->retry_at) {
            if (t) t->soft_wanted = false;
            soft_backlog_.pop_front();
            continue;
        }
        // Under the hourglass 4 MB at a time behind the read-ahead; in play (what the load's eight seconds left)
        // one at a time, only when no read-ahead is waiting.
        bool under = g_log_loading || hold_feed_;   // the last frame drawn the loading screen, or the scene asking
        if (under ? pre_bytes_ > (4u << 20) : (pre_bytes_ > 0 || !pre_backlog_.empty())) return;
        if (load_jobs_ >= LOAD_RING - 1 || load_bytes_ > (8u << 20) || g_pre_in_tail - g_pre_in_head >= LOAD_RING - 1) return;
        int id = soft_backlog_.front();
        t->soft_wanted = false;
        soft_backlog_.pop_front();
        if (!queue_load(id, *t, true, true) && !t->failed) ++fill_dropped_;   // no room left in the block
    }
    if (fill_open_ && load_jobs_ == 0) {
        fill_open_ = false;
        logf("HOST stored bytes: the level's fill asked for %u pages, %u kept, %u without room; %u MB of %u kept in all",
             fill_asked_, fill_kept_, fill_dropped_, (unsigned)(stored_bytes_ >> 20), (unsigned)(STORED_ARENA >> 20));
    }
}

// Room in the block for n stored bytes: the least recently used copies go (not the scene's own, none a job reads).
unsigned char* Renderer::stored_room(size_t n) {
    unsigned char* p = stored_take(n);
    if (p) return p;
    static unsigned failed_frame = ~0u;
    static size_t failed_n = 0;
    if (failed_frame == frame_no_ && n >= failed_n) return NULL;   // nothing to let go this frame: not searched again
    std::vector<std::pair<unsigned, size_t> > order;
    for (size_t i = 0; i < textures_.size(); ++i)
        if (textures_[i].stored && !textures_[i].loading && !textures_[i].scene_kept) order.push_back(std::make_pair(textures_[i].stored_used, i));
    std::sort(order.begin(), order.end());
    for (size_t k = 0; k < order.size(); ++k) {
        forget_stored(textures_[order[k].second]);
        if ((p = stored_take(n)) != NULL) return p;
    }
    failed_frame = frame_no_;
    failed_n = n;
    return NULL;
}

// Kept stored bytes go, least recently used first (none a job is reading), until want bytes are freed.
size_t Renderer::release_stored(size_t want) {
    std::vector<std::pair<unsigned, size_t> > order;
    for (size_t i = 0; i < textures_.size(); ++i)
        if (textures_[i].stored && !textures_[i].loading) order.push_back(std::make_pair(textures_[i].stored_used, i));
    std::sort(order.begin(), order.end());
    size_t freed = 0;
    for (size_t k = 0; k < order.size() && freed < want; ++k) {
        freed += textures_[order[k].second].stored_n;
        forget_stored(textures_[order[k].second]);
    }
    return freed;
}

void Renderer::forget_stored(Tex& t) {
    if (!t.stored) return;
    stored_give(t.stored, t.stored_n);
    stored_bytes_ -= t.stored_n;
    t.stored = NULL;
    t.stored_n = 0;
}

// A job for the loader thread: the drawn ring, or the prefetch ring (read when nothing drawn waits). A drawn
// texture whose prefetch is still queued moves to the drawn ring. False when the in-flight cap (8 MB of
// buffers) keeps it back, or it can't be read.
bool Renderer::queue_load(int id, Tex& t, bool pre, bool stored_only) {
    if (t.loading && t.prefetching && !pre) {
        pthread_mutex_lock(&g_load_lock);
        for (unsigned k = g_pre_in_head; k != g_pre_in_tail; ++k) {
            LoadJob* q = g_pre_in[k % LOAD_RING];
            if (q && q->id == id && q->key == t.key) {
                g_pre_in[k % LOAD_RING] = NULL;
                q->pre = false;
                pre_bytes_ -= q->bytes;
                g_load_in[g_load_in_tail++ % LOAD_RING] = q;
                pthread_cond_signal(&g_load_cond);
                break;
            }
        }
        pthread_mutex_unlock(&g_load_lock);
        t.prefetching = false;   // already being read when not found: it comes back as it is
        return true;
    }
    if (t.loading) return true;
    if (stored_only && t.stored) return true;
    if (load_jobs_ >= LOAD_RING - 1 || load_bytes_ > (8u << 20)) return false;
    // The prefetch ring also holds the empty slots of prefetches moved to the drawn ring until the loader
    // passes them (the loader moves its head; a stale read only holds a prefetch back a frame).
    if (pre && g_pre_in_tail - g_pre_in_head >= LOAD_RING - 1) return false;
    ch360_pack_entry pe;
    if (!ch360_pack_find(ch360_ctex_pack, t.key.c_str(), t.key.size(), &pe) || pe.size < 28) {
        logf("texture %s: missing from the pack (run tools/stage_console.py)", t.key.c_str());
        t.failed = true;
        return false;
    }
    unsigned n = pe.size - 28;
    // The stored bytes: the texture's kept copy, or read into a buffer kept after (room made from the
    // least recently used); without it, read from the pack as before.
    unsigned char* stored = t.stored;
    bool fresh = false;
    if (!stored && g_stored_base && pe.stored <= PAGE_MAX + (1u << 20) && (stored = stored_room(pe.stored)) != NULL) fresh = true;
    if (stored_only && !stored) return false;
    if (t.stored) t.stored_used = frame_no_;
    unsigned char* data = NULL;
    if (!stored_only && (data = arena_take(n ? n : 1)) == NULL) data = (unsigned char*)malloc(n ? n : 1);
    if (!stored_only && !data) {
        if (fresh) stored_give(stored, pe.stored);
        t.retry_at = frame_no_ + 120;
        static unsigned told;
        if (told < 32) {   // drawn, it goes without its texture for two seconds (Renderer::draw_without counts those)
            ++told;
            logf("texture %s: no buffer for its load (%u KB; %u jobs, %u KB in flight)%s", t.key.c_str(), n >> 10, load_jobs_,
                 (unsigned)(load_bytes_ >> 10), pre ? ", read ahead" : ", drawn without it for now");
        }
        return false;
    }
    LoadJob* j = new LoadJob();
    j->id = id;
    j->key = t.key;
    j->e = pe;
    j->data = data;
    j->stored = stored;
    j->fresh = fresh;
    j->n = stored_only ? 0 : n;
    j->bytes = (stored_only ? 0 : n) + (fresh ? pe.stored : 0);
    j->fmt = j->w = j->h = 0;
    j->state = 1;
    j->pre = pre;
    j->queued = now_ms();
    j->read_ms = 0;
    ++load_jobs_;
    load_bytes_ += j->bytes;
    if (pre) pre_bytes_ += j->bytes;
    if (fresh) stored_bytes_ += pe.stored;   // counted from now: its buffer is made
    t.loading = true;
    t.prefetching = pre;
    pthread_mutex_lock(&g_load_lock);
    if (pre) g_pre_in[g_pre_in_tail++ % LOAD_RING] = j;
    else g_load_in[g_load_in_tail++ % LOAD_RING] = j;
    pthread_cond_signal(&g_load_cond);
    pthread_mutex_unlock(&g_load_lock);
    return true;
}

void Renderer::load_packed(int id, Tex& t) {
    if (g_loader) {
        queue_load(id, t, false);
        return;
    }
    double t0 = now_ms();
    ch360_pack_entry e;
    unsigned char head[28];
    bool ok = ch360_pack_find(ch360_ctex_pack, t.key.c_str(), t.key.size(), &e) && e.size >= 28 &&
              ch360_pack_read(&e, 0, head, sizeof(head)) == 0 && ch360_u32(head) == 0x31585443u;
    unsigned fmt = ok ? ch360_u32(head + 4) : 0, w = ok ? ch360_u32(head + 8) : 0, h = ok ? ch360_u32(head + 12) : 0,
             n = ok ? ch360_u32(head + 24) : 0;
    if (!ok || w == 0 || h == 0 || w > 8192 || h > 8192 || n == 0 || n != e.size - 28) {
        logf("texture %s: missing from the pack or unreadable (run tools/stage_console.py)", t.key.c_str());
        t.failed = true;
        return;
    }
    VkFormat f = fmt == 1 ? VK_FORMAT_BC1_RGBA_UNORM_BLOCK : fmt == 2 ? VK_FORMAT_BC3_UNORM_BLOCK : TARGET_FORMAT;
    VkBuffer buf;
    VkDeviceSize off;
    unsigned char* dst = NULL;
    if (make_image(t, f, (int)w, (int)h)) {
        dst = staging(n, &buf, &off);
        if (!dst) destroy(t, true);
    }
    if (!dst) {
        t.retry_at = frame_no_ + 120;
        logf("texture %s: no memory, drawn without it for now", t.key.c_str());
        return;
    }
    double t1 = now_ms();
    bool read = true;
    if (staging_cached_) {
        read = ch360_pack_read(&e, 28, dst, n) == 0;
    } else {
        for (unsigned got = 0; read && got < n;) {
            unsigned want = n - got < bounce_.size() ? n - got : (unsigned)bounce_.size();
            read = ch360_pack_read(&e, 28 + got, &bounce_[0], want) == 0;
            if (read) g_memcpy(dst + got, &bounce_[0], want);
            got += want;
        }
    }
    if (!read) {
        destroy(t, true);
        logf("texture %s: bad read from the pack", t.key.c_str());
        t.failed = true;
        return;
    }
    double t2 = now_ms();
    record_copy(t, buf, off);
    g_texture_bytes = texture_bytes_;
    if (loads_logged_ < 400) {
        ++loads_logged_;
        unsigned free_mb, total_mb;
        memory_mb(&free_mb, &total_mb);
        logf("texture %s: format %u, %ux%u, %u KB (%u KB stored) in %u ms (read and decode %u); %u MB free, textures %u MB",
             t.key.c_str(), fmt, w, h, n >> 10, e.stored >> 10, (unsigned)(now_ms() - t0), (unsigned)(t2 - t1), free_mb,
             (unsigned)(texture_bytes_ >> 20));
    }
}

// The order pages give way in (ascending): the warm start's pages no one has drawn yet first, those the scene's learned
// list expects latest first (they were read only into free room, on a guess); then the rest by when last drawn.
static unsigned long long give_way(const Tex& t, unsigned when) {
    if (t.warm) return 0xFFFFFFFFull - t.warm_rank;
    return (1ull << 32) | when;
}

// Frees textures not drawn in the last three frames (the GPU is done with
// them: two frames are in flight), oldest first, until want bytes are freed.
// A texture read again after being let go counts RELOAD_CREDIT frames
// younger for each time (up to RELOAD_CAP): the twenty-fourth run's Forest Follies
// read 638 MB of textures in 99 s, 120 MB of them pages loaded two to eleven
// times (the player's, the explosions'), let go for pages behind the camera
// that never came back.
size_t Renderer::release_unused(size_t want) {
    std::vector<std::pair<unsigned long long, size_t> > order;
    // The least recently drawn or asked for first. Read-ahead pages not drawn yet went first before the thirty-ninth
    // run: they were the ones about to be drawn (within reach of the view, asked again every 30 game frames), and
    // each frame's own load let them go, to be read again moments later.
    for (size_t i = 0; i < textures_.size(); ++i)
        if (textures_[i].image && !textures_[i].key.empty() && !textures_[i].pinned && frame_no_ - textures_[i].last_used > 2) {
            const Tex& t = textures_[i];
            unsigned credit = (t.reloads < RELOAD_CAP ? t.reloads : RELOAD_CAP) * RELOAD_CREDIT;
            order.push_back(std::make_pair(give_way(t, t.last_used + credit), i));
        }
    std::sort(order.begin(), order.end());
    size_t freed = 0;
    for (size_t k = 0; k < order.size() && freed < want; ++k) {
        Tex& t = textures_[order[k].second];
        freed += t.bytes;
        t.evicted_drawn = t.drawn_since_load;
        destroy(t, true);
        t.evicted = true;
        ++evictions;
    }
    return freed;
}

// Frees textures not drawn (or, read ahead, not wanted) for more than age frames, oldest first, until want
// bytes are freed: room for read-ahead. The often reloaded wait their credit longer (release_unused).
size_t Renderer::release_aged(size_t want, unsigned age) {
    std::vector<std::pair<unsigned long long, size_t> > order;
    for (size_t i = 0; i < textures_.size(); ++i) {
        const Tex& t = textures_[i];
        unsigned credit = (t.reloads < RELOAD_CAP ? t.reloads : RELOAD_CAP) * RELOAD_CREDIT;
        // the scene's first seconds' pages not drawn yet stay through its first FIRST_FRAMES frames (Renderer::first);
        // the warm start's not drawn yet give way at any age
        if (t.image && !t.key.empty() && !t.pinned && frame_no_ - t.last_used > 2
            && (t.warm || frame_no_ - t.last_used > age + credit) && !(t.first_wanted && frame_no_ <= first_until_))
            order.push_back(std::make_pair(give_way(t, t.last_used + credit), i));
    }
    std::sort(order.begin(), order.end());
    size_t freed = 0;
    for (size_t k = 0; k < order.size() && freed < want; ++k) {
        Tex& t = textures_[order[k].second];
        freed += t.bytes;
        t.evicted_drawn = t.drawn_since_load;
        destroy(t, true);
        t.evicted = true;
        ++evictions;
    }
    return freed;
}

// Textures not drawn for a while go when the set passes the budget.
void Renderer::evict() {
    if (texture_bytes_ <= TEXTURE_BUDGET) return;
    for (unsigned age = 600; age >= 30 && texture_bytes_ > TEXTURE_BUDGET * 7 / 8; age /= 2)
        for (size_t i = 0; i < textures_.size() && texture_bytes_ > TEXTURE_BUDGET * 7 / 8; ++i) {
            Tex& t = textures_[i];
            if (t.image && !t.key.empty() && !t.pinned && (t.warm || frame_no_ - t.last_used > age)) {
                t.evicted_drawn = t.drawn_since_load;
                destroy(t, false);
                t.evicted = true;
                ++evictions;
            }
        }
}

// Read-ahead asks made while another thread had the renderer (the replay thread drawing the frame in between,
// waiting in its acquire for the vblank): kept here and taken as the next frame starts, so the game's thread never
// waits on them (each sprite near the view asks during the game's update).
// A texture's file named (key non-empty) or a read-ahead ask (wanted 0/1), in the order the game made them.
struct Ask {
    int id, wanted;
    std::string key;
};
pthread_mutex_t g_ask_lock = PTHREAD_MUTEX_INITIALIZER;
std::vector<Ask> g_asks, g_asks_taken;

// The asks queued meanwhile, in their order (g_gpu_lock held): before anything newer, and before a frame draws.
void Renderer::take_asks() {
    pthread_mutex_lock(&g_ask_lock);
    g_asks_taken.swap(g_asks);
    pthread_mutex_unlock(&g_ask_lock);
    for (size_t i = 0; i < g_asks_taken.size(); ++i) {
        const Ask& a = g_asks_taken[i];
        if (!a.key.empty()) texture_file(a.id, a.key.c_str());
        else if (a.wanted == 4) warm(a.id);
        else if (a.wanted == 3) first(a.id);
        else if (a.wanted == 2) fill(a.id);
        else prefetch(a.id, a.wanted != 0);
    }
    g_asks_taken.clear();
}

void Renderer::frame(const ch360_frame* f) {
    ++frame_no_;
    double t0 = now_ms();
    unsigned uploads_at = uploads;   // the loader's textures taken here count as this frame's loads
    take_asks();
    take_loads();
    feed_prefetch();
    if (scene_report_due_ && !(g_log_loading || hold_feed_)) {
        scene_report_due_ = false;
        memory_report();
    }

    // Pass 1: which items meet their view (the glue worked out their boxes;
    // the scissor would clip the rest away: the map draws 17 MB of textures
    // wholly off screen), load what those draw, then run the uploads.
    Stage marker("vk: loading textures");
    on_view_.assign(f->item_count, 0);
    unsigned uploads0 = uploads_at;
    double fill[2] = { 0, 0 };   // pixels the items cover (their boxes in their views): the screen's, render textures'
    for (unsigned v = 0; v < f->view_count; ++v) {
        const ch360_view& view = f->views[v];
        float tw = view.target ? (float)view.tw : (float)W, th = view.target ? (float)view.th : (float)H;
        float rx0 = view.x < 0 ? 0 : view.x, ry0 = view.y < 0 ? 0 : view.y;
        float rx1 = view.x + view.w > tw ? tw : view.x + view.w, ry1 = view.y + view.h > th ? th : view.y + view.h;
        unsigned end = view.first_item + view.items;
        for (unsigned i = view.first_item; i < end && i < f->item_count; ++i) {
            const ch360_item& it = f->items[i];
            bool on = it.count > 0 && (it.x0 > it.x1 || (it.x1 >= rx0 && it.x0 <= rx1 && it.y1 >= ry0 && it.y0 <= ry1));
            on_view_[i] = on ? 1 : 0;
            if (!on) continue;
            if (it.x0 > it.x1) fill[view.target ? 1 : 0] += (double)(rx1 - rx0) * (ry1 - ry0);
            else {
                float ax0 = it.x0 > rx0 ? it.x0 : rx0, ax1 = it.x1 < rx1 ? it.x1 : rx1;
                float ay0 = it.y0 > ry0 ? it.y0 : ry0, ay1 = it.y1 < ry1 ? it.y1 : ry1;
                if (ax1 > ax0 && ay1 > ay0) fill[view.target ? 1 : 0] += (double)(ax1 - ax0) * (ay1 - ay0);
            }
            load_for(it.texture);
            // The light ray's two more textures, the film grain's overlay, the Kitchen's mask, the PostProcessing blits' own.
            if (it.mode == 6 || it.mode == 17 || it.mode == 43 || (it.mode >= FIRST_POSTFX_MODE && it.mode <= LAST_POSTFX_MODE))
                for (int k = 0; k < 2; ++k) load_for(it.textures[k]);
        }
    }
    finish_waits();
    if (frame_no_ % 600 == 300) room_report();
    double t1 = now_ms();
    Frame& fr = frames_[frame_];
    g_stage = "vk: waiting for the frame's fence";
    vkWaitForFences(dev_, 1, &fr.fence, VK_TRUE, ~(uint64_t)0);
    double t2 = now_ms();
    gpu_wait_ms += t2 - t1;
    vkResetFences(dev_, 1, &fr.fence);
    if (fr.query_count > 1) {
        uint64_t ts[QSLOTS];
        if (vkGetQueryPoolResults(dev_, fr.queries, 0, fr.query_count, sizeof(ts), ts, sizeof(uint64_t), VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
            double total = (double)(ts[fr.query_count - 1] - ts[0]) * ts_period_ms_;
            for (unsigned q = 1; q < fr.query_count; ++q) {
                double d = (double)(ts[q] - ts[q - 1]) * ts_period_ms_;
                stats_.gpu_kind[fr.query_kind[q]] += d;
                host_gpu_[fr.query_kind[q]] += d;
            }
            stats_.gpu_ms += total;
            stats_.gpu_frames += 1;
            host_gpu_[GPU_KINDS] += total;
            ++host_gpu_frames_;
        }
    }
    fr.query_count = 0;
    for (size_t i = 0; i < fr.dead.size(); ++i) {
        if (fr.dead[i].fb) vkDestroyFramebuffer(dev_, fr.dead[i].fb, NULL);
        if (fr.dead[i].set) vkFreeDescriptorSets(dev_, desc_pool_, 1, &fr.dead[i].set);
        if (fr.dead[i].view) vkDestroyImageView(dev_, fr.dead[i].view, NULL);
        if (fr.dead[i].image) vkDestroyImage(dev_, fr.dead[i].image, NULL);
        if (fr.dead[i].mem) vkFreeMemory(dev_, fr.dead[i].mem, NULL);
    }
    fr.dead.clear();
    free_targets();
    flush_uploads();
    double t3 = now_ms();

    uint32_t image = 0;
    g_stage = "vk: acquiring a swapchain image";
    VkResult r = vkAcquireNextImageKHR(dev_, swapchain_, ~(uint64_t)0, fr.acquired, VK_NULL_HANDLE, &image);
    if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) {
        vk(r, "vkAcquireNextImageKHR");
        return;
    }
    double t4 = now_ms();
    g_stage = "vk: recording";
    VkCommandBuffer cmd = fr.cmd;
    vkResetCommandBuffer(cmd, 0);
    VkCommandBufferBeginInfo bi;
    memset(&bi, 0, sizeof(bi));
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(cmd, &bi);
    // Every 4th frame timed on the GPU: a stamp as its work starts and as each run of passes of one
    // kind (render textures, effect blits, the screen) ends.
    bool timed = fr.queries != VK_NULL_HANDLE && frame_no_ % 4 == 0;
    int run_kind = -1;
    unsigned passes = 0;
    if (timed) {
        vkCmdResetQueryPool(cmd, fr.queries, 0, QSLOTS);
        vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, fr.queries, fr.query_count++);
    }
    auto stamp = [&](bool last) {   // the run of run_kind passes ends (the last slot kept for the frame's end)
        if (!timed || run_kind < 0 || fr.query_count >= (last ? QSLOTS : QSLOTS - 1)) return;
        fr.query_kind[fr.query_count] = (unsigned char)run_kind;
        vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, fr.queries, fr.query_count++);
    };
    auto kind_of = [&](const ch360_view& view) {
        if (view.target == 0) return (int)GPU_SCREEN;
        unsigned m = view.items && view.first_item < f->item_count ? f->items[view.first_item].mode : 0;
        return m >= 11 && m <= 18 ? (int)GPU_FX : (int)GPU_RT;
    };
    VkDeviceSize base = (VkDeviceSize)frame_ * VERTEX_RING;
    vkCmdBindVertexBuffers(cmd, 0, 1, &vbuf_, &base);
    ch360_vertex* ring = (ch360_vertex*)(vmap_ + base);
    size_t used = 0, cap = VERTEX_RING / sizeof(ch360_vertex);
    // More vertices than the ring holds: the largest items (a sky's or a cloud bank's layers, meshes of
    // thousands of triangles) are left out until the rest fits. The ring used to stop at the first item
    // that didn't fit, so everything drawn after Hilda Berg's night sky went (the twenty-second run).
    size_t drop_from = ~(size_t)0;
    unsigned drop_left = 0;
    {
        size_t need = 0;
        for (unsigned i = 0; i < f->item_count; ++i) need += f->items[i].count;
        if (need > cap) {
            size_t wanted = need;
            std::vector<unsigned> big;
            for (unsigned i = 0; i < f->item_count; ++i)
                if (f->items[i].count >= 3000) big.push_back(f->items[i].count);
            std::sort(big.begin(), big.end());
            while (need > cap && !big.empty()) {
                need -= big.back();
                drop_from = big.back();
                ++drop_left;
                big.pop_back();
            }
            if (!overflow_logged_)
                logf("vk: a frame wanted %u vertices of the ring's %u: its %u largest items left out", (unsigned)wanted, (unsigned)cap, drop_left);
            overflow_logged_ = true;
        }
    }

    // Pass 2: record the views' draws, consecutive items of one pipeline and
    // texture batched into one draw; each item's vertices are copied as the
    // glue wrote them. A render pass per run of views with one target: render
    // textures first (the engine lists them so), the screen last.
    VkPipeline bound = VK_NULL_HANDLE;
    VkPipelineLayout pushed = VK_NULL_HANDLE;   // the layout the viewport constants were last pushed with
    VkDescriptorSet bound_set = VK_NULL_HANDLE;
    size_t batch_start = 0, batch_count = 0;
    unsigned draws = 0;
    bool stencil_dirty = false;   // a mask has written the stencil since it was last cleared
    bool in_pass = false, screen_begun = false, skip_target = false;
    bool cur_hdr = false;   // the target being drawn is half floats
    bool hdr_logged = false;
    unsigned cur_target = 0;
    int pw = W, ph = H;
    float pc[4] = { 2.0f / W, -2.0f / H, -1.0f, 1.0f };
    auto flush = [&]() {
        if (batch_count) {
            vkCmdDraw(cmd, (uint32_t)batch_count, 1, (uint32_t)batch_start, 0);
            ++draws;
        }
        batch_start = used;
        batch_count = 0;
    };
    auto use_layout = [&](VkPipelineLayout layout) {
        if (layout != pushed) {
            vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(pc), pc);
            pushed = layout;
        }
    };
    auto begin = [&](const ch360_view& view) {
        flush();
        if (in_pass) vkCmdEndRenderPass(cmd);
        in_pass = false;
        int kind = kind_of(view);
        if (kind != run_kind) {
            stamp(false);
            run_kind = kind;
        }
        ++passes;
        cur_target = view.target;
        skip_target = false;
        cur_hdr = false;
        VkClearValue clears[2];
        memset(clears, 0, sizeof(clears));
        clears[1].depthStencil.depth = 1.0f;
        VkRenderPassBeginInfo rbi;
        memset(&rbi, 0, sizeof(rbi));
        rbi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        if (view.target == 0) {
            rbi.renderPass = screen_begun ? pass_load_ : pass_;
            rbi.framebuffer = fbs_[image];
            pw = W;
            ph = H;
            clears[0].color.float32[3] = 1.0f;
            // Unity's screen pixels (bottom-left origin) straight to clip space: y flips here.
            pc[0] = 2.0f / W; pc[1] = -2.0f / H; pc[2] = -1.0f; pc[3] = 1.0f;
            screen_begun = true;
        } else {
            Target* t = target(view.target, (int)view.tw, (int)view.th, (view.clear & 8) != 0);
            if (!t) {
                skip_target = true;
                return;
            }
            // Its pixels kept (a grab's copy gone on from, a camera that doesn't clear): loaded, once it has some.
            bool load = (view.clear & 4) && t->drawn;
            cur_hdr = t->hdr;
            rbi.renderPass = cur_hdr ? (load ? rt_hdr_pass_load_ : rt_hdr_pass_) : (load ? rt_pass_load_ : rt_pass_);
            t->drawn = true;
            rbi.framebuffer = t->fb;
            pw = (int)view.tw;
            ph = (int)view.th;
            // Cleared to its camera's colour, alpha too (a blit replaces it all).
            if (view.clear & 1) {
                clears[0].color.float32[0] = view.r;
                clears[0].color.float32[1] = view.g;
                clears[0].color.float32[2] = view.b;
                clears[0].color.float32[3] = view.a;
            }
            // A render texture's first row is Unity's bottom one, as a texture's is: no flip.
            pc[0] = 2.0f / pw; pc[1] = 2.0f / ph; pc[2] = -1.0f; pc[3] = -1.0f;
        }
        rbi.renderArea.extent.width = (uint32_t)pw;
        rbi.renderArea.extent.height = (uint32_t)ph;
        rbi.clearValueCount = 2;
        rbi.pClearValues = clears;
        vkCmdBeginRenderPass(cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
        VkViewport vp = { 0, 0, (float)pw, (float)ph, 0, 1 };
        vkCmdSetViewport(cmd, 0, 1, &vp);
        bound = VK_NULL_HANDLE;
        bound_set = VK_NULL_HANDLE;
        pushed = VK_NULL_HANDLE;
        use_layout(pipe_layout_);
        stencil_dirty = false;
        in_pass = true;
    };
    for (unsigned v = 0; v < f->view_count; ++v) {
        const ch360_view& view = f->views[v];
        bool first = !in_pass || view.target != cur_target;
        if (first && (skip_target ? view.target != cur_target : true)) begin(view);
        if (skip_target) continue;
        flush();
        VkRect2D sc;
        int x0 = (int)view.x, y0 = view.target ? (int)view.y : ph - (int)(view.y + view.h);
        sc.offset.x = x0 < 0 ? 0 : x0;
        sc.offset.y = y0 < 0 ? 0 : y0;
        sc.extent.width = (uint32_t)(view.w < 0 ? 0 : (view.w > pw ? pw : view.w));
        sc.extent.height = (uint32_t)(view.h < 0 ? 0 : (view.h > ph ? ph : view.h));
        vkCmdSetScissor(cmd, 0, 1, &sc);
        // A camera that clears depth clears the stencil too (Unity): only needed once a mask wrote it.
        if ((view.clear & 2) && stencil_dirty) {
            VkClearAttachment ca;
            memset(&ca, 0, sizeof(ca));
            ca.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
            ca.clearValue.depthStencil.depth = 1.0f;
            VkClearRect cr;
            cr.rect = sc;
            cr.baseArrayLayer = 0;
            cr.layerCount = 1;
            vkCmdClearAttachments(cmd, 1, &ca, 1, &cr);
            stencil_dirty = false;
        }
        // A render texture's first view, over all of it, was cleared with its pass.
        bool whole = view.x <= 0 && view.y <= 0 && view.x + view.w >= pw && view.y + view.h >= ph;
        if ((view.clear & 1) && !(first && view.target && whole)) {
            VkClearAttachment ca;
            memset(&ca, 0, sizeof(ca));
            ca.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            ca.clearValue.color.float32[0] = view.r;
            ca.clearValue.color.float32[1] = view.g;
            ca.clearValue.color.float32[2] = view.b;
            ca.clearValue.color.float32[3] = view.target ? view.a : 1.0f;
            VkClearRect cr;
            cr.rect = sc;
            cr.baseArrayLayer = 0;
            cr.layerCount = 1;
            vkCmdClearAttachments(cmd, 1, &ca, 1, &cr);
        }
        unsigned end = view.first_item + view.items;
        for (unsigned i = view.first_item; i < end && i < f->item_count; ++i) {
            const ch360_item& it = f->items[i];
            if (!on_view_[i]) continue;
            Tex* t = it.texture >= 0 ? sampled(it.texture) : &white_;
            if (!t || !t->image) {
                if (it.texture >= 0 && it.texture < CH360_RT_BASE) draw_without(it.texture, t);
                continue;
            }
            unsigned mode = it.mode;
            if (mode >= FIRST_PASS_MODE && mode <= LAST_PASS_MODE) {
                // The game's blend and mask shaders: the item drawn once per pass, each with its state.
                const FxPasses& ps = PASSES[mode - FIRST_PASS_MODE];
                if (ps.n == 0) continue;
                if (cur_hdr) {   // their pipelines are the eight-bit targets'
                    if (!hdr_logged) logf("vk: item mode %u into a half-float target (not drawn)", mode);
                    hdr_logged = true;
                    continue;
                }
                if (used + it.count > cap) break;
                flush();
                Tex* g = it.textures[0] >= 0 ? sampled(it.textures[0]) : NULL;   // a grab, the grab shaders'
                VkDescriptorSet sets[2] = { t->set, g && g->image ? g->set : white_.set };
                g_memcpy(&ring[used], &f->vertices[it.first], it.count * sizeof(ch360_vertex));
                // A pass with no stencil of its own takes the item's sprite mask interaction, as Unity draws
                // every shader of a masked sprite (UGUI masks are clipped before this, ch360_imports.c).
                int own = it.stencil == 3 ? STENCIL_INSIDE : it.stencil == 4 ? STENCIL_OUTSIDE : STENCIL_NONE;
                for (int k = 0; k < ps.n; ++k) {
                    FxPass q = ps.p[k];
                    if (q.stencil == STENCIL_NONE && own != STENCIL_NONE) { q.stencil = (signed char)own; q.ref = 1; }
                    VkPipeline pp = pass_pipeline(q);
                    if (!pp) continue;
                    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pp);
                    if (k == 0) {
                        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, fx_layout_, 0, 2, sets, 0, NULL);
                        pushed = VK_NULL_HANDLE;
                        use_layout(fx_layout_);
                        vkCmdPushConstants(cmd, fx_layout_, VK_SHADER_STAGE_FRAGMENT_BIT, 16, 48, it.params);
                    }
                    if (ps.p[k].lo != 0.0f || ps.p[k].hi != 0.0f) {   // the pass's band or cap into p2.xy
                        float band[2] = { ps.p[k].lo, ps.p[k].hi };
                        vkCmdPushConstants(cmd, fx_layout_, VK_SHADER_STAGE_FRAGMENT_BIT, 48, sizeof(band), band);
                    }
                    if (ps.p[k].stencil == STENCIL_WRITE) stencil_dirty = true;
                    vkCmdDraw(cmd, it.count, 1, (uint32_t)used, 0);
                    ++draws;
                }
                used += it.count;
                batch_start = used;
                bound = VK_NULL_HANDLE;
                bound_set = VK_NULL_HANDLE;
                continue;
            }
            int m = mode < 20 ? (int)PIPE_MODE[mode]
                  : mode >= FIRST_POSTFX_MODE && mode <= LAST_POSTFX_MODE ? (int)(MODE_BLOOM_PRE + (mode - FIRST_POSTFX_MODE))
                  : (int)MODE_SPRITE;
            VkPipeline pipe;
            if (mode == 7) {   // a sprite mask: the stencil alone
                if (it.stencil != 1 && it.stencil != 2) continue;
                pipe = mask_pipes_[it.stencil - 1];
                stencil_dirty = true;
            } else {
                pipe = pipeline(m, it.stencil == 3 ? STENCIL_INSIDE : it.stencil == 4 ? STENCIL_OUTSIDE : STENCIL_NONE, cur_hdr);
                if (!pipe) {
                    if (cur_hdr && !hdr_logged) logf("vk: item mode %u into a half-float target (not drawn)", mode);
                    if (cur_hdr) hdr_logged = true;
                    continue;
                }
            }
            if (drop_left > 0 && it.count >= drop_from) {
                --drop_left;
                ++ring_drops;
                continue;
            }
            if (used + it.count > cap) {
                if (!overflow_logged_) logf("vk: vertex ring full (%u vertices)", (unsigned)cap);
                overflow_logged_ = true;
                ++ring_drops;
                continue;
            }
            if (m == MODE_LIGHTRAY || m >= FIRST_FX) {
                // A draw of its own: more textures and its floats (the light ray three textures and
                // three floats; the effects two and twelve; the uber blit three and twelve).
                flush();
                bool ray = m == MODE_LIGHTRAY, three = ray || m == MODE_UBER;
                VkPipelineLayout layout = ray ? ray_layout_ : m == MODE_UBER ? fx3_layout_ : fx_layout_;
                Tex* e[2];
                for (int k = 0; k < 2; ++k) {
                    e[k] = it.textures[k] >= 0 ? sampled(it.textures[k]) : NULL;
                    if (!e[k] || !e[k]->image) e[k] = &white_;
                }
                VkDescriptorSet sets[3] = { t->set, e[0]->set, e[1]->set };
                vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
                vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, three ? 3 : 2, sets, 0, NULL);
                pushed = VK_NULL_HANDLE;
                use_layout(layout);
                const float* params = it.params;
                float bokeh[12];
                if (m == MODE_BOKEH_S || m == MODE_BOKEH_M || m == MODE_BOKEH_L || m == MODE_BOKEH_XL) {
                    // The bokeh's loop count after p0 (bokeh_s/m/l/xl.frag): an int in the block, which xost keeps
                    // as a hardware loop (unrolled, the kernels need more than the 64 registers): the small
                    // kernel's rings step by 2 pi / 5, the others' by 2 pi / 7.
                    memcpy(bokeh, it.params, sizeof(bokeh));
                    int32_t passes = m == MODE_BOKEH_S ? 5 : 7;
                    memcpy(&bokeh[4], &passes, sizeof(passes));
                    params = bokeh;
                }
                vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_FRAGMENT_BIT, 16, ray ? 16 : 48, params);
                g_memcpy(&ring[used], &f->vertices[it.first], it.count * sizeof(ch360_vertex));
                vkCmdDraw(cmd, it.count, 1, (uint32_t)used, 0);
                ++draws;
                used += it.count;
                batch_start = used;
                bound = pipe;
                bound_set = VK_NULL_HANDLE;
                continue;
            }
            if (pipe != bound || t->set != bound_set) {
                flush();
                if (pipe != bound) vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
                use_layout(pipe_layout_);
                if (t->set != bound_set)
                    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe_layout_, 0, 1, &t->set, 0, NULL);
                bound = pipe;
                bound_set = t->set;
            }
            g_memcpy(&ring[used], &f->vertices[it.first], it.count * sizeof(ch360_vertex));
            used += it.count;
            batch_count += it.count;
        }
    }
    flush();
    if (in_pass) vkCmdEndRenderPass(cmd);
    if (!screen_begun) {   // nothing drew to the screen: present it cleared
        ch360_view none;
        memset(&none, 0, sizeof(none));
        begin(none);
        vkCmdEndRenderPass(cmd);
    }
    stamp(true);
    vkEndCommandBuffer(cmd);
    double t5 = now_ms();
    VkPipelineStageFlags stage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    VkSubmitInfo si;
    memset(&si, 0, sizeof(si));
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.waitSemaphoreCount = 1;
    si.pWaitSemaphores = &fr.acquired;
    si.pWaitDstStageMask = &stage;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd;
    si.signalSemaphoreCount = 1;
    si.pSignalSemaphores = &fr.rendered;
    g_stage = "vk: submitting";
    vk(vkQueueSubmit(queue_, 1, &si, fr.fence), "vkQueueSubmit");
    double t6 = now_ms();
    VkPresentInfoKHR pi;
    memset(&pi, 0, sizeof(pi));
    pi.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
    pi.waitSemaphoreCount = 1;
    pi.pWaitSemaphores = &fr.rendered;
    pi.swapchainCount = 1;
    pi.pSwapchains = &swapchain_;
    pi.pImageIndices = &image;
    g_stage = "vk: presenting";
    vk(vkQueuePresentKHR(queue_, &pi), "vkQueuePresentKHR");
    double t7 = now_ms();
    present_ms += t7 - t6;
    frame_ = (frame_ + 1) % FRAMES;
    g_stage = "vk: evicting";
    evict();
    g_texture_bytes = texture_bytes_;

    // Where the host's part of a frame goes, averaged over 300 frames (after
    // the player's FRAMES line): the glue writing the list, pass 1 with its
    // texture loads, the GPU fence, uploads, acquiring, recording (vertex
    // copies), vkQueueSubmit and present.
    host_ms_[0] += f->build_ms;
    host_ms_[1] += t1 - t0;
    host_ms_[2] += t2 - t1;
    host_ms_[3] += t3 - t2;
    host_ms_[4] += t4 - t3;
    host_ms_[5] += t5 - t4;
    host_ms_[6] += t6 - t5;
    host_ms_[7] += t7 - t6;
    host_draws_ += draws;
    host_vertices_ += used;
    host_items_ += f->item_count;
    host_passes_ += passes;
    // Forest Follies' frames had 43,000 vertices (the glue's 9 ms) where the PC's bot saw 7,000: the window's
    // densest frame names the textures drawing most of them.
    if (f->vertex_count > 15000 && f->vertex_count > dense_verts_) {
        dense_verts_ = f->vertex_count;
        dense_frame_ = frame_no_;
        std::map<int, unsigned> by;
        for (unsigned i = 0; i < f->item_count; ++i) by[f->items[i].texture] += f->items[i].count;
        std::vector<std::pair<unsigned, int> > top;
        for (std::map<int, unsigned>::iterator i = by.begin(); i != by.end(); ++i) top.push_back(std::make_pair(i->second, i->first));
        std::sort(top.rbegin(), top.rend());
        size_t at = 0;
        dense_top_[0] = 0;
        for (size_t k = 0; k < top.size() && k < 4 && at < sizeof(dense_top_) - 1; ++k) {
            Tex* t = top[k].second < CH360_RT_BASE ? tex(top[k].second) : NULL;
            std::string name = t && !t->key.empty() ? t->key.substr(0, t->key.find("_CAB-")) : "render texture";
            if (t && t->key.size() > 6 && t->key.find("_c", t->key.size() - 6) != std::string::npos) name += t->key.substr(t->key.rfind("_c"));
            at += (size_t)snprintf(dense_top_ + at, sizeof(dense_top_) - at, "%s%s %u", k ? ", " : "", name.c_str(), top[k].first);
        }
    }
    host_fill_[0] += fill[0] / (W * H);
    host_fill_[1] += fill[1] / (W * H);
    stats_.frames += 1;
    stats_.fence_ms += t2 - t1;
    stats_.present_ms += t7 - t6;
    stats_.host_ms += t6 - t0;
    stats_.loads_ms += t1 - t0;
    stats_.uploads_ms += t3 - t2;
    stats_.textures += uploads - uploads0;
    stats_.fill_screen += fill[0] / (W * H);
    stats_.fill_offscreen += fill[1] / (W * H);
    stats_.draws += draws;
    stats_.passes += passes;
    // A host part over 12 ms (texture loads, a GPU behind, uploads...) said frame by frame, six a window.
    if (t6 - t0 > 12.0) {
        stats_.slow += 1;
        ++host_slow_;
        if (host_slow_logged_ < 6 && ch360_verbose) {
            ++host_slow_logged_;
            logf("HOST SLOW frame %u: %.1f ms: boxes+loads %.1f (%u textures), fence %.1f, uploads %.1f, acquire %.1f, record %.1f, "
                 "submit %.1f, present %.1f; %u draws, %u passes, %u items", frame_no_, t6 - t0, t1 - t0, uploads - uploads0, t2 - t1,
                 t3 - t2, t4 - t3, t5 - t4, t6 - t5, t7 - t6, draws, passes, f->item_count);
        }
    }
    if (frame_no_ % 300 == 0) {
        logf("HOST frames %u-%u: glue %.1f, boxes+loads %.1f, fence %.1f, uploads %.1f, acquire %.1f, record %.1f, submit %.1f, "
             "present %.1f ms/frame; %u draws, %u vertices, %u items a frame; %u items left on halved atlas pages so far; "
             "%u items drawn without their texture",
             frame_no_ - 299, frame_no_, host_ms_[0] / 300, host_ms_[1] / 300, host_ms_[2] / 300, host_ms_[3] / 300,
             host_ms_[4] / 300, host_ms_[5] / 300, host_ms_[6] / 300, host_ms_[7] / 300, host_draws_ / 300,
             (unsigned)(host_vertices_ / 300), host_items_ / 300, ch360_remap_misses(), without_items_);
        without_items_ = 0;
        // The GPU's own time (time stamps on every 4th frame), the passes and the pixels the items cover.
        double gf = host_gpu_frames_ ? host_gpu_frames_ : 1;
        logf("GPU frames %u-%u: %.1f ms/frame (render textures %.1f, effects %.1f, screen %.1f; %u frames timed); %.1f passes a frame; "
             "fill %.2f screens + %.2f in render textures a frame; %u slow host parts (%u said); effects over nothing so far: %u views "
             "left out, %u passes made clears, %u sprites left out",
             frame_no_ - 299, frame_no_, host_gpu_[GPU_KINDS] / gf, host_gpu_[GPU_RT] / gf, host_gpu_[GPU_FX] / gf, host_gpu_[GPU_SCREEN] / gf,
             host_gpu_frames_, host_passes_ / 300.0, host_fill_[0] / 300, host_fill_[1] / 300, host_slow_, host_slow_logged_,
             ch360_fold_counts(NULL, NULL, NULL), fold_cleared_now(), fold_items_now());
        if (dense_verts_) logf("HOST densest frame %u: %u vertices: %s", dense_frame_, dense_verts_, dense_top_);
        dense_verts_ = 0;
        memset(host_ms_, 0, sizeof(host_ms_));
        memset(host_gpu_, 0, sizeof(host_gpu_));
        memset(host_fill_, 0, sizeof(host_fill_));
        host_draws_ = host_items_ = 0;
        host_vertices_ = 0;
        host_gpu_frames_ = host_passes_ = host_slow_ = host_slow_logged_ = 0;
    }
}

Renderer* g_renderer = NULL;

// ------------------------------------------------------------ the loading screen kept moving

// Frames the game marks as its loading screen (the hourglass faded in on a black screen: ConsoleHost's
// LoadingScreen) are kept, and while the game thread is held up past REPLAY_AFTER_MS a thread on
// hardware thread 3 draws them again until the game draws, the kept frame nearest where the
// hourglass's animation would be by then (the game sends where it is in its cycle with each frame;
// the twentieth run's guess at the cycle from repeated frames looped a few frames too fast). The frames
// are kept one per slot of the cycle, from every cycle the screen has shown: the last 96 frames held
// 12-67 of a 2.2 s cycle, so a long hold-up drew its first part over and over (the twenty-first run): a scene's activation
// (its Awakes and Starts) and the full collections of a load held the hourglass still for 0.7-2.2 s
// (the eighteenth and nineteenth runs). The renderer is used by one thread at a time (g_gpu_lock).
pthread_mutex_t g_gpu_lock = PTHREAD_MUTEX_INITIALIZER;
struct GpuLock {
    GpuLock() { pthread_mutex_lock(&g_gpu_lock); }
    ~GpuLock() { pthread_mutex_unlock(&g_gpu_lock); }
};
const unsigned RECORD = 64;            // slots over the hourglass's cycle (~35 ms each for its 2.2 s)
// Two vblanks without a game frame: a load's game frames came 50-100 ms apart and the hourglass stepped
// between them (the twenty-fourth run).
const double REPLAY_AFTER_MS = 34;
struct Recorded {
    bool kept;
    unsigned phase;                    // where the hourglass was in its cycle, ms
    std::vector<ch360_view> views;
    std::vector<ch360_item> items;
    std::vector<ch360_vertex> verts;
};
// The kept frames, a set for each loading screen (ConsoleHost.LoadingScreen's kind: the hourglass on black, or black
// with only the film grain and crackle; its cycle; and what the frames show: their items and modes, not textures, the
// hourglass's frames may be on pages of their own). A set stays from one load to the next while it's the same screen,
// so a hold-up in a load's first frames (before the game recorded the cycle again) has the whole cycle to draw from;
// and the black screen's set stays through the hourglass's loads: every load starts on black (SceneLoader.load_cr's
// GC.Collect and unloads come on the hourglass's first frame of fading in), one set forgot the other each time, and
// those 1-3 s hold-ups showed a still screen (the forty-seventh run), as did the results screen's and King Dice's
// rooms' loads, black throughout.
// The iris all but closed (KIND_IRIS: SceneLoader's Iris_In in its last three frames, a hole of under 3% of the screen)
// is shown, never kept, and a hold-up on it draws the black screen's frames: load_cr's collection and the old scene's
// unload come on that frame (irisIn_cr waits 0.6 s of the iris's 0.67), and it held still for 1.5-1.8 s at the start of
// every load (the forty-eighth run).
const unsigned KIND_HOURGLASS = 0, KIND_BLACK = 1, KIND_FADING = 2, KIND_IRIS = 3, SETS = 6;
struct RecSet {
    bool used;
    unsigned kind, period, shape;
    unsigned count, head;              // slots holding a frame, the newest frame's slot
    unsigned long long touched;
    Recorded slot[RECORD];
};
RecSet g_sets[SETS];
RecSet* g_cur = NULL;                  // the set the last loading frame drew from or into (the replay's)
unsigned long long g_set_clock = 0;

unsigned loading_shape(const ch360_frame* f) {
    unsigned h = f->item_count * 2654435761u;
    for (unsigned k = 0; k < f->item_count; ++k) {
        const ch360_item& it = f->items[k];
        h = (h ^ (it.mode * 131u + 7u)) * 16777619u;
    }
    return h;
}

void forget_set(RecSet& s) {
    for (unsigned k = 0; k < RECORD; ++k) {
        s.slot[k].kept = false;
        std::vector<ch360_view>().swap(s.slot[k].views);
        std::vector<ch360_item>().swap(s.slot[k].items);
        std::vector<ch360_vertex>().swap(s.slot[k].verts);
    }
    s.count = s.head = 0;
    s.used = false;
}

// The set for this screen (made, in place of the one used longest ago, if want_new).
RecSet* find_set(unsigned kind, unsigned period, unsigned shape, bool any_shape, bool want_new) {
    RecSet* best = NULL;
    for (unsigned i = 0; i < SETS; ++i) {
        RecSet& s = g_sets[i];
        if (!s.used || s.kind != kind || s.period != period || (!any_shape && s.shape != shape)) continue;
        if (!best || s.touched > best->touched) best = &s;
    }
    if (best || !want_new) return best;
    RecSet* old = &g_sets[0];
    for (unsigned i = 0; i < SETS; ++i) {
        if (!g_sets[i].used) { old = &g_sets[i]; break; }
        if (g_sets[i].touched < old->touched) old = &g_sets[i];
    }
    forget_set(*old);
    old->used = true;
    old->kind = kind;
    old->period = period;
    old->shape = shape;
    return old;
}

bool g_loading_screen = false;               // the last frame the game drew was the loading screen
double g_last_draw_ms = 0;

// A loading screen's frame kept: the hourglass and the fader over the load's empty scene draw 6-10 items and
// a few hundred vertices. Behind the fader the scene before it or the level being held can still draw (40-55
// items, 8,000-38,000 vertices): those frames were kept too, each slot keeping its vectors' room after (16 MB
// of the host's heap from Hilda Berg's hold on, the twenty-ninth run's textures 100 MB down to 82), and
// forgot the hourglass's frames (one slot left for a 4 s hold-up). They are shown, and count as the loading
// screen, but aren't kept.
const unsigned RECORD_ITEMS = 24, RECORD_VERTICES = 2048;

// After the game's draw (g_gpu_lock held); a frame recorded ahead (0x40000000: the hourglass's other
// frames, ConsoleHost.RecordHourglass) only fills its slot.
void record_loading(const ch360_frame* f) {
    bool ahead = (f->loading & 0x40000000u) != 0;
    if (!f->loading) {
        g_loading_screen = false;   // the sets stay for the next loading screen
        if (!ahead) g_log_loading = false;
        return;
    }
    unsigned kind = (f->loading >> 28) & 3, period = (f->loading >> 16) & 0xFFF;
    bool big = f->item_count > RECORD_ITEMS || f->vertex_count > RECORD_VERTICES;
    if (kind == KIND_FADING || kind == KIND_IRIS || big) {
        if (ahead) return;
        // Shown, not kept: the hourglass fading in or out, the iris closing, or the screen with a scene still drawing
        // behind its fader. A hold-up then draws the kept frames of its kind (the hourglass's for a fading one, else the
        // black ones).
        RecSet* s = kind == KIND_FADING ? find_set(KIND_HOURGLASS, period, 0, true, false)
                                        : find_set(kind == KIND_IRIS ? KIND_BLACK : kind, period, 0, true, false);
        if (!s) s = find_set(KIND_BLACK, period, 0, true, false);
        if (!s)
            for (unsigned i = 0; i < SETS; ++i)
                if (g_sets[i].used && g_sets[i].kind == KIND_BLACK && (!s || g_sets[i].touched > s->touched)) s = &g_sets[i];
        if (s) { s->touched = ++g_set_clock; g_cur = s; }
        g_loading_screen = s != NULL;
        g_log_loading = true;
        return;
    }
    RecSet* s = find_set(kind, period, loading_shape(f), false, true);
    s->touched = ++g_set_clock;
    unsigned phase = period ? (f->loading & 0xFFFF) % period : 0;
    unsigned at = period ? (unsigned)((unsigned long long)phase * RECORD / period) : 0;
    Recorded& r = s->slot[at];
    if (!r.kept) ++s->count;
    r.kept = true;
    r.phase = phase;
    r.views.assign(f->views, f->views + f->view_count);
    r.items.assign(f->items, f->items + f->item_count);
    r.verts.assign(f->vertices, f->vertices + f->vertex_count);
    if (ahead) return;
    s->head = at;
    g_cur = s;
    g_loading_screen = true;
    g_log_loading = true;
}

// The kept frame to draw when the screen is at phase ms of its cycle: the newest of those nearest before it (the
// newest frame if the cycle isn't known).
unsigned replay_pick(const RecSet& s, unsigned phase) {
    unsigned best = s.head, gap = ~0u;
    if (!s.period) return s.head;
    for (unsigned i = 0; i < RECORD; ++i) {
        if (!s.slot[i].kept) continue;
        unsigned d = (phase + s.period - s.slot[i].phase) % s.period;
        if (d < gap) { gap = d; best = i; }
    }
    return best;
}

extern bool g_tw_ready;            // the frame in between (below)
static void draw_tween_locked();

void* replay_thread(void*) {
    xsdk_thread_move(3);
    unsigned from_phase = 0, drawn = 0, last = ~0u;
    double stall_from = 0;
    bool replaying = false;
    RecSet* replay_set = NULL;
    for (;;) {
        struct timespec ts = { 0, 4000000 };
        g_replay_stage = "sleeping";
        nanosleep(&ts, NULL);
        g_replay_stage = "waiting for the renderer";
        pthread_mutex_lock(&g_gpu_lock);
        g_replay_stage = "checking";
        if (g_tw_ready) {
            g_replay_stage = "drawing the frame in between";
            const char* game_stage = (const char*)g_stage;   // the renderer's markers name the game thread's
            draw_tween_locked();
            g_stage = game_stage;
            pthread_mutex_unlock(&g_gpu_lock);
            continue;
        }
        double t = now_ms();
        RecSet* set = g_cur;
        bool stalled = g_renderer && g_loading_screen && set && set->count >= 8 && t - g_last_draw_ms >= REPLAY_AFTER_MS;
        if (stalled) {
            if (!replaying) {
                from_phase = set->slot[set->head].phase;
                drawn = 0;
                last = ~0u;
                stall_from = g_last_draw_ms;
                replaying = true;
                replay_set = set;
            }
            if (set != replay_set) {   // the frames' set changed (not while the game is held up): start again
                replay_set = set;
                from_phase = set->slot[set->head].phase;
                last = ~0u;
            }
            unsigned phase = set->period ? (unsigned)((from_phase + (unsigned long long)(t - stall_from)) % set->period) : 0;
            unsigned pick = replay_pick(*set, phase);
            if (pick == last) {   // the same picture: wait
                pthread_mutex_unlock(&g_gpu_lock);
                continue;
            }
            last = pick;
            const Recorded& r = set->slot[pick];
            ch360_frame f;
            memset(&f, 0, sizeof(f));
            f.views = r.views.empty() ? NULL : &r.views[0];
            f.view_count = (unsigned)r.views.size();
            f.items = r.items.empty() ? NULL : &r.items[0];
            f.item_count = (unsigned)r.items.size();
            f.vertices = r.verts.empty() ? NULL : &r.verts[0];
            f.vertex_count = (unsigned)r.verts.size();
            f.loading = 0x80000000u;
            g_replay_stage = "drawing a kept frame";
            g_renderer->frame(&f);   // presents at the next vblank
            ++drawn;
        } else if (replaying) {
            replaying = false;
            logf("HOST loading screen: %u frames drawn again over a %u ms hold-up (%s, a cycle of %u ms, %u of 64 slots kept)", drawn,
                 (unsigned)(g_last_draw_ms - stall_from), replay_set && replay_set->kind == KIND_BLACK ? "black" : "the hourglass",
                 replay_set ? replay_set->period : 0, replay_set ? replay_set->count : 0);
        }
        pthread_mutex_unlock(&g_gpu_lock);
    }
    return NULL;
}

// ------------------------------------------------------------ audio

// The player mixes 48 kHz stereo each frame (ch360_plat_audio); a thread
// feeds xsdk's audio frames (256 samples, six channels) from a ring; a full
// ring drops the oldest samples. The player keeps the ring a little ahead
// (ch360_plat_audio_queued, ConsoleHost.AudioLead), and when a frame comes
// late and the ring runs low the thread mixes the last mix's voices on itself
// (ch360_mix_extend): silence only when nothing plays.
const unsigned AUDIO_RING = 96000; // frames (2 s)
float g_ring[AUDIO_RING * 2];
volatile unsigned g_ring_read = 0, g_ring_write = 0;
pthread_mutex_t g_audio_lock = PTHREAD_MUTEX_INITIALIZER;
bool g_audio_open = false;
unsigned g_audio_underruns = 0;

// Under this many frames left before an output frame, the thread mixes the voices on (ch360_mix_extend),
// 256 at a time. The loading screen's crackle through a load's hold-ups (up to ~4 s with nothing mixed)
// and every slow frame's gap (the twenty-ninth run: a crackle at each) are the voices going on now. It
// replaced a loop of the loading screen's last 0.75 s, which played what was heard last as the screen came
// up (a sound repeating and skipping before Hilda Berg's load) and no other gap.
const unsigned AUDIO_LOW = 512;

void* audio_thread(void*) {
    xsdk_thread_move(4);
    for (;;) {
        float* out = NULL;
        if (xsdk_audio_next_frame(0, &out) != 0 || !out) {
            struct timespec ts = { 0, 2000000 };
            nanosleep(&ts, NULL);
            continue;
        }
        memset(out, 0, XSDK_AUDIO_FRAME_FLOATS * sizeof(float));
        float* left = out + XSDK_AUDIO_FRONT_LEFT * XSDK_AUDIO_FRAME_SAMPLES;
        float* right = out + XSDK_AUDIO_FRONT_RIGHT * XSDK_AUDIO_FRAME_SAMPLES;
        pthread_mutex_lock(&g_audio_lock);
        unsigned avail = g_ring_write - g_ring_read;
        pthread_mutex_unlock(&g_audio_lock);
        // the game's frame is late: its voices go on (not under g_audio_lock: the mixer takes it to write)
        for (int k = 0; k < 8 && avail < AUDIO_LOW; ++k) {
            int n = ch360_mix_extend(XSDK_AUDIO_FRAME_SAMPLES);
            if (n <= 0) break;
            avail += (unsigned)n;
        }
        pthread_mutex_lock(&g_audio_lock);
        if (g_ring_write - g_ring_read < XSDK_AUDIO_FRAME_SAMPLES) ++g_audio_underruns;
        for (int i = 0; i < XSDK_AUDIO_FRAME_SAMPLES && g_ring_read != g_ring_write; ++i) {
            unsigned at = (g_ring_read % AUDIO_RING) * 2;
            float l = g_ring[at], r = g_ring[at + 1];
            ++g_ring_read;
            left[i] = l < -1.0f ? -1.0f : l > 1.0f ? 1.0f : l;
            right[i] = r < -1.0f ? -1.0f : r > 1.0f ? 1.0f : r;
        }
        pthread_mutex_unlock(&g_audio_lock);
        xsdk_audio_queue_frame();
    }
    return NULL;
}

// ------------------------------------------------------------ frame loop state

unsigned g_frames = 0;
double g_frame_start = 0, g_logic_ms = 0, g_worst_ms = 0;
unsigned g_slow = 0, g_held_quit = 0;
bool g_back_was = false;

}  // namespace

// ------------------------------------------------------------ the platform layer

// The host's tallies since the last call, for the player's per-scene summaries (u32s: counts, ms x 100, fill x 100).
extern "C" void ch360_plat_host_stats(unsigned* out, int n) {
    if (!g_renderer || n <= 0) return;
    GpuLock lock;
    HostStats& s = g_renderer->stats_;
    static unsigned underruns_seen = 0;
    unsigned f, tot;
    memory_mb(&f, &tot);
    double v[CH360_HOST_STATS] = {
        s.frames, s.gpu_frames, s.gpu_ms * 100, s.gpu_kind[GPU_RT] * 100, s.gpu_kind[GPU_FX] * 100, s.gpu_kind[GPU_SCREEN] * 100,
        s.fence_ms * 100, s.present_ms * 100, s.host_ms * 100, s.loads_ms * 100, s.uploads_ms * 100, s.textures,
        s.fill_screen * 100, s.fill_offscreen * 100, s.draws, s.passes, (double)(g_audio_underruns - underruns_seen),
        (double)(g_renderer->texture_bytes() >> 20), (double)f, s.slow, s.demand, s.again };
    underruns_seen = g_audio_underruns;
    for (int i = 0; i < n && i < CH360_HOST_STATS; ++i) out[i] = v[i] < 0 ? 0 : v[i] > 4294967295.0 ? 0xFFFFFFFFu : (unsigned)v[i];
    memset(&s, 0, sizeof(s));
    Renderer::WaitCauses& w = g_renderer->waits_;
    // the loader since the last line: what it read from the drive and how fast, and its decoding time
    static double read0 = 0, dec0 = 0;
    static unsigned long long bytes0 = 0;
    double rd = ch360_pack_read_ms - read0, dc = ch360_pack_decode_ms - dec0;
    unsigned long long by = ch360_pack_read_bytes - bytes0;
    read0 = ch360_pack_read_ms;
    dec0 = ch360_pack_decode_ms;
    bytes0 = ch360_pack_read_bytes;
    logf("HOST texture waits: %u never asked ahead, %u asked and held back, %u asked and still being read, %u let go before; "
         "the read-ahead held back by memory in %u frames (%u MB free at the least); pages decoded from their kept stored bytes %u, "
         "from the drive %u; the loader read %u MB in %u ms (%u MB/s), decoded in %u ms",
         w.never, w.queued, w.reading, w.let_go, w.held_frames, w.held_low_mb, w.from_memory, w.from_drive,
         (unsigned)(by >> 20), (unsigned)rd, rd > 0 ? (unsigned)((double)by / rd / 1048.576) : 0u, (unsigned)dc);
    memset(&w, 0, sizeof(w));
}

namespace {
extern unsigned g_tweens_drawn;   // the frames drawn in between (below)

// The every-600-frames report, on the log's thread: newlib's heap walk (mallinfo) and the renderer's figures (read
// without its lock: a report, not a measurement) cost the game's thread a vblank under the locked 30.
void host_report() {
    if (!g_renderer) {
        g_report_due = false;
        return;
    }
    unsigned f, tot;
    memory_mb(&f, &tot);
    struct mallinfo mi = mallinfo();   // newlib's heap: grown to (arena), in use
    // Times in tenths of a millisecond (integers only in the log).
    logf("frame %u: %u ms/frame x10 (worst %u, %u over 17.5); gpu wait %u, present %u; memory %u MB free of %u, player %u MB (%u given back: %u "
         "commits, %u decommits, room made %u times), textures %u MB (%u uploads, %u evicted), stored %u MB; host heap %u MB (%u in use); items left out for the vertex ring %u; audio underruns %u, "
         "%u ms carried on; %u frames drawn in between",
         g_report_frames, (unsigned)(g_report_logic_ms / 60), (unsigned)(g_report_worst_ms * 10), g_report_slow,
         (unsigned)(g_renderer->gpu_wait_ms / 60), (unsigned)(g_renderer->present_ms / 60), f, tot, ch360_memory_kb() / 1024,
         ch360_gc_memory(NULL, NULL) / 1024, g_gc_commits, g_gc_decommits, g_gc_made_room, (unsigned)(g_renderer->texture_bytes() >> 20), g_renderer->uploads, g_renderer->evictions,
         (unsigned)(g_renderer->stored_bytes() >> 20), (unsigned)(mi.arena >> 20), (unsigned)(mi.uordblks >> 20), g_renderer->ring_drops,
         g_audio_underruns, (unsigned)(ch360_mix_carried() / 48), g_tweens_drawn);
    unsigned am[7];
    ch360_audio_memory(am);
    logf("audio memory: %u clips decoded %u KB (peak %u), compressed %u KB open + %u KB kept, stream buffers %u KB, %u decoders",
         am[0], am[1], am[2], am[3], am[4], am[5], am[6]);
    g_renderer->gpu_wait_ms = g_renderer->present_ms = 0;
    g_report_due = false;
}
}  // namespace

extern "C" int ch360_plat_frame_begin(void) {
    g_stage = "host: frame begin";
    double t = now_ms();
    if (g_frames > 0) {
        double ms = t - g_frame_start;
        g_logic_ms += ms;
        if (ms > g_worst_ms) g_worst_ms = ms;
        if (ms > 17.5) ++g_slow;
    }
    g_frame_start = t;
    if (g_frames > 0 && g_frames % 600 == 0 && !g_report_due) {
        // the game's figures now; the rest, and the writing, on the log's thread (host_report)
        g_report_frames = g_frames;
        g_report_logic_ms = g_logic_ms;
        g_report_worst_ms = g_worst_ms;
        g_report_slow = g_slow;
        g_report_due = true;
        g_logic_ms = g_worst_ms = 0;
        g_slow = 0;
    }
    ++g_frames;
    g_frames_seen = g_frames;
    if (g_frames <= 3 || g_frames == 10 || g_frames == 60 || g_frames == 300) logf("frame %u", g_frames);
    // Back + Start held for a second quits; Back alone writes the log now.
    unsigned held = 0;
    for (uint32_t user = 0; user < 4; ++user) {
        INPUT_STATE xs;
        memset(&xs, 0, sizeof(xs));
        if (XamInputGetState(user, 0, &xs) == 0) held |= xs.gamepad.buttons;
    }
    bool back = (held & INPUT_GAMEPAD_BACK) != 0;
    if (back && !g_back_was) flush_log();
    g_back_was = back;
    g_held_quit = back && (held & INPUT_GAMEPAD_START) ? g_held_quit + 1 : 0;
    if (g_held_quit > 60) {
        logf("Back + Start: quit");
        flush_log();
        return 0;
    }
    g_stage = "game";
    return 1;
}

extern "C" int ch360_plat_pad(int index, ch360_pad* out) {
    INPUT_STATE xs;
    memset(&xs, 0, sizeof(xs));
    if (index < 0 || index > 3 || XamInputGetState((uint32_t)index, 0, &xs) != 0) return 0;
    out->buttons = xs.gamepad.buttons;
    out->lx = xs.gamepad.thumb_lx;
    out->ly = xs.gamepad.thumb_ly;
    out->rx = xs.gamepad.thumb_rx;
    out->ry = xs.gamepad.thumb_ry;
    out->lt = xs.gamepad.left_trigger;
    out->rt = xs.gamepad.right_trigger;
    return 1;
}

// ------------------------------------------------------------ the frame drawn in between (the locked 30)

// ConsoleHost.LockedThirty: the run-and-gun levels' game frames come a fixed 1/30 s apart, and after each the host
// draws the same frame again with every matched sprite moved on by half its last move (ch360_imports.c), presented
// at the vblank between the two (the replay thread draws it as soon as it is handed over; a game frame finds one
// still waiting and draws it first, so the order holds). game:\full60.txt turns it off.
namespace {
bool g_tween_off = false;
// invincible.txt next to default.xex: the game's own debug invincibility kept on (TestSwitches.cs), for testing
bool g_invincible = false;
std::vector<ch360_view> g_tw_views;
std::vector<ch360_item> g_tw_items;
std::vector<ch360_vertex> g_tw_verts;
bool g_tw_ready = false;   // under g_gpu_lock
unsigned g_tweens_drawn = 0;

}  // namespace

extern "C" int ch360_plat_tween(int on) {
    return on && !g_tween_off && g_renderer ? 1 : 0;
}

namespace {

// The frame in between, if one waits (g_gpu_lock held).
static void draw_tween_locked() {
    if (!g_tw_ready) return;
    g_tw_ready = false;
    ch360_frame f;
    memset(&f, 0, sizeof(f));
    f.views = g_tw_views.empty() ? NULL : &g_tw_views[0];
    f.view_count = (unsigned)g_tw_views.size();
    f.items = g_tw_items.empty() ? NULL : &g_tw_items[0];
    f.item_count = (unsigned)g_tw_items.size();
    f.vertices = g_tw_verts.empty() ? NULL : &g_tw_verts[0];
    f.vertex_count = (unsigned)g_tw_verts.size();
    g_renderer->frame(&f);   // presents at the next vblank
    ++g_tweens_drawn;
}
}  // namespace

extern "C" void ch360_plat_draw_tween(const ch360_frame* n, const float* shifts) {
    GpuLock lock;
    g_tw_views.assign(n->views, n->views + n->view_count);
    g_tw_items.assign(n->items, n->items + n->item_count);
    g_tw_verts.assign(n->vertices, n->vertices + n->vertex_count);
    for (unsigned i = 0; i < n->item_count; ++i) {
        float dx = shifts[2 * i], dy = shifts[2 * i + 1];
        if (dx == 0.0f && dy == 0.0f) continue;
        ch360_item& it = g_tw_items[i];
        for (unsigned k = it.first; k < it.first + it.count && k < g_tw_verts.size(); ++k) {
            g_tw_verts[k].x += dx;
            g_tw_verts[k].y += dy;
        }
        if (it.x0 <= it.x1) {   // its screen box, when worked out
            it.x0 += dx;
            it.x1 += dx;
            it.y0 += dy;
            it.y1 += dy;
        }
    }
    g_tw_ready = true;
}

extern "C" void ch360_plat_draw(const ch360_frame* f) {
    if (f->loading & 0x40000000u) {   // the hourglass's frame recorded ahead: kept, not drawn
        GpuLock lock;
        record_loading(f);
        return;
    }
    {
        GpuLock lock;
        draw_tween_locked();   // the last frame's in-between one, if the replay thread hasn't drawn it yet
        g_renderer->frame(f);
        record_loading(f);
        g_last_draw_ms = now_ms();
    }
    g_stage = "game";
}

static void ask(int id, int wanted, const char* key);   // below

extern "C" void ch360_plat_texture_file(int id, const char* key) {
    if (!key || !*key) return;
    ask(id, 0, key);
}
extern "C" int ch360_plat_textures_waited(void) {
    GpuLock lock;
    return g_renderer ? g_renderer->waited() : 0;
}
extern "C" int ch360_plat_textures_pending(void) {
    GpuLock lock;
    return g_renderer ? g_renderer->pending() : 0;
}
// Both made in the game's update: when the replay thread has the renderer (the frame in between, waiting in its
// acquire for the vblank) they are queued (Renderer::take_asks), so the game's thread never waits on it. The every-600-
// frames report took the lock in the thirty-eighth run and Treetop missed its locked 30 by a vblank each time.
static void ask(int id, int wanted, const char* key) {
    if (pthread_mutex_trylock(&g_gpu_lock) == 0) {
        g_renderer->take_asks();   // what was queued before it first
        if (key) g_renderer->texture_file(id, key);
        else if (wanted == 4) g_renderer->warm(id);
        else if (wanted == 3) g_renderer->first(id);
        else if (wanted == 2) g_renderer->fill(id);
        else g_renderer->prefetch(id, wanted != 0);
        pthread_mutex_unlock(&g_gpu_lock);
        return;
    }
    Ask a;
    a.id = id;
    a.wanted = wanted;
    if (key) a.key = key;
    pthread_mutex_lock(&g_ask_lock);
    g_asks.push_back(a);
    pthread_mutex_unlock(&g_ask_lock);
}

extern "C" void ch360_plat_texture_prefetch(int id, int wanted) {
    ask(id, wanted, NULL);
}

extern "C" void ch360_plat_texture_guess(int id) {
    ask(id, 2, NULL);
}

extern "C" void ch360_plat_texture_first(int id) {
    ask(id, 3, NULL);
}
extern "C" void ch360_plat_texture_age(int frames) {
    unsigned age = frames > 0 ? (unsigned)frames : 0;
    if (age && age != g_ahead_age) logf("HOST read-ahead age in play: %u frames (readahead.txt)", age);
    g_ahead_age = age;
}

extern "C" void ch360_plat_texture_warm(int id) {
    ask(id, 4, NULL);
}
extern "C" void ch360_plat_textures_scene(int begin) {
    GpuLock lock;
    if (g_renderer) g_renderer->scene_read_ahead(begin != 0);
}

extern "C" void ch360_plat_texture_pixels(int id, int width, int height, const unsigned char* bgra) {
    Stage stage("vk: run-time texture");
    GpuLock lock;
    g_renderer->texture_pixels(id, width, height, bgra);
}

extern "C" int ch360_plat_audio_queued(void) {
    if (!g_audio_open) return -1;
    pthread_mutex_lock(&g_audio_lock);
    unsigned n = g_ring_write - g_ring_read;
    pthread_mutex_unlock(&g_audio_lock);
    return (int)n;
}

extern "C" void ch360_plat_audio_native(const float* lr, int frames) {
    if (!g_audio_open) return;
    Stage stage("host: audio");
    pthread_mutex_lock(&g_audio_lock);
    for (int i = 0; i < frames; ++i, lr += 2) {
        if (g_ring_write - g_ring_read >= AUDIO_RING) ++g_ring_read;   // full: drop the oldest
        unsigned at = (g_ring_write % AUDIO_RING) * 2;
        g_ring[at] = lr[0];
        g_ring[at + 1] = lr[1];
        ++g_ring_write;
    }
    pthread_mutex_unlock(&g_audio_lock);
}

extern "C" void ch360_plat_audio(const unsigned char* s, int frames) {
    if (!g_audio_open) return;
    Stage stage("host: audio");
    pthread_mutex_lock(&g_audio_lock);
    // Little-endian floats into the ring as byte-swapped words: no trip
    // through the FPU (each one a load-hit-store stall on this CPU).
    for (int i = 0; i < frames; ++i, s += 8) {
        if (g_ring_write - g_ring_read >= AUDIO_RING) ++g_ring_read;   // full: drop the oldest
        unsigned at = (g_ring_write % AUDIO_RING) * 2;
        uint32_t l = (uint32_t)s[0] | ((uint32_t)s[1] << 8) | ((uint32_t)s[2] << 16) | ((uint32_t)s[3] << 24);
        uint32_t r = (uint32_t)s[4] | ((uint32_t)s[5] << 8) | ((uint32_t)s[6] << 16) | ((uint32_t)s[7] << 24);
        memcpy(&g_ring[at], &l, 4);
        memcpy(&g_ring[at + 1], &r, 4);
        ++g_ring_write;
    }
    pthread_mutex_unlock(&g_audio_lock);
}

extern "C" void ch360_plat_log(const char* text, size_t len) {
    log_text(text, len);
#ifdef CH360_TEST64
    flush_log(true);   // on the drive before the next check, which may stop the console
#endif
}

// The wasm runtime's waits (poll_oneoff, wasi clocks) and sleeps, marked for
// the heartbeat; a sleep over two seconds is logged (in hex).
extern "C" void __real_srt_clock_wait_until(unsigned long long deadline_ns);
extern "C" void __wrap_srt_clock_wait_until(unsigned long long deadline_ns) {
    Stage stage("runtime: waiting for a deadline");
    __real_srt_clock_wait_until(deadline_ns);
}
extern "C" void __real_srt_plat_sleep_ns(unsigned long long ns);
extern "C" void __wrap_srt_plat_sleep_ns(unsigned long long ns) {
    if (ns > 2000000000ull) logf("runtime: sleep of 0x%08x%08x ns", (unsigned)(ns >> 32), (unsigned)ns);
    Stage stage("runtime: sleeping");
    __real_srt_plat_sleep_ns(ns);
}

// The game's save files (Platform.FileWriter -> ch360_plat_file_write): written whole by a thread of their own. A
// save comes at every death, win and map event, and its open, write and close on the drive were part of the frame
// the player died in (150-270 ms, the forty-first run). The file is on the drive a moment later, as before; a second
// save of the same file while one waits takes its place, and anything that opens a file under save/ waits for the
// queue first (save_drain: so does the exit).
struct SaveJob {
    std::string path;
    std::vector<unsigned char> data;
};
static pthread_mutex_t g_save_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_save_cond = PTHREAD_COND_INITIALIZER, g_save_idle = PTHREAD_COND_INITIALIZER;
static std::deque<SaveJob*> g_save_queue;
static bool g_save_busy = false, g_save_thread = false;
static volatile bool g_save_failed = false;   // a write here failed: every save after it is left to the game
static unsigned g_saves_written = 0;

static void save_write(const SaveJob& j) {
    double t0 = now_ms();
    int fd = open(j.path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd < 0) {
        logf("save: cannot open %s to write: saves go through the game's own writes from now", j.path.c_str());
        g_save_failed = true;
        return;
    }
    size_t done = 0;
    while (done < j.data.size()) {
        ssize_t w = write(fd, &j.data[done], j.data.size() - done);
        if (w <= 0) break;
        done += (size_t)w;
    }
    close(fd);
    ++g_saves_written;
    if (done != j.data.size()) {
        logf("save: %s short, %u of %u bytes written: saves go through the game's own writes from now", j.path.c_str(), (unsigned)done,
             (unsigned)j.data.size());
        g_save_failed = true;
    }
    else if (g_saves_written <= 4 || ch360_verbose)
        logf("save: %s written off the frame, %u bytes in %u ms", j.path.c_str(), (unsigned)done, (unsigned)(now_ms() - t0));
}

static void* save_writer(void*) {
    xsdk_thread_move(5);
    for (;;) {
        pthread_mutex_lock(&g_save_lock);
        while (g_save_queue.empty()) pthread_cond_wait(&g_save_cond, &g_save_lock);
        SaveJob* j = g_save_queue.front();
        g_save_queue.pop_front();
        g_save_busy = true;
        pthread_mutex_unlock(&g_save_lock);
        save_write(*j);
        delete j;
        pthread_mutex_lock(&g_save_lock);
        g_save_busy = false;
        if (g_save_queue.empty()) pthread_cond_broadcast(&g_save_idle);
        pthread_mutex_unlock(&g_save_lock);
    }
    return NULL;
}

// Every queued save on the drive (nothing queued: no wait).
static void save_drain() {
    if (!g_save_thread) return;
    pthread_mutex_lock(&g_save_lock);
    while (!g_save_queue.empty() || g_save_busy) pthread_cond_wait(&g_save_idle, &g_save_lock);
    pthread_mutex_unlock(&g_save_lock);
}

extern "C" int ch360_plat_file_write(const char* path, const void* data, size_t n) {
    if (g_save_failed) return 0;
    SaveJob* j = new SaveJob();
    j->path = path;
    j->data.assign((const unsigned char*)data, (const unsigned char*)data + n);
    pthread_mutex_lock(&g_save_lock);
    if (!g_save_thread) {
        pthread_t th;
        g_save_thread = pthread_create(&th, NULL, save_writer, NULL) == 0;
    }
    if (!g_save_thread) {   // no thread: written here, as it always was
        pthread_mutex_unlock(&g_save_lock);
        save_write(*j);
        delete j;
        return g_save_failed ? 0 : 1;
    }
    for (size_t i = 0; i < g_save_queue.size(); ++i)
        if (g_save_queue[i]->path == j->path) {   // a newer save of a file still waiting: in its place
            delete g_save_queue[i];
            g_save_queue[i] = j;
            j = NULL;
            break;
        }
    if (j) g_save_queue.push_back(j);
    pthread_cond_signal(&g_save_cond);
    pthread_mutex_unlock(&g_save_lock);
    return 1;
}

// Whether a path is under the port's save folder (game:/save/...).
static bool save_path(const char* path) {
    for (const char* p = path; *p; ++p)
        if ((p[0] == '/' || p[0] == '\\') && p[1] == 's' && p[2] == 'a' && p[3] == 'v' && p[4] == 'e' && (p[5] == '/' || p[5] == '\\' || p[5] == 0))
            return true;
    return false;
}

// The runtime's file calls, counted and timed for the heartbeat.
extern "C" int __real_srt_plat_open(const char* path, int flags, void** out);
extern "C" int __wrap_srt_plat_open(const char* path, int flags, void** out) {
    Stage stage("runtime: opening a file");
    if (g_save_thread && save_path(path)) save_drain();   // a save still waiting is on the drive first
    ++g_io_opens;
    double t0 = now_ms();
    int r = __real_srt_plat_open(path, flags, out);
    g_io_ms += now_ms() - t0;
    return r;
}
extern "C" int __real_srt_plat_read(void* f, void* buf, size_t len, size_t* done);
extern "C" int __wrap_srt_plat_read(void* f, void* buf, size_t len, size_t* done) {
    Stage stage("runtime: reading a file");
    ++g_io_reads;
    double t0 = now_ms();
    int r = __real_srt_plat_read(f, buf, len, done);
    g_io_ms += now_ms() - t0;
    g_io_bytes += *done;
    return r;
}
extern "C" int __real_srt_plat_seek(void* f, long long offset, int whence, unsigned long long* pos);
extern "C" int __wrap_srt_plat_seek(void* f, long long offset, int whence, unsigned long long* pos) {
    ++g_io_seeks;
    return __real_srt_plat_seek(f, offset, whence, pos);
}

// The player's linear memory grows by committing pages (physical memory:
// the console has no paging). Textures not drawn lately make room first,
// so the game gets memory the renderer could give back: in the sixth run
// the player reached 183 MB at the map (150 MB on PC) with textures at
// their 96 MB budget and 39 MB free.
extern "C" int __real_srt_plat_commit(void* base, unsigned long long from, unsigned long long to);
// The renderer's lock within ms (false: not got): the commit hook's making room must never wait on a holder that
// waits for the game's thread.
static bool gpu_lock_within(unsigned ms) {
    double until = now_ms() + ms;
    while (pthread_mutex_trylock(&g_gpu_lock) != 0) {
        if (now_ms() > until) return false;
        struct timespec ts = { 0, 1000000 };
        nanosleep(&ts, NULL);
    }
    return true;
}
extern "C" int __wrap_srt_plat_commit(void* base, unsigned long long from, unsigned long long to) {
    if (g_renderer && to > from) {
        unsigned free_mb, total_mb;
        memory_mb(&free_mb, &total_mb);
        // Each growth, to find why the console's player outgrows the PC's.
        logf("memory: player %u -> %u MB at frame %u (%s); %u MB free, textures %u MB", (unsigned)(from >> 20),
             (unsigned)(to >> 20), g_frames_seen, (const char*)g_stage, free_mb, (unsigned)(g_texture_bytes >> 20));
        unsigned need_mb = (unsigned)((to - from) >> 20) + 1 + PLAYER_FLOOR_MB;
        if (free_mb < need_mb) {
            size_t freed = 0;
            if (gpu_lock_within(1000)) {
                freed = g_renderer->make_room((size_t)(need_mb - free_mb) << 20);
                pthread_mutex_unlock(&g_gpu_lock);
            } else {
                logf("memory: the renderer's lock stayed held for a second (replay thread: %s), the player grows without "
                     "making room", (const char*)g_replay_stage);
            }
            logf("memory: the player grows to %u MB with %u MB free; %u KB of textures let go", (unsigned)(to >> 20), free_mb,
                 (unsigned)(freed >> 10));
        }
    }
    int r = __real_srt_plat_commit(base, from, to);
    if (r != 0 && g_renderer) {
        size_t freed = 0;
        if (gpu_lock_within(1000)) {
            freed = g_renderer->make_room((size_t)(to - from) * 2);
            pthread_mutex_unlock(&g_gpu_lock);
        }
        if (freed > 0) r = __real_srt_plat_commit(base, from, to);
    }
    if (r != 0) logf("memory: the player couldn't grow to %u MB", (unsigned)(to >> 20));
    return r;
}

extern "C" int ch360_plat_texture_tight(void) {
    return g_renderer && g_renderer->ahead_tight() ? 1 : 0;
}

// The collector's pages (ch360_imports.c, "the collector's memory"): linear memory the player doesn't use for now
// goes back to the console (decommitted: the textures' room), and comes back, zeroed, before the collector uses it;
// textures not drawn lately make room when free memory would fall under the player's floor.
extern "C" int ch360_plat_memory_decommit(void* p, size_t n) {
    void* q = p;
    uint32_t size = (uint32_t)n;
    NTSTATUS st = NtFreeVirtualMemory(&q, &size, MEM_DECOMMIT, 0);
    if (!NT_SUCCESS(st)) {
        // never seen; if a console refuses, the pages stay the player's from here on (zeroed by the caller)
        logf("memory: the console didn't take %u KB of the player's pages back (status %08x): none given back from now",
             (unsigned)(n >> 10), (unsigned)st);
        ch360_gc_memory_off = 1;
        return -1;
    }
    ++g_gc_decommits;
    return 0;
}
extern "C" int ch360_plat_memory_commit(void* p, size_t n) {
    unsigned free_mb, total_mb;
    memory_mb(&free_mb, &total_mb);
    unsigned need_mb = (unsigned)(n >> 20) + 1 + PLAYER_FLOOR_MB;
    if (g_renderer && free_mb < need_mb && gpu_lock_within(1000)) {
        g_renderer->make_room((size_t)(need_mb - free_mb) << 20);
        pthread_mutex_unlock(&g_gpu_lock);
        ++g_gc_made_room;
    }
    for (int tries = 0;; ++tries) {
        void* q = p;
        uint32_t size = (uint32_t)n;
        if (NT_SUCCESS(NtAllocateVirtualMemory(&q, &size, MEM_COMMIT, PAGE_READWRITE, 0))) {
            ++g_gc_commits;
            return 0;
        }
        // no memory: twice what it asks from the textures, and again (the renderer's lock can be held a while)
        size_t freed = 0;
        if (g_renderer && gpu_lock_within(1000)) {
            freed = g_renderer->make_room(n * 2 + (4u << 20));
            pthread_mutex_unlock(&g_gpu_lock);
        }
        if (tries >= 5 || (freed == 0 && tries >= 2)) {
            memory_mb(&free_mb, &total_mb);
            logf("memory: %u KB of the player's pages could not be committed again (%u MB free, textures %u MB)", (unsigned)(n >> 10),
                 free_mb, (unsigned)(g_texture_bytes >> 20));
            return -1;
        }
    }
}


int main() {
    FILE* fresh = fopen(CH360_LOG_PATH, "wb");
    if (fresh) fclose(fresh);
    logf("Cuphead360 (xSDK) %s", CH360_GIT_COMMIT);
    {
#ifdef CH360_TEST64
        FILE* q = NULL;   // the test build logs whatever nolog.txt says
#else
        FILE* q = fopen("game:/nolog.txt", "rb");
#endif
        if (q) {
            fclose(q);
            ch360_quiet = 1;
            logf("no log (nolog.txt): nothing more is written this session; no timing of phases or scripts");
            flush_log(true);
            ch360_nolog = 1;
        } else if ((q = fopen("game:/quiet.txt", "rb")) != NULL) {
            fclose(q);
            ch360_quiet = 1;
            logf("quiet run (quiet.txt): no timing of phases or scripts, no texture or slow-part lines");
        }
        // The test switches: each acts only when its file is beside the XEX (one build for testing and for players).
        else if ((q = fopen("game:/profile.txt", "rb")) != NULL) {
            fclose(q);
            ch360_verbose = 1;
            logf("profile run (profile.txt): scripts timed, texture and slow-part lines");
        }
        if ((q = fopen("game:/nofold.txt", "rb")) != NULL) {
            fclose(q);
            ch360_fold_effects = 0;
            logf("nofold.txt: image effects over an empty layer are drawn as the game asks (Glumstone's geese)");
        }
        if ((q = fopen("game:/nodecommit.txt", "rb")) != NULL) {
            fclose(q);
            ch360_gc_memory_off = 1;
            logf("nodecommit.txt: the collector's unused memory stays the player's (as before the forty-second run's build)");
        }
        if ((q = fopen("game:/full60.txt", "rb")) != NULL) {
            fclose(q);
            g_tween_off = true;
            logf("full60.txt: the run-and-gun levels run as fast as they can, without the locked 30 and its frames in between");
        }
        if ((q = fopen("game:/invincible.txt", "rb")) != NULL) {
            fclose(q);
            g_invincible = true;
            logf("invincible.txt: the player takes no damage (for playing every level through as a test)");
        }
    }
    unsigned f, t;
    memory_mb(&f, &t);
    logf("memory at start: %u MB free of %u MB", f, t);
    flush_log(true);
    // The player's linear memory is reserved first (committed as it grows):
    // xsdk's heap takes the free address space at its first growth.
#ifdef CH360_TEST64
    static const char* const argv[] = { "cuphead360", "run", "--console", "1", "--data", "/GameData", "--save", "/save",
                                        "--test64", "1" };
    const int argc = (int)(sizeof(argv) / sizeof(argv[0]));
#else
    static const char* const argv_play[] = { "cuphead360", "run", "--console", "1", "--data", "/GameData", "--save", "/save" };
    static const char* const argv_invincible[] = { "cuphead360", "run", "--console", "1", "--data", "/GameData", "--save", "/save",
                                                   "--invincible", "1" };
    const char* const* argv = g_invincible ? argv_invincible : argv_play;
    const int argc = g_invincible ? (int)(sizeof(argv_invincible) / sizeof(argv_invincible[0])) : (int)(sizeof(argv_play) / sizeof(argv_play[0]));
#endif
    ch360_staged_names = 1;   // GameData/ctex and audio as stage_console.py writes them
#ifdef CH360_TEST64
    // Its own data segments file, so a test build from another wasm build sits beside the play build.
    ch360_player_data_at("game:/GameData/PLAYER_TEST.DAT");
#endif
    if (ch360_prepare("game:/", argc, argv, 448) != 0) {
        logf("player set-up failed");
        flush_log();
        return 1;
    }
    memory_mb(&f, &t);
    logf("player module ready: %u MB free", f);
    {
        unsigned boxes, targets, pages = ch360_remap_counts(&boxes, &targets);
        logf("packs: textures %s; sprite pages for %u atlas pages (%u sprites, %u pages)",
             ch360_ctex_pack >= 0 ? "CTEX*.PAK" : "none (loose files)", pages, boxes, targets);
    }
    pthread_t th;
    if (pthread_create(&th, NULL, log_writer, NULL) == 0) g_log_thread = true;
    static Renderer renderer;
    g_renderer = &renderer;
    if (!renderer.init()) {
        logf("renderer set-up failed");
        flush_log();
        return 1;
    }
    renderer.start_loader();
    {
        pthread_t rth;
        pthread_create(&rth, NULL, replay_thread, NULL);
    }
    if (xsdk_audio_open(0) == 0) {
        g_audio_open = true;
        pthread_t ath;
        // a big stack: carrying a streamed voice on decodes it here, and stb_vorbis's scratch is alloca'd
        pthread_attr_t aattr;
        pthread_attr_init(&aattr);
        pthread_attr_setstacksize(&aattr, 512 * 1024);
        pthread_create(&ath, &aattr, audio_thread, NULL);
        pthread_attr_destroy(&aattr);
    } else {
        logf("no audio output");
    }
    g_stage = "game";
    ch360_frame_drain = 0;   // the log thread drains the player's output instead
    g_player_started = true;
    int code = ch360_start(16, 0);
    save_drain();
    memory_mb(&f, &t);
    logf("player exit %d after %u frames; memory %u MB free, player %u MB", code, g_frames, f, ch360_memory_kb() / 1024);
    flush_log();
    return 0;
}
