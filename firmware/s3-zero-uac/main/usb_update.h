#pragma once
#include "tuning.h"

#define K01_UPDATE_ID 3
void k01_update_init(k01_tuning_t* tuning);
bool k01_update_busy(void);
void k01_update_status(uint8_t* out);
void k01_update_receive(const uint8_t* buf, const char* serial, bool streaming,
                        const k01_tuning_t* tuning);
