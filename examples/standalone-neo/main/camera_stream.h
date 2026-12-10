/*
 * SPDX-FileCopyrightText: 2025 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include "media_stream.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    LIVE_MODE = 0,
    SD_MODE
} capture_mode_t;

/**
 * @brief Set the current video capture mode (live or SD card mode).
 *
 * @param mode  The capture mode to set.
 */
void camera_stream_set_mode(capture_mode_t mode);

/**
 * @brief Main camera streaming FreeRTOS task.
 *
 * Must be launched from application main entry point.
 *
 * @param pvParameters Task parameters (unused).
 */
void camera_stream_task(void *pvParameters);

/**
 * @brief Terminate the camera streaming subsystem and cleanup resources.
 *
 * @return esp_err_t
 */
esp_err_t camera_stream_terminate(void);

/**
 * @brief Get the video capture interface for the camera stream.
 *
 * @return Pointer to media_stream_video_capture_t.
 */
media_stream_video_capture_t *camera_stream_get_video_capture(void);

#ifdef __cplusplus
}
#endif
