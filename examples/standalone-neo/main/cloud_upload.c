/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <ctype.h>
#include <time.h>
#include <sys/stat.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "mbedtls/md.h"
#include "json_parser.h"
#include "esp_rmaker_node.h"
#include "rmaker_camera.h"
#include "rec_storage.h"
#include "photo_store.h"
#include "cloud_upload.h"

static const char *TAG = "cloud_upload";

#define CLOUD_CHUNK             (32 * 1024)
#define CLOUD_HTTP_TIMEOUT_MS   20000
#define CLOUD_PROGRESS_MS       1000
#define CLOUD_MAX_FILES         40          /* manifest.json + poster + 4 files x 9 segments */
/* TLS handshake + SD reads + data-channel sends from the progress callback
 * (SCTP -> DTLS, 8 KB on its own): a 16 KB internal-RAM stack, created per
 * job and freed after it so idle time costs no internal RAM (scarce while
 * streaming). Below the media tasks (encoder 4, players 3). */
#define CLOUD_TASK_STACK        (16 * 1024)
#define CLOUD_TASK_PRIO         2
#define CLOUD_SANE_EPOCH        1600000000

typedef struct {
    char path[128];
    char key[160];
    const char *content_type;
    uint32_t bytes;
} cloud_file_t;

static struct {
    SemaphoreHandle_t lock;
    bool inited;
    cloud_status_t status;
    cloud_event_cb_t cb;
    void *cb_ctx;
    rmaker_aws_creds_t creds;
    int64_t creds_expire_us;    /* 0 = none */
    SemaphoreHandle_t creds_lock;   /* creds: upload task and presign (command worker) */
    char *node_id;
    char prefix[64];            /* key prefix; see cloud_upload_set_prefix */
    bool prefix_set;
    esp_http_client_handle_t client;
    uint8_t *buf;
    int64_t last_progress_us;
} s_cu;

/* ---- SigV4 --------------------------------------------------------------- */

static void hex(const uint8_t *in, size_t n, char *out)
{
    static const char d[] = "0123456789abcdef";
    for (size_t i = 0; i < n; i++) {
        out[2 * i] = d[in[i] >> 4];
        out[2 * i + 1] = d[in[i] & 15];
    }
    out[2 * n] = '\0';
}

static void sha256_hex(const char *s, char out[65])
{
    uint8_t dig[32];
    /* mbedtls/sha256.h is not public in mbedTLS 4 (ESP-IDF 6); md.h is, as for hmac() below. */
    mbedtls_md(mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), (const unsigned char *)s, strlen(s), dig);
    hex(dig, 32, out);
}

static void hmac(const uint8_t *key, size_t klen, const char *msg, uint8_t out[32])
{
    mbedtls_md_hmac(mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), key, klen,
                    (const unsigned char *)msg, strlen(msg), out);
}

/* kSigning = HMAC(HMAC(HMAC(HMAC("AWS4"+secret, date), region), "s3"), "aws4_request").
 * Caller holds creds_lock. */
static esp_err_t signing_key(const char *date, const char *region, uint8_t k[32])
{
    size_t kslen = 4 + strlen(s_cu.creds.secret_key);
    char *ksecret = malloc(kslen + 1);
    if (!ksecret) {
        return ESP_ERR_NO_MEM;
    }
    snprintf(ksecret, kslen + 1, "AWS4%s", s_cu.creds.secret_key);
    hmac((const uint8_t *)ksecret, kslen, date, k);
    memset(ksecret, 0, kslen);
    free(ksecret);
    hmac(k, 32, region, k);
    hmac(k, 32, "s3", k);
    hmac(k, 32, "aws4_request", k);
    return ESP_OK;
}

/* RFC 3986 encoding for SigV4 query values (unreserved chars kept). */
static size_t uri_encode(const char *in, char *out, size_t n)
{
    static const char d[] = "0123456789ABCDEF";
    size_t o = 0;
    for (; *in && o + 4 < n; in++) {
        unsigned char c = (unsigned char)*in;
        if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            out[o++] = (char)c;
        } else {
            out[o++] = '%';
            out[o++] = d[c >> 4];
            out[o++] = d[c & 15];
        }
    }
    out[o] = '\0';
    return o;
}

/* Keys are built from ids the firmware generates and fixed file names; anything
 * else would need URI encoding, so it is refused instead. */
static bool key_ok(const char *key)
{
    for (; *key; key++) {
        if (!(isalnum((unsigned char)*key) || *key == '/' || *key == '.' || *key == '_' || *key == '-')) {
            return false;
        }
    }
    return true;
}

/*
 * Signs one PUT of `key` with the cached file-role credentials and sends the
 * file at `path`. SigV4 header signing over host, x-amz-content-sha256
 * (UNSIGNED-PAYLOAD: the body is not hashed, TLS protects it), x-amz-date and
 * the session token; content-type is sent unsigned. Returns the HTTP status
 * in *status (0 on a transport failure).
 */
static esp_err_t s3_put(const cloud_file_t *f, int *status)
{
    *status = 0;
    const char *region = rmaker_camera_get_aws_region();
    if (!region || !key_ok(f->key)) {
        return ESP_ERR_INVALID_ARG;
    }
    char host[160], url[352];
    snprintf(host, sizeof(host), "%s.s3.%s.amazonaws.com", rmaker_camera_get_files_bucket(), region);
    snprintf(url, sizeof(url), "https://%s/%s", host, f->key);

    time_t now = time(NULL);
    if (now < CLOUD_SANE_EPOCH) {
        ESP_LOGE(TAG, "clock not synced; cannot sign");
        return ESP_ERR_INVALID_STATE;
    }
    struct tm tm;
    gmtime_r(&now, &tm);
    char amz_date[17], date[9];
    strftime(amz_date, sizeof(amz_date), "%Y%m%dT%H%M%SZ", &tm);
    memcpy(date, amz_date, 8);
    date[8] = '\0';

    static const char *signed_hdrs = "host;x-amz-content-sha256;x-amz-date;x-amz-security-token";
    xSemaphoreTake(s_cu.creds_lock, portMAX_DELAY);
    /* Canonical request: the session token is long, so this lives on the heap. */
    size_t creq_len = 512 + strlen(f->key) + strlen(s_cu.creds.session_token);
    char *creq = malloc(creq_len);
    if (!creq) {
        xSemaphoreGive(s_cu.creds_lock);
        return ESP_ERR_NO_MEM;
    }
    snprintf(creq, creq_len,
             "PUT\n/%s\n\nhost:%s\nx-amz-content-sha256:UNSIGNED-PAYLOAD\nx-amz-date:%s\n"
             "x-amz-security-token:%s\n\n%s\nUNSIGNED-PAYLOAD",
             f->key, host, amz_date, s_cu.creds.session_token, signed_hdrs);
    char creq_hash[65];
    sha256_hex(creq, creq_hash);
    free(creq);

    char scope[64];
    snprintf(scope, sizeof(scope), "%s/%s/s3/aws4_request", date, region);
    char sts[256];
    snprintf(sts, sizeof(sts), "AWS4-HMAC-SHA256\n%s\n%s\n%s", amz_date, scope, creq_hash);

    uint8_t k[32];
    if (signing_key(date, region, k) != ESP_OK) {
        xSemaphoreGive(s_cu.creds_lock);
        return ESP_ERR_NO_MEM;
    }
    uint8_t sig[32];
    hmac(k, 32, sts, sig);
    char sig_hex[65];
    hex(sig, 32, sig_hex);

    char auth[256];
    snprintf(auth, sizeof(auth),
             "AWS4-HMAC-SHA256 Credential=%s/%s, SignedHeaders=%s, Signature=%s",
             s_cu.creds.access_key, scope, signed_hdrs, sig_hex);

    /* One handle per job keeps the TLS session across the files of a recording. */
    if (!s_cu.client) {
        esp_http_client_config_t cfg = {
            .url = url,
            .method = HTTP_METHOD_PUT,
            .timeout_ms = CLOUD_HTTP_TIMEOUT_MS,
            .crt_bundle_attach = esp_crt_bundle_attach,
            .buffer_size = 2048,
            .buffer_size_tx = 2048,
            .keep_alive_enable = true,
        };
        s_cu.client = esp_http_client_init(&cfg);
        if (!s_cu.client) {
            xSemaphoreGive(s_cu.creds_lock);
            return ESP_ERR_NO_MEM;
        }
    } else {
        esp_http_client_set_url(s_cu.client, url);
        esp_http_client_set_method(s_cu.client, HTTP_METHOD_PUT);
    }
    /* set_header copies the values, so the credentials may change after this. */
    esp_http_client_set_header(s_cu.client, "Host", host);
    esp_http_client_set_header(s_cu.client, "x-amz-date", amz_date);
    esp_http_client_set_header(s_cu.client, "x-amz-content-sha256", "UNSIGNED-PAYLOAD");
    esp_http_client_set_header(s_cu.client, "x-amz-security-token", s_cu.creds.session_token);
    esp_http_client_set_header(s_cu.client, "Authorization", auth);
    esp_http_client_set_header(s_cu.client, "Content-Type", f->content_type);
    xSemaphoreGive(s_cu.creds_lock);

    FILE *fp = fopen(f->path, "rb");
    if (!fp) {
        return ESP_ERR_NOT_FOUND;
    }
    esp_err_t ret = ESP_FAIL;
    esp_err_t err = esp_http_client_open(s_cu.client, (int)f->bytes);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "open %s: %s", f->key, esp_err_to_name(err));
        goto done;
    }
    uint32_t sent = 0;
    while (sent < f->bytes) {
        size_t n = fread(s_cu.buf, 1, CLOUD_CHUNK, fp);
        if (n == 0) {
            break;
        }
        size_t off = 0;
        while (off < n) {
            int w = esp_http_client_write(s_cu.client, (const char *)s_cu.buf + off, (int)(n - off));
            if (w <= 0) {
                ESP_LOGW(TAG, "write %s failed at %" PRIu32, f->key, sent);
                goto done;
            }
            off += (size_t)w;
        }
        sent += (uint32_t)n;
        xSemaphoreTake(s_cu.lock, portMAX_DELAY);
        s_cu.status.done_bytes += (uint32_t)n;
        xSemaphoreGive(s_cu.lock);
        int64_t t = esp_timer_get_time();
        if (s_cu.cb && t - s_cu.last_progress_us > CLOUD_PROGRESS_MS * 1000) {
            s_cu.last_progress_us = t;
            cloud_status_t st;
            cloud_upload_get_status(&st);
            s_cu.cb(&st, false, ESP_OK, s_cu.cb_ctx);
        }
    }
    if (sent != f->bytes) {
        ESP_LOGW(TAG, "%s: file shorter than expected (%" PRIu32 "/%" PRIu32 ")", f->path, sent, f->bytes);
        goto done;
    }
    if (esp_http_client_fetch_headers(s_cu.client) < 0) {
        goto done;
    }
    *status = esp_http_client_get_status_code(s_cu.client);
    char sink[512];
    int n;
    int shown = 0;
    while ((n = esp_http_client_read(s_cu.client, sink, sizeof(sink) - 1)) > 0) {
        if (*status != 200 && shown < 2) {
            sink[n] = '\0';
            ESP_LOGW(TAG, "S3 %d for %s: %s", *status, f->key, sink);
            shown++;
        }
    }
    ret = *status == 200 ? ESP_OK : ESP_FAIL;
done:
    fclose(fp);
    /* Close the connection but keep the handle (and its TLS session ticket). */
    esp_http_client_close(s_cu.client);
    return ret;
}

const char *cloud_upload_get_prefix(void)
{
    return s_cu.prefix_set ? s_cu.prefix : CONFIG_RMAKER_CAMERA_FILES_PREFIX;
}

void cloud_upload_set_prefix(const char *prefix)
{
    strlcpy(s_cu.prefix, prefix ? prefix : "", sizeof(s_cu.prefix));
    /* Trim slashes: keys are built as "<prefix>/<node>/...", "" = root. */
    size_t n = strlen(s_cu.prefix);
    while (n > 0 && s_cu.prefix[n - 1] == '/') {
        s_cu.prefix[--n] = '\0';
    }
    s_cu.prefix_set = true;
    ESP_LOGI(TAG, "key prefix now '%s'", s_cu.prefix);
}

/* Builds "<prefix>/<node>/<rest>" or "<node>/<rest>" with an empty prefix. */
static void make_key(char *out, size_t n, const char *rest)
{
    const char *prefix = cloud_upload_get_prefix();
    if (prefix[0]) {
        snprintf(out, n, "%s/%s/%s", prefix, s_cu.node_id, rest);
    } else {
        snprintf(out, n, "%s/%s", s_cu.node_id, rest);
    }
}

/* ---- credentials --------------------------------------------------------- */

/* Refreshes the cached file-role credentials when they are missing, forced,
 * or valid for less than `min_valid_s`. Caller holds creds_lock. */
static esp_err_t ensure_creds_locked(bool force, uint32_t min_valid_s)
{
    int64_t now = esp_timer_get_time();
    if (!force && s_cu.creds_expire_us && now + (int64_t)min_valid_s * 1000000 < s_cu.creds_expire_us) {
        return ESP_OK;
    }
    rmaker_camera_aws_creds_free(&s_cu.creds);
    s_cu.creds_expire_us = 0;
    rmaker_aws_creds_t fresh = {0};
    esp_err_t err = rmaker_camera_fetch_aws_credentials(rmaker_camera_get_file_role_alias(), &fresh);
    if (err != ESP_OK) {
        return err;
    }
    s_cu.creds = fresh;
    s_cu.creds_expire_us = now + (int64_t)fresh.expires_in_s * 1000000;
    xSemaphoreTake(s_cu.lock, portMAX_DELAY);
    s_cu.status.creds = true;
    xSemaphoreGive(s_cu.lock);
    return ESP_OK;
}

static esp_err_t ensure_creds(bool force)
{
    xSemaphoreTake(s_cu.creds_lock, portMAX_DELAY);
    esp_err_t err = ensure_creds_locked(force, 0);
    xSemaphoreGive(s_cu.creds_lock);
    return err;
}

/* ---- job file lists ---------------------------------------------------- */

static bool add_file(cloud_file_t *files, int *n, const char *path, const char *key, const char *ctype)
{
    struct stat st;
    if (*n >= CLOUD_MAX_FILES || stat(path, &st) != 0 || st.st_size <= 0) {
        return false;
    }
    cloud_file_t *f = &files[*n];
    strlcpy(f->path, path, sizeof(f->path));
    strlcpy(f->key, key, sizeof(f->key));
    f->content_type = ctype;
    f->bytes = (uint32_t)st.st_size;
    (*n)++;
    return true;
}

static int list_photo_files(const char *id, cloud_file_t *files)
{
    int n = 0;
    char path[96], key[160], rest[64];
    photo_path(id, false, path, sizeof(path));
    snprintf(rest, sizeof(rest), "photos/%s.jpg", id);
    make_key(key, sizeof(key), rest);
    if (!add_file(files, &n, path, key, "image/jpeg")) {
        return 0;                                   /* no photo: nothing to do */
    }
    photo_path(id, true, path, sizeof(path));
    snprintf(rest, sizeof(rest), "photos/%s_t.jpg", id);
    make_key(key, sizeof(key), rest);
    add_file(files, &n, path, key, "image/jpeg");   /* thumb is optional */
    return n;
}

static int list_rec_files(const char *rec_id, cloud_file_t *files)
{
    char dir[96], path[128], key[160];
    snprintf(dir, sizeof(dir), "%s/%s", REC_ROOT, rec_id);
    snprintf(path, sizeof(path), "%s/manifest.json", dir);
    FILE *f = fopen(path, "r");
    if (!f) {
        return 0;
    }
    char buf[512];
    size_t len = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[len] = '\0';
    int segments = 1;
    jparse_ctx_t jctx;
    if (json_parse_start(&jctx, buf, (int)len) == OS_SUCCESS) {
        json_obj_get_int(&jctx, "segments", &segments);
        json_parse_end(&jctx);
    }
    int n = 0;
    char rest[96];
    snprintf(rest, sizeof(rest), "rec/%s/manifest.json", rec_id);
    make_key(key, sizeof(key), rest);
    add_file(files, &n, path, key, "application/json");
    snprintf(path, sizeof(path), "%s/poster.jpg", dir);
    snprintf(rest, sizeof(rest), "rec/%s/poster.jpg", rec_id);
    make_key(key, sizeof(key), rest);
    add_file(files, &n, path, key, "image/jpeg");
    static const char *const names[] = { "v_%03d.h264", "v_%03d.idx", "a_%03d.opus", "a_%03d.idx" };
    for (int seg = 0; seg < segments; seg++) {
        for (int i = 0; i < 4; i++) {
            char name[24];
            snprintf(name, sizeof(name), names[i], seg);
            snprintf(path, sizeof(path), "%s/%s", dir, name);
            snprintf(rest, sizeof(rest), "rec/%s/%s", rec_id, name);
            make_key(key, sizeof(key), rest);
            add_file(files, &n, path, key, "application/octet-stream");   /* audio may be absent */
        }
    }
    return n;
}

bool cloud_upload_rec_marked(const char *rec_id)
{
    char path[128];
    struct stat st;
    snprintf(path, sizeof(path), "%s/%s/%s", REC_ROOT, rec_id, REC_CLOUD_MARK);
    return stat(path, &st) == 0;
}

static void mark_done(cloud_kind_t kind, const char *id)
{
    if (kind == CLOUD_KIND_PHOTO) {
        photo_set_cloud(id, true);
        return;
    }
    char path[128];
    snprintf(path, sizeof(path), "%s/%s/%s", REC_ROOT, id, REC_CLOUD_MARK);
    FILE *f = fopen(path, "w");
    if (f) {
        fclose(f);
    }
}

/* ---- worker ---------------------------------------------------------------- */

static esp_err_t run_job(cloud_kind_t kind, const char *id)
{
    cloud_file_t *files = calloc(CLOUD_MAX_FILES, sizeof(cloud_file_t));
    if (!files) {
        return ESP_ERR_NO_MEM;
    }
    int n = kind == CLOUD_KIND_PHOTO ? list_photo_files(id, files) : list_rec_files(id, files);
    if (n == 0) {
        free(files);
        return ESP_ERR_NOT_FOUND;
    }
    uint32_t total = 0;
    for (int i = 0; i < n; i++) {
        total += files[i].bytes;
    }
    xSemaphoreTake(s_cu.lock, portMAX_DELAY);
    s_cu.status.total_bytes = total;
    s_cu.status.done_bytes = 0;
    xSemaphoreGive(s_cu.lock);

    esp_err_t err = ensure_creds(false);
    if (err != ESP_OK) {
        free(files);
        return err;
    }
    int64_t t0 = esp_timer_get_time();
    for (int i = 0; i < n && err == ESP_OK; i++) {
        int status = 0;
        uint32_t before;
        xSemaphoreTake(s_cu.lock, portMAX_DELAY);
        before = s_cu.status.done_bytes;
        xSemaphoreGive(s_cu.lock);
        err = s3_put(&files[i], &status);
        if (err != ESP_OK && (status == 403 || status == 0 || status >= 500)) {
            /* Expired/rejected credentials, or a dropped connection: one retry
             * with fresh credentials, from the start of this file. */
            ESP_LOGW(TAG, "%s: HTTP %d, retrying once", files[i].key, status);
            xSemaphoreTake(s_cu.lock, portMAX_DELAY);
            s_cu.status.done_bytes = before;
            xSemaphoreGive(s_cu.lock);
            if (ensure_creds(status == 403) == ESP_OK) {
                err = s3_put(&files[i], &status);
            }
        }
        ESP_LOGI(TAG, "%s -> HTTP %d (%" PRIu32 " bytes)", files[i].key, status, files[i].bytes);
    }
    if (err == ESP_OK) {
        int64_t ms = (esp_timer_get_time() - t0) / 1000;
        ESP_LOGI(TAG, "%s %s: %d object(s), %" PRIu32 " KB in %lld ms (%lld KB/s)",
                 kind == CLOUD_KIND_PHOTO ? "photo" : "recording", id, n, total / 1024, (long long)ms,
                 ms > 0 ? (long long)(total / 1024 * 1000 / ms) : 0);
        mark_done(kind, id);
    }
    free(files);
    return err;
}

/* One job per task instance; see CLOUD_TASK_STACK. */
static void cloud_task(void *arg)
{
    (void)arg;
    cloud_kind_t kind;
    char id[40];
    xSemaphoreTake(s_cu.lock, portMAX_DELAY);
    kind = s_cu.status.kind;
    strlcpy(id, s_cu.status.id, sizeof(id));
    xSemaphoreGive(s_cu.lock);

    esp_err_t err = run_job(kind, id);
    if (s_cu.client) {
        esp_http_client_cleanup(s_cu.client);
        s_cu.client = NULL;
    }
    cloud_status_t st;
    xSemaphoreTake(s_cu.lock, portMAX_DELAY);
    s_cu.status.busy = false;
    st = s_cu.status;
    xSemaphoreGive(s_cu.lock);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "upload of %s failed: %s", id, esp_err_to_name(err));
    }
    if (s_cu.cb) {
        s_cu.cb(&st, true, err, s_cu.cb_ctx);
    }
    vTaskDelete(NULL);
}

/* ---- public API ------------------------------------------------------------ */

bool cloud_upload_enabled(void)
{
    return rmaker_camera_get_files_bucket()[0] != '\0' && s_cu.inited;
}

esp_err_t cloud_upload_start(cloud_kind_t kind, const char *id)
{
    if (!cloud_upload_enabled()) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    if (!id || !id[0] || strlen(id) >= sizeof(s_cu.status.id) || !key_ok(id) || strchr(id, '/')) {
        return ESP_ERR_INVALID_ARG;
    }
    if (kind == CLOUD_KIND_PHOTO && !photo_id_ok(id)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_cu.node_id) {
        return ESP_ERR_INVALID_STATE;   /* cached at init; see cloud_upload_init */
    }
    char path[128];
    struct stat st;
    if (kind == CLOUD_KIND_PHOTO) {
        photo_path(id, false, path, sizeof(path));
    } else {
        snprintf(path, sizeof(path), "%s/%s/manifest.json", REC_ROOT, id);
    }
    if (stat(path, &st) != 0) {
        return ESP_ERR_NOT_FOUND;
    }
    xSemaphoreTake(s_cu.lock, portMAX_DELAY);
    if (s_cu.status.busy) {
        xSemaphoreGive(s_cu.lock);
        return ESP_ERR_INVALID_STATE;
    }
    s_cu.status.busy = true;
    s_cu.status.kind = kind;
    strlcpy(s_cu.status.id, id, sizeof(s_cu.status.id));
    s_cu.status.done_bytes = 0;
    s_cu.status.total_bytes = 0;
    xSemaphoreGive(s_cu.lock);
    s_cu.last_progress_us = 0;
    if (xTaskCreate(cloud_task, "cloud_up", CLOUD_TASK_STACK, NULL, CLOUD_TASK_PRIO, NULL) != pdPASS) {
        ESP_LOGE(TAG, "upload task unavailable (internal RAM)");
        xSemaphoreTake(s_cu.lock, portMAX_DELAY);
        s_cu.status.busy = false;
        xSemaphoreGive(s_cu.lock);
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

void cloud_upload_get_status(cloud_status_t *out)
{
    if (!s_cu.lock) {
        memset(out, 0, sizeof(*out));
        return;
    }
    xSemaphoreTake(s_cu.lock, portMAX_DELAY);
    *out = s_cu.status;
    xSemaphoreGive(s_cu.lock);
}

void cloud_upload_set_event_cb(cloud_event_cb_t cb, void *ctx)
{
    s_cu.cb_ctx = ctx;
    s_cu.cb = cb;
}

/* A path the phone may write under this node's folder: `photos/...` or
 * `rec/...`, plain key characters, no `..` or empty segments. */
static bool rel_path_ok(const char *rel)
{
    size_t n = strlen(rel);
    if (n < 5 || n > CLOUD_PRESIGN_PATH_MAX || !key_ok(rel) || strstr(rel, "..") || strstr(rel, "//") ||
        rel[n - 1] == '/') {
        return false;
    }
    return strncmp(rel, "photos/", 7) == 0 || strncmp(rel, "rec/", 4) == 0;
}

esp_err_t cloud_upload_presign_put(const char *rel, uint32_t expires_s, char **out_url,
                                   char *out_key, size_t key_size)
{
    *out_url = NULL;
    if (!cloud_upload_enabled()) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    if (!rel || !rel_path_ok(rel)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (expires_s == 0 || expires_s > CLOUD_PRESIGN_MAX_S) {
        expires_s = CLOUD_PRESIGN_DEFAULT_S;
    }
    if (!s_cu.node_id) {
        return ESP_ERR_INVALID_STATE;   /* cached at init; see cloud_upload_init */
    }
    const char *region = rmaker_camera_get_aws_region();
    time_t now = time(NULL);
    if (!region || now < CLOUD_SANE_EPOCH) {
        return ESP_ERR_INVALID_STATE;
    }
    char key[160], host[160];
    make_key(key, sizeof(key), rel);
    snprintf(host, sizeof(host), "%s.s3.%s.amazonaws.com", rmaker_camera_get_files_bucket(), region);

    struct tm tm;
    gmtime_r(&now, &tm);
    char amz_date[17], date[9];
    strftime(amz_date, sizeof(amz_date), "%Y%m%dT%H%M%SZ", &tm);
    memcpy(date, amz_date, 8);
    date[8] = '\0';

    xSemaphoreTake(s_cu.creds_lock, portMAX_DELAY);
    /* The URL must outlive its expiry: refresh credentials that would lapse first. */
    esp_err_t err = ensure_creds_locked(false, expires_s + 60);
    if (err != ESP_OK) {
        xSemaphoreGive(s_cu.creds_lock);
        return err;
    }
    size_t tok_len = strlen(s_cu.creds.session_token);
    size_t cap = 3 * tok_len + 1024;
    char *query = malloc(cap);
    char *enc = malloc(3 * tok_len + 1);
    char *creq = malloc(cap + 512);
    if (!query || !enc || !creq) {
        free(query);
        free(enc);
        free(creq);
        xSemaphoreGive(s_cu.creds_lock);
        return ESP_ERR_NO_MEM;
    }
    /* Canonical query: parameters sorted by name, values RFC 3986 encoded. */
    char cred[160], cred_enc[256];
    snprintf(cred, sizeof(cred), "%s/%s/%s/s3/aws4_request", s_cu.creds.access_key, date, region);
    uri_encode(cred, cred_enc, sizeof(cred_enc));
    uri_encode(s_cu.creds.session_token, enc, 3 * tok_len + 1);
    snprintf(query, cap,
             "X-Amz-Algorithm=AWS4-HMAC-SHA256&X-Amz-Credential=%s&X-Amz-Date=%s&X-Amz-Expires=%" PRIu32
             "&X-Amz-Security-Token=%s&X-Amz-SignedHeaders=host",
             cred_enc, amz_date, expires_s, enc);
    free(enc);
    /* Only host is signed and the payload is unsigned, so the phone may send
     * any body and content type to exactly this key until the URL expires. */
    snprintf(creq, cap + 512, "PUT\n/%s\n%s\nhost:%s\n\nhost\nUNSIGNED-PAYLOAD", key, query, host);
    char creq_hash[65];
    sha256_hex(creq, creq_hash);
    free(creq);
    char scope[64], sts[256];
    snprintf(scope, sizeof(scope), "%s/%s/s3/aws4_request", date, region);
    snprintf(sts, sizeof(sts), "AWS4-HMAC-SHA256\n%s\n%s\n%s", amz_date, scope, creq_hash);
    uint8_t k[32], sig[32];
    err = signing_key(date, region, k);
    xSemaphoreGive(s_cu.creds_lock);
    if (err != ESP_OK) {
        free(query);
        return err;
    }
    hmac(k, 32, sts, sig);
    memset(k, 0, sizeof(k));
    char sig_hex[65];
    hex(sig, 32, sig_hex);

    size_t url_len = strlen(host) + strlen(key) + strlen(query) + 96;
    char *url = malloc(url_len);
    if (!url) {
        free(query);
        return ESP_ERR_NO_MEM;
    }
    snprintf(url, url_len, "https://%s/%s?%s&X-Amz-Signature=%s", host, key, query, sig_hex);
    free(query);
    if (out_key) {
        strlcpy(out_key, key, key_size);
    }
    ESP_LOGI(TAG, "presigned PUT for %s (%" PRIu32 " s)", key, expires_s);
    *out_url = url;
    return ESP_OK;
}

esp_err_t cloud_upload_init(void)
{
    if (rmaker_camera_get_files_bucket()[0] == '\0') {
        ESP_LOGI(TAG, "no files bucket configured; cloud uploads disabled");
        return ESP_ERR_NOT_SUPPORTED;
    }
    if (s_cu.inited) {
        return ESP_OK;
    }
    s_cu.lock = xSemaphoreCreateMutex();
    s_cu.creds_lock = xSemaphoreCreateMutex();
    s_cu.buf = heap_caps_malloc(CLOUD_CHUNK, MALLOC_CAP_SPIRAM);
    if (!s_cu.lock || !s_cu.creds_lock || !s_cu.buf) {
        return ESP_ERR_NO_MEM;
    }
    /* The node id comes from NVS (flash): read it here, on the init task's
     * internal-RAM stack. The callers (data-channel worker, PSRAM stack) must
     * not touch flash. The region, bucket and role alias are cached by
     * rmaker_camera_resolve_deployment() for the same reason. */
    s_cu.node_id = esp_rmaker_get_node_id();
    if (!s_cu.node_id || !rmaker_camera_get_aws_region()) {
        ESP_LOGE(TAG, "node id or region unavailable; cloud uploads disabled");
        return ESP_ERR_INVALID_STATE;
    }
    s_cu.inited = true;
    ESP_LOGI(TAG, "cloud uploads to s3://%s/%s/<node>/ (role %s)", rmaker_camera_get_files_bucket(),
             CONFIG_RMAKER_CAMERA_FILES_PREFIX, rmaker_camera_get_file_role_alias());
    return ESP_OK;
}
