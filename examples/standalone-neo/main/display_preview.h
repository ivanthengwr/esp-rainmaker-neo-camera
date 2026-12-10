/*
 * SPDX-FileCopyrightText: 2025-2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file display_preview.h
 * @brief Live camera preview on the LCD.
 *
 * A converted raw-frame sink on media_stream's raw bus: the bus centre-crops
 * and PPA-scales each camera frame to a 240x240 RGB565 buffer on the sink's
 * own task, and this module copies it into an LVGL canvas. The canvas is
 * created on a parent object supplied by the UI (app_ui.c); the display itself
 * is started by the UI. The sink is enabled only while the preview is visible
 * and not paused, and is limited to ~6 fps.
 */

#pragma once

#include <stdbool.h>
#include "esp_err.h"
#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Create the preview canvas as a child of @p parent (full 240x240)
 *        and register the raw-frame sink that feeds it.
 *
 * Caller holds the LVGL lock. May run before the camera starts. Idempotent.
 */
esp_err_t display_preview_attach(lv_obj_t *parent);

/** @brief The canvas object (NULL before attach). */
lv_obj_t *display_preview_get_canvas(void);

/** @brief Show/hide gate: the UI sets this when the analyzer screen is (in)active. */
void display_preview_set_visible(bool visible);

/** @brief Freeze the canvas on the last rendered frame (true) or resume (false). */
void display_preview_set_paused(bool paused);

/** @brief Called by camera_stream when a WebRTC viewer connects/disconnects. */
void display_preview_set_streaming(bool active);

#ifdef __cplusplus
}
#endif
