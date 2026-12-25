#include "dtmf_dolphin_audio.h"

#include <furi.h>
#include <furi_hal_speaker.h>
#include <math.h>
#include <stdlib.h>

/* Local ESP32 port: stream synthesized DTMF samples through the shared
 * furi_hal_speaker PCM path instead of STM32WB TIM16/DMA CH1. */

static DTMFDolphinAudio* current_player;
static FuriThread* playback_thread;
static volatile bool playback_stop;

static size_t calc_waveform_period(float freq) {
    if(freq <= 0.0f) {
        return 0;
    }
    size_t period = (size_t)((float)DTMF_DOLPHIN_SAMPLE_RATE / freq + 0.5f);
    return period ? period : 1;
}

void dtmf_dolphin_audio_clear_samples(DTMFDolphinAudio* player) {
    for(size_t i = 0; i < player->buffer_length; i++) {
        player->sample_buffer[i] = 0;
    }
}

DTMFDolphinOsc* dtmf_dolphin_osc_alloc(void) {
    DTMFDolphinOsc* osc = malloc(sizeof(DTMFDolphinOsc));
    osc->cached_freq = 0;
    osc->offset = 0;
    osc->period = 0;
    osc->lookup_table = NULL;
    return osc;
}

DTMFDolphinPulseFilter* dtmf_dolphin_pulse_filter_alloc(void) {
    DTMFDolphinPulseFilter* pf = malloc(sizeof(DTMFDolphinPulseFilter));
    pf->duration = 0;
    pf->period = 0;
    pf->offset = 0;
    pf->lookup_table = NULL;
    return pf;
}

DTMFDolphinAudio* dtmf_dolphin_audio_alloc(void) {
    DTMFDolphinAudio* player = malloc(sizeof(DTMFDolphinAudio));
    player->buffer_length = SAMPLE_BUFFER_LENGTH;
    player->half_buffer_length = SAMPLE_BUFFER_LENGTH / 2;
    player->sample_buffer = malloc(sizeof(uint16_t) * player->buffer_length);
    player->buffer_buffer = NULL;
    player->osc1 = dtmf_dolphin_osc_alloc();
    player->osc2 = dtmf_dolphin_osc_alloc();
    player->volume = 1.0f;
    player->queue = furi_message_queue_alloc(10, sizeof(DTMFDolphinCustomEvent));
    player->filter = dtmf_dolphin_pulse_filter_alloc();
    player->playing = false;
    dtmf_dolphin_audio_clear_samples(player);

    return player;
}

void osc_generate_lookup_table(DTMFDolphinOsc* osc, float freq) {
    if(osc->lookup_table != NULL) {
        free(osc->lookup_table);
        osc->lookup_table = NULL;
    }
    osc->offset = 0;
    osc->cached_freq = freq;
    osc->period = calc_waveform_period(freq);
    if(!osc->period) {
        return;
    }
    osc->lookup_table = malloc(sizeof(float) * osc->period);

    for(size_t i = 0; i < osc->period; i++) {
        osc->lookup_table[i] = sin(i * PERIOD_2_PI / osc->period) + 1;
    }
}

void filter_generate_lookup_table(
    DTMFDolphinPulseFilter* pf,
    uint16_t pulses,
    uint16_t pulse_ms,
    uint16_t gap_ms) {
    if(pf->lookup_table != NULL) {
        free(pf->lookup_table);
        pf->lookup_table = NULL;
    }
    pf->offset = 0;
    pf->duration = 0;
    pf->period = 0;

    size_t pulse_period = (size_t)pulse_ms * DTMF_DOLPHIN_SAMPLE_RATE / 1000;
    size_t gap_period = (size_t)gap_ms * DTMF_DOLPHIN_SAMPLE_RATE / 1000;
    if(!pulse_period || !gap_period || !pulses) {
        return;
    }
    pf->period = (uint16_t)(pulse_period + gap_period);
    pf->duration = pf->period * pulses;
    pf->lookup_table = malloc(sizeof(bool) * pf->duration);

    for(size_t i = 0; i < pf->duration; i++) {
        pf->lookup_table[i] = i % pf->period < pulse_period;
    }
}

static float sample_frame(DTMFDolphinOsc* osc) {
    float frame = 0.0f;
    if(osc->period && osc->lookup_table) {
        frame = osc->lookup_table[osc->offset];
        osc->offset = (osc->offset + 1) % osc->period;
    }
    return frame;
}

static bool sample_filter(DTMFDolphinPulseFilter* pf) {
    bool frame = false;
    if(pf->duration && pf->offset < pf->duration) {
        frame = pf->lookup_table[pf->offset];
        pf->offset++;
    }
    return frame;
}

void dtmf_dolphin_osc_free(DTMFDolphinOsc* osc) {
    if(osc->lookup_table != NULL) {
        free(osc->lookup_table);
    }
    free(osc);
}

void dtmf_dolphin_filter_free(DTMFDolphinPulseFilter* pf) {
    if(pf->lookup_table != NULL) {
        free(pf->lookup_table);
    }
    free(pf);
}

void dtmf_dolphin_audio_free(DTMFDolphinAudio* player) {
    if(!player) return;
    furi_message_queue_free(player->queue);
    dtmf_dolphin_osc_free(player->osc1);
    dtmf_dolphin_osc_free(player->osc2);
    dtmf_dolphin_filter_free(player->filter);
    free(player->sample_buffer);
    free(player);
    if(current_player == player) current_player = NULL;
}

static bool dtmf_dolphin_push_chunk(DTMFDolphinAudio* player) {
    if(!player || !player->filter || !player->playing) return false;
    const size_t chunk_frames = 256;
    int16_t stereo[chunk_frames * 2];
    size_t produced = 0;
    for(size_t i = 0; i < chunk_frames; i++) {
        if(player->filter->offset >= player->filter->duration) {
            break;
        }
        float data = 0.0f;
        if(player->osc2->period) {
            data = (sample_frame(player->osc1) / 2) + (sample_frame(player->osc2) / 2);
        } else {
            data = sample_frame(player->osc1);
        }
        data *= sample_filter(player->filter) ? player->volume : 0.0f;
        data *= 127.5f;
        data += 127.5f;
        if(data < 0.0f) data = 0.0f;
        if(data > 255.0f) data = 255.0f;
        int16_t pcm = (int16_t)(((int)data - 128) * 200);
        stereo[produced * 2] = pcm;
        stereo[produced * 2 + 1] = pcm;
        produced++;
    }
    if(produced == 0) {
        return false;
    }
    size_t pushed = furi_hal_speaker_pcm_push(stereo, produced, 50);
    return pushed > 0;
}

static int32_t dtmf_dolphin_playback_callback(void* context) {
    DTMFDolphinAudio* player = context;
    while(!playback_stop && player->filter->offset < player->filter->duration) {
        if(!dtmf_dolphin_push_chunk(player)) {
            furi_delay_ms(2);
        }
    }
    return 0;
}

bool dtmf_dolphin_audio_play_tones(
    float freq1,
    float freq2,
    uint16_t pulses,
    uint16_t pulse_ms,
    uint16_t gap_ms) {
    if(current_player != NULL) {
        if(current_player->playing) {
            // Cannot start playing while still playing something else
            return false;
        }
        dtmf_dolphin_audio_free(current_player);
    }
    current_player = dtmf_dolphin_audio_alloc();

    osc_generate_lookup_table(current_player->osc1, freq1);
    osc_generate_lookup_table(current_player->osc2, freq2);
    filter_generate_lookup_table(current_player->filter, pulses, pulse_ms, gap_ms);

    if(!current_player->filter->duration || !furi_hal_speaker_acquire(1000)) {
        dtmf_dolphin_audio_free(current_player);
        return false;
    }
    if(!furi_hal_speaker_pcm_start(DTMF_DOLPHIN_SAMPLE_RATE)) {
        furi_hal_speaker_release();
        dtmf_dolphin_audio_free(current_player);
        return false;
    }
    playback_stop = false;
    playback_thread = furi_thread_alloc();
    if(!playback_thread) {
        furi_hal_speaker_pcm_stop();
        furi_hal_speaker_release();
        dtmf_dolphin_audio_free(current_player);
        return false;
    }
    furi_thread_set_name(playback_thread, "DtmfDolphin");
    furi_thread_set_stack_size(playback_thread, 4096);
    furi_thread_set_callback(playback_thread, dtmf_dolphin_playback_callback);
    furi_thread_set_context(playback_thread, current_player);
    furi_thread_start(playback_thread);
    current_player->playing = true;
    return true;
}

bool dtmf_dolphin_audio_stop_tones(void) {
    if(current_player == NULL) {
        return false;
    }
    if(!current_player->playing) {
        // Can't stop a player that isn't playing.
        dtmf_dolphin_audio_free(current_player);
        return false;
    }
    current_player->playing = false;
    playback_stop = true;
    if(playback_thread) {
        furi_thread_join(playback_thread);
        furi_thread_free(playback_thread);
        playback_thread = NULL;
    }
    furi_hal_speaker_pcm_stop();
    furi_hal_speaker_release();
    dtmf_dolphin_audio_free(current_player);
    return true;
}

bool dtmf_dolphin_audio_handle_tick(void) {
    /* Playback runs on its own thread while held; drawing stays responsive. */
    return current_player && current_player->playing;
}
