/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file agent_token.h
 * @brief Credentials for the ESP Private Agents gateway.
 *
 * The device stores one Cognito refresh token in NVS and exchanges it for
 * hour-long access tokens through `POST /user/auth/tokens`, which is
 * unauthenticated and needs no client id. Refresh tokens do not rotate, so the
 * stored value keeps working until the user pool's expiry (30 days by default).
 *
 * Everything here touches flash and TLS, so call it only from a task with an
 * internal-RAM stack.
 */

#pragma once

#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** @brief Open the NVS namespace. Idempotent. */
esp_err_t agent_token_init(void);

/** @brief Store the refresh token and drop any cached access token. */
esp_err_t agent_token_set_refresh(const char *refresh_token);

/**
 * @brief Store the refresh token unless the same one is already stored.
 *
 * The phone app sends the user's token again whenever an agent is picked;
 * writing an unchanged token would cost a flash write and a fresh access
 * token each time.
 *
 * @param[out] changed Set to true when the token was written; may be NULL.
 */
esp_err_t agent_token_set_refresh_if_changed(const char *refresh_token, bool *changed);

/** @brief Erase the stored refresh token. */
esp_err_t agent_token_clear(void);

/**
 * @brief The agent this camera talks to.
 *
 * The id stored on the device with agent_token_set_agent_id(), else
 * CONFIG_RMAKER_AGENT_ID. Read from flash once, by agent_token_init().
 *
 * @return Static string; empty when no agent is set (the analyzer and the
 *         alert descriptions are then off).
 */
const char *agent_token_agent_id(void);

/**
 * @brief Gateway host of the agents deployment (no scheme).
 *
 * The host stored on the device with agent_token_set_host(), else
 * CONFIG_RMAKER_AGENT_HOST. Read from flash once, by agent_token_init().
 */
const char *agent_token_host(void);

/**
 * @brief Store the gateway host on the device (NVS), or clear it.
 *
 * Call from a task whose stack is in internal RAM (it writes flash).
 *
 * @param host Host name only, e.g. "api.example.com"; NULL or "" removes the
 *        stored host and returns to CONFIG_RMAKER_AGENT_HOST.
 * @return ESP_OK, ESP_ERR_INVALID_SIZE, ESP_ERR_INVALID_ARG, or an NVS error.
 */
esp_err_t agent_token_set_host(const char *host);

/**
 * @brief Store the agent id on the device (NVS), or clear it.
 *
 * Call from a task whose stack is in internal RAM (it writes flash).
 *
 * @param agent_id Letters, digits, '-' and '_', 8 to 63 characters; NULL or
 *        "" removes the stored id and returns to CONFIG_RMAKER_AGENT_ID.
 * @return ESP_OK, ESP_ERR_INVALID_SIZE, ESP_ERR_INVALID_ARG, or an NVS error.
 */
esp_err_t agent_token_set_agent_id(const char *agent_id);

/** @brief True when a refresh token is present. */
bool agent_token_available(void);

/**
 * @brief Borrow a valid access token, refreshing it when it is close to expiry.
 *
 * @param[out] out Pointer to an internally owned string. Do not free. Valid
 *                 until the next call.
 */
esp_err_t agent_token_get_access(const char **out);

/** @brief Print credential state to the console. */
void agent_token_print_status(void);

/**
 * @brief Drop the cached access token so the next use fetches a fresh one.
 *
 * Called when the gateway rejects the token (401/403) or a connection that
 * carries it fails to come up; also the `agent-token expire` test hook.
 */
void agent_token_invalidate(void);

/**
 * @brief Test hook: corrupt the cached access token in place.
 *
 * The local expiry still looks valid, so the next request is sent with a bad
 * token and the gateway answers 401. Exercises the invalidate-and-retry path.
 */
void agent_token_corrupt(void);

#ifdef __cplusplus
}
#endif
