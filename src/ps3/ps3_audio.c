/* The player's mix on the PS3's audio output. The player mixes 48 kHz stereo
 * each frame (ch360_plat_audio) into a ring; a thread woken by cellAudio's
 * mixer (every block of 256 samples) copies the next block into the port's
 * buffer a few blocks ahead of the mixer's read position. A full ring drops
 * the oldest samples. When a frame comes late and the ring runs low the
 * thread mixes the last mix's voices on (ch360_mix_extend), as the Xbox 360
 * host does: silence only when nothing plays. */
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/event_queue.h>
#include <sys/ppu_thread.h>
#include <cell/audio.h>
#include "ch360_host.h"
#include "ps3_audio.h"

#define AUDIO_RING 96000u   /* frames (2 s) */
#define AUDIO_BLOCK CELL_AUDIO_BLOCK_SAMPLES
/* Under this many frames left, the thread mixes the voices on before the next block. */
#define AUDIO_LOW 512u
/* Blocks written ahead of the mixer's read position (8 of 16: about 43 ms). */
#define AUDIO_LOOKAHEAD 8u
#define AUDIO_WAIT_US (100 * 1000)
/* Lower runs first. Every pthread starts at 1000 and equal ones don't preempt each other: at that the decoder
 * or a file reader kept this thread waiting, at times with the mixer held. */
#define AUDIO_PRIORITY 500

static float audio_ring[AUDIO_RING * 2];
static volatile unsigned audio_read, audio_write;
static pthread_mutex_t audio_lock = PTHREAD_MUTEX_INITIALIZER;
static int audio_open;
static unsigned audio_underrun_count;

static uint32_t audio_port;
static sys_event_queue_t audio_queue;
static float* audio_port_buffer;
static volatile uint64_t* audio_port_read_index;
static unsigned audio_port_blocks;
static pthread_t audio_thread;

static float audio_clamp(float v) {
    return v < -1.0f ? -1.0f : v > 1.0f ? 1.0f : v;
}

/* The next block from the ring into the port's buffer, silence where the ring ran out. */
static void audio_fill_block(float* block) {
    unsigned i, avail;
    int k;
    pthread_mutex_lock(&audio_lock);
    avail = audio_write - audio_read;
    pthread_mutex_unlock(&audio_lock);
    /* not under audio_lock: the mixer takes it to write */
    for (k = 0; k < 8 && avail < AUDIO_LOW; ++k) {
        int n = ch360_mix_extend(AUDIO_BLOCK);
        if (n <= 0) break;
        avail += (unsigned)n;
    }
    memset(block, 0, AUDIO_BLOCK * 2 * sizeof(float));
    pthread_mutex_lock(&audio_lock);
    if (audio_write - audio_read < AUDIO_BLOCK) ++audio_underrun_count;
    for (i = 0; i < AUDIO_BLOCK && audio_read != audio_write; ++i) {
        unsigned at = (audio_read % AUDIO_RING) * 2;
        block[i * 2] = audio_clamp(audio_ring[at]);
        block[i * 2 + 1] = audio_clamp(audio_ring[at + 1]);
        ++audio_read;
    }
    pthread_mutex_unlock(&audio_lock);
}

static void* audio_thread_main(void* arg) {
    sys_ppu_thread_t self;
    int rc;
    (void)arg;
    sys_ppu_thread_get_id(&self);
    if ((rc = sys_ppu_thread_set_priority(self, AUDIO_PRIORITY)) != CELL_OK)
        printf("[host] audio thread priority not set: 0x%08x\n", (unsigned)rc);
    for (;;) {
        sys_event_t event;
        unsigned block;
        /* a timeout still feeds a block: the mixer keeps reading whether or not its event arrived */
        sysEventQueueReceive(audio_queue, &event, AUDIO_WAIT_US);
        block = (unsigned)((*audio_port_read_index + AUDIO_LOOKAHEAD) % audio_port_blocks);
        audio_fill_block(audio_port_buffer + (size_t)block * AUDIO_BLOCK * 2);
    }
    return NULL;
}

int ps3_audio_open(void) {
    CellAudioPortParam param;
    CellAudioPortConfig config;
    sys_ipc_key_t key;
    int rc;
    if (audio_open) return 0;
    rc = cellAudioInit();
    if (rc != CELL_OK && rc != (int)CELL_AUDIO_ERROR_ALREADY_INIT) return rc;
    memset(&param, 0, sizeof(param));
    param.nChannel = CELL_AUDIO_PORT_2CH;
    param.nBlock = CELL_AUDIO_BLOCK_16;
    param.attr = CELL_AUDIO_PORTATTR_BGM | CELL_AUDIO_PORTATTR_INITLEVEL;
    param.level = 1.0f;
    if ((rc = cellAudioPortOpen(&param, &audio_port)) != CELL_OK) return rc;
    memset(&config, 0, sizeof(config));
    if ((rc = cellAudioGetPortConfig(audio_port, &config)) != CELL_OK) goto close_port;
    if ((rc = cellAudioCreateNotifyEventQueue(&audio_queue, &key)) != CELL_OK) goto close_port;
    if ((rc = cellAudioSetNotifyEventQueue(key)) != CELL_OK) goto destroy_queue;
    audio_port_buffer = (float*)(uintptr_t)config.portAddr;
    audio_port_read_index = (volatile uint64_t*)(uintptr_t)config.readIndexAddr;
    audio_port_blocks = (unsigned)config.nBlock;
    memset(audio_port_buffer, 0, (size_t)config.portSize);
    if ((rc = cellAudioPortStart(audio_port)) != CELL_OK) goto remove_queue;
    if ((rc = pthread_create(&audio_thread, NULL, audio_thread_main, NULL)) != 0) {
        cellAudioPortStop(audio_port);
        goto remove_queue;
    }
    audio_open = 1;
    return 0;

remove_queue:
    cellAudioRemoveNotifyEventQueue(key);
destroy_queue:
    sysEventQueueDestroy(audio_queue, 0);
close_port:
    cellAudioPortClose(audio_port);
    return rc;
}

int ps3_audio_queued(void) {
    unsigned n;
    if (!audio_open) return -1;
    pthread_mutex_lock(&audio_lock);
    n = audio_write - audio_read;
    pthread_mutex_unlock(&audio_lock);
    return (int)n;
}

/* One frame into the ring (audio_lock held). */
static void audio_push(float left, float right) {
    unsigned at;
    if (audio_write - audio_read >= AUDIO_RING) ++audio_read;   /* full: drop the oldest */
    at = (audio_write % AUDIO_RING) * 2;
    audio_ring[at] = left;
    audio_ring[at + 1] = right;
    ++audio_write;
}

void ps3_audio_write_native(const float* lr, int frames) {
    int i;
    if (!audio_open) return;
    pthread_mutex_lock(&audio_lock);
    for (i = 0; i < frames; ++i, lr += 2) audio_push(lr[0], lr[1]);
    pthread_mutex_unlock(&audio_lock);
}

void ps3_audio_write_f32le(const unsigned char* f32le, int frames) {
    int i;
    if (!audio_open) return;
    pthread_mutex_lock(&audio_lock);
    for (i = 0; i < frames; ++i, f32le += 8) audio_push(ch360_f32(f32le), ch360_f32(f32le + 4));
    pthread_mutex_unlock(&audio_lock);
}

unsigned ps3_audio_underruns(void) {
    return audio_underrun_count;
}
