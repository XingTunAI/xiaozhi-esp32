#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif
void StartCounterBle(void);
int CounterBleApprovalState(void);
void CounterBleApprove(void);
int CounterBleTrustedCount(void);
bool CounterBleClearTrust(void);
typedef bool (*CounterQuoteHandler)(const char*, size_t, uint32_t);
void CounterBleSetQuoteHandler(CounterQuoteHandler handler);
bool CounterBleQuoteCurrent(uint32_t token);
void CounterBleQuoteComplete(uint32_t token, bool displayed);
#ifdef __cplusplus
}
#endif
