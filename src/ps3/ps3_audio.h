/* The PS3's audio output (cellAudio) fed from the player's 48 kHz stereo mix. */
#ifndef PS3_AUDIO_H
#define PS3_AUDIO_H

/* Opens a stereo cellAudio port and starts the thread that feeds it; 0 on success, else the cellAudio error. */
int ps3_audio_open(void);
/* Mixed frames waiting to be played, or -1 when no port is open. */
int ps3_audio_queued(void);
/* Frames of interleaved stereo floats into the ring: native order, or little-endian bytes (the player's mix). */
void ps3_audio_write_native(const float* lr, int frames);
void ps3_audio_write_f32le(const unsigned char* f32le, int frames);
/* Output blocks that found the ring short of a full block. */
unsigned ps3_audio_underruns(void);
#ifdef CH360_OGG_STREAM_FILES
void ch360_ogg_preload_scene(const char* object_name);
#endif

#endif
