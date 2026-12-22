/**
 * @file furi_hal_speaker.h
 * Speaker HAL — I2S tone generation (T-Embed) / no-op stubs (other boards)
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <common_defines.h>
#include "furi_hal_gpio.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Init speaker */
void furi_hal_speaker_init(void);

/** Deinit speaker */
void furi_hal_speaker_deinit(void);

/** Acquire speaker ownership
 *
 * @warning    You must acquire speaker ownership before use
 *
 * @param      timeout  Timeout during which speaker ownership must be acquired
 *
 * @return     bool  returns true on success
 */
FURI_WARN_UNUSED bool furi_hal_speaker_acquire(uint32_t timeout);

/** Release speaker ownership
 *
 * @warning    You must release speaker ownership after use
 */
void furi_hal_speaker_release(void);

/** Check current process speaker ownership
 *
 * @warning    always returns true if called from ISR
 *
 * @return     bool returns true if process owns speaker
 */
bool furi_hal_speaker_is_mine(void);

/** Play a note
 *
 * @warning    no ownership check if called from ISR
 *
 * @param      frequency  The frequency
 * @param      volume     The volume
 */
void furi_hal_speaker_start(float frequency, float volume);

/** Set volume
 *
 * @warning    no ownership check if called from ISR
 *
 * @param      volume  The volume
 */
void furi_hal_speaker_set_volume(float volume);

/** Stop playback
 *
 * @warning    no ownership check if called from ISR
 */
void furi_hal_speaker_stop(void);

/** Mirror a GPIO pin (e.g. CC1101 GDO0) onto the speaker as 1-bit audio.
 *
 * Replaces the STM32 hardware TIM-bridge that wired the demodulator output
 * straight to the speaker PWM pin. On ESP32 we sample the pin in software at
 * a fixed rate and emit ±amplitude PCM via the existing I2S writer thread.
 *
 * Caller must hold speaker ownership (acquire) before calling.
 *
 * @param      gdo_pin  GPIO pin to mirror (must be a valid input pin)
 * @param      volume   Output volume 0.0–1.0 (cubic-curve scaled, like _start)
 */
void furi_hal_speaker_start_gdo_mirror(const GpioPin* gdo_pin, float volume);

/* --- PCM streaming through the speaker path (Streaming app) ---
 *
 * The Streaming player feeds decoded stereo int16 PCM (sample-interleaved
 * L/R, rate set with pcm_start) into the same board speaker path the tone
 * generator uses: I2S_NUM_0 on every board, with the ES8311 codec configured
 * on the Cardputer-ADV. Caller must already hold speaker ownership
 * (furi_hal_speaker_acquire) and the speaker HAL must be initialised.
 *
 * The ring buffer prefers PSRAM and falls back to internal RAM so the
 * no-PSRAM Cardputer can still play. All PCM buffers are freed by
 * furi_hal_speaker_pcm_stop() (and by furi_hal_speaker_deinit()). */

/** Start PCM playback at sample_rate. Allocates the ring buffer; returns
 * false when the speaker HAL is not up or no buffer can be allocated. */
bool furi_hal_speaker_pcm_start(uint32_t sample_rate);

/** Stop PCM playback and free the PCM ring/scratch buffers. */
void furi_hal_speaker_pcm_stop(void);

/** Reconfigure the I2S sample rate for PCM playback (e.g. a new track). */
void furi_hal_speaker_pcm_set_sample_rate(uint32_t sample_rate);

/** Push n_frames stereo int16 frames. Blocks until the ring has room or
 * timeout_ms elapses. Returns the number of frames accepted. */
size_t furi_hal_speaker_pcm_push(
    const int16_t* stereo_pcm,
    size_t n_frames,
    uint32_t timeout_ms);

/** Drop queued PCM (seek / stop). */
void furi_hal_speaker_pcm_flush(void);

/** True while queued PCM has not been played out yet. */
bool furi_hal_speaker_pcm_has_pending(void);

/* --- Shared audio internals for the microphone HAL (furi_hal_mic.c) ---
 * On boards where the mic is the ES8311 codec ADC, capture shares the speaker's
 * full-duplex I2S channel and codec. These are defined only on such boards and
 * only referenced from furi_hal_mic.c's mic-enabled build path. */

/** Full-duplex I2S RX channel handle (i2s_chan_handle_t as void*), or NULL. */
void* furi_hal_speaker_i2s_rx_handle(void);

/** Idempotently apply the ES8311 ADC/mic register sequence (brings up capture). */
void furi_hal_speaker_es8311_adc_init(void);

#ifdef __cplusplus
}
#endif
