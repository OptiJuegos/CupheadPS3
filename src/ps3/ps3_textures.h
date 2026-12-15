/* The textures the draw lists name: converted files (GameData/ctex/<key>.ctx), run-time pixels (font atlases)
 * and render textures (CH360_RT_BASE + n), all in RSX local memory. */
#ifndef PS3_TEXTURES_H
#define PS3_TEXTURES_H

#include <stdint.h>

typedef struct ps3_texture {
    uint32_t offset;   /* RSX local offset */
    uint32_t pitch;
    uint32_t remap;
    uint16_t width, height;
    uint8_t format;    /* CELL_GCM_TEXTURE_*, linear and normalized */
} ps3_texture;

/* A render texture: its texture, and whether anything was drawn into it since it was made. */
typedef struct ps3_target {
    ps3_texture tex;
    int drawn;
} ps3_target;

/* root: the folder holding GameData. */
void ps3_textures_open(const char* root);
/* The platform layer's texture calls (ch360_plat_texture_file, ch360_plat_texture_pixels). */
void ps3_textures_file(int id, const char* key);
void ps3_textures_pixels(int id, int width, int height, const unsigned char* bgra);
/* A new frame: textures drawn before it may make room for the ones it loads. */
void ps3_textures_frame(void);
/* Texture id for drawing (a render texture's too), loaded on first use; NULL when it can't be. */
const ps3_texture* ps3_textures_get(int id);
/* Render texture number target at width x height, made or remade at that size; NULL without memory. */
ps3_target* ps3_textures_target(unsigned target, unsigned width, unsigned height);
/* A 1x1 white texture (items with no texture). */
const ps3_texture* ps3_textures_white(void);

#endif
