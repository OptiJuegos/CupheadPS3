/* The RSX programs: one vertex program for every draw, a fragment program per kind of item. */
#ifndef PS3_PROGRAMS_H
#define PS3_PROGRAMS_H

#include <cell/gcm.h>

enum {
    PS3_PROG_SPRITE,
    PS3_PROG_COPY,
    PS3_PROG_BLUR7,
    PS3_PROG_BLUR7G,
    PS3_PROG_GRAIN,
    PS3_PROG_SCREEN,
    PS3_PROG_MULTIPLY,
    PS3_PROG_OVERLAY,
    PS3_PROG_SDF,
    PS3_PROG_TMP,
    PS3_PROG_MASK,
    PS3_PROG_DOWN4,
    PS3_PROG_COLOROVERLAY,
    PS3_PROG_AM_INV,
    PS3_PROG_AM_STRAIGHT,
    PS3_PROG_AM_SQ,
    PS3_PROG_AM_A,
    PS3_PROG_AM_CLEAR,
    PS3_PROG_AM_SCREEN,
    PS3_PROG_STENCILMASK,
    PS3_PROG_BLENDK,
    PS3_PROG_BLENDM,
    PS3_PROG_BLENDN,
    PS3_PROG_MONO,
    PS3_PROG_BAND,
    PS3_PROG_CAPPED,
    PS3_PROG_MULFB,
    PS3_PROG_GRABOVL,
    PS3_PROG_HONEY,
    PS3_PROG_ICE,
    PS3_PROG_KITCHEN,
    PS3_PROG_IGNORE,
    PS3_PROG_CHALICE,
    PS3_PROGS
};

/* The vertex program's inputs (attribute indices) and constants. */
typedef struct ps3_vertex_program {
    CGprogram program;
    void* ucode;
    int attr_pos, attr_uv, attr_color, attr_blend;
    CGparameter viewport, p0, p1, p2;
} ps3_vertex_program;

/* Prepares every program (fragment programs copied to local memory). 0 on success. */
int ps3_programs_open(void);
const ps3_vertex_program* ps3_programs_vertex(void);
/* Binds fragment program prog. */
void ps3_programs_use(CellGcmContextData* ctx, int prog);

#endif
