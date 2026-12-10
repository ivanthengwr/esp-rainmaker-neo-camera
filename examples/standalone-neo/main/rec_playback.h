/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    REC_PB_IDLE = 0,
    REC_PB_PLAYING,
    REC_PB_PAUSED,
} rec_pb_state_t;

/** @brief Total duration of a recording in ms (reads its manifest). */
esp_err_t rec_playback_duration(const char *rec_id, uint32_t *out_dur_ms);

/**
 * @brief Start playing rec_id to one WebRTC viewer (peer_id), from pos_ms.
 *
 * The viewer is taken off the live fan-out; recorded video+audio are written
 * to its tracks at recorded cadence. Only one playback runs at a time.
 */
esp_err_t rec_playback_start(const char *peer_id, const char *rec_id, uint32_t pos_ms);

esp_err_t rec_playback_pause(void);
esp_err_t rec_playback_resume(void);
esp_err_t rec_playback_seek(uint32_t pos_ms, uint32_t *out_pos_ms);

/** @brief Stop playback and return the viewer to the live feed. */
esp_err_t rec_playback_stop(void);

typedef struct {
    rec_pb_state_t state;
    char     rec_id[40];
    char     peer_id[64];
    uint32_t pos_ms;
    uint32_t dur_ms;
} rec_playback_status_t;

void rec_playback_get_status(rec_playback_status_t *out);
bool rec_playback_is_active(void);

/**
 * On-device playback sink. All callbacks run on the player task: on_image
 * hands over one storyboard JPEG at its presentation time, on_audio one Opus
 * frame about 60 ms ahead of its time, on_progress once a second and on
 * pause/resume/end (ended=true is the last call).
 */
typedef struct {
    void (*on_image)(const uint8_t *jpeg, size_t len, uint32_t pts_ms, void *ctx);
    void (*on_audio)(const uint8_t *opus, size_t len, void *ctx);
    void (*on_progress)(rec_pb_state_t state, uint32_t pos_ms, uint32_t dur_ms, bool ended, void *ctx);
    void *ctx;
} rec_local_sink_t;

/**
 * @brief Play rec_id on the device itself (storyboard images + audio) from
 *        pos_ms. Shares the single player with WebRTC playback:
 *        ESP_ERR_INVALID_STATE while a phone viewer is playing.
 */
esp_err_t rec_playback_start_local(const char *rec_id, uint32_t pos_ms, const rec_local_sink_t *sink);

/**
 * @brief Ask the player to stop without waiting for it (for callers holding
 *        locks the player's final callback needs). The sink's on_progress
 *        with ended=true follows once the task has exited.
 */
void rec_playback_request_stop(void);

/** @brief Callbacks so the command layer can emit progress/ended events. */
typedef void (*rec_playback_evt_cb_t)(const char *peer_id, const char *rec_id,
                                      rec_pb_state_t state, uint32_t pos_ms,
                                      uint32_t dur_ms, bool ended, void *ctx);
void rec_playback_set_event_cb(rec_playback_evt_cb_t cb, void *ctx);

#ifdef __cplusplus
}
#endif
