/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * LAN file server for recordings. A second esp_http_server instance (the
 * local-control one is protocomm's and cannot take raw handlers) serving the
 * recording directories read-only, gated by the local-control PoP.
 */

#include <string.h>
#include <stdio.h>
#include <ctype.h>
#include "esp_log.h"
#include "esp_http_server.h"
#include "esp_heap_caps.h"
#include "util/esp_rmaker_nvs.h"
#include "rec_storage.h"
#include "photo_store.h"
#include "rec_http.h"

static const char *TAG = "rec_http";

#define REC_HTTP_CHUNK      (16 * 1024)
#define REC_HTTP_TOKEN_MAX  32
/* Where esp_rmaker_local_ctrl keeps its PoP (RMAKER_NVS_PART_NAME / LOCAL_CTRL_NVS_*). */
#define REC_HTTP_POP_PARTITION "nvs"
#define REC_HTTP_POP_NAMESPACE "local_ctrl"
#define REC_HTTP_POP_KEY       "pop"

static httpd_handle_t s_server;
static char s_token[REC_HTTP_TOKEN_MAX + 1];

/* Recording ids are digits and file names are plain; anything else is refused
 * so the URI can never escape REC_ROOT. */
static bool safe_component(const char *s, size_t len, bool allow_dot)
{
    if (len == 0 || len > 40 || s[0] == '.') {
        return false;
    }
    for (size_t i = 0; i < len; i++) {
        if (!(isalnum((unsigned char)s[i]) || s[i] == '_' || (allow_dot && s[i] == '.'))) {
            return false;
        }
    }
    return true;
}

static const char *content_type_for(const char *file)
{
    const char *dot = strrchr(file, '.');
    if (!dot) {
        return "application/octet-stream";
    }
    if (strcmp(dot, ".json") == 0) return "application/json";
    if (strcmp(dot, ".jpg") == 0) return "image/jpeg";
    return "application/octet-stream";
}

/* The local-control service generates and persists its PoP when it starts,
 * which is after this server; so the token is read from NVS on first use,
 * with the same helper the service uses (strings are stored as blobs). */
static bool load_token(void)
{
    if (s_token[0]) {
        return true;
    }
    char *pop = esp_rmaker_nvs_get_string(REC_HTTP_POP_PARTITION, REC_HTTP_POP_NAMESPACE, REC_HTTP_POP_KEY);
    if (!pop || !pop[0]) {
        free(pop);
        return false;
    }
    strlcpy(s_token, pop, sizeof(s_token));
    free(pop);
    ESP_LOGI(TAG, "PoP loaded; recordings file server armed");
    return true;
}

static bool token_ok(httpd_req_t *req)
{
    if (!load_token()) {
        return false;                   /* no PoP yet: refuse rather than open up */
    }
    char query[96] = "";
    char tok[REC_HTTP_TOKEN_MAX + 1] = "";
    bool ok = httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK &&
              httpd_query_key_value(query, "t", tok, sizeof(tok)) == ESP_OK &&
              strcmp(tok, s_token) == 0;
    if (!ok) {
        /* Path only: the query carries the token. */
        const char *q = strchr(req->uri, '?');
        ESP_LOGW(TAG, "GET %.*s: %s token", (int)(q ? q - req->uri : strlen(req->uri)), req->uri,
                 tok[0] ? "wrong" : "no");
    }
    return ok;
}

static esp_err_t send_file(httpd_req_t *req, const char *path, const char *shown);

/* GET /rec/<id>/<file>?t=<token> */
static esp_err_t rec_get_handler(httpd_req_t *req)
{
    if (!token_ok(req)) {
        httpd_resp_send_err(req, HTTPD_401_UNAUTHORIZED, "token");
        return ESP_OK;
    }
    /* Split "/rec/<id>/<file>" (query already stripped by the parser). */
    const char *p = req->uri + strlen("/rec/");
    const char *slash = strchr(p, '/');
    const char *q = strchr(p, '?');
    if (!slash || (q && q < slash)) {
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "path");
        return ESP_OK;
    }
    size_t id_len = (size_t)(slash - p);
    const char *file = slash + 1;
    size_t file_len = q ? (size_t)(q - file) : strlen(file);
    if (!safe_component(p, id_len, false) || !safe_component(file, file_len, true)) {
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "name");
        return ESP_OK;
    }
    char path[160];
    snprintf(path, sizeof(path), "%s/%.*s/%.*s", REC_ROOT, (int)id_len, p, (int)file_len, file);
    return send_file(req, path, path + strlen(REC_ROOT) + 1);
}

/* GET /photo/<id>.jpg?t=<token> or /photo/<id>_t.jpg (thumbnail) */
static esp_err_t photo_get_handler(httpd_req_t *req)
{
    if (!token_ok(req)) {
        httpd_resp_send_err(req, HTTPD_401_UNAUTHORIZED, "token");
        return ESP_OK;
    }
    const char *file = req->uri + strlen("/photo/");
    const char *q = strchr(file, '?');
    size_t file_len = q ? (size_t)(q - file) : strlen(file);
    if (!safe_component(file, file_len, true) || file_len < 5 ||
        strncmp(file + file_len - 4, ".jpg", 4) != 0) {
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "name");
        return ESP_OK;
    }
    char path[160];
    snprintf(path, sizeof(path), "%s/%.*s", PHOTO_ROOT, (int)file_len, file);
    return send_file(req, path, path + strlen(PHOTO_ROOT) + 1);
}

static esp_err_t send_file(httpd_req_t *req, const char *path, const char *shown)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "no such file");
        return ESP_OK;
    }
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    ESP_LOGI(TAG, "GET %s (%ld bytes)", shown, size);

    uint8_t *buf = heap_caps_malloc(REC_HTTP_CHUNK, MALLOC_CAP_SPIRAM);
    if (!buf) {
        fclose(f);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "oom");
        return ESP_OK;
    }
    char len_str[24];
    snprintf(len_str, sizeof(len_str), "%ld", size);
    httpd_resp_set_type(req, content_type_for(path));
    httpd_resp_set_hdr(req, "X-File-Length", len_str);   /* progress; body is chunked */
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");

    esp_err_t ret = ESP_OK;
    size_t n;
    while ((n = fread(buf, 1, REC_HTTP_CHUNK, f)) > 0) {
        if (httpd_resp_send_chunk(req, (const char *)buf, n) != ESP_OK) {
            ret = ESP_FAIL;               /* client went away */
            break;
        }
    }
    fclose(f);
    free(buf);
    if (ret == ESP_OK) {
        httpd_resp_send_chunk(req, NULL, 0);
    } else {
        httpd_resp_sendstr_chunk(req, NULL);
    }
    return ret;
}

esp_err_t rec_http_start(const char *token)
{
    if (s_server) {
        return ESP_OK;
    }
    if (token) {
        strlcpy(s_token, token, sizeof(s_token));
    } else {
        load_token();                   /* may not exist yet; retried per request */
    }
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.server_port = REC_HTTP_PORT;
    cfg.ctrl_port = 32770;              /* distinct from protocomm's instance */
    cfg.max_open_sockets = 2;           /* lwIP has 16 sockets for everything */
    cfg.max_uri_handlers = 3;
    cfg.stack_size = 6144;
    cfg.lru_purge_enable = true;
    cfg.uri_match_fn = httpd_uri_match_wildcard;
    esp_err_t err = httpd_start(&s_server, &cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "start failed: %s", esp_err_to_name(err));
        return err;
    }
    const httpd_uri_t get_uri = { .uri = "/rec/*", .method = HTTP_GET, .handler = rec_get_handler };
    const httpd_uri_t photo_uri = { .uri = "/photo/*", .method = HTTP_GET, .handler = photo_get_handler };
    httpd_register_uri_handler(s_server, &get_uri);
    httpd_register_uri_handler(s_server, &photo_uri);
    ESP_LOGI(TAG, "recordings file server on port %d (%s)", REC_HTTP_PORT,
             s_token[0] ? "PoP loaded" : "PoP pending");
    return ESP_OK;
}
