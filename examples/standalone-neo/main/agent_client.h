/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file agent_client.h
 * @brief Talks to the ESP Private Agents gateway: picture in, description out.
 *
 * Protocol reference: `docs/agents-protocol.md`, verified against the live
 * gateway. Shape of a shot:
 *
 *   1. A WebSocket is already open and handshaken, so a conversation id exists.
 *      This is ordering, not optimisation: the upload needs that id.
 *   2. `POST /user/agents/{id}/media/upload-url` over a kept-alive connection.
 *   3. `PUT` the JPEG to the presigned URL.
 *   4. One `multimodal` frame on the socket carrying the media reference.
 *   5. `assistant_delta` frames stream back until `transaction_end`.
 *
 * The socket is recycled only after an idle period, never in the shutter path,
 * because a conversation cannot be restarted on an open socket and the
 * reconnect costs seconds. A burst of shots therefore shares one conversation.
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
    AGENT_STAGE_CONNECTING = 0, /*!< session not up yet; the shot waits for it */
    AGENT_STAGE_UPLOADING,      /*!< asking for the URL and pushing the bytes */
    AGENT_STAGE_WAITING,        /*!< picture sent, model is thinking */
} agent_stage_t;

typedef struct {
    void (*on_stage)(agent_stage_t stage, void *ctx);
    void (*on_delta)(const char *text_so_far, void *ctx);
    void (*on_final)(const char *text, void *ctx);
    void *ctx;
} agent_callbacks_t;

/** @brief Per-shot timings, microseconds from the start of the call. */
typedef struct {
    int64_t upload_url_us;
    int64_t uploaded_us;
    int64_t sent_us;
    int64_t first_token_us;
    int64_t done_us;
    int input_tokens;
} agent_timing_t;

/** @brief Create the worker task. Does not connect. */
esp_err_t agent_client_init(void);

/**
 * @brief Ask for a live session. Returns immediately; connection happens on the
 *        worker task. Safe to call when already connected.
 */
void agent_client_request_connect(void);

/** @brief Drop the session and stop reconnecting (leaving the Analyzer screen). */
void agent_client_request_disconnect(void);

/**
 * @brief The refresh token or the agent id was replaced: open a session with
 *        the new ones (after a running shot, never underneath it). Does
 *        nothing until both a token and an agent id are present.
 */
void agent_client_credentials_changed(void);

/** @brief True when a conversation is open and a picture can be sent. */
bool agent_client_ready(void);

/** @brief One-line state description for the UI and console. */
const char *agent_client_state_name(void);

/**
 * @brief Send a JPEG and stream back the description. Blocks until the reply is
 *        complete. Call from a task with an internal-RAM stack.
 *
 * @param jpeg      Image bytes, borrowed for the duration of the call.
 * @param len       Image length.
 * @param cb        Progress and reply callbacks; may be NULL.
 * @param timing    Filled in when non-NULL.
 */
esp_err_t agent_client_analyze(const uint8_t *jpeg, size_t len,
                               const agent_callbacks_t *cb, agent_timing_t *timing);

/**
 * @brief Same as agent_client_analyze() with a per-call prompt (NULL or empty
 *        falls back to the Kconfig prompt). The gesture flow names the gesture.
 */
esp_err_t agent_client_analyze_ex(const uint8_t *jpeg, size_t len, const char *prompt_text,
                                  const agent_callbacks_t *cb, agent_timing_t *timing);

/** @brief Text-only turn, for bench testing without the camera. */
esp_err_t agent_client_ask(const char *question, const agent_callbacks_t *cb);

#ifdef __cplusplus
}
#endif
