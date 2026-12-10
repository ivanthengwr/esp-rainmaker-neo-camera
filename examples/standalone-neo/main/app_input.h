/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file app_input.h
 * @brief P4X-EYE physical controls -> application events.
 *
 * Mapping:
 *   - Rotary encoder push (GPIO2)  : SHUTTER on press-down (lowest latency),
 *                                    SHUTTER_LONG when held >= 1 s.
 *   - Button 1 (GPIO3, "menu")     : BACK on release.
 *   - Button 2 (GPIO4, "up")       : TALK_DOWN / TALK_UP. app_main: a tap toggles the
 *                                    camera mic, a hold is push-to-talk.
 *   - Button 3 (GPIO5, "down")     : AUX on press-down (spare; used for the speaker test).
 *   - Knob rotate (GPIO48/47)      : KNOB_CW / KNOB_CCW, one event per detent.
 *   - BOOT (GPIO35) stays with app_button (hold-to-reset), not handled here.
 *
 * Events are delivered from a dedicated input task, never from the button or
 * knob timer callbacks, so handlers may block briefly (LVGL lock, queue send).
 */

#pragma once

#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    APP_INPUT_SHUTTER = 0,
    APP_INPUT_SHUTTER_LONG,
    APP_INPUT_BACK,
    APP_INPUT_TALK_DOWN,
    APP_INPUT_TALK_UP,
    APP_INPUT_AUX,
    APP_INPUT_KNOB_CW,
    APP_INPUT_KNOB_CCW,
    APP_INPUT_EVENT_MAX,
} app_input_event_t;

typedef struct {
    app_input_event_t event;
    int64_t timestamp_us;   /* esp_timer_get_time() at the hardware event */
} app_input_msg_t;

typedef void (*app_input_cb_t)(const app_input_msg_t *msg, void *ctx);

/** @brief Create the buttons, knob and dispatch task. Idempotent. */
esp_err_t app_input_init(void);

/** @brief Install the single event handler (replaces any previous one). */
void app_input_set_handler(app_input_cb_t cb, void *ctx);

/** @brief Inject an event as if the hardware produced it (console testing). */
esp_err_t app_input_inject(app_input_event_t event);

/** @brief Parse an event name ("shutter", "back", "cw", ...); APP_INPUT_EVENT_MAX if unknown. */
app_input_event_t app_input_event_from_name(const char *name);

/** @brief Human-readable event name for logs. */
const char *app_input_event_name(app_input_event_t event);

#ifdef __cplusplus
}
#endif
