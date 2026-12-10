/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file analyzer_flow.h
 * @brief Shutter -> snapshot -> vision agent -> reply, with per-stage timing.
 *
 * The flow runs on its own task. analyzer_flow_trigger() is cheap and can be
 * called from the input handler; a trigger while a shot is in progress is
 * ignored (the second press would otherwise queue behind the first).
 *
 * Stage boundaries (all esp_timer microseconds, relative to the press):
 *   press -> click started -> jpeg ready -> upload done -> first token ->
 *   first audio -> done
 * A single summary line is logged per shot so runs can be tabulated.
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    ANALYZER_IDLE = 0,
    ANALYZER_CAPTURING,
    ANALYZER_CONNECTING,    /*!< picture ready, waiting for the agent session */
    ANALYZER_UPLOADING,
    ANALYZER_WAITING,
    ANALYZER_REPLYING,
    ANALYZER_DONE,
    ANALYZER_ERROR,
} analyzer_state_t;

typedef struct {
    uint32_t shot;
    size_t jpeg_bytes;
    uint16_t jpeg_w;
    uint16_t jpeg_h;
    int64_t t_press_us;
    int64_t t_click_us;
    int64_t t_jpeg_us;
    int64_t t_upload_us;
    int64_t t_first_token_us;
    int64_t t_first_audio_us;
    int64_t t_done_us;
    int input_tokens;
    esp_err_t result;
} analyzer_shot_t;

/**
 * @brief State change notification. Runs on the analyzer task.
 *
 * @param state  New state.
 * @param shot   Timing record so far (never NULL).
 * @param text   For ANALYZER_REPLYING: the reply text accumulated so far.
 *               For ANALYZER_ERROR: a short user-facing message. Else NULL.
 */
typedef void (*analyzer_event_cb_t)(analyzer_state_t state, const analyzer_shot_t *shot,
                                    const char *text, void *ctx);

typedef struct {
    uint16_t jpeg_width;        /* 0 = camera native */
    uint16_t jpeg_height;
    uint8_t jpeg_quality;       /* 1..100 */
    bool play_shutter_sound;
} analyzer_config_t;

#define ANALYZER_CONFIG_DEFAULT() { \
    .jpeg_width = 640,              \
    .jpeg_height = 360,             \
    .jpeg_quality = 40,             \
    .play_shutter_sound = true,     \
}

esp_err_t analyzer_flow_init(const analyzer_config_t *cfg);
void analyzer_flow_set_event_handler(analyzer_event_cb_t cb, void *ctx);

/**
 * @brief Start a shot. Non-blocking.
 *
 * @param t_press_us  Timestamp of the physical press (esp_timer), or 0 for "now".
 * @return ESP_OK, ESP_ERR_INVALID_STATE when a shot is already running.
 */
esp_err_t analyzer_flow_trigger(int64_t t_press_us);

analyzer_state_t analyzer_flow_get_state(void);

/**
 * @brief Last captured JPEG (valid until the next shot starts). May be NULL.
 */
const uint8_t *analyzer_flow_last_jpeg(size_t *len);

#ifdef __cplusplus
}
#endif
