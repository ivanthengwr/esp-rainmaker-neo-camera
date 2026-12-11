/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdlib.h>
#include <string.h>
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "json_parser.h"
#include "sdkconfig.h"

#include "agent_token.h"

static const char *TAG = "agent_token";

/* kconfgen omits a string option whose value is empty, so the symbol does not
 * reach the header at all when no built-in credential is configured. */
#ifndef CONFIG_RMAKER_AGENT_REFRESH_TOKEN
#define CONFIG_RMAKER_AGENT_REFRESH_TOKEN ""
#endif

/* Same for the agent id. */
#ifndef CONFIG_RMAKER_AGENT_ID
#define CONFIG_RMAKER_AGENT_ID ""
#endif

#define NVS_NAMESPACE   "agent"
#define NVS_KEY_REFRESH "refresh"
#define NVS_KEY_AGENT_ID "agent_id"
#define NVS_KEY_HOST    "host"
#define AGENT_ID_MAX    63
#define AGENT_HOST_MAX  79
/* Refresh this long before the access token actually expires. */
#define RENEW_MARGIN_S  120
/* A Cognito access token is ~1.2 kB; the JSON around it adds a little. */
#define RESP_BUF_SIZE   4096
/* The Authorization header alone is over 1 kB, so the request buffer must be
 * generous or esp_http_client truncates the request line. */
#define HTTP_TX_BUF     4096

static char *s_access;          /* cached access token, heap */
static int64_t s_expires_us;    /* esp_timer time when it goes stale */
static bool s_nvs_ready;
/* The agent this camera talks to: stored on the device, else the build's. Read
 * once at init, so users on PSRAM stacks never touch flash for it. */
static char s_agent_id[AGENT_ID_MAX + 1];
/* The gateway of the agents deployment, same rule. */
static char s_host[AGENT_HOST_MAX + 1];

esp_err_t agent_token_init(void)
{
    if (s_nvs_ready) {
        return ESP_OK;
    }
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READONLY, &h);
    bool stored_id = false, stored_host = false;
    if (err == ESP_OK) {
        size_t len = sizeof(s_agent_id);
        stored_id = (nvs_get_str(h, NVS_KEY_AGENT_ID, s_agent_id, &len) == ESP_OK && s_agent_id[0]);
        len = sizeof(s_host);
        stored_host = (nvs_get_str(h, NVS_KEY_HOST, s_host, &len) == ESP_OK && s_host[0]);
        nvs_close(h);
    } else if (err != ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGW(TAG, "NVS open failed: %s", esp_err_to_name(err));
    }
    if (!stored_id) {
        strlcpy(s_agent_id, CONFIG_RMAKER_AGENT_ID, sizeof(s_agent_id));
    }
    if (!stored_host) {
        strlcpy(s_host, CONFIG_RMAKER_AGENT_HOST, sizeof(s_host));
    }
    s_nvs_ready = true;
    return ESP_OK;
}

const char *agent_token_host(void)
{
    return s_host[0] ? s_host : CONFIG_RMAKER_AGENT_HOST;
}

/* Stores or erases one string of the agent namespace. */
static esp_err_t store_setting(const char *key, const char *value)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    if (value) {
        err = nvs_set_str(h, key, value);
    } else {
        err = nvs_erase_key(h, key);
        if (err == ESP_ERR_NVS_NOT_FOUND) {
            err = ESP_OK;
        }
    }
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    return err;
}

esp_err_t agent_token_set_host(const char *host)
{
    if (!host || !*host) {
        esp_err_t err = store_setting(NVS_KEY_HOST, NULL);
        strlcpy(s_host, CONFIG_RMAKER_AGENT_HOST, sizeof(s_host));
        return err;
    }
    /* A host name only: no scheme, path or port. */
    size_t len = strlen(host);
    if (len < 4 || len > AGENT_HOST_MAX || !strchr(host, '.')) {
        return ESP_ERR_INVALID_SIZE;
    }
    for (const char *p = host; *p; p++) {
        bool ok = (*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9') ||
                  *p == '-' || *p == '.';
        if (!ok) {
            return ESP_ERR_INVALID_ARG;
        }
    }
    esp_err_t err = store_setting(NVS_KEY_HOST, host);
    if (err == ESP_OK) {
        strlcpy(s_host, host, sizeof(s_host));
        /* An access token from the other gateway is of no use here. */
        free(s_access);
        s_access = NULL;
        s_expires_us = 0;
    }
    return err;
}

const char *agent_token_agent_id(void)
{
    return s_agent_id;
}

esp_err_t agent_token_set_agent_id(const char *agent_id)
{
    nvs_handle_t h;
    esp_err_t err;
    if (!agent_id || !*agent_id) {
        /* Back to the build's value (usually none). */
        err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h);
        if (err == ESP_OK) {
            err = nvs_erase_key(h, NVS_KEY_AGENT_ID);
            if (err == ESP_ERR_NVS_NOT_FOUND) {
                err = ESP_OK;
            }
            if (err == ESP_OK) {
                err = nvs_commit(h);
            }
            nvs_close(h);
        }
        strlcpy(s_agent_id, CONFIG_RMAKER_AGENT_ID, sizeof(s_agent_id));
        return err;
    }
    /* It goes into a URL path as is: letters, digits, '-' and '_' only. */
    size_t len = strlen(agent_id);
    if (len < 8 || len > AGENT_ID_MAX) {
        return ESP_ERR_INVALID_SIZE;
    }
    for (const char *p = agent_id; *p; p++) {
        bool ok = (*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9') ||
                  *p == '-' || *p == '_';
        if (!ok) {
            return ESP_ERR_INVALID_ARG;
        }
    }
    err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_str(h, NVS_KEY_AGENT_ID, agent_id);
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    if (err == ESP_OK) {
        strlcpy(s_agent_id, agent_id, sizeof(s_agent_id));
    }
    return err;
}

/* Stored credential wins; the built-in one is the fallback so a single image
 * can be flashed to several boards. Survives Wi-Fi and factory resets either
 * way: the reset clears a fixed list of namespaces and ours is not on it. */
static char *load_refresh_token(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &h) == ESP_OK) {
        size_t len = 0;
        if (nvs_get_str(h, NVS_KEY_REFRESH, NULL, &len) == ESP_OK && len > 0) {
            char *buf = malloc(len);
            if (buf && nvs_get_str(h, NVS_KEY_REFRESH, buf, &len) == ESP_OK) {
                nvs_close(h);
                return buf;
            }
            free(buf);
        }
        nvs_close(h);
    }
    if (CONFIG_RMAKER_AGENT_REFRESH_TOKEN[0]) {
        return strdup(CONFIG_RMAKER_AGENT_REFRESH_TOKEN);
    }
    return NULL;
}

/* True when the value in use came from the image rather than from flash. */
static bool refresh_token_is_built_in(void)
{
    nvs_handle_t h;
    bool stored = false;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &h) == ESP_OK) {
        size_t len = 0;
        stored = (nvs_get_str(h, NVS_KEY_REFRESH, NULL, &len) == ESP_OK && len > 0);
        nvs_close(h);
    }
    return !stored && CONFIG_RMAKER_AGENT_REFRESH_TOKEN[0] != '\0';
}

esp_err_t agent_token_set_refresh(const char *refresh_token)
{
    if (!refresh_token || !*refresh_token) {
        return ESP_ERR_INVALID_ARG;
    }
    /* A Cognito refresh token is a five-part JWE and runs well over 1 kB. A
     * short one means the console truncated the paste, which otherwise only
     * shows up later as "Invalid refresh token" from the gateway. */
    size_t len = strlen(refresh_token);
    int dots = 0;
    for (const char *p = refresh_token; *p; p++) {
        if (*p == '.') {
            dots++;
        }
    }
    if (dots != 4 || len < 512) {
        ESP_LOGE(TAG, "Refresh token looks truncated: %u chars, %d dots (expected 4). "
                 "Not stored.", (unsigned)len, dots);
        return ESP_ERR_INVALID_SIZE;
    }
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_str(h, NVS_KEY_REFRESH, refresh_token);
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    /* Any cached access token belongs to the old credential. */
    free(s_access);
    s_access = NULL;
    s_expires_us = 0;
    return err;
}

esp_err_t agent_token_set_refresh_if_changed(const char *refresh_token, bool *changed)
{
    if (changed) {
        *changed = false;
    }
    if (!refresh_token || !*refresh_token) {
        return ESP_ERR_INVALID_ARG;
    }
    bool same = false;
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &h) == ESP_OK) {
        size_t len = 0;
        if (nvs_get_str(h, NVS_KEY_REFRESH, NULL, &len) == ESP_OK && len == strlen(refresh_token) + 1) {
            char *stored = malloc(len);
            same = stored && nvs_get_str(h, NVS_KEY_REFRESH, stored, &len) == ESP_OK &&
                   strcmp(stored, refresh_token) == 0;
            free(stored);
        }
        nvs_close(h);
    }
    if (same) {
        return ESP_OK;
    }
    esp_err_t err = agent_token_set_refresh(refresh_token);
    if (err == ESP_OK && changed) {
        *changed = true;
    }
    return err;
}

esp_err_t agent_token_clear(void)
{
    free(s_access);
    s_access = NULL;
    s_expires_us = 0;
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_erase_key(h, NVS_KEY_REFRESH);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        err = ESP_OK;
    }
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    return err;
}

bool agent_token_available(void)
{
    char *rt = load_refresh_token();
    bool have = rt != NULL;
    free(rt);
    return have;
}

/* POST /user/auth/tokens {"refresh_token": "..."} -> {"access_token", "expires_in"} */
static esp_err_t exchange_refresh_token(void)
{
    char *rt = load_refresh_token();
    if (!rt) {
        ESP_LOGE(TAG, "No refresh token stored. Use: agent-token set <token>");
        return ESP_ERR_NOT_FOUND;
    }

    esp_err_t ret = ESP_FAIL;
    char *body = NULL;
    char *resp = NULL;
    esp_http_client_handle_t client = NULL;

    size_t body_len = strlen(rt) + 32;
    body = malloc(body_len);
    resp = malloc(RESP_BUF_SIZE);
    if (!body || !resp) {
        ret = ESP_ERR_NO_MEM;
        goto done;
    }
    int n = snprintf(body, body_len, "{\"refresh_token\":\"%s\"}", rt);

    char url[160];
    snprintf(url, sizeof(url), "https://%s/user/auth/tokens", agent_token_host());

    esp_http_client_config_t cfg = {
        .url = url,
        .method = HTTP_METHOD_POST,
        .timeout_ms = 15000,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .buffer_size = 2048,
        .buffer_size_tx = HTTP_TX_BUF,
    };
    client = esp_http_client_init(&cfg);
    if (!client) {
        ret = ESP_FAIL;
        goto done;
    }
    esp_http_client_set_header(client, "Content-Type", "application/json");

    int64_t t0 = esp_timer_get_time();
    ret = esp_http_client_open(client, n);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "connect failed: %s", esp_err_to_name(ret));
        goto done;
    }
    if (esp_http_client_write(client, body, n) != n) {
        ESP_LOGE(TAG, "request write failed");
        ret = ESP_FAIL;
        goto done;
    }
    esp_http_client_fetch_headers(client);
    int status = esp_http_client_get_status_code(client);
    int len = esp_http_client_read_response(client, resp, RESP_BUF_SIZE - 1);
    if (len < 0) {
        len = 0;
    }
    resp[len] = '\0';

    if (status != 200) {
        ESP_LOGE(TAG, "token exchange HTTP %d: %.120s", status, resp);
        ret = (status == 400) ? ESP_ERR_INVALID_STATE : ESP_FAIL;
        goto done;
    }

    jparse_ctx_t jctx;
    if (json_parse_start(&jctx, resp, len) != OS_SUCCESS) {
        ESP_LOGE(TAG, "token response is not JSON");
        ret = ESP_FAIL;
        goto done;
    }
    int tok_len = 0;
    int expires_in = 3600;
    json_obj_get_int(&jctx, "expires_in", &expires_in);
    if (json_obj_get_strlen(&jctx, "access_token", &tok_len) != OS_SUCCESS || tok_len <= 0) {
        json_parse_end(&jctx);
        ESP_LOGE(TAG, "token response has no access_token");
        ret = ESP_FAIL;
        goto done;
    }
    char *tok = malloc(tok_len + 1);
    if (!tok) {
        json_parse_end(&jctx);
        ret = ESP_ERR_NO_MEM;
        goto done;
    }
    json_obj_get_string(&jctx, "access_token", tok, tok_len + 1);
    json_parse_end(&jctx);

    free(s_access);
    s_access = tok;
    s_expires_us = esp_timer_get_time() + (int64_t)(expires_in - RENEW_MARGIN_S) * 1000000;
    ESP_LOGI(TAG, "Access token obtained in %" PRId32 " ms, valid %d s",
             (int32_t)((esp_timer_get_time() - t0) / 1000), expires_in);
    ret = ESP_OK;

done:
    if (client) {
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
    }
    free(body);
    free(resp);
    free(rt);
    return ret;
}

esp_err_t agent_token_get_access(const char **out)
{
    if (!out) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_access && esp_timer_get_time() < s_expires_us) {
        *out = s_access;
        return ESP_OK;
    }
    esp_err_t err = exchange_refresh_token();
    if (err != ESP_OK) {
        return err;
    }
    *out = s_access;
    return ESP_OK;
}

void agent_token_invalidate(void)
{
    free(s_access);
    s_access = NULL;
    s_expires_us = 0;
}

void agent_token_corrupt(void)
{
    if (s_access && s_access[0]) {
        size_t n = strlen(s_access);
        /* Flip one character of the signature so the gateway rejects it with
         * 401 while the local expiry still looks valid. */
        s_access[n - 1] = (s_access[n - 1] == 'A') ? 'B' : 'A';
    }
}

void agent_token_print_status(void)
{
    char *rt = load_refresh_token();
    printf("agent credentials:\n");
    printf("  refresh token : %s\n", !rt ? "MISSING (agent-token set <token>)" :
           refresh_token_is_built_in() ? "built into the image" : "stored in flash");
    if (s_access) {
        int64_t left = (s_expires_us - esp_timer_get_time()) / 1000000;
        printf("  access token  : cached, renews in %lld s\n", (long long)(left > 0 ? left : 0));
    } else {
        printf("  access token  : none yet\n");
    }
    printf("  host          : %s\n", agent_token_host());
    printf("  agent id      : %s\n", s_agent_id[0] ? s_agent_id : "NOT SET (agent-token id <agent id>)");
    free(rt);
}
