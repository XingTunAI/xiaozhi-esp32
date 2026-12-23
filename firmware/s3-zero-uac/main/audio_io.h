#pragma once
#include <stdint.h>
#include "driver/i2c_master.h"

#define PLAY_RATE 32000
#define PLAY_FUNC 1

void usb_start(void);
void usb_push(const int16_t* pcm, unsigned frames);
void playback_init(i2c_master_bus_handle_t bus);
void playback_stream(bool enabled);
void playback_gain(int q16);
