/* The RSX's start and the frame's end. Two display buffers: the frame is built
 * in the back one while the front one shows, and flipped at the vblank. Before
 * a frame touches memory the RSX reads (vertices, textures) the host waits for
 * the RSX to finish the frames before it (ps3_gcm_wait_idle): a back-end label
 * written after them and the flip done. */
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/memory.h>
#include <sysutil/video.h>
#include "ps3_gcm.h"
#include "ps3_vram.h"

/* The I/O buffer the RSX reads commands from: LV2 1 MB pages, not the heap (which is all the player's). */
#define GCM_IO_SIZE (1024 * 1024)
#define GCM_COMMAND_SIZE (512 * 1024)
#define GCM_LABEL_FENCE 200
#define GCM_BUFFERS 2
#define GCM_POLL_US 50
#define GCM_STALL_US 2000000

static CellGcmContextData* gcm_ctx;
static uint32_t gcm_color_offset[GCM_BUFFERS], gcm_color_pitch;
static const uint8_t* gcm_color_address[GCM_BUFFERS];
static uint32_t gcm_depth_offset, gcm_depth_pitch;
static unsigned gcm_back;
static uint32_t gcm_fence_value;
static volatile uint32_t* gcm_fence_label;
static int gcm_flip_pending;

CellGcmContextData* ps3_gcm_context(void) { return gcm_ctx; }
uint32_t ps3_gcm_back_offset(void) { return gcm_color_offset[gcm_back]; }
uint32_t ps3_gcm_back_pitch(void) { return gcm_color_pitch; }
uint32_t ps3_gcm_depth_offset(void) { return gcm_depth_offset; }
uint32_t ps3_gcm_depth_pitch(void) { return gcm_depth_pitch; }

uint32_t ps3_gcm_offset(const void* p) {
    uint32_t offset = 0;
    if (cellGcmAddressToOffset((void*)p, &offset) != 0) printf("[gcm] %p is not RSX memory\n", p);
    return offset;
}

static int gcm_configure_video(void) {
    videoConfiguration config;
    memset(&config, 0, sizeof(config));
    config.resolution = VIDEO_RESOLUTION_720;
    config.format = VIDEO_BUFFER_FORMAT_XRGB;
    config.aspect = VIDEO_ASPECT_AUTO;
    config.pitch = gcm_color_pitch;
    return videoConfigure(0, &config, NULL, 0);
}

/* Display buffers and the depth buffer from the start of local memory; the rest is ps3_vram's. */
static int gcm_make_buffers(void) {
    CellGcmConfig config;
    uintptr_t at, end;
    int i;
    cellGcmGetConfiguration(&config);
    at = (uintptr_t)config.localAddress;
    end = at + config.localSize;
    gcm_color_pitch = PS3_GCM_WIDTH * 4;
    gcm_depth_pitch = PS3_GCM_WIDTH * 4;
    for (i = 0; i < GCM_BUFFERS; ++i) {
        gcm_color_address[i] = (const uint8_t*)at;
        gcm_color_offset[i] = ps3_gcm_offset((void*)at);
        if (cellGcmSetDisplayBuffer((uint8_t)i, gcm_color_offset[i], gcm_color_pitch, PS3_GCM_WIDTH, PS3_GCM_HEIGHT) != 0)
            return -1;
        at += (uintptr_t)gcm_color_pitch * PS3_GCM_HEIGHT;
    }
    gcm_depth_offset = ps3_gcm_offset((void*)at);
    at += (uintptr_t)gcm_depth_pitch * PS3_GCM_HEIGHT;
    at = (at + 0xffff) & ~(uintptr_t)0xffff;
    ps3_vram_init((void*)at, (uint32_t)(end - at));
    printf("[gcm] local memory %u MB, %u MB after the display buffers\n", (unsigned)(config.localSize >> 20),
           (unsigned)((end - at) >> 20));
    return 0;
}

int ps3_gcm_open(void) {
    sys_addr_t io = 0;
    int rc;
    if ((rc = sys_memory_allocate(GCM_IO_SIZE, SYS_MEMORY_PAGE_SIZE_1M, &io)) != 0) {
        printf("[gcm] no memory for the command buffer: 0x%08x\n", (unsigned)rc);
        return rc;
    }
    if ((rc = cellGcmInit(GCM_COMMAND_SIZE, GCM_IO_SIZE, (void*)(uintptr_t)io)) != 0) {
        printf("[gcm] cellGcmInit failed: 0x%08x\n", (unsigned)rc);
        return rc;
    }
    gcm_ctx = CELL_GCM_CURRENT;
    if (gcm_make_buffers() != 0) {
        printf("[gcm] display buffers refused\n");
        return -1;
    }
    if ((rc = gcm_configure_video()) != 0) {
        printf("[gcm] 720p output refused: 0x%08x\n", (unsigned)rc);
        return rc;
    }
    /* A label keeps its value from the last application: start the fence from it. */
    gcm_fence_label = (volatile uint32_t*)cellGcmGetLabelAddress(GCM_LABEL_FENCE);
    *gcm_fence_label = 0;
    gcm_fence_value = 0;
    cellGcmSetFlipMode(CELL_GCM_DISPLAY_VSYNC);
    return 0;
}

/* Polls ready until it holds; a wait past GCM_STALL_US is reported once (a stuck RSX, a lost flip). */
static void gcm_wait(int (*ready)(void), const char* what) {
    unsigned waited = 0;
    while (!ready()) {
        usleep(GCM_POLL_US);
        waited += GCM_POLL_US;
        if (waited == GCM_STALL_US) {
            printf("[gcm] still waiting for %s after %u ms (fence %u of %u, flip status %u)\n", what, GCM_STALL_US / 1000,
                   (unsigned)*gcm_fence_label, (unsigned)gcm_fence_value, (unsigned)cellGcmGetFlipStatus());
            fflush(stdout);
        }
    }
}

static int gcm_fence_passed(void) { return *gcm_fence_label >= gcm_fence_value; }
static int gcm_flip_done(void) { return cellGcmGetFlipStatus() == 0; }

void ps3_gcm_wait_idle(void) {
    ++gcm_fence_value;
    cellGcmSetWriteBackEndLabel(gcm_ctx, GCM_LABEL_FENCE, gcm_fence_value);
    cellGcmFlush(gcm_ctx);
    gcm_wait(gcm_fence_passed, "the RSX's fence");
    if (gcm_flip_pending) {
        gcm_wait(gcm_flip_done, "the flip");
        gcm_flip_pending = 0;
    }
}

int ps3_gcm_save_back(const char* path) {
    static uint8_t row[PS3_GCM_WIDTH * 3];
    FILE* f;
    int x, y;
    ps3_gcm_wait_idle();
    f = fopen(path, "wb");
    if (f == NULL) return -1;
    fprintf(f, "P6\n%d %d\n255\n", PS3_GCM_WIDTH, PS3_GCM_HEIGHT);
    for (y = 0; y < PS3_GCM_HEIGHT; ++y) {
        const uint8_t* src = gcm_color_address[gcm_back] + (size_t)y * gcm_color_pitch;
        for (x = 0; x < PS3_GCM_WIDTH; ++x) {   /* A, R, G, B by address */
            row[x * 3] = src[x * 4 + 1];
            row[x * 3 + 1] = src[x * 4 + 2];
            row[x * 3 + 2] = src[x * 4 + 3];
        }
        fwrite(row, 1, sizeof(row), f);
    }
    return fclose(f) == 0 ? 0 : -1;
}

void ps3_gcm_present(void) {
    cellGcmResetFlipStatus();
    if (cellGcmSetFlip(gcm_ctx, (uint8_t)gcm_back) != 0) printf("[gcm] flip refused\n");
    cellGcmFlush(gcm_ctx);
    gcm_flip_pending = 1;
    gcm_back ^= 1;
}
