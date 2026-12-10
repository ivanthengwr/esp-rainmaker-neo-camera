/*
 * SPDX-FileCopyrightText: 2025 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include "app_webrtc_if.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Get the multiplexing signaling client interface
 *
 * Returns a webrtc_signaling_client_if_t that wraps the KVS signaling client
 * and adds support for local signaling. Outbound messages for peers with IDs
 * starting with "local-" are routed to a local response queue instead of KVS.
 *
 * @return Pointer to the static signaling client interface (never freed)
 */
webrtc_signaling_client_if_t *rmaker_signaling_mux_if_get(void);

/**
 * @brief Inject a local signaling message and wait for the response
 *
 * Called by the local signaling HTTP endpoint handler to inject an incoming
 * WebRTC message (SDP offer or ICE candidate) into the WebRTC engine and
 * collect the outbound response (SDP answer or ICE candidates).
 *
 * This function blocks until either:
 * - A response message is available in the local response queue
 * - The timeout expires
 *
 * @param[in]  incoming    The incoming WebRTC message (e.g., SDP offer)
 * @param[out] outgoing    Buffer to receive the outbound response message.
 *                         Caller must free outgoing->payload if non-NULL.
 * @param[in]  timeout_ms  Maximum time to wait for a response (in ms)
 *
 * @return ESP_OK on success, ESP_ERR_TIMEOUT if no response within timeout
 */
esp_err_t rmaker_signaling_mux_inject_local_message(
    const webrtc_message_t *incoming,
    webrtc_message_t *outgoing,
    uint32_t timeout_ms);

/**
 * @brief Drain a message from the local response queue (non-injecting)
 *
 * Receives the next outbound message from the local response queue without
 * injecting anything. Used to collect ICE candidates after the answer.
 *
 * @param[out] outgoing    Buffer to receive the message. Caller must free payload.
 * @param[in]  timeout_ms  Maximum time to wait
 *
 * @return ESP_OK on success, ESP_ERR_TIMEOUT if no message within timeout
 */
esp_err_t rmaker_signaling_mux_drain_local_response(
    webrtc_message_t *outgoing,
    uint32_t timeout_ms);

/**
 * @brief Flush all pending messages from the local response queue.
 *
 * Call when a new session starts (new offer) to discard stale
 * answer/ICE messages from a previous session.
 */
void rmaker_signaling_mux_flush_local_responses(void);

/**
 * @brief Inject an offer into the WebRTC engine synchronously.
 * Must be called from a task with adequate stack (e.g., esp_work_queue).
 * The answer/ICE will arrive in the local response queue.
 */
void rmaker_signaling_mux_inject_offer_sync(const webrtc_message_t *offer);

/**
 * @brief Warm the KVS ICE-server cache (one-shot per boot).
 *
 * Fetches STUN/TURN configuration in the background so the first viewer's
 * offer does not pay the cold GetIceServerConfig round-trip (~4.6 s) inline on
 * the answer path. Safe to call whenever KVS signaling is connected — repeated
 * calls after the first are no-ops. Non-blocking (runs on the work queue).
 */
void rmaker_signaling_mux_prewarm_ice(void);

#ifdef __cplusplus
}
#endif
