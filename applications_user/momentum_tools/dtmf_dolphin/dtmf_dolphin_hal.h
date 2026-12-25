#pragma once
#include <furi.h>
#include <furi_hal.h>

/* Local ESP32 port: the STM32WB TIM16/DMA CH1 speaker path is replaced with
 * furi_hal_speaker_pcm_* streaming in dtmf_dolphin_audio.c. Keep this header
 * and the HAL entry points as portable no-ops so the app builds for all
 * ESP32 targets that expose the shared speaker PCM path. */

#define DTMF_DOLPHIN_SAMPLE_RATE 31250
#define DTMF_DOLPHIN_HAL_DMA_PRESCALER 4
#define DTMF_DOLPHIN_HAL_DMA_AUTORELOAD 255

#ifdef __cplusplus
extern "C" {
#endif

void dtmf_dolphin_speaker_init(void);
void dtmf_dolphin_speaker_start(void);
void dtmf_dolphin_speaker_stop(void);
void dtmf_dolphin_dma_init(uint32_t address, size_t size);
void dtmf_dolphin_dma_start(void);
void dtmf_dolphin_dma_stop(void);
void dtmf_dolphin_gpio_deinit(void);

#ifdef __cplusplus
}
#endif
