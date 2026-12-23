#pragma once
#include <stdint.h>

// One capture task owns the state. Input is interleaved TDM, output is MIC1..4.
void meeting_init(void);
void meeting_reset(void);
void meeting_configure(unsigned scene, int presence_db);
void meeting_process(const int16_t* pcm, const int32_t gain_q16[4], int16_t* out);
