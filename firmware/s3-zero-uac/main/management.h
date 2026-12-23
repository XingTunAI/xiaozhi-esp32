#pragma once

#include <stdbool.h>
#include <stdint.h>

#define K01_REPORT_ID 1
#define K01_STATUS_SIZE 63

void management_init(void);
bool management_pending(void);
void management_rx_ready(void);
void management_tx_ready(void);
bool usb_playback_active(void);
void management_status(uint8_t* out, const char* serial, bool capturing);
