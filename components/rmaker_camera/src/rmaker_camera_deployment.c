/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Where this camera's cloud lives: the AWS IoT credentials provider, the IoT
 * role aliases for video and files, the region and the files bucket.
 *
 * Nothing here is known at build time. Each value is taken from the first
 * source that has it:
 *
 *   1. a Kconfig override (CONFIG_RMAKER_CAMERA_*), for a deployment that is
 *      set up by hand;
 *   2. the deployment's server config, which the RainMaker Neo SDK requests
 *      after it connects (esp_rmaker_server_config_get(); selected by the
 *      claim options for video streaming and file storage);
 *   3. what an older or self-hosted deployment offers instead: the
 *      `mqtt_cred_host` key of the factory partition for the endpoint, the
 *      standard role alias names, and the region read out of a host name.
 *
 * The files bucket has no third source: without one, cloud copies are off.
 *
 * What the deployment answered is kept in NVS, tied to the node id. A later
 * boot with no connection to the cloud uses that copy after one wait, so the
 * camera still comes up for viewers on the LAN and for its own recording.
 *
 * rmaker_camera_resolve_deployment() does the lookups once, on the caller's
 * task. The getters only return what it cached, so they are safe from tasks
 * whose stacks are in PSRAM (no NVS access, no SDK call).
 */

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "esp_log.h"
#include "esp_err.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "sdkconfig.h"

#include <esp_rmaker_core.h>
#include <esp_rmaker_credentials.h>
#if CONFIG_ESP_RMAKER_NEO_SERVER_CONFIG
#include <esp_rmaker_server_config.h>
#endif

#include "rmaker_camera.h"

static const char *TAG = "rmaker_camera_cloud";

/* Factory NVS key some deployments write next to the node certificate. */
#define FACTORY_KEY_CRED_HOST       "mqtt_cred_host"
/* Role alias names of a stock RainMaker Neo deployment. */
#define DEFAULT_KVS_ROLE_ALIAS      "rmng-node-video-role-v1"
#define DEFAULT_FILE_ROLE_ALIAS     "rmng-node-file-role-v1"

/* Copy of the last resolved values, for a boot with no cloud connection. */
#define CACHE_NAMESPACE             "cam_cloud"
#define CACHE_KEY_NODE              "node"
#define CACHE_KEY_ENDPOINT          "endpoint"
#define CACHE_KEY_REGION            "region"
#define CACHE_KEY_KVS_ALIAS         "kvs_alias"
#define CACHE_KEY_FILE_ALIAS        "file_alias"
#define CACHE_KEY_BUCKET            "bucket"

/* Server config keys that are not compiled in resolve to this. */
#define KEY_NONE                    (-1)

#if CONFIG_ESP_RMAKER_NEO_SERVER_CONFIG_KEY_CRED_ENDPOINT
#define KEY_CRED_ENDPOINT           ((int)ESP_RMAKER_SERVER_CONFIG_CREDENTIAL_PROVIDER_ENDPOINT)
#else
#define KEY_CRED_ENDPOINT           KEY_NONE
#endif
#if CONFIG_ESP_RMAKER_NEO_SERVER_CONFIG_KEY_STACK_REGION
#define KEY_REGION                  ((int)ESP_RMAKER_SERVER_CONFIG_STACK_REGION)
#else
#define KEY_REGION                  KEY_NONE
#endif
#if CONFIG_ESP_RMAKER_NEO_SERVER_CONFIG_KEY_VIDEO_ROLE_ALIAS
#define KEY_KVS_ROLE_ALIAS          ((int)ESP_RMAKER_SERVER_CONFIG_NODE_VIDEO_ROLE_ALIASES)
#else
#define KEY_KVS_ROLE_ALIAS          KEY_NONE
#endif
#if CONFIG_ESP_RMAKER_NEO_SERVER_CONFIG_KEY_FILE_ROLE_ALIAS
#define KEY_FILE_ROLE_ALIAS         ((int)ESP_RMAKER_SERVER_CONFIG_NODE_FILE_ROLE_ALIASES)
#else
#define KEY_FILE_ROLE_ALIAS         KEY_NONE
#endif
#if CONFIG_ESP_RMAKER_NEO_SERVER_CONFIG_KEY_FILES_BUCKET_NAME
#define KEY_FILES_BUCKET            ((int)ESP_RMAKER_SERVER_CONFIG_FILES_BUCKET_NAME)
#else
#define KEY_FILES_BUCKET            KEY_NONE
#endif

/* Set once by rmaker_camera_resolve_deployment() and never freed. */
static char *s_cred_endpoint;
static char *s_region;
static char *s_kvs_role_alias;
static char *s_file_role_alias;
static char *s_files_bucket;
static bool s_resolved;

/* A value from the deployment's server config. Role aliases may list several
 * versions, comma-separated; the last is the newest.
 * @return ESP_OK, ESP_ERR_TIMEOUT (not received yet) or ESP_ERR_NOT_FOUND. */
static esp_err_t server_config_value(int key, bool last_of_list, uint32_t wait_ms, char **p_value)
{
#if CONFIG_ESP_RMAKER_NEO_SERVER_CONFIG
    if (key == KEY_NONE) {
        return ESP_ERR_NOT_FOUND;
    }
    char *value = NULL;
    esp_rmaker_error_t err = esp_rmaker_server_config_get((esp_rmaker_server_config_key_t)key, &value, wait_ms);
    if (err == ESP_RMAKER_TIMEOUT) {
        return ESP_ERR_TIMEOUT;
    }
    if (err != ESP_RMAKER_OK || !value || !value[0]) {
        free(value);
        return ESP_ERR_NOT_FOUND;
    }
    if (last_of_list) {
        char *last = strrchr(value, ',');
        if (last && last[1]) {
            memmove(value, last + 1, strlen(last + 1) + 1);
        }
    }
    *p_value = value;
    return ESP_OK;
#else
    (void)key;
    (void)last_of_list;
    (void)wait_ms;
    (void)p_value;
    return ESP_ERR_NOT_FOUND;
#endif
}

/* Reads a string from the RainMaker factory NVS partition. Values written as
 * a binary blob are accepted as well as NVS strings. */
static char *factory_get_string(const char *key)
{
    esp_err_t err = nvs_flash_init_partition(CONFIG_ESP_RMAKER_NEO_FACTORY_PARTITION_NAME);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        return NULL;
    }
    nvs_handle_t h;
    err = nvs_open_from_partition(CONFIG_ESP_RMAKER_NEO_FACTORY_PARTITION_NAME,
                                  CONFIG_ESP_RMAKER_NEO_FACTORY_NAMESPACE, NVS_READONLY, &h);
    if (err != ESP_OK) {
        return NULL;
    }
    size_t len = 0;
    char *val = NULL;
    if (nvs_get_str(h, key, NULL, &len) == ESP_OK && len > 0) {
        val = calloc(1, len);
        if (val && nvs_get_str(h, key, val, &len) != ESP_OK) {
            free(val);
            val = NULL;
        }
    } else if (nvs_get_blob(h, key, NULL, &len) == ESP_OK && len > 0) {
        val = calloc(1, len + 1);
        if (val && nvs_get_blob(h, key, val, &len) != ESP_OK) {
            free(val);
            val = NULL;
        }
    }
    if (val) {
        /* Trim trailing NULs / whitespace a blob may carry. */
        size_t n = strlen(val);
        while (n > 0 && (val[n - 1] == '\r' || val[n - 1] == '\n' || val[n - 1] == ' ')) {
            val[--n] = '\0';
        }
        if (n == 0) {
            free(val);
            val = NULL;
        }
    }
    nvs_close(h);
    return val;
}

/* Extracts the region label that follows ".iot." in an AWS IoT hostname. */
static char *region_from_iot_host(const char *host)
{
    if (!host) {
        return NULL;
    }
    const char *p = strstr(host, ".iot.");
    if (!p) {
        return NULL;
    }
    p += strlen(".iot.");
    const char *end = strchr(p, '.');
    if (!end || end == p) {
        return NULL;
    }
    return strndup(p, (size_t)(end - p));
}

static char *cache_get(nvs_handle_t h, const char *key)
{
    size_t len = 0;
    if (nvs_get_str(h, key, NULL, &len) != ESP_OK || len <= 1) {
        return NULL;
    }
    char *val = malloc(len);
    if (val && nvs_get_str(h, key, val, &len) != ESP_OK) {
        free(val);
        val = NULL;
    }
    return val;
}

/* Loads the copy kept for this node. The endpoint and the region must both be
 * there; the bucket may be absent. */
static bool cache_load(char **endpoint, char **region, char **kvs_alias, char **file_alias, char **bucket)
{
    char *node_id = esp_rmaker_get_node_id();
    nvs_handle_t h;
    if (!node_id || nvs_open(CACHE_NAMESPACE, NVS_READONLY, &h) != ESP_OK) {
        free(node_id);
        return false;
    }
    char *owner = cache_get(h, CACHE_KEY_NODE);
    bool ok = owner && strcmp(owner, node_id) == 0;
    free(owner);
    free(node_id);
    if (ok) {
        *endpoint = cache_get(h, CACHE_KEY_ENDPOINT);
        *region = cache_get(h, CACHE_KEY_REGION);
        *kvs_alias = cache_get(h, CACHE_KEY_KVS_ALIAS);
        *file_alias = cache_get(h, CACHE_KEY_FILE_ALIAS);
        *bucket = cache_get(h, CACHE_KEY_BUCKET);
        ok = *endpoint && *region && *kvs_alias && *file_alias;
        if (!ok) {
            free(*endpoint);
            free(*region);
            free(*kvs_alias);
            free(*file_alias);
            free(*bucket);
            *endpoint = *region = *kvs_alias = *file_alias = *bucket = NULL;
        }
    }
    nvs_close(h);
    return ok;
}

static void cache_put(nvs_handle_t h, const char *key, const char *value, bool *changed)
{
    char *old = cache_get(h, key);
    const char *want = value ? value : "";
    if (!old || strcmp(old, want) != 0) {
        if (nvs_set_str(h, key, want) == ESP_OK) {
            *changed = true;
        }
    }
    free(old);
}

/* Keeps the resolved values for a later boot. Writes only what changed. */
static void cache_store(void)
{
    char *node_id = esp_rmaker_get_node_id();
    nvs_handle_t h;
    if (!node_id || nvs_open(CACHE_NAMESPACE, NVS_READWRITE, &h) != ESP_OK) {
        free(node_id);
        return;
    }
    bool changed = false;
    cache_put(h, CACHE_KEY_NODE, node_id, &changed);
    cache_put(h, CACHE_KEY_ENDPOINT, s_cred_endpoint, &changed);
    cache_put(h, CACHE_KEY_REGION, s_region, &changed);
    cache_put(h, CACHE_KEY_KVS_ALIAS, s_kvs_role_alias, &changed);
    cache_put(h, CACHE_KEY_FILE_ALIAS, s_file_role_alias, &changed);
    cache_put(h, CACHE_KEY_BUCKET, s_files_bucket, &changed);
    if (changed) {
        nvs_commit(h);
    }
    nvs_close(h);
    free(node_id);
}

/* One value: the Kconfig override if set, else the server config. Only the
 * first lookup that reaches the server waits; the values arrive together. */
static esp_err_t lookup(const char *override, int key, bool last_of_list, uint32_t *p_wait_ms, char **p_value)
{
    if (override && override[0]) {
        *p_value = strdup(override);
        return *p_value ? ESP_OK : ESP_ERR_NO_MEM;
    }
    esp_err_t err = server_config_value(key, last_of_list, *p_wait_ms, p_value);
    if (key != KEY_NONE) {
        *p_wait_ms = 0;
    }
    return err;
}

esp_err_t rmaker_camera_resolve_deployment(uint32_t wait_ms, bool accept_fallbacks)
{
    if (s_resolved) {
        return ESP_OK;
    }
    char *endpoint = NULL, *region = NULL, *kvs_alias = NULL, *file_alias = NULL, *bucket = NULL;

    esp_err_t err = lookup(CONFIG_RMAKER_CAMERA_IOT_CRED_ENDPOINT, KEY_CRED_ENDPOINT, false, &wait_ms, &endpoint);
    bool timed_out = (err == ESP_ERR_TIMEOUT);
    err = lookup(CONFIG_RMAKER_CAMERA_AWS_REGION, KEY_REGION, false, &wait_ms, &region);
    timed_out |= (err == ESP_ERR_TIMEOUT);
    if (timed_out) {
        /* No answer from the deployment within the wait. What it answered on
         * an earlier boot is as good; otherwise do not settle for less unless
         * the caller says so (the bucket and the role aliases come in the
         * same answer). */
        free(endpoint);
        free(region);
        endpoint = region = NULL;
        if (cache_load(&endpoint, &region, &kvs_alias, &file_alias, &bucket)) {
            s_cred_endpoint = endpoint;
            s_region = region;
            s_kvs_role_alias = kvs_alias;
            s_file_role_alias = file_alias;
            s_files_bucket = bucket;
            s_resolved = true;
            ESP_LOGW(TAG, "No answer from the deployment yet: using the settings kept from an earlier boot");
            ESP_LOGI(TAG, "Credentials endpoint: %s, region: %s, files bucket: %s", s_cred_endpoint, s_region,
                     s_files_bucket ? s_files_bucket : "(none: cloud copies off)");
            return ESP_OK;
        }
        if (!accept_fallbacks) {
            return ESP_ERR_TIMEOUT;
        }
        wait_ms = 0;
        lookup(CONFIG_RMAKER_CAMERA_IOT_CRED_ENDPOINT, KEY_NONE, false, &wait_ms, &endpoint);
        lookup(CONFIG_RMAKER_CAMERA_AWS_REGION, KEY_NONE, false, &wait_ms, &region);
    }
    if (!endpoint) {
        endpoint = factory_get_string(FACTORY_KEY_CRED_HOST);
    }
    if (!region) {
        region = region_from_iot_host(endpoint);
    }
    if (!region) {
        char *mqtt_host = NULL;
        if (esp_rmaker_credentials_get_mqtt_host(&mqtt_host) == ESP_RMAKER_OK && mqtt_host) {
            region = region_from_iot_host(mqtt_host);
            free(mqtt_host);
        }
    }

    if (!endpoint || !region) {
        /* The two values nothing works without. */
        ESP_LOGW(TAG, "Deployment settings incomplete (credentials endpoint %s, region %s)%s",
                 endpoint ? "ok" : "missing", region ? "ok" : "missing",
                 timed_out ? "; no server config received so far" : "");
        free(endpoint);
        free(region);
        return timed_out ? ESP_ERR_TIMEOUT : ESP_ERR_NOT_FOUND;
    }

    if (lookup(CONFIG_RMAKER_CAMERA_KVS_ROLE_ALIAS, KEY_KVS_ROLE_ALIAS, true, &wait_ms, &kvs_alias) != ESP_OK) {
        kvs_alias = strdup(DEFAULT_KVS_ROLE_ALIAS);
    }
    if (lookup(CONFIG_RMAKER_CAMERA_FILE_ROLE_ALIAS, KEY_FILE_ROLE_ALIAS, true, &wait_ms, &file_alias) != ESP_OK) {
        file_alias = strdup(DEFAULT_FILE_ROLE_ALIAS);
    }
    if (lookup(CONFIG_RMAKER_CAMERA_FILES_BUCKET, KEY_FILES_BUCKET, false, &wait_ms, &bucket) != ESP_OK) {
        bucket = NULL;
    }
    if (!kvs_alias || !file_alias) {
        free(endpoint);
        free(region);
        free(kvs_alias);
        free(file_alias);
        free(bucket);
        return ESP_ERR_NO_MEM;
    }

    s_cred_endpoint = endpoint;
    s_region = region;
    s_kvs_role_alias = kvs_alias;
    s_file_role_alias = file_alias;
    s_files_bucket = bucket;
    s_resolved = true;
    if (!timed_out) {
        cache_store();
    }
    ESP_LOGI(TAG, "Credentials endpoint: %s, region: %s", s_cred_endpoint, s_region);
    ESP_LOGI(TAG, "Role aliases: video %s, files %s; files bucket: %s", s_kvs_role_alias, s_file_role_alias,
             s_files_bucket ? s_files_bucket : "(none: cloud copies off)");
    return ESP_OK;
}

const char *rmaker_camera_get_iot_cred_endpoint(void)
{
    return s_cred_endpoint;
}

const char *rmaker_camera_get_aws_region(void)
{
    return s_region;
}

const char *rmaker_camera_get_kvs_role_alias(void)
{
    return s_kvs_role_alias;
}

const char *rmaker_camera_get_file_role_alias(void)
{
    return s_file_role_alias;
}

const char *rmaker_camera_get_files_bucket(void)
{
    return s_files_bucket ? s_files_bucket : "";
}
