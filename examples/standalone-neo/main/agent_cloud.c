/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>

#include "esp_log.h"
#include <esp_rmaker_core.h>
#include <esp_rmaker_event_loop.h>
#include <esp_rmaker_common_events.h>
#include "esp_rmaker_standard_types.h"

#include "agent_client.h"
#include "agent_cloud.h"
#include "agent_token.h"

static const char *TAG = "agent_cloud";

/* What the ESP RainMaker Home app looks for (it matches on the two types). */
#define AGENT_AUTH_SERVICE_NAME  "Agent Auth"
#define AGENT_AUTH_SERVICE_TYPE  "esp.service.agent-auth"
#define REFRESH_TOKEN_PARAM_NAME "Refresh Token"
#define REFRESH_TOKEN_PARAM_TYPE "esp.param.refresh-token"
#define AGENT_ID_PARAM_NAME      "Agent ID"
/* Log tag of the SDK code that prints incoming parameter payloads. */
#define SDK_PARAM_WRITE_LOG_TAG  "rmng_dm_state_chg"

static esp_rmaker_param_t *s_agent_id_param;

void agent_cloud_report_agent_id(void)
{
    if (s_agent_id_param) {
        /* Letters, digits, '-' and '_' only (agent_token_set_agent_id), so it
         * is safe in the reporter, which embeds a string unescaped. */
        esp_rmaker_param_update_and_report(s_agent_id_param, esp_rmaker_str(agent_token_agent_id()));
    }
}

/* The refresh token. Write-only: it is never reported back, and never logged. */
static esp_rmaker_error_t agent_auth_write_cb(const esp_rmaker_device_t *device,
                                              const esp_rmaker_param_t *param,
                                              const esp_rmaker_param_val_t val,
                                              void *priv_data, esp_rmaker_write_ctx_t *ctx)
{
    (void)device; (void)param; (void)priv_data;
    if (ctx && ctx->src == ESP_RMAKER_REQ_SRC_INIT) {
        return ESP_RMAKER_OK;
    }
    if (val.type != RMAKER_VAL_TYPE_STRING || !val.val.s || !val.val.s[0]) {
        return ESP_RMAKER_OK;
    }
    bool changed = false;
    esp_err_t err = agent_token_set_refresh_if_changed(val.val.s, &changed);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Refresh token from the app not stored: %s", esp_err_to_name(err));
    } else if (changed) {
        ESP_LOGI(TAG, "Refresh token from the app stored (%u chars)", (unsigned)strlen(val.val.s));
        agent_client_credentials_changed();
    }
    return ESP_RMAKER_OK;
}

bool agent_cloud_handle_device_write(const esp_rmaker_param_t *param, esp_rmaker_param_val_t val,
                                     esp_rmaker_write_ctx_t *ctx)
{
    if (!s_agent_id_param || param != s_agent_id_param) {
        return false;
    }
    if ((ctx && ctx->src == ESP_RMAKER_REQ_SRC_INIT) || val.type != RMAKER_VAL_TYPE_STRING || !val.val.s) {
        return true;
    }
    if (strcmp(val.val.s, agent_token_agent_id()) != 0) {
        /* "" returns to the build's value (usually none). */
        esp_err_t err = agent_token_set_agent_id(val.val.s);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "Agent id from the app refused: %s", esp_err_to_name(err));
        } else {
            ESP_LOGI(TAG, "Agent id from the app: %s",
                     agent_token_agent_id()[0] ? agent_token_agent_id() : "(none)");
            agent_client_credentials_changed();
        }
    }
    /* Report what is in use: a refused write snaps the app's value back. */
    agent_cloud_report_agent_id();
    return true;
}

/* A factory reset hands the camera to its next owner: the token is the
 * previous user's account, so it must not stay behind. */
static void factory_reset_handler(void *arg, osal_event_base_t event_base, int32_t event_id, void *event_data)
{
    (void)arg; (void)event_base; (void)event_id; (void)event_data;
    agent_token_clear();
    agent_token_set_agent_id(NULL);
    ESP_LOGI(TAG, "Factory reset: agent token and agent id cleared");
}

esp_err_t agent_cloud_register(const esp_rmaker_node_t *node, const esp_rmaker_device_t *camera_device)
{
    if (!node || !camera_device) {
        return ESP_ERR_INVALID_ARG;
    }
    agent_token_init();
    /* The SDK logs the whole payload of every parameter write at info level,
     * which would put the refresh token on the console and into any log a
     * user shares. Parameter writes are logged by their handlers instead. */
    esp_log_level_set(SDK_PARAM_WRITE_LOG_TAG, ESP_LOG_WARN);

    esp_rmaker_device_t *service = esp_rmaker_service_create(AGENT_AUTH_SERVICE_NAME, AGENT_AUTH_SERVICE_TYPE, NULL);
    esp_rmaker_param_t *token = esp_rmaker_param_create(REFRESH_TOKEN_PARAM_NAME, REFRESH_TOKEN_PARAM_TYPE,
                                                        esp_rmaker_str(""), PROP_FLAG_WRITE);
    if (!service || !token ||
        esp_rmaker_device_add_param(service, token) != ESP_RMAKER_OK ||
        esp_rmaker_device_add_cb(service, agent_auth_write_cb, NULL) != ESP_RMAKER_OK ||
        esp_rmaker_node_add_device(node, service) != ESP_RMAKER_OK) {
        ESP_LOGE(TAG, "Agent auth service not added");
        return ESP_FAIL;
    }

    /* Hidden from the generic parameter list, like the camera's other
     * parameters; the app's camera settings find it by name. */
    s_agent_id_param = esp_rmaker_param_create(AGENT_ID_PARAM_NAME, ESP_RMAKER_UI_HIDDEN,
                                               esp_rmaker_str(agent_token_agent_id()),
                                               PROP_FLAG_READ | PROP_FLAG_WRITE);
    if (!s_agent_id_param || esp_rmaker_device_add_param(camera_device, s_agent_id_param) != ESP_RMAKER_OK) {
        ESP_LOGE(TAG, "Agent ID parameter not added");
        s_agent_id_param = NULL;
        return ESP_FAIL;
    }

    if (osal_event_handler_register(RMAKER_COMMON_EVENT, RMAKER_EVENT_FACTORY_RESET,
                                    factory_reset_handler, NULL) != OSAL_ERR_OK) {
        ESP_LOGW(TAG, "No factory reset hook: a reset keeps the agent token");
    }
    return ESP_OK;
}
