#pragma once
#include <stdint.h>
#include "driver/i2c_master.h"

#define PLAY_RATE 32000
#ifdef K01_DUPLEX
#define PLAY_FUNC 0
#define PLAY_INTERFACE 2
#define PLAY_FIFO_BYTES CFG_TUD_AUDIO_FUNC_1_EP_OUT_SW_BUF_SZ
#else
#define PLAY_FUNC 1
#define PLAY_INTERFACE 3
#define PLAY_FIFO_BYTES CFG_TUD_AUDIO_FUNC_2_EP_OUT_SW_BUF_SZ
#endif

void usb_start(void);
void usb_push(const int16_t* pcm, unsigned frames);
void playback_init(i2c_master_bus_handle_t bus);
void playback_stream(bool enabled);
void playback_gain(int q16);
