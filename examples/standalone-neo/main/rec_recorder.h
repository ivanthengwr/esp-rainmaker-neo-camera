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

/**
 * @brief Start the recorder subsystem: mount the card and install the outbound
 *        media tap. Recording itself stays off until rec_recorder_start().
 */
esp_err_t rec_recorder_init(void);

/** @brief Begin a new recording. out_id (>= 32 bytes) receives its id. */
esp_err_t rec_recorder_start(char *out_id, size_t out_id_size);

/** @brief Stop the current recording. out_dur_ms may be NULL. */
esp_err_t rec_recorder_stop(uint32_t *out_dur_ms);

typedef struct {
    bool recording;
    char rec_id[40];
    uint32_t elapsed_ms;
    uint32_t frames_written;
    uint32_t frames_dropped;
} rec_recorder_state_t;

void rec_recorder_get_state(rec_recorder_state_t *out);

/** @brief True while a recording is in progress. */
bool rec_recorder_is_active(void);

/** @brief Called (from the stopping task) once a recording is finalised on the card. */
typedef void (*rec_change_cb_t)(void *ctx);
void rec_recorder_set_change_cb(rec_change_cb_t cb, void *ctx);

/**
 * @brief Called from the starting/stopping task whenever the recorder goes
 *        active or idle, by any path (data channel, Recording param, console).
 *        Unlike the change callback it also fires on start and when an empty
 *        recording is discarded; check rec_recorder_is_active() for the state.
 */
void rec_recorder_set_state_cb(rec_change_cb_t cb, void *ctx);

#ifdef __cplusplus
}
#endif
