#include "dtmf_dolphin_hal.h"

/* Portable no-op HAL hooks; playback is handled through the local
 * furi_hal_speaker PCM streaming API in dtmf_dolphin_audio.c. */
void dtmf_dolphin_speaker_init(void) {}
void dtmf_dolphin_speaker_start(void) {}
void dtmf_dolphin_speaker_stop(void) {}
void dtmf_dolphin_dma_init(uint32_t address, size_t size) {
    UNUSED(address);
    UNUSED(size);
}
void dtmf_dolphin_dma_start(void) {}
void dtmf_dolphin_dma_stop(void) {}
void dtmf_dolphin_gpio_deinit(void) {}
