/* How an item is drawn: one pass or several, each a fragment program, a blend state and a stencil state.
 * Item modes 20-45 (Effects.cs) are drawn in their passes, as Unity draws every pass of a sprite's shader;
 * the table is the Xbox 360 host's (PASSES). */
#ifndef PS3_PASSES_H
#define PS3_PASSES_H

#include <cell/gcm.h>

/* Blend states (Unity's factors and ops of the game's blend and mask shaders). */
enum {
    PS3_BLEND_PREMUL,     /* premultiplied over */
    PS3_BLEND_REPLACE,    /* no blending */
    PS3_BLEND_MASK_WRITE, /* alpha alone, replaced */
    PS3_BLEND_MASKED0,    /* alpha worn away */
    PS3_BLEND_MASKED1,    /* colour by the target's alpha, alpha kept */
    PS3_BLEND_REV_DA,
    PS3_BLEND_ADD_DA,
    PS3_BLEND_REV_IDA,
    PS3_BLEND_ADD_IDA,
    PS3_BLEND_NO_COLOR,
    PS3_BLEND_MUL,        /* the target times the colour */
    PS3_BLEND_ADD_LIT,    /* plus it, alpha as Unity's SrcAlpha blend */
    PS3_BLEND_REV_SUB,    /* less it */
    PS3_BLEND_MULTIPLY,   /* Blend Zero SrcColor, alpha too */
    PS3_BLEND_SCREEN,     /* Blend One OneMinusSrcColor */
    PS3_BLEND_SCREEN_RGB  /* the same, the target's alpha kept */
};

/* Stencil states: none; draw where it is 1 or more, or 0 (sprite masks); add or take away one (a sprite
 * mask); write the pass's value; draw where it equals the value, or is under it. */
enum {
    PS3_STENCIL_NONE,
    PS3_STENCIL_INSIDE,
    PS3_STENCIL_OUTSIDE,
    PS3_STENCIL_ADD,
    PS3_STENCIL_REMOVE,
    PS3_STENCIL_WRITE,
    PS3_STENCIL_EQUAL,
    PS3_STENCIL_GREATER
};

typedef struct ps3_pass {
    signed char prog, blend, stencil;
    unsigned char ref;
    float lo, hi;   /* the pass's own p2.xy (an alpha band, a cap) when not both 0 */
} ps3_pass;

typedef struct ps3_passes {
    int n;
    ps3_pass p[6];
} ps3_passes;

/* Item mode 20-45's passes, or NULL for other modes. */
const ps3_passes* ps3_passes_for(unsigned mode);
void ps3_passes_blend(CellGcmContextData* ctx, int blend);
void ps3_passes_stencil(CellGcmContextData* ctx, int stencil, unsigned ref);

#endif
