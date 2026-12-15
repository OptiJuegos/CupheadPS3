/* The passes of item modes 20-45 and the RSX blend and stencil states they use (the Xbox 360 host's
 * PASSES table and make_pipeline's blend and stencil cases). */
#include "ps3_passes.h"
#include "ps3_programs.h"

#define FIRST_PASS_MODE 20
#define LAST_PASS_MODE 45
#define COLOR_MASK_ALL (CELL_GCM_COLOR_MASK_R | CELL_GCM_COLOR_MASK_G | CELL_GCM_COLOR_MASK_B | CELL_GCM_COLOR_MASK_A)

static const ps3_passes passes[LAST_PASS_MODE - FIRST_PASS_MODE + 1] = {
    { 1, { { PS3_PROG_AM_INV, PS3_BLEND_MASK_WRITE, PS3_STENCIL_NONE, 0 } } },   /* 20 AlphaMask */
    { 2, { { PS3_PROG_AM_INV, PS3_BLEND_MASKED0, PS3_STENCIL_NONE, 0 },
           { PS3_PROG_AM_STRAIGHT, PS3_BLEND_MASKED1, PS3_STENCIL_NONE, 0 } } },   /* 21 AlphaMasked */
    { 2, { { PS3_PROG_AM_SQ, PS3_BLEND_REV_IDA, PS3_STENCIL_NONE, 0 },
           { PS3_PROG_SPRITE, PS3_BLEND_ADD_IDA, PS3_STENCIL_NONE, 0 } } },   /* 22 ..NonDestructive */
    { 2, { { PS3_PROG_AM_SQ, PS3_BLEND_REV_DA, PS3_STENCIL_NONE, 0 },
           { PS3_PROG_SPRITE, PS3_BLEND_ADD_DA, PS3_STENCIL_NONE, 0 } } },   /* 23 ..Reversed */
    { 2, { { PS3_PROG_AM_SQ, PS3_BLEND_REV_IDA, PS3_STENCIL_NONE, 0 },
           { PS3_PROG_AM_SCREEN, PS3_BLEND_ADD_IDA, PS3_STENCIL_NONE, 0 } } },   /* 24 ..Screen */
    { 2, { { PS3_PROG_AM_SQ, PS3_BLEND_REV_DA, PS3_STENCIL_NONE, 0 },
           { PS3_PROG_AM_SCREEN, PS3_BLEND_ADD_DA, PS3_STENCIL_NONE, 0 } } },   /* 25 ..ReversedScreen */
    { 2, { { PS3_PROG_AM_A, PS3_BLEND_REV_DA, PS3_STENCIL_NONE, 0 },
           { PS3_PROG_SPRITE, PS3_BLEND_ADD_DA, PS3_STENCIL_NONE, 0 } } },   /* 26 ..ReversedGlyphs */
    { 1, { { PS3_PROG_AM_CLEAR, PS3_BLEND_MASK_WRITE, PS3_STENCIL_NONE, 0 } } },   /* 27 AlphaMaskClearer */
    { 1, { { PS3_PROG_STENCILMASK, PS3_BLEND_NO_COLOR, PS3_STENCIL_WRITE, 5 } } },   /* 28 StencilMask */
    { 1, { { PS3_PROG_SPRITE, PS3_BLEND_PREMUL, PS3_STENCIL_EQUAL, 5 } } },   /* 29 StencilMasked */
    { 6, { { PS3_PROG_BAND, PS3_BLEND_NO_COLOR, PS3_STENCIL_WRITE, 9, 0.4f, 0.5f },
           { PS3_PROG_BAND, PS3_BLEND_NO_COLOR, PS3_STENCIL_WRITE, 10, 0.5f, 0.6f },
           { PS3_PROG_BAND, PS3_BLEND_NO_COLOR, PS3_STENCIL_WRITE, 11, 0.6f, 0.7f },
           { PS3_PROG_BAND, PS3_BLEND_NO_COLOR, PS3_STENCIL_WRITE, 12, 0.7f, 0.8f },
           { PS3_PROG_BAND, PS3_BLEND_NO_COLOR, PS3_STENCIL_WRITE, 13, 0.8f, 0.9f },
           { PS3_PROG_BAND, PS3_BLEND_NO_COLOR, PS3_STENCIL_WRITE, 14, 0.8999f, 2.0f } } },   /* 30 StencilMaskMulti */
    { 6, { { PS3_PROG_CAPPED, PS3_BLEND_PREMUL, PS3_STENCIL_GREATER, 9, 1.0f, 0 },
           { PS3_PROG_CAPPED, PS3_BLEND_PREMUL, PS3_STENCIL_EQUAL, 9, 0.5f, 0 },
           { PS3_PROG_CAPPED, PS3_BLEND_PREMUL, PS3_STENCIL_EQUAL, 10, 0.4f, 0 },
           { PS3_PROG_CAPPED, PS3_BLEND_PREMUL, PS3_STENCIL_EQUAL, 11, 0.3f, 0 },
           { PS3_PROG_CAPPED, PS3_BLEND_PREMUL, PS3_STENCIL_EQUAL, 12, 0.2f, 0 },
           { PS3_PROG_CAPPED, PS3_BLEND_PREMUL, PS3_STENCIL_EQUAL, 13, 0.1f, 0 } } },   /* 31 ..MaskedMultiReversed */
    { 1, { { PS3_PROG_BAND, PS3_BLEND_NO_COLOR, PS3_STENCIL_WRITE, 0, -1.0f, 2.0f } } },   /* 32 StencilMaskMultiClearer */
    { 2, { { PS3_PROG_BLENDK, PS3_BLEND_MUL, PS3_STENCIL_NONE, 0 },
           { PS3_PROG_BLENDM, PS3_BLEND_ADD_LIT, PS3_STENCIL_NONE, 0 } } },   /* 33 Blend Modes/Screen */
    { 3, { { PS3_PROG_BLENDK, PS3_BLEND_MUL, PS3_STENCIL_NONE, 0 },
           { PS3_PROG_BLENDM, PS3_BLEND_ADD_LIT, PS3_STENCIL_NONE, 0 },
           { PS3_PROG_BLENDN, PS3_BLEND_REV_SUB, PS3_STENCIL_NONE, 0 } } },   /* 34 Hard Light */
    { 1, { { PS3_PROG_MONO, PS3_BLEND_PREMUL, PS3_STENCIL_NONE, 0 } } },   /* 35 MonochromeNoBlack */
    { 1, { { PS3_PROG_HONEY, PS3_BLEND_REPLACE, PS3_STENCIL_NONE, 0 } } },   /* 36 Honey */
    { 1, { { PS3_PROG_ICE, PS3_BLEND_PREMUL, PS3_STENCIL_NONE, 0 } } },   /* 37 IceCubes */
    { 1, { { PS3_PROG_GRABOVL, PS3_BLEND_PREMUL, PS3_STENCIL_NONE, 0 } } },   /* 38 Blend Modes/Overlay */
    { 1, { { PS3_PROG_IGNORE, PS3_BLEND_PREMUL, PS3_STENCIL_NONE, 0 } } },   /* 39 ScreenIgnoreColor */
    { 1, { { PS3_PROG_MULFB, PS3_BLEND_MULTIPLY, PS3_STENCIL_NONE, 0 } } },   /* 40 Sprites/MultiplyBlend */
    { 1, { { PS3_PROG_SPRITE, PS3_BLEND_SCREEN, PS3_STENCIL_NONE, 0 } } },   /* 41 Sprites/ScreenBlend */
    { 1, { { PS3_PROG_SPRITE, PS3_BLEND_SCREEN_RGB, PS3_STENCIL_NONE, 0 } } },   /* 42 Particles/Additive (Soft) */
    { 1, { { PS3_PROG_KITCHEN, PS3_BLEND_PREMUL, PS3_STENCIL_NONE, 0 } } },   /* 43 KitchenBasementPlayer */
    { 1, { { PS3_PROG_TMP, PS3_BLEND_PREMUL, PS3_STENCIL_NONE, 0 } } },   /* 44 TMP distance-field text */
    { 1, { { PS3_PROG_CHALICE, PS3_BLEND_PREMUL, PS3_STENCIL_NONE, 0 } } },   /* 45 ChaliceRecolor */
};

const ps3_passes* ps3_passes_for(unsigned mode) {
    return mode >= FIRST_PASS_MODE && mode <= LAST_PASS_MODE ? &passes[mode - FIRST_PASS_MODE] : NULL;
}

/* Colour factors, alpha factors and the colour op for one blend state. */
static void blend_set(CellGcmContextData* ctx, uint16_t sc, uint16_t dc, uint16_t sa, uint16_t da, uint16_t op) {
    cellGcmSetBlendEnable(ctx, CELL_GCM_TRUE);
    cellGcmSetBlendFunc(ctx, sc, dc, sa, da);
    cellGcmSetBlendEquation(ctx, op, CELL_GCM_FUNC_ADD);
}

void ps3_passes_blend(CellGcmContextData* ctx, int blend) {
    const uint16_t ZERO = CELL_GCM_ZERO, ONE = CELL_GCM_ONE, ISA = CELL_GCM_ONE_MINUS_SRC_ALPHA;
    const uint16_t DA = CELL_GCM_DST_ALPHA, IDA = CELL_GCM_ONE_MINUS_DST_ALPHA, ADD = CELL_GCM_FUNC_ADD;
    const uint16_t REV = CELL_GCM_FUNC_REVERSE_SUBTRACT;
    cellGcmSetColorMask(ctx, blend == PS3_BLEND_NO_COLOR ? 0 : COLOR_MASK_ALL);
    switch (blend) {
    case PS3_BLEND_REPLACE: cellGcmSetBlendEnable(ctx, CELL_GCM_FALSE); break;
    case PS3_BLEND_MASK_WRITE: blend_set(ctx, ZERO, ONE, ONE, ZERO, ADD); break;
    case PS3_BLEND_MASKED0: blend_set(ctx, ZERO, ONE, IDA, ONE, ADD); break;
    case PS3_BLEND_MASKED1: blend_set(ctx, IDA, DA, ZERO, ONE, ADD); break;
    case PS3_BLEND_REV_DA: blend_set(ctx, DA, ONE, ZERO, ONE, REV); break;
    case PS3_BLEND_ADD_DA: blend_set(ctx, DA, ONE, ZERO, ONE, ADD); break;
    case PS3_BLEND_REV_IDA: blend_set(ctx, IDA, ONE, ZERO, ONE, REV); break;
    case PS3_BLEND_ADD_IDA: blend_set(ctx, IDA, ONE, ZERO, ONE, ADD); break;
    case PS3_BLEND_MUL: blend_set(ctx, ZERO, CELL_GCM_SRC_COLOR, ZERO, ONE, ADD); break;
    case PS3_BLEND_ADD_LIT: blend_set(ctx, ONE, ONE, CELL_GCM_SRC_ALPHA, ISA, ADD); break;
    case PS3_BLEND_REV_SUB: blend_set(ctx, ONE, ONE, ZERO, ONE, REV); break;
    case PS3_BLEND_MULTIPLY: blend_set(ctx, ZERO, CELL_GCM_SRC_COLOR, ZERO, CELL_GCM_SRC_ALPHA, ADD); break;
    case PS3_BLEND_SCREEN: blend_set(ctx, ONE, CELL_GCM_ONE_MINUS_SRC_COLOR, ONE, ISA, ADD); break;
    case PS3_BLEND_SCREEN_RGB: blend_set(ctx, ONE, CELL_GCM_ONE_MINUS_SRC_COLOR, ZERO, ONE, ADD); break;
    default: blend_set(ctx, ONE, ISA, ONE, ISA, ADD); break;   /* PS3_BLEND_PREMUL, PS3_BLEND_NO_COLOR */
    }
}

void ps3_passes_stencil(CellGcmContextData* ctx, int stencil, unsigned ref) {
    int writes = stencil == PS3_STENCIL_ADD || stencil == PS3_STENCIL_REMOVE || stencil == PS3_STENCIL_WRITE;
    uint32_t func = CELL_GCM_ALWAYS, pass_op = CELL_GCM_KEEP;
    if (stencil == PS3_STENCIL_NONE) {
        cellGcmSetStencilTestEnable(ctx, CELL_GCM_FALSE);
        return;
    }
    /* The test compares the reference with the stored value: ref <= stencil inside, ref > stencil outside. */
    switch (stencil) {
    case PS3_STENCIL_INSIDE: func = CELL_GCM_LEQUAL; break;
    case PS3_STENCIL_OUTSIDE:
    case PS3_STENCIL_GREATER: func = CELL_GCM_GREATER; break;
    case PS3_STENCIL_EQUAL: func = CELL_GCM_EQUAL; break;
    case PS3_STENCIL_ADD: pass_op = CELL_GCM_INCR; break;
    case PS3_STENCIL_REMOVE: pass_op = CELL_GCM_DECR; break;
    case PS3_STENCIL_WRITE: pass_op = CELL_GCM_REPLACE; break;
    default: break;
    }
    cellGcmSetStencilTestEnable(ctx, CELL_GCM_TRUE);
    cellGcmSetStencilMask(ctx, writes ? 0xff : 0);
    cellGcmSetStencilFunc(ctx, func, (int32_t)ref, 0xff);
    cellGcmSetStencilOp(ctx, CELL_GCM_KEEP, CELL_GCM_KEEP, pass_op);
}
