/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** TCP port of the recordings file server (the local-control HTTP port + 10). */
#define REC_HTTP_PORT 8090

/**
 * @brief Start the LAN file server for recordings:
 *        GET /rec/<id>/<file>?t=<token> streams one file of a recording
 *        (manifest.json, poster.jpg, v_NNN.h264/.idx, a_NNN.opus/.idx,
 *        s_NNNNN.jpg). The token is the local-control PoP, which only users
 *        of this node can read, so the phone can pull recordings over Wi-Fi
 *        with no WebRTC session and nothing in the cloud. Pass NULL to read
 *        the PoP from the local-control service's NVS entry (on first use).
 */
esp_err_t rec_http_start(const char *token);

#ifdef __cplusplus
}
#endif
