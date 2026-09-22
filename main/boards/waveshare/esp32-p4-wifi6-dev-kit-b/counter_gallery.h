#pragma once
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
#include <lvgl.h>
#include <memory>
#include "counter_gallery_format.h"
// Temporarily disabled to reserve RAM and CPU for the main device functions.
constexpr bool kCounterGalleryTaskEnabled = false;
struct CounterGallery {
    counter_gallery::Manifest manifest;
    lv_image_dsc_t images[3]{};
    ~CounterGallery();
};
std::shared_ptr<const CounterGallery> GetCounterGallery();
extern "C" {
#endif
void StartCounterGallery(void);
void ResetCounterGalleryTransfer(void);
// Called only by the authorized BLE connection; response is status + received uint32 LE.
void CounterGalleryCommand(uint8_t command, const uint8_t* payload, size_t length, uint8_t* reply);
#ifdef __cplusplus
}
#endif
