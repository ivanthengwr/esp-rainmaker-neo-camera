/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file agent_cloud.h
 * @brief Agent credentials set from the phone app instead of the console.
 *
 * The node offers the `esp.service.agent-auth` service that Espressif's agent
 * devices use: the phone app writes the refresh token of the user's ESP
 * Private Agents sign-in to its `esp.param.refresh-token` parameter. The
 * camera device also gets an "Agent ID" parameter, which the app's camera
 * settings write when the user picks one of their agents. Both end in the
 * store that the `agent-token` console command writes to.
 */

#pragma once

#include <stdbool.h>
#include "esp_err.h"
#include <esp_rmaker_core.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Add the agent-auth service to the node and "Agent ID" to the camera.
 *
 * Call while the node is being built, after the camera device was added.
 */
esp_err_t agent_cloud_register(const esp_rmaker_node_t *node, const esp_rmaker_device_t *camera_device);

/**
 * @brief Handle a write to a camera device parameter that belongs here.
 *
 * @return true when @p param was the "Agent ID" parameter (handled, whatever
 *         the outcome); false when the caller should go on with its own.
 */
bool agent_cloud_handle_device_write(const esp_rmaker_param_t *param, esp_rmaker_param_val_t val,
                                     esp_rmaker_write_ctx_t *ctx);

/**
 * @brief Report the agent id in use, after it was changed on the console.
 *
 * Call from a task with an internal-RAM stack.
 */
void agent_cloud_report_agent_id(void);

#ifdef __cplusplus
}
#endif
