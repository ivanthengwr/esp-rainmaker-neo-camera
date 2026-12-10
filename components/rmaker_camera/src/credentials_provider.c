/*
 * SPDX-FileCopyrightText: 2025-2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * AWS temporary credentials for the KVS WebRTC master on RainMaker Neo.
 *
 * Classic RainMaker exposed esp_rmaker_get_aws_security_token(); the Neo SDK
 * has no AWS credential API, so this file talks to the AWS IoT credentials
 * provider directly:
 *
 *   GET https://<mqtt_cred_host>/role-aliases/<role alias>/credentials
 *   header  x-amzn-iot-thingname: <node id>
 *   mTLS    node certificate + key from the Neo credentials store (fctry)
 *
 * The credentials-provider host, the role aliases and the region are the
 * deployment's; rmaker_camera_deployment.c finds them (Kconfig override, else
 * the deployment's server config) and this file only reads what it cached.
 */

#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <inttypes.h>

#include "esp_log.h"
#include "esp_err.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "json_parser.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "freertos/idf_additions.h"
#include "esp_heap_caps.h"
#include "sdkconfig.h"

#include <esp_rmaker_core.h>
#include <esp_rmaker_credentials.h>

#include "credentials_provider.h"
#include "rmaker_camera.h"

static const char *TAG = "rmaker_camera_creds";

#define CRED_URL_FMT                "https://%s/role-aliases/%s/credentials"
#define CRED_HEADER_THING_NAME      "x-amzn-iot-thingname"
#define CRED_HTTP_TIMEOUT_MS        10000
#define CRED_RESP_MAX_LEN           4096
/* STS sessions from the credentials provider last 1 h; refresh early. */
#define CRED_DEFAULT_TTL_S          (3600 - 300)
#define CRED_EXPIRY_MARGIN_S        60
/* Anything earlier than this means the clock is not synced yet. */
#define CRED_SANE_EPOCH             1600000000
/* Worker task: TLS handshake + JSON parse; stack MUST be in internal RAM (see below). */
#define CRED_TASK_STACK_SIZE        (16 * 1024)
#define CRED_TASK_PRIORITY          5

typedef struct {
    char *access_key;
    char *secret_key;
    char *session_token;
    uint32_t expires_in_s;
} aws_creds_t;

static aws_creds_t s_creds;
static SemaphoreHandle_t s_lock;
static char *s_channel_name;

static void creds_free(aws_creds_t *c)
{
    free(c->access_key);
    free(c->secret_key);
    free(c->session_token);
    memset(c, 0, sizeof(*c));
}

/* ---- factory / identity helpers ------------------------------------------------ */

/*
 * Copies a Neo credential blob into a NUL-terminated buffer, as esp_http_client
 * expects for PEM material. Only PEM is accepted: the credentials provider
 * endpoint is plain TLS, and DER / raw-key blobs would need re-encoding.
 */
static char *credential_to_pem(const esp_rmaker_credential_t *cred, const char *what)
{
    if (!cred || !cred->credential || cred->len == 0) {
        ESP_LOGE(TAG, "%s: empty credential", what);
        return NULL;
    }
    size_t len = cred->len;
    while (len > 0 && cred->credential[len - 1] == '\0') {
        len--;
    }
    /* Kept for the firmware's lifetime (node identity below): PSRAM, not the
     * scarce internal heap that malloc() picks for blocks this small. */
    char *pem = heap_caps_malloc_prefer(len + 1, 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT, MALLOC_CAP_DEFAULT);
    if (!pem) {
        return NULL;
    }
    memcpy(pem, cred->credential, len);
    pem[len] = '\0';
    if (strncmp(pem, "-----BEGIN", 10) != 0) {
        ESP_LOGE(TAG, "%s: not PEM encoded; only PEM node credentials are supported", what);
        free(pem);
        return NULL;
    }
    return pem;
}

const char *rmaker_camera_get_channel_name(void)
{
    if (s_channel_name) {
        return s_channel_name;
    }
    char *node_id = esp_rmaker_get_node_id();
    if (!node_id) {
        ESP_LOGE(TAG, "Node ID not available yet");
        return NULL;
    }
    size_t len = strlen(CONFIG_RMAKER_CAMERA_CHANNEL_PREFIX) + strlen(node_id) + 1;
    s_channel_name = malloc(len);
    if (s_channel_name) {
        snprintf(s_channel_name, len, "%s%s", CONFIG_RMAKER_CAMERA_CHANNEL_PREFIX, node_id);
    }
    free(node_id);
    return s_channel_name;
}

/* ---- credentials fetch ---------------------------------------------------------- */

/* Days since 1970-01-01 for a proleptic Gregorian date (Howard Hinnant's algorithm). */
static int64_t days_from_civil(int y, unsigned m, unsigned d)
{
    y -= m <= 2;
    const int64_t era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = (unsigned)(y - era * 400);
    const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (int64_t)doe - 719468;
}

/* "2026-09-17T09:00:00Z" -> epoch seconds; 0 when unparseable. */
static time_t iso8601_to_epoch(const char *s)
{
    int y, mo, d, h, mi, se;
    if (!s || sscanf(s, "%d-%d-%dT%d:%d:%d", &y, &mo, &d, &h, &mi, &se) != 6) {
        return 0;
    }
    return (time_t)(days_from_civil(y, (unsigned)mo, (unsigned)d) * 86400 + h * 3600 + mi * 60 + se);
}

static char *json_get_alloc_string(jparse_ctx_t *jctx, const char *key)
{
    int len = 0;
    if (json_obj_get_strlen(jctx, key, &len) != 0 || len <= 0) {
        return NULL;
    }
    char *val = calloc(1, (size_t)len + 1);
    if (!val) {
        return NULL;
    }
    if (json_obj_get_string(jctx, key, val, len + 1) != 0) {
        free(val);
        return NULL;
    }
    return val;
}

static esp_err_t parse_credentials(const char *body, int body_len, aws_creds_t *out)
{
    jparse_ctx_t jctx;
    if (json_parse_start(&jctx, body, body_len) != 0) {
        ESP_LOGE(TAG, "Credentials response is not JSON");
        return ESP_FAIL;
    }
    esp_err_t ret = ESP_FAIL;
    if (json_obj_get_object(&jctx, "credentials") != 0) {
        char *msg = json_get_alloc_string(&jctx, "message");
        ESP_LOGE(TAG, "No 'credentials' object in response%s%s", msg ? ": " : "", msg ? msg : "");
        free(msg);
        goto done;
    }
    out->access_key = json_get_alloc_string(&jctx, "accessKeyId");
    out->secret_key = json_get_alloc_string(&jctx, "secretAccessKey");
    out->session_token = json_get_alloc_string(&jctx, "sessionToken");
    char *expiration = json_get_alloc_string(&jctx, "expiration");
    json_obj_leave_object(&jctx);

    if (!out->access_key || !out->secret_key || !out->session_token) {
        ESP_LOGE(TAG, "Credentials response missing key fields");
        free(expiration);
        goto done;
    }

    out->expires_in_s = CRED_DEFAULT_TTL_S;
    time_t now = time(NULL);
    time_t exp = iso8601_to_epoch(expiration);
    if (exp > 0 && now > CRED_SANE_EPOCH && exp > now + CRED_EXPIRY_MARGIN_S) {
        out->expires_in_s = (uint32_t)(exp - now - CRED_EXPIRY_MARGIN_S);
    } else if (expiration) {
        ESP_LOGW(TAG, "Using default TTL (expiration '%s', clock %ld)", expiration, (long)now);
    }
    free(expiration);
    ret = ESP_OK;
done:
    json_parse_end(&jctx);
    return ret;
}

/* ---- node identity ------------------------------------------------------------ */

/*
 * Thing name, certificate and key for the mTLS fetch. Reading them goes through
 * the Neo credentials store (NVS), which must not run on a PSRAM stack, so they
 * are read once, on the internal-RAM fetch task, and then kept in PSRAM for the
 * life of the firmware (the MQTT client keeps its own copy of the key the same
 * way). With the identity cached a fetch touches no flash, which is what lets
 * the PSRAM fallback worker below run it.
 */
typedef struct {
    char *thing_name;
    char *cert_pem;
    char *key_pem;
} node_identity_t;

static node_identity_t *s_identity;       /* published once, never freed */
static QueueHandle_t s_psram_jobs;        /* fallback worker's queue; NULL until it runs */
static portMUX_TYPE s_publish_mux = portMUX_INITIALIZER_UNLOCKED;

static void psram_worker_start(void);

static void identity_free(node_identity_t *id)
{
    if (id) {
        free(id->thing_name);
        free(id->cert_pem);
        free(id->key_pem);
        free(id);
    }
}

static node_identity_t *identity_cached(void)
{
    portENTER_CRITICAL(&s_publish_mux);
    node_identity_t *id = s_identity;
    portEXIT_CRITICAL(&s_publish_mux);
    return id;
}

/* The cached identity, read from the credentials store on first use. Until it is
 * cached this reads NVS: internal-RAM stacks only. */
static const node_identity_t *identity_get(void)
{
    node_identity_t *id = identity_cached();
    if (id) {
        return id;
    }
    node_identity_t *fresh = calloc(1, sizeof(*fresh));
    char *thing_name = NULL;
    esp_rmaker_credential_t cert = {0};
    esp_rmaker_credential_t key = {0};
    if (!fresh) {
        return NULL;
    }
    if (esp_rmaker_credentials_get_thing_name(&thing_name) != ESP_RMAKER_OK || !thing_name) {
        ESP_LOGE(TAG, "Thing name unavailable");
        goto fail;
    }
    size_t tlen = strlen(thing_name) + 1;
    fresh->thing_name = heap_caps_malloc_prefer(tlen, 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT, MALLOC_CAP_DEFAULT);
    if (!fresh->thing_name) {
        goto fail;
    }
    memcpy(fresh->thing_name, thing_name, tlen);
    if (esp_rmaker_credentials_get_client_cert(&cert) != ESP_RMAKER_OK ||
        esp_rmaker_credentials_get_private_key(&key) != ESP_RMAKER_OK) {
        ESP_LOGE(TAG, "Node certificate / key unavailable");
        goto fail;
    }
    fresh->cert_pem = credential_to_pem(&cert, "client certificate");
    fresh->key_pem = credential_to_pem(&key, "client key");
    if (!fresh->cert_pem || !fresh->key_pem) {
        goto fail;
    }
    esp_rmaker_credentials_free_credential(&cert);
    esp_rmaker_credentials_free_credential(&key);
    free(thing_name);

    portENTER_CRITICAL(&s_publish_mux);
    bool installed = (s_identity == NULL);
    if (installed) {
        s_identity = fresh;
    }
    id = s_identity;
    portEXIT_CRITICAL(&s_publish_mux);
    if (installed) {
        psram_worker_start();
    } else {
        identity_free(fresh);   /* another fetch cached it first */
    }
    return id;

fail:
    esp_rmaker_credentials_free_credential(&cert);
    esp_rmaker_credentials_free_credential(&key);
    free(thing_name);
    identity_free(fresh);
    return NULL;
}

/* ---- fetch -------------------------------------------------------------------- */

static esp_err_t fetch_credentials(const char *role_alias, aws_creds_t *out)
{
    /* Resolved (and cached) at init on the caller's task; a fetch that gets past
     * here has a cached host, so the PSRAM worker never reaches its NVS read. */
    const char *cred_host = rmaker_camera_get_iot_cred_endpoint();
    if (!cred_host) {
        return ESP_ERR_NOT_FOUND;
    }

    const node_identity_t *id = identity_get();
    if (!id) {
        return ESP_FAIL;
    }

    esp_err_t ret = ESP_FAIL;
    char *url = NULL;
    char *body = NULL;
    esp_http_client_handle_t client = NULL;
    const char *thing_name = id->thing_name;
    const char *cert_pem = id->cert_pem;
    const char *key_pem = id->key_pem;

    size_t url_len = strlen(CRED_URL_FMT) + strlen(cred_host) + strlen(role_alias) + 1;
    url = malloc(url_len);
    if (!url) {
        ret = ESP_ERR_NO_MEM;
        goto cleanup;
    }
    snprintf(url, url_len, CRED_URL_FMT, cred_host, role_alias);

    esp_http_client_config_t cfg = {
        .url = url,
        .method = HTTP_METHOD_GET,
        .timeout_ms = CRED_HTTP_TIMEOUT_MS,
        .client_cert_pem = cert_pem,
        .client_cert_len = strlen(cert_pem) + 1,
        .client_key_pem = key_pem,
        .client_key_len = strlen(key_pem) + 1,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .buffer_size = 2048,
        .buffer_size_tx = 1024,
    };
    client = esp_http_client_init(&cfg);
    if (!client) {
        ESP_LOGE(TAG, "HTTP client init failed");
        goto cleanup;
    }
    esp_http_client_set_header(client, CRED_HEADER_THING_NAME, thing_name);

    ESP_LOGI(TAG, "Fetching AWS credentials: %s (thing %s)", url, thing_name);
    esp_err_t err = esp_http_client_open(client, 0);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "HTTP open failed: %s", esp_err_to_name(err));
        goto cleanup;
    }
    int64_t content_len = esp_http_client_fetch_headers(client);
    int status = esp_http_client_get_status_code(client);
    int cap = (content_len > 0 && content_len < CRED_RESP_MAX_LEN) ? (int)content_len : CRED_RESP_MAX_LEN;
    body = malloc((size_t)cap + 1);
    if (!body) {
        ret = ESP_ERR_NO_MEM;
        goto cleanup;
    }
    int total = 0;
    while (total < cap) {
        int n = esp_http_client_read(client, body + total, cap - total);
        if (n <= 0) {
            break;
        }
        total += n;
    }
    body[total] = '\0';

    if (status != 200) {
        ESP_LOGE(TAG, "Credentials provider returned HTTP %d: %.*s", status, total, body);
        goto cleanup;
    }
    ret = parse_credentials(body, total, out);
    if (ret == ESP_OK) {
        ESP_LOGI(TAG, "AWS credentials for %s obtained, valid for ~%" PRIu32 " s", role_alias, out->expires_in_s);
    }

cleanup:
    if (client) {
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
    }
    free(body);
    free(url);
    if (ret != ESP_OK) {
        creds_free(out);
    }
    return ret;
}

/*
 * The KVS SDK calls the credentials callback from its own threads, whose stacks
 * live in PSRAM (CONFIG_FREERTOS_TASK_CREATE_ALLOW_EXT_MEM). A flash access
 * (the NVS identity read) from such a task trips
 * esp_task_stack_is_sane_cache_disabled() in cache_utils.c. So the fetch runs on
 * a short-lived task with an internal-RAM stack (classic RainMaker used its work
 * queue for the same reason).
 *
 * That task needs 16 KB of contiguous internal RAM, which a live WebRTC session
 * leaves no room for (largest free internal block ~8 KB): every
 * `cloud.presign` from the phone failed, and so would a KVS credential refresh
 * mid-session. Once the identity is cached the fetch touches no flash, so it then
 * falls back to a long-lived worker with a PSRAM stack. Long-lived because a
 * self-deleting WithCaps task needs a helper task (internal RAM again) to free it.
 */
typedef struct {
    const char *role_alias;
    aws_creds_t *out;
    esp_err_t ret;
    SemaphoreHandle_t done;
} fetch_job_t;

/* Self-deleting: after the give the task touches nothing of the job, and
 * FreeRTOS frees its internal-RAM stack once it is gone. The waiter used to
 * delete it and free a static stack right after the give, which raced the
 * task still running on the other core (heap corruption on the dual-core P4). */
static void fetch_credentials_task(void *arg)
{
    fetch_job_t *job = (fetch_job_t *)arg;
    job->ret = fetch_credentials(job->role_alias, job->out);
    xSemaphoreGive(job->done);
    vTaskDelete(NULL);
}

/* The fallback worker: runs fetches only once the identity is cached (it is
 * started by the fetch that caches it), so it never touches flash. */
static void psram_fetch_worker(void *arg)
{
    QueueHandle_t q = (QueueHandle_t)arg;
    fetch_job_t *job;
    for (;;) {
        if (xQueueReceive(q, &job, portMAX_DELAY) == pdTRUE) {
            job->ret = fetch_credentials(job->role_alias, job->out);
            xSemaphoreGive(job->done);
        }
    }
}

static void psram_worker_start(void)
{
    QueueHandle_t q = xQueueCreate(2, sizeof(fetch_job_t *));
    if (!q) {
        ESP_LOGW(TAG, "PSRAM credentials worker not started (queue)");
        return;
    }
    if (xTaskCreateWithCaps(psram_fetch_worker, "kvs_creds_ps", CRED_TASK_STACK_SIZE, q,
                            CRED_TASK_PRIORITY, NULL, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        ESP_LOGW(TAG, "PSRAM credentials worker not started; fetches while streaming will fail");
        vQueueDelete(q);
        return;
    }
    portENTER_CRITICAL(&s_publish_mux);
    s_psram_jobs = q;
    portEXIT_CRITICAL(&s_publish_mux);
}

static esp_err_t fetch_credentials_off_caller(const char *role_alias, aws_creds_t *out)
{
    fetch_job_t job = { .role_alias = role_alias, .out = out, .ret = ESP_FAIL,
                        .done = xSemaphoreCreateBinary() };
    if (!job.done) {
        return ESP_ERR_NO_MEM;
    }
    /* xTaskCreate allocates the stack from internal RAM (the NVS read needs it). */
    if (xTaskCreate(fetch_credentials_task, "kvs_creds", CRED_TASK_STACK_SIZE, &job,
                    CRED_TASK_PRIORITY, NULL) != pdPASS) {
        portENTER_CRITICAL(&s_publish_mux);
        QueueHandle_t q = s_psram_jobs;
        portEXIT_CRITICAL(&s_publish_mux);
        fetch_job_t *jp = &job;
        if (!q || xQueueSend(q, &jp, pdMS_TO_TICKS(3 * CRED_HTTP_TIMEOUT_MS)) != pdTRUE) {
            ESP_LOGE(TAG, "Failed to create credentials task (internal RAM, largest %u B)%s",
                     (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
                     q ? "; PSRAM worker busy" : "; no PSRAM worker yet");
            vSemaphoreDelete(job.done);
            return ESP_ERR_NO_MEM;
        }
        ESP_LOGI(TAG, "Internal RAM short (largest %u B): fetching on the PSRAM worker",
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    }
    xSemaphoreTake(job.done, portMAX_DELAY);
    vSemaphoreDelete(job.done);
    return job.ret;
}

/* Callback-based supplier for kvs_signaling (kvs_fetch_credentials_cb_t). */
int rmaker_fetch_aws_credentials(uint64_t user_data,
                                 const char **pAK, uint32_t *pAKLen,
                                 const char **pSK, uint32_t *pSKLen,
                                 const char **pTok, uint32_t *pTokLen,
                                 uint32_t *pExp)
{
    (void)user_data;
    if (!s_lock) {
        s_lock = xSemaphoreCreateMutex();
        if (!s_lock) {
            return -1;
        }
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);

    aws_creds_t fresh = {0};
    const char *role_alias = rmaker_camera_get_kvs_role_alias();
    if (!role_alias) {
        ESP_LOGE(TAG, "KVS role alias not known yet (deployment settings not resolved)");
        xSemaphoreGive(s_lock);
        return -1;
    }
    if (fetch_credentials_off_caller(role_alias, &fresh) != ESP_OK) {
        xSemaphoreGive(s_lock);
        ESP_LOGE(TAG, "Failed to fetch AWS credentials");
        return -1;
    }
    /* The KVS SDK holds the returned pointers until the next fetch, so the
     * previous set is released only once a replacement exists. */
    creds_free(&s_creds);
    s_creds = fresh;

    *pAK = s_creds.access_key;
    *pAKLen = (uint32_t)strlen(s_creds.access_key);
    *pSK = s_creds.secret_key;
    *pSKLen = (uint32_t)strlen(s_creds.secret_key);
    *pTok = s_creds.session_token;
    *pTokLen = (uint32_t)strlen(s_creds.session_token);
    *pExp = s_creds.expires_in_s;

    xSemaphoreGive(s_lock);
    return 0;
}

/* Same fetch for any role alias, with the caller owning the result. Used for
 * the file role behind S3 uploads; the KVS role keeps its cached copy above. */
esp_err_t rmaker_camera_fetch_aws_credentials(const char *role_alias, rmaker_aws_creds_t *out)
{
    if (!role_alias || !out) {
        return ESP_ERR_INVALID_ARG;
    }
    aws_creds_t fresh = {0};
    esp_err_t ret = fetch_credentials_off_caller(role_alias, &fresh);
    if (ret != ESP_OK) {
        return ret;
    }
    out->access_key = fresh.access_key;
    out->secret_key = fresh.secret_key;
    out->session_token = fresh.session_token;
    out->expires_in_s = fresh.expires_in_s;
    return ESP_OK;
}

void rmaker_camera_aws_creds_free(rmaker_aws_creds_t *creds)
{
    if (!creds) {
        return;
    }
    free(creds->access_key);
    free(creds->secret_key);
    free(creds->session_token);
    memset(creds, 0, sizeof(*creds));
}
