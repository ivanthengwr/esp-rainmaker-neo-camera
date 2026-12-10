/*
 * SPDX-FileCopyrightText: 2025 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Initialize local WebRTC signaling over the local control HTTP server.
 *
 * Registers a "webrtc_signal" endpoint that accepts offers via HTTP POST
 * and returns answers/ICE candidates via polling.
 */
esp_err_t rmaker_local_signaling_init(void);

#ifdef __cplusplus
}
#endif
