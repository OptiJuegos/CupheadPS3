/* The draw list on the RSX, as the Xbox 360 host draws it. Views run in order;
 * consecutive views with the same target share its pass. A target is the
 * screen (the display buffer being built) or a render texture. Positions are in
 * the target's pixels from the bottom left: the screen keeps that origin, a render
 * texture is drawn with its first row at y = 0, which is how its texels are then
 * sampled. Items are triangle lists into the frame's vertices, copied to a ring
 * in local memory once the RSX has finished the frame before.
 *
 * Drawn so far: sprites (modes 0, 4 and 7), screen, multiply and overlay (1-3),
 * distance-field text (5), the copy, downsample, seven-tap blur, gamma blur and film grain
 * (11-14, 17), the colour overlay (19), the multi-pass modes (20-45, ps3_passes)
 * and the sprite masks' stencil. Other modes are logged once and left out. */
#include <stdio.h>
#include <string.h>
#include <sys/sys_time.h>
#include "ps3_gcm.h"
#include "ps3_log.h"
#include "ps3_passes.h"
#include "ps3_programs.h"
#include "ps3_render.h"
#include "ps3_textures.h"
#include "ps3_vram.h"

/* Vertices a frame: Hilda Berg's night sky draws ~150,000 (see the Xbox 360 host's VERTEX_RING). */
#define RENDER_RING_BYTES (4 * 1024 * 1024)
#define RENDER_MODES 64

/* Item modes (ch360_host.h). */
#define MODE_SPRITE 0
#define MODE_SCREEN 1
#define MODE_MULTIPLY 2
#define MODE_OVERLAY 3
#define MODE_SDF 5
/* modes 4 and 7 use the sprite program too (the Xbox 360 host's PIPE_MODE); 7 is the sprite mask's */
#define MODE_SPRITE_4 4
#define MODE_SPRITE_MASK 7
#define MODE_COPY 11
#define MODE_DOWN4 12
#define MODE_BLUR7 13
#define MODE_BLUR7G 14
#define MODE_GRAIN 17
#define MODE_COLOROVERLAY 19
/* The blits (11-18) replace their target. */
#define FIRST_BLIT 11
#define LAST_BLIT 18

/* Sprite masks (ch360_item.stencil): a mask adds or takes away one where its sprite is; a masked item
 * draws where the stencil is 1 or more (inside) or 0 (outside). */
#define STENCIL_NONE 0
#define STENCIL_ADD 1
#define STENCIL_REMOVE 2
#define STENCIL_INSIDE 3
#define STENCIL_OUTSIDE 4

static ch360_vertex* render_ring;
static uint32_t render_ring_offset;
static unsigned char render_mode_logged[RENDER_MODES];
static int render_ready;
/* screenshot.txt next to GameData: frame numbers to save there as frame-<n>.ppm (a check of what the RSX drew). */
#define RENDER_SHOTS 32
static long render_frames, render_shot_at[RENDER_SHOTS];
static int render_shots;
static char render_root[256];

static void render_read_shot_request(const char* root) {
    char path[300];
    FILE* f;
    snprintf(render_root, sizeof(render_root), "%s", root);
    snprintf(path, sizeof(path), "%s/screenshot.txt", root);
    f = fopen(path, "r");
    if (f == NULL) return;
    while (render_shots < RENDER_SHOTS && fscanf(f, "%ld", &render_shot_at[render_shots]) == 1) ++render_shots;
    fclose(f);
}

int ps3_render_open(const char* root) {
    if (ps3_gcm_open() != 0) return -1;
    render_ring = (ch360_vertex*)ps3_vram_alloc(RENDER_RING_BYTES, 128);
    if (render_ring == NULL) {
        printf("[render] no local memory for the vertex ring\n");
        return -1;
    }
    render_ring_offset = ps3_gcm_offset(render_ring);
    if (ps3_programs_open() != 0) return -1;
    ps3_textures_open(root);
    render_read_shot_request(root);
    render_ready = 1;
    return 0;
}

static void render_log_mode(unsigned mode, const char* what) {
    unsigned m = mode < RENDER_MODES ? mode : RENDER_MODES - 1;
    if (render_mode_logged[m]) return;
    render_mode_logged[m] = 1;
    printf("[render] item mode %u %s: not drawn yet\n", mode, what);
}

/* The fragment program for an item's mode, or -1 for modes not drawn yet. */
static int render_program_for(unsigned mode) {
    switch (mode) {
    case MODE_SPRITE:
    case MODE_SPRITE_4:
    case MODE_SPRITE_MASK:
        return PS3_PROG_SPRITE;
    case MODE_SCREEN:
        return PS3_PROG_SCREEN;
    case MODE_MULTIPLY:
        return PS3_PROG_MULTIPLY;
    case MODE_OVERLAY:
        return PS3_PROG_OVERLAY;
    case MODE_SDF:
        return PS3_PROG_SDF;
    case MODE_COPY:
        return PS3_PROG_COPY;
    case MODE_DOWN4:
        return PS3_PROG_DOWN4;
    case MODE_BLUR7:
        return PS3_PROG_BLUR7;
    case MODE_BLUR7G:
        return PS3_PROG_BLUR7G;
    case MODE_COLOROVERLAY:
        return PS3_PROG_COLOROVERLAY;
    case MODE_GRAIN:
        return PS3_PROG_GRAIN;
    default:
        return -1;
    }
}

/* The frame just built, saved if screenshot.txt named it. */
static void render_save_if_asked(void) {
    char path[300];
    int i;
    for (i = 0; i < render_shots; ++i) {
        if (render_shot_at[i] != render_frames) continue;
        snprintf(path, sizeof(path), "%s/frame-%05ld.ppm", render_root, render_frames);
        printf("[render] frame %ld saved to %s: %s\n", render_frames, path, ps3_gcm_save_back(path) == 0 ? "ok" : "failed");
    }
}

/* A clear writes through the colour and stencil masks: open them (a pass that draws no colour shuts them). */
static void render_clear(CellGcmContextData* ctx, uint32_t argb, uint32_t what) {
    cellGcmSetColorMask(ctx, CELL_GCM_COLOR_MASK_R | CELL_GCM_COLOR_MASK_G | CELL_GCM_COLOR_MASK_B | CELL_GCM_COLOR_MASK_A);
    cellGcmSetStencilMask(ctx, 0xff);
    cellGcmSetClearColor(ctx, argb);
    cellGcmSetClearDepthStencil(ctx, 0xffffff00u);
    cellGcmSetClearSurface(ctx, what);
}

static void render_bind_texture(CellGcmContextData* ctx, unsigned unit, const ps3_texture* t) {
    CellGcmTexture tex;
    memset(&tex, 0, sizeof(tex));
    tex.format = t->format;
    tex.mipmap = 1;
    tex.dimension = CELL_GCM_TEXTURE_DIMENSION_2;
    tex.cubemap = CELL_GCM_FALSE;
    tex.remap = t->remap;
    tex.width = t->width;
    tex.height = t->height;
    tex.depth = 1;
    tex.location = CELL_GCM_LOCATION_LOCAL;
    tex.pitch = t->pitch;
    tex.offset = t->offset;
    cellGcmSetTexture(ctx, (uint8_t)unit, &tex);
    cellGcmSetTextureControl(ctx, (uint8_t)unit, CELL_GCM_TRUE, 0, 0, CELL_GCM_TEXTURE_MAX_ANISO_1);
    cellGcmSetTextureFilter(ctx, (uint8_t)unit, 0, CELL_GCM_TEXTURE_LINEAR, CELL_GCM_TEXTURE_LINEAR,
                            CELL_GCM_TEXTURE_CONVOLUTION_QUINCUNX);
    cellGcmSetTextureAddress(ctx, (uint8_t)unit, CELL_GCM_TEXTURE_CLAMP_TO_EDGE, CELL_GCM_TEXTURE_CLAMP_TO_EDGE,
                             CELL_GCM_TEXTURE_CLAMP_TO_EDGE, CELL_GCM_TEXTURE_UNSIGNED_REMAP_NORMAL,
                             CELL_GCM_TEXTURE_ZFUNC_NEVER, 0);
}

/* The state every draw shares: the vertex program and the frame's vertices. */
static void render_frame_state(CellGcmContextData* ctx) {
    const ps3_vertex_program* vp = ps3_programs_vertex();
    cellGcmSetVertexProgram(ctx, vp->program, vp->ucode);
    cellGcmSetVertexDataArray(ctx, (uint8_t)vp->attr_pos, 0, sizeof(ch360_vertex), 2, CELL_GCM_VERTEX_F,
                              CELL_GCM_LOCATION_LOCAL, render_ring_offset + 0);
    cellGcmSetVertexDataArray(ctx, (uint8_t)vp->attr_uv, 0, sizeof(ch360_vertex), 2, CELL_GCM_VERTEX_F,
                              CELL_GCM_LOCATION_LOCAL, render_ring_offset + 8);
    cellGcmSetVertexDataArray(ctx, (uint8_t)vp->attr_color, 0, sizeof(ch360_vertex), 4, CELL_GCM_VERTEX_UB,
                              CELL_GCM_LOCATION_LOCAL, render_ring_offset + 16);
    cellGcmSetVertexDataArray(ctx, (uint8_t)vp->attr_blend, 0, sizeof(ch360_vertex), 4, CELL_GCM_VERTEX_UB,
                              CELL_GCM_LOCATION_LOCAL, render_ring_offset + 20);
    cellGcmSetVertexAttribInputMask(ctx, (uint16_t)((1u << vp->attr_pos) | (1u << vp->attr_uv) |
                                                    (1u << vp->attr_color) | (1u << vp->attr_blend)));
    cellGcmSetInvalidateVertexCache(ctx);
    cellGcmSetColorMask(ctx, CELL_GCM_COLOR_MASK_R | CELL_GCM_COLOR_MASK_G | CELL_GCM_COLOR_MASK_B | CELL_GCM_COLOR_MASK_A);
    cellGcmSetDepthTestEnable(ctx, CELL_GCM_FALSE);
    cellGcmSetStencilTestEnable(ctx, CELL_GCM_FALSE);
    cellGcmSetAlphaTestEnable(ctx, CELL_GCM_FALSE);
    cellGcmSetCullFaceEnable(ctx, CELL_GCM_FALSE);
    cellGcmSetBlendEquation(ctx, CELL_GCM_FUNC_ADD, CELL_GCM_FUNC_ADD);
    cellGcmSetBlendFunc(ctx, CELL_GCM_ONE, CELL_GCM_ONE_MINUS_SRC_ALPHA, CELL_GCM_ONE, CELL_GCM_ONE_MINUS_SRC_ALPHA);
}

/* The pass into a view's target: its surface, its viewport and the constants mapping its pixels. The screen
 * starts black; a render texture starts cleared unless the view goes on with what it held. 0 if it can't be
 * drawn into. */
static int render_begin_target(CellGcmContextData* ctx, const ch360_view* view, int screen_begun) {
    const ps3_vertex_program* vp = ps3_programs_vertex();
    CellGcmSurface sf;
    float scale[4], offset[4], constants[4];
    unsigned width = PS3_GCM_WIDTH, height = PS3_GCM_HEIGHT;
    uint32_t clear_argb = 0xff000000u;
    int clear = !screen_begun;
    memset(&sf, 0, sizeof(sf));
    sf.colorOffset[0] = ps3_gcm_back_offset();
    sf.colorPitch[0] = ps3_gcm_back_pitch();
    if (view->target != 0) {
        ps3_target* t = ps3_textures_target(view->target, view->tw, view->th);
        if (t == NULL) return 0;
        if (view->clear & 8) render_log_mode(view->clear, "(a half-float render texture, drawn as 8 bits)");
        width = view->tw;
        height = view->th;
        sf.colorOffset[0] = t->tex.offset;
        sf.colorPitch[0] = t->tex.pitch;
        clear = !((view->clear & 4) && t->drawn);
        clear_argb = 0;
        if (view->clear & 1)
            clear_argb = ((uint32_t)(view->a * 255.0f) << 24) | ((uint32_t)(view->r * 255.0f) << 16) |
                         ((uint32_t)(view->g * 255.0f) << 8) | (uint32_t)(view->b * 255.0f);
        t->drawn = 1;
    }
    sf.type = CELL_GCM_SURFACE_PITCH;
    sf.antiAlias = CELL_GCM_SURFACE_CENTER_1;
    sf.colorFormat = CELL_GCM_SURFACE_A8R8G8B8;
    sf.colorTarget = CELL_GCM_SURFACE_TARGET_0;
    sf.colorLocation[0] = CELL_GCM_LOCATION_LOCAL;
    for (int i = 1; i < 4; ++i) {
        sf.colorLocation[i] = CELL_GCM_LOCATION_LOCAL;
        sf.colorPitch[i] = 64;
    }
    sf.depthFormat = CELL_GCM_SURFACE_Z24S8;
    sf.depthLocation = CELL_GCM_LOCATION_LOCAL;
    sf.depthOffset = ps3_gcm_depth_offset();
    sf.depthPitch = ps3_gcm_depth_pitch();
    sf.width = (uint16_t)width;
    sf.height = (uint16_t)height;
    cellGcmSetSurface(ctx, &sf);

    /* Clip space +1 is the first row: the screen's top, a render texture's y = 0. */
    scale[0] = width * 0.5f;
    scale[1] = height * -0.5f;
    scale[2] = 0.5f;
    scale[3] = 0.0f;
    offset[0] = width * 0.5f;
    offset[1] = height * 0.5f;
    offset[2] = 0.5f;
    offset[3] = 0.0f;
    cellGcmSetViewport(ctx, 0, 0, (uint16_t)width, (uint16_t)height, 0.0f, 1.0f, scale, offset);
    constants[0] = 2.0f / width;
    constants[1] = view->target ? -2.0f / height : 2.0f / height;
    constants[2] = -1.0f;
    constants[3] = view->target ? 1.0f : -1.0f;
    cellGcmSetVertexProgramParameter(ctx, vp->viewport, constants);
    /* What earlier passes drew into a render texture is sampled from here on. */
    cellGcmSetInvalidateTextureCache(ctx, CELL_GCM_INVALIDATE_TEXTURE);

    if (clear) {
        cellGcmSetScissor(ctx, 0, 0, (uint16_t)width, (uint16_t)height);
        render_clear(ctx, clear_argb, CELL_GCM_CLEAR_R | CELL_GCM_CLEAR_G | CELL_GCM_CLEAR_B | CELL_GCM_CLEAR_A |
                                          CELL_GCM_CLEAR_Z | CELL_GCM_CLEAR_S);
    }
    return 1;
}

/* The view's scissor (in the target's rows) and the clears it asks for within it. */
static void render_view_scissor(CellGcmContextData* ctx, const ch360_view* view, int first_in_target) {
    unsigned tw = view->target ? view->tw : PS3_GCM_WIDTH, th = view->target ? view->th : PS3_GCM_HEIGHT;
    int x0 = (int)view->x, y0 = view->target ? (int)view->y : (int)th - (int)(view->y + view->h);
    int w = (int)view->w, h = (int)view->h;
    int whole = view->x <= 0 && view->y <= 0 && view->x + view->w >= tw && view->y + view->h >= th;
    if (x0 < 0) { w += x0; x0 = 0; }
    if (y0 < 0) { h += y0; y0 = 0; }
    if (w < 0) w = 0;
    if (h < 0) h = 0;
    cellGcmSetScissor(ctx, (uint16_t)x0, (uint16_t)y0, (uint16_t)w, (uint16_t)h);
    if (view->clear & 2) render_clear(ctx, 0, CELL_GCM_CLEAR_Z | CELL_GCM_CLEAR_S);
    if ((view->clear & 1) && !(first_in_target && view->target && whole)) {
        float a = view->target ? view->a : 1.0f;
        render_clear(ctx, ((uint32_t)(a * 255.0f) << 24) | ((uint32_t)(view->r * 255.0f) << 16) |
                              ((uint32_t)(view->g * 255.0f) << 8) | (uint32_t)(view->b * 255.0f),
                     CELL_GCM_CLEAR_R | CELL_GCM_CLEAR_G | CELL_GCM_CLEAR_B | CELL_GCM_CLEAR_A);
    }
}

/* The passes an item draws in: its mode's own (20-45), or one pass of its mode's program. A sprite mask
 * (stencil 1, 2) writes the stencil alone; a masked item (3, 4) tests it in every pass with no stencil
 * of its own. 0 if the mode is not drawn yet. */
static int render_item_passes(const ch360_item* it, ps3_passes* out) {
    const ps3_passes* table = ps3_passes_for(it->mode);
    int own = it->stencil == STENCIL_INSIDE ? PS3_STENCIL_INSIDE : it->stencil == STENCIL_OUTSIDE ? PS3_STENCIL_OUTSIDE
                                                                                                  : PS3_STENCIL_NONE;
    int k;
    memset(out, 0, sizeof(*out));
    if (it->stencil == STENCIL_ADD || it->stencil == STENCIL_REMOVE) {
        out->n = 1;
        out->p[0].prog = PS3_PROG_MASK;
        out->p[0].blend = PS3_BLEND_NO_COLOR;
        out->p[0].stencil = it->stencil == STENCIL_ADD ? PS3_STENCIL_ADD : PS3_STENCIL_REMOVE;
        out->p[0].ref = 1;
        return 1;
    }
    if (table != NULL) {
        *out = *table;
    } else {
        int prog = render_program_for(it->mode);
        if (prog < 0) return 0;
        out->n = 1;
        out->p[0].prog = (signed char)prog;
        /* The blits replace their target; everything else is premultiplied over it. */
        out->p[0].blend = it->mode >= FIRST_BLIT && it->mode <= LAST_BLIT ? PS3_BLEND_REPLACE : PS3_BLEND_PREMUL;
    }
    for (k = 0; k < out->n; ++k)
        if (out->p[k].stencil == PS3_STENCIL_NONE && own != PS3_STENCIL_NONE) {
            out->p[k].stencil = (signed char)own;
            out->p[k].ref = 1;
        }
    return 1;
}

static void render_item(CellGcmContextData* ctx, const ch360_item* it, unsigned vertex_count) {
    const ps3_vertex_program* vp = ps3_programs_vertex();
    const ps3_texture* tex;
    const ps3_texture* second;
    ps3_passes passes;
    int k;
    if (it->count == 0 || it->first + it->count > vertex_count) return;
    if (!render_item_passes(it, &passes)) {
        render_log_mode(it->mode, "");
        return;
    }
    tex = it->texture >= 0 ? ps3_textures_get(it->texture) : ps3_textures_white();
    if (tex == NULL) return;
    render_bind_texture(ctx, 0, tex);
    /* The second texture: the film grain's overlay, a grab of the target, the Kitchen's shadow mask. */
    second = it->textures[0] >= 0 ? ps3_textures_get(it->textures[0]) : NULL;
    render_bind_texture(ctx, 1, second ? second : ps3_textures_white());
    cellGcmSetVertexProgramParameter(ctx, vp->p0, &it->params[0]);
    cellGcmSetVertexProgramParameter(ctx, vp->p1, &it->params[4]);
    for (k = 0; k < passes.n; ++k) {
        const ps3_pass* pass = &passes.p[k];
        float p2[4];
        memcpy(p2, &it->params[8], sizeof(p2));
        if (pass->lo != 0.0f || pass->hi != 0.0f) {
            p2[0] = pass->lo;
            p2[1] = pass->hi;
        }
        cellGcmSetVertexProgramParameter(ctx, vp->p2, p2);
        ps3_passes_blend(ctx, pass->blend);
        ps3_passes_stencil(ctx, pass->stencil, pass->ref);
        ps3_programs_use(ctx, pass->prog);
        cellGcmSetDrawArrays(ctx, CELL_GCM_PRIMITIVE_TRIANGLES, it->first, it->count);
    }
}

void ps3_render_frame(const ch360_frame* f) {
    CellGcmContextData* ctx = ps3_gcm_context();
    unsigned vertex_count = f->vertex_count, v;
    unsigned cur_target = 0;
    int in_target = 0, skip_target = 0, screen_begun = 0;
    uint64_t started = sys_time_get_system_time();
    if (!render_ready) return;
    /* The ring and the textures may be written once the frames before are done with them. */
    ps3_gcm_wait_idle();
    ps3_costs.rsx_us += (uint32_t)(sys_time_get_system_time() - started);
    ps3_textures_frame(f->loading != 0);
    if ((size_t)vertex_count * sizeof(ch360_vertex) > RENDER_RING_BYTES) {
        printf("[render] %u vertices are more than the ring holds; the items past it are left out\n", vertex_count);
        vertex_count = RENDER_RING_BYTES / sizeof(ch360_vertex);
    }
    memcpy(render_ring, f->vertices, (size_t)vertex_count * sizeof(ch360_vertex));
    render_frame_state(ctx);
    for (v = 0; v < f->view_count; ++v) {
        const ch360_view* view = &f->views[v];
        unsigned i, end = view->first_item + view->items;
        int first = !in_target || view->target != cur_target;
        if (first) {
            cur_target = view->target;
            in_target = 1;
            skip_target = !render_begin_target(ctx, view, screen_begun);
            if (view->target == 0) screen_begun = 1;
        }
        if (skip_target) continue;
        render_view_scissor(ctx, view, first);
        for (i = view->first_item; i < end && i < f->item_count; ++i) render_item(ctx, &f->items[i], vertex_count);
    }
    /* Nothing drew to the screen: it still shows a cleared frame, not the one two flips back. */
    if (!screen_begun) {
        ch360_view screen;
        memset(&screen, 0, sizeof(screen));
        render_begin_target(ctx, &screen, 0);
    }
    ++render_frames;
    render_save_if_asked();
    ps3_gcm_present();
    ps3_costs.draw_us += (uint32_t)(sys_time_get_system_time() - started);
    if (render_frames == 1) printf("[render] first frame submitted: %u views, %u items\n", f->view_count, f->item_count);
}
