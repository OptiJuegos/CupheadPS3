/* The RSX programs from their embedded containers (ps3_shaders.h). The vertex
 * program's microcode stays in main memory (the command stream carries it); a
 * fragment program's is copied to local memory, where the RSX reads it. */
#include <stdio.h>
#include <string.h>
#include "ps3_gcm.h"
#include "ps3_programs.h"
#include "ps3_shaders.h"
#include "ps3_vram.h"

static ps3_vertex_program prog_vertex;
static CGprogram prog_fragment[PS3_PROGS];
static uint32_t prog_fragment_offset[PS3_PROGS];

static int prog_attribute(CGprogram program, const char* name) {
    CGparameter p = cellGcmCgGetNamedParameter(program, name);
    if (p == NULL) {
        printf("[prog] the vertex program has no input %s\n", name);
        return -1;
    }
    return (int)cellGcmCgGetParameterResource(program, p) - CG_ATTR0;
}

static CGparameter prog_constant(CGprogram program, const char* name) {
    CGparameter p = cellGcmCgGetNamedParameter(program, name);
    if (p == NULL) printf("[prog] the vertex program has no constant %s\n", name);
    return p;
}

static int prog_open_vertex(void) {
    uint32_t size = 0;
    ps3_vertex_program* v = &prog_vertex;
    v->program = (CGprogram)ps3_shader_ch360_vpo;
    cellGcmCgInitProgram(v->program);
    cellGcmCgGetUCode(v->program, &v->ucode, &size);
    v->attr_pos = prog_attribute(v->program, "in_pos");
    v->attr_uv = prog_attribute(v->program, "in_uv");
    v->attr_color = prog_attribute(v->program, "in_color");
    v->attr_blend = prog_attribute(v->program, "in_blend");
    v->viewport = prog_constant(v->program, "viewport");
    v->p0 = prog_constant(v->program, "p0");
    v->p1 = prog_constant(v->program, "p1");
    v->p2 = prog_constant(v->program, "p2");
    if (v->ucode == NULL || size == 0 || v->attr_pos < 0 || v->attr_uv < 0 || v->attr_color < 0 || v->attr_blend < 0)
        return -1;
    return v->viewport && v->p0 && v->p1 && v->p2 ? 0 : -1;
}

static int prog_open_fragment(int prog, unsigned char* container, const char* name) {
    void* ucode = NULL;
    uint32_t size = 0;
    void* local;
    prog_fragment[prog] = (CGprogram)container;
    cellGcmCgInitProgram(prog_fragment[prog]);
    cellGcmCgGetUCode(prog_fragment[prog], &ucode, &size);
    local = ucode && size ? ps3_vram_alloc(size, 64) : NULL;
    if (local == NULL) {
        printf("[prog] fragment program %s could not be loaded\n", name);
        return -1;
    }
    memcpy(local, ucode, size);
    prog_fragment_offset[prog] = ps3_gcm_offset(local);
    return 0;
}

int ps3_programs_open(void) {
    static const struct {
        int prog;
        unsigned char* container;
        const char* name;
    } fragments[PS3_PROGS] = {
        { PS3_PROG_SPRITE, ps3_shader_sprite_fpo, "sprite" },
        { PS3_PROG_COPY, ps3_shader_copy_fpo, "copy" },
        { PS3_PROG_BLUR7, ps3_shader_blur7_fpo, "blur7" },
        { PS3_PROG_BLUR7G, ps3_shader_blur7g_fpo, "blur7g" },
        { PS3_PROG_GRAIN, ps3_shader_filmgrain_fpo, "filmgrain" },
        { PS3_PROG_SCREEN, ps3_shader_screen_fpo, "screen" },
        { PS3_PROG_MULTIPLY, ps3_shader_multiply_fpo, "multiply" },
        { PS3_PROG_OVERLAY, ps3_shader_overlay_fpo, "overlay" },
        { PS3_PROG_SDF, ps3_shader_sdf_fpo, "sdf" },
        { PS3_PROG_TMP, ps3_shader_tmp_fpo, "tmp" },
        { PS3_PROG_MASK, ps3_shader_mask_fpo, "mask" },
        { PS3_PROG_DOWN4, ps3_shader_down4_fpo, "down4" },
        { PS3_PROG_COLOROVERLAY, ps3_shader_coloroverlay_fpo, "coloroverlay" },
        { PS3_PROG_AM_INV, ps3_shader_am_inv_fpo, "am_inv" },
        { PS3_PROG_AM_STRAIGHT, ps3_shader_am_straight_fpo, "am_straight" },
        { PS3_PROG_AM_SQ, ps3_shader_am_sq_fpo, "am_sq" },
        { PS3_PROG_AM_A, ps3_shader_am_a_fpo, "am_a" },
        { PS3_PROG_AM_CLEAR, ps3_shader_am_clear_fpo, "am_clear" },
        { PS3_PROG_AM_SCREEN, ps3_shader_am_screen_fpo, "am_screen" },
        { PS3_PROG_STENCILMASK, ps3_shader_stencilmask_fpo, "stencilmask" },
        { PS3_PROG_BLENDK, ps3_shader_blendk_fpo, "blendk" },
        { PS3_PROG_BLENDM, ps3_shader_blendm_fpo, "blendm" },
        { PS3_PROG_BLENDN, ps3_shader_blendn_fpo, "blendn" },
        { PS3_PROG_MONO, ps3_shader_mono_fpo, "mono" },
        { PS3_PROG_BAND, ps3_shader_band_fpo, "band" },
        { PS3_PROG_CAPPED, ps3_shader_capped_fpo, "capped" },
        { PS3_PROG_MULFB, ps3_shader_mulfb_fpo, "mulfb" },
        { PS3_PROG_GRABOVL, ps3_shader_grabovl_fpo, "grabovl" },
        { PS3_PROG_HONEY, ps3_shader_honey_fpo, "honey" },
        { PS3_PROG_ICE, ps3_shader_ice_fpo, "ice" },
        { PS3_PROG_KITCHEN, ps3_shader_kitchen_fpo, "kitchen" },
        { PS3_PROG_IGNORE, ps3_shader_ignore_fpo, "ignore" },
        { PS3_PROG_CHALICE, ps3_shader_chalice_fpo, "chalice" },
    };
    int i;
    if (prog_open_vertex() != 0) {
        printf("[prog] the vertex program could not be loaded\n");
        return -1;
    }
    for (i = 0; i < PS3_PROGS; ++i)
        if (prog_open_fragment(fragments[i].prog, fragments[i].container, fragments[i].name) != 0) return -1;
    return 0;
}

const ps3_vertex_program* ps3_programs_vertex(void) { return &prog_vertex; }

void ps3_programs_use(CellGcmContextData* ctx, int prog) {
    cellGcmSetFragmentProgram(ctx, prog_fragment[prog], prog_fragment_offset[prog]);
}
