/* The loading screen's frames kept and drawn again during a hold-up, as the Xbox 360 host's replay thread does
 * (main.cpp). A level's activation held the screen still for up to 7.5 s on RPCS3 (the boss tour of 2026-12-13).
 *
 * The game marks its loading-screen frames (ch360_frame.loading): the hourglass and the black screen with the film
 * grain are kept, a slot per part of their cycle, from the frames it shows and those it records ahead (drawn into a
 * slot, not shown). The hourglass fading and the iris all but closed are shown, never kept: a hold-up on them draws
 * the hourglass's or the black screen's frames. A frame with a scene still drawing behind the fader is too large to
 * keep and is held up on its kind's frames, the other kind's when too few of them are kept (a level's activation after
 * a load the hourglass never showed alone). When no frame came for HOLD_US, the thread draws the kept frame for where
 * the cycle would be now; the game's next frame ends it. */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/sys_time.h>
#include "ps3_gcm.h"
#include "ps3_loading.h"
#include "ps3_render.h"

#define KIND_HOURGLASS 0
#define KIND_BLACK 1
#define KIND_FADING 2
#define KIND_IRIS 3
/* The hourglass and the fader draw 6-10 items and a few hundred vertices, in 6 views. */
#define SLOTS 12
#define SLOT_VIEWS 8
#define SLOT_ITEMS 24
#define SLOT_VERTICES 512
/* Slots kept before a hold-up is drawn from them; a hold-up shorter than HOLD_US isn't one. */
#define SLOTS_TO_REPLAY 2
#define HOLD_US 150000
#define POLL_US 4000
#define THREAD_STACK (64 * 1024)

typedef struct {
    int kept;
    unsigned phase, view_count, item_count, vertex_count;
    ch360_view views[SLOT_VIEWS];
    ch360_item items[SLOT_ITEMS];
    ch360_vertex vertices[SLOT_VERTICES];
} loading_slot;

typedef struct {
    unsigned period, count, head;
    loading_slot slot[SLOTS];
} loading_set;

/* All below under ps3_gcm_lock. */
static loading_set sets[2];          /* the hourglass's, the black screen's */
static loading_set* showing;         /* the set a hold-up now draws from, or NULL (the game isn't on its loading screen) */
static uint64_t last_drawn_us;       /* the game's last frame shown */
/* CH360_SHOT_HOLDUP=1: the third frame drawn again in each of the first hold-ups of each kind saved next to GameData
 * (holdup-<kind>-N.ppm), a check of what the screen shows through them. */
#define SHOTS 3
static char shot_root[256];
static unsigned shots_taken[2];
static int shots_wanted = -1;

static int frame_fits(const ch360_frame* f) {
    static unsigned reported;
    if (f->view_count <= SLOT_VIEWS && f->item_count <= SLOT_ITEMS && f->vertex_count <= SLOT_VERTICES) return 1;
    if (reported < 8) {
        ++reported;
        printf("[host] loading screen frame not kept (kind %u): %u views, %u items, %u vertices\n", (f->loading >> 28) & 3,
               f->view_count, f->item_count, f->vertex_count);
    }
    return 0;
}

static void keep(loading_set* s, const ch360_frame* f, unsigned period, unsigned phase, int ahead) {
    unsigned at = period ? phase * SLOTS / period : 0;
    loading_slot* slot = &s->slot[at];
    if (s->period != period) {
        memset(s->slot, 0, sizeof(s->slot));
        s->period = period;
        s->count = 0;
    }
    if (!slot->kept) ++s->count;
    slot->kept = 1;
    slot->phase = phase;
    slot->view_count = f->view_count;
    slot->item_count = f->item_count;
    slot->vertex_count = f->vertex_count;
    memcpy(slot->views, f->views, f->view_count * sizeof(ch360_view));
    memcpy(slot->items, f->items, f->item_count * sizeof(ch360_item));
    memcpy(slot->vertices, f->vertices, f->vertex_count * sizeof(ch360_vertex));
    if (!ahead) s->head = at;
}

void ps3_loading_frame(const ch360_frame* f) {
    int ahead = (f->loading & 0x40000000u) != 0;
    unsigned kind = (f->loading >> 28) & 3, period = (f->loading >> 16) & 0xFFF;
    unsigned phase = period ? (f->loading & 0xFFFF) % period : 0;
    if (!ahead) last_drawn_us = sys_time_get_system_time();
    if (!f->loading) {
        showing = NULL;
        return;
    }
    if ((kind == KIND_HOURGLASS || kind == KIND_BLACK) && frame_fits(f)) {
        keep(&sets[kind], f, period, phase, ahead);
        if (!ahead) showing = &sets[kind];
        return;
    }
    if (ahead) return;
    showing = &sets[kind == KIND_HOURGLASS || kind == KIND_FADING ? KIND_HOURGLASS : KIND_BLACK];
}

/* The kept frame for phase ms into the cycle: the one nearest before it (the newest if the cycle isn't known). */
static unsigned pick(const loading_set* s, unsigned phase) {
    unsigned best = s->head, gap = ~0u, i;
    if (!s->period) return s->head;
    for (i = 0; i < SLOTS; ++i) {
        unsigned d;
        if (!s->slot[i].kept) continue;
        d = (phase + s->period - s->slot[i].phase) % s->period;
        if (d < gap) {
            gap = d;
            best = i;
        }
    }
    return best;
}

static void* loading_main(void* arg) {
    unsigned from_phase = 0, drawn = 0, last = ~0u;
    uint64_t held_from = 0, unshown = 0;
    loading_set* replaying = NULL;
    (void)arg;
    for (;;) {
        uint64_t now;
        loading_set* s;
        usleep(POLL_US);
        ps3_gcm_lock();
        now = sys_time_get_system_time();
        s = showing;
        if (s && s->count < SLOTS_TO_REPLAY) s = &sets[s == &sets[KIND_BLACK] ? KIND_HOURGLASS : KIND_BLACK];   /* the other kind's */
        if (s && s->count >= SLOTS_TO_REPLAY && now - last_drawn_us >= HOLD_US) {
            const loading_slot* slot;
            ch360_frame frame;
            unsigned at;
            if (replaying != s) {
                if (!replaying) {
                    held_from = last_drawn_us;
                    drawn = 0;
                }
                replaying = s;
                from_phase = s->slot[s->head].phase;
                last = ~0u;
            }
            at = pick(s, s->period ? (unsigned)((from_phase + (now - held_from) / 1000) % s->period) : 0);
            if (at != last) {
                last = at;
                slot = &s->slot[at];
                memset(&frame, 0, sizeof(frame));
                frame.views = slot->views;
                frame.view_count = slot->view_count;
                frame.items = slot->items;
                frame.item_count = slot->item_count;
                frame.vertices = slot->vertices;
                frame.vertex_count = slot->vertex_count;
                ps3_render_frame(&frame);
                ++drawn;
                if (shots_wanted < 0) shots_wanted = getenv("CH360_SHOT_HOLDUP") != NULL;   /* env.txt is read as the player starts */
                if (drawn == 3 && shots_wanted && shots_taken[s == &sets[KIND_BLACK]] < SHOTS) {
                    char path[300];
                    int black = s == &sets[KIND_BLACK];
                    snprintf(path, sizeof(path), "%s/holdup-%s-%u.ppm", shot_root, black ? "black" : "hourglass", shots_taken[black]++);
                    printf("[host] loading screen: hold-up frame saved to %s: %s\n", path, ps3_gcm_save_back(path) == 0 ? "ok" : "failed");
                }
            }
        } else if (!replaying && now - last_drawn_us >= 1000000 && last_drawn_us != unshown) {
            unshown = last_drawn_us;   /* once a hold-up */
            printf("[host] loading screen: a hold-up not drawn (%s)\n", !s ? "the last frame wasn't the loading screen's"
                   : "too few of its frames kept");
        } else if (replaying) {
            printf("[host] loading screen: %u frames drawn again over a %u ms hold-up (%s, %u of %u slots kept)\n", drawn,
                   (unsigned)((last_drawn_us - held_from) / 1000), replaying == &sets[KIND_BLACK] ? "black" : "the hourglass",
                   replaying->count, SLOTS);
            replaying = NULL;
        }
        ps3_gcm_unlock();
    }
    return NULL;
}

void ps3_loading_open(const char* root) {
    pthread_attr_t attr;
    pthread_t thread;
    snprintf(shot_root, sizeof(shot_root), "%s", root);
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, THREAD_STACK);
    if (pthread_create(&thread, &attr, loading_main, NULL) != 0) printf("[host] no loading-screen thread: hold-ups stand still\n");
    pthread_attr_destroy(&attr);
}
