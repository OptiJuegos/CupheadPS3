/* The RSX renderer alone, without the game: a draw list of a cleared screen, a render texture drawn into and
 * blitted to the screen, and a sprite over it, for 300 frames. With screenshot.txt next to the ELF the frame it
 * names is saved as frame.ppm. Run it in RPCS3 like the game's ELF (link_ps3_probe.ps1's libraries). */
#include <stdio.h>
#include <string.h>
#include <sys/process.h>
#include "ps3_render.h"

#define TEST_FRAMES 300

/* A quad as two triangles: x0, y0 to x1, y1 in pixels, uv 0..1, one colour. */
static void quad(ch360_vertex* v, float x0, float y0, float x1, float y1, unsigned rgba) {
    const float px[6] = { x0, x1, x1, x0, x1, x0 }, py[6] = { y0, y0, y1, y0, y1, y1 };
    const float pu[6] = { 0, 1, 1, 0, 1, 0 }, pv[6] = { 0, 0, 1, 0, 1, 1 };
    int i;
    for (i = 0; i < 6; ++i) {
        v[i].x = px[i];
        v[i].y = py[i];
        v[i].u = pu[i];
        v[i].v = pv[i];
        v[i].color[0] = (unsigned char)(rgba >> 24);
        v[i].color[1] = (unsigned char)(rgba >> 16);
        v[i].color[2] = (unsigned char)(rgba >> 8);
        v[i].color[3] = (unsigned char)rgba;
        memset(v[i].blend, 255, 4);
    }
}

int main(void) {
    static ch360_vertex vertices[18];
    ch360_view views[2];
    ch360_item items[3];
    ch360_frame frame;
    int n;
    setvbuf(stdout, NULL, _IOLBF, 0);   /* each line on the TTY as it is written */
    if (ps3_render_open("/app_home") != 0) {
        printf("render test: the renderer did not start\n");
        return 1;
    }
    memset(views, 0, sizeof(views));
    memset(items, 0, sizeof(items));
    /* render texture 1: cleared blue, a red quad in its lower left quarter */
    views[0].w = 1280; views[0].h = 720; views[0].clear = 1; views[0].b = 1.0f; views[0].a = 1.0f;
    views[0].first_item = 0; views[0].items = 1; views[0].target = 1; views[0].tw = 1280; views[0].th = 720;
    quad(&vertices[0], 0, 0, 640, 360, 0xff0000ffu);
    items[0].texture = -1; items[0].mode = 0; items[0].first = 0; items[0].count = 6; items[0].x0 = 1; items[0].x1 = 0;
    /* the screen: the render texture copied over it, then a green quad top right */
    views[1].w = 1280; views[1].h = 720; views[1].clear = 1; views[1].first_item = 1; views[1].items = 2;
    quad(&vertices[6], 0, 0, 1280, 720, 0xffffffffu);
    items[1].texture = CH360_RT_BASE + 1; items[1].mode = 11; items[1].first = 6; items[1].count = 6; items[1].x0 = 1;
    quad(&vertices[12], 960, 540, 1240, 700, 0x00ff00ffu);
    items[2].texture = -1; items[2].mode = 0; items[2].first = 12; items[2].count = 6; items[2].x0 = 1;
    memset(&frame, 0, sizeof(frame));
    frame.views = views;
    frame.view_count = 2;
    frame.items = items;
    frame.item_count = 3;
    frame.vertices = vertices;
    frame.vertex_count = 18;
    for (n = 0; n < TEST_FRAMES; ++n) ps3_render_frame(&frame);
    printf("render test: %d frames drawn\n", TEST_FRAMES);
    return 0;
}
