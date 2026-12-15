/* The PS3 controllers as the player's pads: the DualShock 3's buttons mapped
 * to the XInput bits the game's controller maps expect (cross is A, circle
 * is B, square is X, triangle is Y, select is Back), its 0..255 sticks to
 * XInput's signed range with up positive. */
#include <string.h>
#include <cell/pad.h>
#include "ps3_pad.h"

#define PAD_PORTS 4

/* XInput's button bits (ch360_pad.buttons). */
#define XI_DPAD_UP 0x0001
#define XI_DPAD_DOWN 0x0002
#define XI_DPAD_LEFT 0x0004
#define XI_DPAD_RIGHT 0x0008
#define XI_START 0x0010
#define XI_BACK 0x0020
#define XI_LEFT_THUMB 0x0040
#define XI_RIGHT_THUMB 0x0080
#define XI_LEFT_SHOULDER 0x0100
#define XI_RIGHT_SHOULDER 0x0200
#define XI_A 0x1000
#define XI_B 0x2000
#define XI_X 0x4000
#define XI_Y 0x8000

static int pad_open;
/* cellPadGetData reports no change with len 0: the last state read stays the pad's state. */
static ch360_pad pad_last[PAD_PORTS];

int ps3_pad_open(void) {
    int32_t rc = cellPadInit(PAD_PORTS);
    if (rc != CELL_OK && rc != (int32_t)CELL_PAD_ERROR_ALREADY_INITIALIZED) return rc;
    pad_open = 1;
    return 0;
}

/* A stick axis, 0..255 with 128 at rest, as XInput's -32768..32767. */
static short pad_axis(unsigned value, int up_is_low) {
    int v = ((int)value - 128) * 256;
    if (up_is_low) v = -v;
    return (short)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
}

static void pad_convert(const CellPadData* data, ch360_pad* out) {
    unsigned d1 = data->button[CELL_PAD_BTN_OFFSET_DIGITAL1];
    unsigned d2 = data->button[CELL_PAD_BTN_OFFSET_DIGITAL2];
    unsigned short b = 0;
    if (d1 & CELL_PAD_CTRL_UP) b |= XI_DPAD_UP;
    if (d1 & CELL_PAD_CTRL_DOWN) b |= XI_DPAD_DOWN;
    if (d1 & CELL_PAD_CTRL_LEFT) b |= XI_DPAD_LEFT;
    if (d1 & CELL_PAD_CTRL_RIGHT) b |= XI_DPAD_RIGHT;
    if (d1 & CELL_PAD_CTRL_START) b |= XI_START;
    if (d1 & CELL_PAD_CTRL_SELECT) b |= XI_BACK;
    if (d1 & CELL_PAD_CTRL_L3) b |= XI_LEFT_THUMB;
    if (d1 & CELL_PAD_CTRL_R3) b |= XI_RIGHT_THUMB;
    if (d2 & CELL_PAD_CTRL_L1) b |= XI_LEFT_SHOULDER;
    if (d2 & CELL_PAD_CTRL_R1) b |= XI_RIGHT_SHOULDER;
    if (d2 & CELL_PAD_CTRL_CROSS) b |= XI_A;
    if (d2 & CELL_PAD_CTRL_CIRCLE) b |= XI_B;
    if (d2 & CELL_PAD_CTRL_SQUARE) b |= XI_X;
    if (d2 & CELL_PAD_CTRL_TRIANGLE) b |= XI_Y;
    out->buttons = b;
    out->lx = pad_axis(data->button[CELL_PAD_BTN_OFFSET_ANALOG_LEFT_X], 0);
    out->ly = pad_axis(data->button[CELL_PAD_BTN_OFFSET_ANALOG_LEFT_Y], 1);
    out->rx = pad_axis(data->button[CELL_PAD_BTN_OFFSET_ANALOG_RIGHT_X], 0);
    out->ry = pad_axis(data->button[CELL_PAD_BTN_OFFSET_ANALOG_RIGHT_Y], 1);
    /* Pressure mode is off: L2 and R2 are digital, so the triggers read fully up or fully down. */
    out->lt = (d2 & CELL_PAD_CTRL_L2) ? 255 : 0;
    out->rt = (d2 & CELL_PAD_CTRL_R2) ? 255 : 0;
}

int ps3_pad_read(int index, ch360_pad* out) {
    CellPadData data;
    if (!pad_open || index < 0 || index >= PAD_PORTS) return 0;
    memset(&data, 0, sizeof(data));
    if (cellPadGetData((uint32_t)index, &data) != CELL_OK) {
        memset(&pad_last[index], 0, sizeof(pad_last[index]));
        return 0;
    }
    if (data.len > 0) pad_convert(&data, &pad_last[index]);
    *out = pad_last[index];
    return 1;
}
