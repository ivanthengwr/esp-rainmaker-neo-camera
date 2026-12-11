/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "esp_websocket_client.h"
#include "json_parser.h"
#include "sdkconfig.h"

#include "kvs_media_ext.h"
#include "agent_client.h"
#include "agent_token.h"

static const char *TAG = "agent";

#define WS_BUFFER_SIZE      4096
#define WS_TASK_STACK       8192
/* Internal-RAM stack size trimmed to ~2x the high-water mark measured after an
 * alert upload (these stacks are carved from the DMA-capable pool the SRTP AES path needs). */
#define AGENT_TASK_STACK    10240   /* internal RAM: prefetch/warm-up run TLS handshakes
                                     * plus ~2 KB of request buffers here; 6 KB left 496 B */
#define RX_BUF_SIZE         8192    /* one reassembled frame */
#define REPLY_MAX           1024    /* two or three sentences, with slack */
#define HTTP_TX_BUF         4096    /* the Bearer header alone is over 1 kB */
#define UPLOAD_RESP_MAX     4096    /* presigned URLs are long */
#define ACK_TIMEOUT_MS      15000
#define REPLY_TIMEOUT_MS    30000
#define READY_WAIT_MS       25000   /* shutter pressed before the session is up */
#define CONNECT_RETRY_MS    5000
/* Recycle the conversation once the camera has been idle this long. Keeps the
 * reconnect out of the shutter path while stopping context growing forever. */
#define IDLE_RECYCLE_MS     8000
/* Force a recycle mid-burst rather than let the context grow without bound. */
#define MAX_INPUT_TOKENS    6000

typedef enum {
    ST_IDLE = 0,        /*!< not wanted */
    ST_CONNECTING,
    ST_READY,           /*!< conversation open */
    ST_BUSY,            /*!< a turn is in flight */
    ST_ERROR,
} state_t;

static const char *k_state_names[] = { "idle", "connecting", "ready", "busy", "error" };

static esp_websocket_client_handle_t s_ws;
static esp_http_client_handle_t s_api;      /* kept alive to the gateway host */
static esp_http_client_handle_t s_put;      /* kept alive to the storage host */
static char s_put_host[128];
static TaskHandle_t s_task;
static QueueHandle_t s_cmds;
static SemaphoreHandle_t s_ack_sem;         /* handshake_ack arrived */
static SemaphoreHandle_t s_done_sem;        /* transaction_end arrived */
static SemaphoreHandle_t s_lock;            /* guards reply/conv/state */
static SemaphoreHandle_t s_turn_lock;       /* a turn excludes a recycle */

static volatile state_t s_state = ST_IDLE;
static bool s_wanted;                       /* Analyzer screen is open */
static bool s_restart_pending;              /* new token or agent id: reopen when no shot runs */
static bool s_no_agent_logged;              /* "no agent" said once, not at every retry */
static char s_conv[48];
static char *s_rx;                          /* frame reassembly */
static int s_rx_len;
static char s_reply[REPLY_MAX];
static int s_reply_len;
static int s_input_tokens;
static int64_t s_last_turn_us;
static bool s_recycle_pending;
static const agent_callbacks_t *s_cb;       /* active only during a turn */
static int64_t s_turn_start_us;
static int64_t s_first_token_us;

typedef enum { CMD_CONNECT, CMD_DISCONNECT, CMD_RECYCLE, CMD_PREFETCH, CMD_RESTART } cmd_t;

/* An upload URL obtained ahead of the shutter press. The gateway's presigned
 * URL is not bound to the object size (verified against the live service) and
 * lives 15 minutes, so its round trip can leave the shutter path entirely. It
 * is tied to a conversation, so a recycle drops it. */
typedef struct {
    char *url;
    char media_id[40];
    char s3_key[256];
    char ctype[40];
    char fname[64];
    char mtype[16];
    char conv[48];
    int64_t fetched_us;
    bool valid;
} prefetched_url_t;
static prefetched_url_t s_pre;
static int64_t s_storage_warm_us;           /* last time the storage socket was known alive */
static bool s_storage_rewarm = true;        /* timed re-warm on; off once a warmed socket is found dead */
#define PREFETCH_MAX_AGE_US   (10LL * 60 * 1000000)  /* URL lives 15 min; renew at 10 */
#define STORAGE_REWARM_US     (8LL * 1000000)        /* storage dropped sockets idle > ~10 s */
/* The re-warm is skipped while a viewer is streaming. Measured: object
 * storage never kept the warmed socket, so every re-warm was a full TLS handshake
 * ("re-opened in 1.9-2.3 s") every 10 s - 20% of the time doing public-key crypto
 * on core 0 and holding the Wi-Fi link while 25 fps of video competed for both. An
 * alert shot during a live view pays that handshake on its PUT instead (the dead-
 * socket retry path, +2.5 s); the stream does not pay it every 10 s. */

static void prefetch_invalidate(void);
static void prefetch_upload_url(void);
static void storage_warm(const char *url);
static bool parse_upload_response(const char *resp, prefetched_url_t *out);

/* ---- small helpers -------------------------------------------------------- */

/* True while any WebRTC viewer has media running (live or playback). */
static bool viewer_streaming(void)
{
    char peer[64];
    return kvs_media_get_any_session_peer(peer, sizeof(peer)) == ESP_OK;
}

static void set_state(state_t st)
{
    s_state = st;
}

const char *agent_client_state_name(void)
{
    return k_state_names[s_state];
}

bool agent_client_ready(void)
{
    return s_state == ST_READY;
}

/* Escape a string for embedding in JSON. Returns bytes written, or -1. */
static int json_escape(char *dst, size_t dst_size, const char *src)
{
    size_t o = 0;
    for (const unsigned char *p = (const unsigned char *)src; *p; p++) {
        const char *esc = NULL;
        char buf[8];
        switch (*p) {
        case '"':  esc = "\\\""; break;
        case '\\': esc = "\\\\"; break;
        case '\n': esc = "\\n";  break;
        case '\r': esc = "\\r";  break;
        case '\t': esc = "\\t";  break;
        default:
            if (*p < 0x20) {
                snprintf(buf, sizeof(buf), "\\u%04x", *p);
                esc = buf;
            }
            break;
        }
        if (esc) {
            size_t l = strlen(esc);
            if (o + l >= dst_size) return -1;
            memcpy(dst + o, esc, l);
            o += l;
        } else {
            if (o + 1 >= dst_size) return -1;
            dst[o++] = (char)*p;
        }
    }
    dst[o] = '\0';
    return (int)o;
}

/* ---- WebSocket receive ---------------------------------------------------- */

static void handle_envelope(const char *json, int len)
{
    jparse_ctx_t jctx;
    if (json_parse_start(&jctx, json, len) != OS_SUCCESS) {
        ESP_LOGW(TAG, "unparseable frame (%d bytes)", len);
        return;
    }
    char type[32] = {0};
    if (json_obj_get_string(&jctx, "type", type, sizeof(type)) != OS_SUCCESS) {
        json_parse_end(&jctx);
        return;
    }

    if (strcmp(type, "assistant_delta") == 0) {
        int dl = 0;
        if (json_obj_get_strlen(&jctx, "content", &dl) == OS_SUCCESS && dl > 0) {
            char *frag = malloc(dl + 1);
            if (frag) {
                json_obj_get_string(&jctx, "content", frag, dl + 1);
                xSemaphoreTake(s_lock, portMAX_DELAY);
                int space = REPLY_MAX - 1 - s_reply_len;
                if (space > 0) {
                    int n = dl < space ? dl : space;
                    memcpy(s_reply + s_reply_len, frag, n);
                    s_reply_len += n;
                    s_reply[s_reply_len] = '\0';
                }
                xSemaphoreGive(s_lock);
                if (s_first_token_us == 0) {
                    s_first_token_us = esp_timer_get_time();
                }
                if (s_cb && s_cb->on_delta) {
                    s_cb->on_delta(s_reply, s_cb->ctx);
                }
                free(frag);
            }
        }
    } else if (strcmp(type, "assistant") == 0) {
        /* Complete text. Only useful when no deltas arrived. */
        int dl = 0;
        if (s_reply_len == 0 && json_obj_get_strlen(&jctx, "content", &dl) == OS_SUCCESS && dl > 0) {
            int n = dl < REPLY_MAX - 1 ? dl : REPLY_MAX - 1;
            xSemaphoreTake(s_lock, portMAX_DELAY);
            json_obj_get_string(&jctx, "content", s_reply, n + 1);
            s_reply_len = (int)strlen(s_reply);
            xSemaphoreGive(s_lock);
        }
    } else if (strcmp(type, "handshake_ack") == 0) {
        /* content is an object, or a JSON string holding one. */
        char conv[48] = {0};
        if (json_obj_get_object(&jctx, "content") == OS_SUCCESS) {
            json_obj_get_string(&jctx, "conversationId", conv, sizeof(conv));
            json_obj_leave_object(&jctx);
        }
        if (conv[0] == '\0') {
            int sl = 0;
            if (json_obj_get_strlen(&jctx, "content", &sl) == OS_SUCCESS && sl > 0) {
                char *inner = malloc(sl + 1);
                if (inner) {
                    json_obj_get_string(&jctx, "content", inner, sl + 1);
                    jparse_ctx_t j2;
                    if (json_parse_start(&j2, inner, sl) == OS_SUCCESS) {
                        json_obj_get_string(&j2, "conversationId", conv, sizeof(conv));
                        json_parse_end(&j2);
                    }
                    free(inner);
                }
            }
        }
        if (conv[0]) {
            xSemaphoreTake(s_lock, portMAX_DELAY);
            strlcpy(s_conv, conv, sizeof(s_conv));
            s_input_tokens = 0;
            xSemaphoreGive(s_lock);
            ESP_LOGI(TAG, "conversation %s", conv);
            xSemaphoreGive(s_ack_sem);
        }
    } else if (strcmp(type, "transaction_end") == 0) {
        xSemaphoreGive(s_done_sem);
    } else if (strcmp(type, "usage_info") == 0) {
        if (json_obj_get_object(&jctx, "content") == OS_SUCCESS) {
            json_obj_get_int(&jctx, "total_input_tokens", &s_input_tokens);
            json_obj_leave_object(&jctx);
        } else {
            int sl = 0;
            if (json_obj_get_strlen(&jctx, "content", &sl) == OS_SUCCESS && sl > 0) {
                char *inner = malloc(sl + 1);
                if (inner) {
                    json_obj_get_string(&jctx, "content", inner, sl + 1);
                    jparse_ctx_t j2;
                    if (json_parse_start(&j2, inner, sl) == OS_SUCCESS) {
                        json_obj_get_int(&j2, "total_input_tokens", &s_input_tokens);
                        json_parse_end(&j2);
                    }
                    free(inner);
                }
            }
        }
    } else if (strcmp(type, "error") == 0) {
        char code[40] = {0};
        char msg[120] = {0};
        if (json_obj_get_object(&jctx, "content") == OS_SUCCESS) {
            json_obj_get_string(&jctx, "code", code, sizeof(code));
            json_obj_get_string(&jctx, "message", msg, sizeof(msg));
            json_obj_leave_object(&jctx);
        }
        ESP_LOGE(TAG, "gateway error %s: %s", code[0] ? code : "?", msg);
        xSemaphoreTake(s_lock, portMAX_DELAY);
        snprintf(s_reply, REPLY_MAX, "%s", msg[0] ? msg :
                 (strcmp(code, "QUOTA_EXCEEDED") == 0 ? "Daily quota exceeded" : "Agent error"));
        s_reply_len = (int)strlen(s_reply);
        xSemaphoreGive(s_lock);
        set_state(ST_ERROR);
        xSemaphoreGive(s_ack_sem);
        xSemaphoreGive(s_done_sem);
    }
    json_parse_end(&jctx);
}

static void ws_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    esp_websocket_event_data_t *e = (esp_websocket_event_data_t *)data;
    switch (id) {
    case WEBSOCKET_EVENT_CONNECTED:
        ESP_LOGI(TAG, "socket connected");
        break;
    case WEBSOCKET_EVENT_DISCONNECTED:
    case WEBSOCKET_EVENT_CLOSED:
        ESP_LOGW(TAG, "socket closed");
        if (s_state == ST_READY || s_state == ST_BUSY) {
            set_state(ST_CONNECTING);
            s_conv[0] = '\0';
            /* Unblock anyone waiting so the turn fails instead of hanging. */
            xSemaphoreGive(s_done_sem);
        }
        break;
    case WEBSOCKET_EVENT_DATA:
        if (e->op_code == 0x08) {      /* close */
            break;
        }
        if (e->op_code != 0x01 && e->op_code != 0x00) {
            break;                      /* ping/pong/binary: not used on the text path */
        }
        if (e->payload_len > RX_BUF_SIZE - 1) {
            ESP_LOGW(TAG, "frame too large (%d bytes), dropped", e->payload_len);
            break;
        }
        if (e->payload_offset == 0) {
            s_rx_len = 0;
        }
        if (s_rx && e->data_len > 0 && s_rx_len + e->data_len < RX_BUF_SIZE) {
            memcpy(s_rx + s_rx_len, e->data_ptr, e->data_len);
            s_rx_len += e->data_len;
            s_rx[s_rx_len] = '\0';
        }
        if (s_rx && s_rx_len >= e->payload_len && s_rx_len > 0) {
            handle_envelope(s_rx, s_rx_len);
            s_rx_len = 0;
        }
        break;
    case WEBSOCKET_EVENT_ERROR:
        ESP_LOGW(TAG, "socket error");
        break;
    default:
        break;
    }
}

/* ---- connection lifecycle ------------------------------------------------- */

static void close_socket(void)
{
    if (s_ws) {
        esp_websocket_client_close(s_ws, pdMS_TO_TICKS(1000));
        esp_websocket_client_destroy(s_ws);
        s_ws = NULL;
    }
    s_conv[0] = '\0';
}

static esp_err_t open_socket(void)
{
    close_socket();
    set_state(ST_CONNECTING);

    if (!agent_token_agent_id()[0]) {
        /* The retry comes back here every few seconds until the user picks
         * an agent: say it once. */
        if (!s_no_agent_logged) {
            s_no_agent_logged = true;
            ESP_LOGW(TAG, "No agent set: pick one in the app's camera settings "
                     "(or console: agent-token id <agent id>)");
        }
        set_state(ST_ERROR);
        return ESP_ERR_INVALID_STATE;
    }
    s_no_agent_logged = false;
    const char *token = NULL;
    esp_err_t err = agent_token_get_access(&token);
    if (err != ESP_OK) {
        set_state(ST_ERROR);
        return err;
    }

    /* The token rides in the query string: that is the path the reference
     * client uses and the one verified against the gateway. */
    size_t uri_len = strlen(token) + 160;
    char *uri = malloc(uri_len);
    if (!uri) {
        return ESP_ERR_NO_MEM;
    }
    snprintf(uri, uri_len, "wss://%s/user/agents/%s/ws?token=%s",
             agent_token_host(), agent_token_agent_id(), token);

    esp_websocket_client_config_t cfg = {
        .uri = uri,
        .task_stack = WS_TASK_STACK,
        .task_prio = 5,
        .buffer_size = WS_BUFFER_SIZE,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .network_timeout_ms = 15000,
        .reconnect_timeout_ms = CONNECT_RETRY_MS,
        .disable_auto_reconnect = true,   /* the worker owns retry policy */
        .pingpong_timeout_sec = 30,
    };
    int64_t t0 = esp_timer_get_time();
    s_ws = esp_websocket_client_init(&cfg);
    free(uri);
    if (!s_ws) {
        set_state(ST_ERROR);
        return ESP_FAIL;
    }
    esp_websocket_register_events(s_ws, WEBSOCKET_EVENT_ANY, ws_event_handler, NULL);
    err = esp_websocket_client_start(s_ws);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "socket start failed: %s", esp_err_to_name(err));
        close_socket();
        set_state(ST_ERROR);
        return err;
    }

    /* Handshake as soon as the transport is up. */
    xSemaphoreTake(s_ack_sem, 0);
    for (int waited = 0; waited < ACK_TIMEOUT_MS; waited += 100) {
        if (esp_websocket_client_is_connected(s_ws)) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    if (!esp_websocket_client_is_connected(s_ws)) {
        ESP_LOGE(TAG, "socket did not come up");
        /* The token rides in the URI, so a rejected token looks like a failed
         * connect. Refreshing costs one ~300 ms exchange on the retry and
         * covers that case without having to see the HTTP status. */
        agent_token_invalidate();
        close_socket();
        set_state(ST_ERROR);
        return ESP_ERR_TIMEOUT;
    }

    static const char *hs =
        "{\"type\":\"handshake\",\"content_type\":\"json\","
        "\"content\":{\"conversationType\":\"text\"}}";
    esp_websocket_client_send_text(s_ws, hs, strlen(hs), pdMS_TO_TICKS(5000));

    if (xSemaphoreTake(s_ack_sem, pdMS_TO_TICKS(ACK_TIMEOUT_MS)) != pdTRUE || s_conv[0] == '\0') {
        ESP_LOGE(TAG, "no handshake ack");
        close_socket();
        set_state(ST_ERROR);
        return ESP_ERR_TIMEOUT;
    }
    prefetch_invalidate();
    set_state(ST_READY);
    ESP_LOGI(TAG, "session ready in %" PRId32 " ms",
             (int32_t)((esp_timer_get_time() - t0) / 1000));
    return ESP_OK;
}

static void agent_task(void *arg)
{
    cmd_t cmd;
    while (1) {
        /* New credentials: reopen with them, but never underneath a shot. If
         * a turn holds the lock, try again on the next pass. */
        if (s_restart_pending && xSemaphoreTake(s_turn_lock, 0) == pdTRUE) {
            s_restart_pending = false;
            if (agent_token_agent_id()[0] && agent_token_available()) {
                s_wanted = true;
                open_socket();
            }
            xSemaphoreGive(s_turn_lock);
        }
        /* Wake on a command, or periodically to handle retry and recycling. */
        if (xQueueReceive(s_cmds, &cmd, pdMS_TO_TICKS(1000)) == pdTRUE) {
            switch (cmd) {
            case CMD_CONNECT:
                s_wanted = true;
                if (s_state != ST_READY && s_state != ST_BUSY) {
                    open_socket();
                }
                break;
            case CMD_DISCONNECT:
                s_wanted = false;
                close_socket();
                set_state(ST_IDLE);
                break;
            case CMD_RECYCLE:
                s_recycle_pending = true;
                break;
            case CMD_PREFETCH:
                prefetch_upload_url();
                break;
            case CMD_RESTART:
                s_restart_pending = true;
                break;
            }
            continue;
        }

        /* Keep the next shot's URL and storage socket ready while idle. */
        if (s_state == ST_READY) {
            bool need_url = !s_pre.valid || strcmp(s_pre.conv, s_conv) != 0 ||
                            (esp_timer_get_time() - s_pre.fetched_us) > PREFETCH_MAX_AGE_US;
            if (need_url) {
                prefetch_upload_url();
            } else if (s_storage_rewarm &&
                       (esp_timer_get_time() - s_storage_warm_us) > STORAGE_REWARM_US &&
                       !viewer_streaming() &&
                       xSemaphoreTake(s_turn_lock, 0) == pdTRUE) {
                storage_warm(s_pre.url);
                xSemaphoreGive(s_turn_lock);
            }
        }

        if (!s_wanted) {
            continue;
        }
        if (s_state == ST_ERROR || s_state == ST_CONNECTING || s_state == ST_IDLE) {
            vTaskDelay(pdMS_TO_TICKS(CONNECT_RETRY_MS));
            if (s_wanted && s_state != ST_READY && s_state != ST_BUSY) {
                open_socket();
            }
            continue;
        }
        /* Fresh conversation once the camera has been quiet for a while, so the
         * reconnect never lands in the shutter path. */
        /* Not while a viewer streams: measured, an alert every ~30 s during
         * a live view made this a socket TLS handshake, a URL prefetch and a 2 s storage
         * handshake every 37 s, under 25 fps of video. The recycle waits for the stream
         * to end; MAX_INPUT_TOKENS still bounds the context meanwhile. */
        if (s_state == ST_READY && s_recycle_pending && s_last_turn_us &&
            (esp_timer_get_time() - s_last_turn_us) > (int64_t)IDLE_RECYCLE_MS * 1000 &&
            !viewer_streaming()) {
            /* Never tear the socket down underneath a shot. If a turn holds the
             * lock, leave the recycle pending and try again next tick. */
            if (xSemaphoreTake(s_turn_lock, 0) == pdTRUE) {
                s_recycle_pending = false;
                ESP_LOGI(TAG, "recycling conversation after idle (%d input tokens)", s_input_tokens);
                open_socket();
                xSemaphoreGive(s_turn_lock);
            }
        }
    }
}

esp_err_t agent_client_init(void)
{
    if (s_task) {
        return ESP_OK;
    }
    agent_token_init();
    s_rx = malloc(RX_BUF_SIZE);
    s_cmds = xQueueCreate(4, sizeof(cmd_t));
    s_ack_sem = xSemaphoreCreateBinary();
    s_done_sem = xSemaphoreCreateBinary();
    s_lock = xSemaphoreCreateMutex();
    s_turn_lock = xSemaphoreCreateMutex();
    if (!s_rx || !s_cmds || !s_ack_sem || !s_done_sem || !s_lock || !s_turn_lock) {
        return ESP_ERR_NO_MEM;
    }
    /* Internal-RAM stack: this task drives NVS, TLS and flash reads. */
    if (xTaskCreate(agent_task, "agent", AGENT_TASK_STACK, NULL, 5, &s_task) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "ready, host %s agent %s", agent_token_host(),
             agent_token_agent_id()[0] ? agent_token_agent_id() : "(unset)");
    return ESP_OK;
}

void agent_client_request_connect(void)
{
    cmd_t c = CMD_CONNECT;
    if (s_cmds) {
        xQueueSend(s_cmds, &c, 0);
    }
}

void agent_client_credentials_changed(void)
{
    cmd_t c = CMD_RESTART;
    if (s_cmds) {
        xQueueSend(s_cmds, &c, 0);
    }
}

void agent_client_request_disconnect(void)
{
    cmd_t c = CMD_DISCONNECT;
    if (s_cmds) {
        xQueueSend(s_cmds, &c, 0);
    }
}

/* ---- one turn ------------------------------------------------------------- */

/* POST /user/agents/{id}/media/upload-url on a kept-alive connection. */
static esp_err_t request_upload_url(size_t jpeg_len, char *resp, size_t resp_size)
{
    const char *token = NULL;
    esp_err_t err = agent_token_get_access(&token);
    if (err != ESP_OK) {
        return err;
    }

    char url[192];
    snprintf(url, sizeof(url), "https://%s/user/agents/%s/media/upload-url",
             agent_token_host(), agent_token_agent_id());

    char body[256];
    int n = snprintf(body, sizeof(body),
                     "{\"conversation_id\":\"%s\",\"filename\":\"shot.jpg\","
                     "\"content_type\":\"image/jpeg\",\"size_bytes\":%u}",
                     s_conv, (unsigned)jpeg_len);
    char auth[1600];
    snprintf(auth, sizeof(auth), "Bearer %s", token);

    /* The connection is deliberately left open between shots: a fresh TLS
     * handshake to the gateway costs well over a second on this part, which is
     * most of the shutter-to-answer budget. The server may still drop an idle
     * socket, so a failed attempt rebuilds the client and retries once. */
    for (int attempt = 0; attempt < 2; attempt++) {
        if (!s_api) {
            esp_http_client_config_t cfg = {
                .url = url,
                .method = HTTP_METHOD_POST,
                .timeout_ms = 15000,
                .crt_bundle_attach = esp_crt_bundle_attach,
                .buffer_size = 2048,
                .buffer_size_tx = HTTP_TX_BUF,
                .keep_alive_enable = true,
            };
            s_api = esp_http_client_init(&cfg);
            if (!s_api) {
                return ESP_FAIL;
            }
        } else {
            esp_http_client_set_url(s_api, url);
            esp_http_client_set_method(s_api, HTTP_METHOD_POST);
        }
        esp_http_client_set_header(s_api, "Content-Type", "application/json");
        esp_http_client_set_header(s_api, "Authorization", auth);

        err = esp_http_client_open(s_api, n);
        if (err == ESP_OK && esp_http_client_write(s_api, body, n) == n) {
            esp_http_client_fetch_headers(s_api);
            int status = esp_http_client_get_status_code(s_api);
            int len = esp_http_client_read_response(s_api, resp, resp_size - 1);
            if (len < 0) {
                len = 0;
            }
            resp[len] = '\0';
            /* No close(): that drops the transport and defeats keep-alive. */
            if (status == 200) {
                return ESP_OK;
            }
            if ((status == 401 || status == 403) && attempt == 0) {
                /* The cached access token was rejected even though it had not
                 * reached its local expiry (revoked, or clock skew). Refresh it
                 * and retry once, silently as far as the user can tell. */
                ESP_LOGW(TAG, "upload-url HTTP %d: access token rejected, refreshing", status);
                agent_token_invalidate();
                if (agent_token_get_access(&token) != ESP_OK) {
                    return ESP_FAIL;
                }
                snprintf(auth, sizeof(auth), "Bearer %s", token);
                continue;
            }
            ESP_LOGE(TAG, "upload-url HTTP %d: %.120s", status, resp);
            return ESP_FAIL;
        }
        ESP_LOGD(TAG, "gateway connection stale, resuming session");
        esp_http_client_close(s_api);
    }
    return ESP_FAIL;
}

/* Host portion of a URL, for deciding whether a cached connection can be reused. */
static void url_host(const char *url, char *out, size_t out_size)
{
    out[0] = '\0';
    const char *p = strstr(url, "://");
    if (!p) {
        return;
    }
    p += 3;
    const char *e = strpbrk(p, "/?");
    size_t n = e ? (size_t)(e - p) : strlen(p);
    if (n >= out_size) {
        n = out_size - 1;
    }
    memcpy(out, p, n);
    out[n] = '\0';
}

/* The presigned path changes per shot but the storage host does not, so the
 * TLS session is kept and only the request is new. */
/* Parse an upload-url response into a pre-fetched slot. */
static bool parse_upload_response(const char *resp, prefetched_url_t *out)
{
    jparse_ctx_t jctx;
    if (json_parse_start(&jctx, resp, strlen(resp)) != OS_SUCCESS) {
        return false;
    }
    int url_len = 0;
    json_obj_get_strlen(&jctx, "upload_url", &url_len);
    free(out->url);
    out->url = url_len > 0 ? malloc(url_len + 1) : NULL;
    if (out->url) {
        json_obj_get_string(&jctx, "upload_url", out->url, url_len + 1);
    }
    out->media_id[0] = out->s3_key[0] = out->ctype[0] = out->fname[0] = out->mtype[0] = '\0';
    json_obj_get_string(&jctx, "media_id", out->media_id, sizeof(out->media_id));
    json_obj_get_string(&jctx, "s3_key", out->s3_key, sizeof(out->s3_key));
    json_obj_get_string(&jctx, "content_type", out->ctype, sizeof(out->ctype));
    json_obj_get_string(&jctx, "filename", out->fname, sizeof(out->fname));
    json_obj_get_string(&jctx, "type", out->mtype, sizeof(out->mtype));
    json_parse_end(&jctx);
    return out->url && out->media_id[0] && out->s3_key[0];
}

static void prefetch_invalidate(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    free(s_pre.url);
    s_pre.url = NULL;
    s_pre.valid = false;
    xSemaphoreGive(s_lock);
}

/* Runs on the agent task, never during a turn. */
static void prefetch_upload_url(void)
{
    if (s_state != ST_READY || !s_conv[0]) {
        return;
    }
    if (xSemaphoreTake(s_turn_lock, 0) != pdTRUE) {
        return;
    }
    char *resp = malloc(UPLOAD_RESP_MAX);
    if (resp) {
        int64_t t0 = esp_timer_get_time();
        /* The size is a placeholder; the URL is not bound to it. */
        if (request_upload_url(1024, resp, UPLOAD_RESP_MAX) == ESP_OK) {
            prefetched_url_t tmp = {0};
            if (parse_upload_response(resp, &tmp)) {
                xSemaphoreTake(s_lock, portMAX_DELAY);
                free(s_pre.url);
                s_pre = tmp;
                strlcpy(s_pre.conv, s_conv, sizeof(s_pre.conv));
                s_pre.fetched_us = esp_timer_get_time();
                s_pre.valid = true;
                xSemaphoreGive(s_lock);
                ESP_LOGI(TAG, "upload URL pre-fetched in %" PRId32 " ms",
                         (int32_t)((esp_timer_get_time() - t0) / 1000));
                if (!viewer_streaming()) {   /* see STORAGE_REWARM_US */
                    storage_warm(s_pre.url);
                }
            } else {
                free(tmp.url);
            }
        }
        free(resp);
    }
    xSemaphoreGive(s_turn_lock);
}

static esp_err_t put_to_storage(const char *put_url, const uint8_t *data, size_t len)
{
    char host[128];
    url_host(put_url, host, sizeof(host));
    if (s_put && strcmp(host, s_put_host) != 0) {
        esp_http_client_cleanup(s_put);
        s_put = NULL;
    }

    for (int attempt = 0; attempt < 2; attempt++) {
        if (!s_put) {
            esp_http_client_config_t cfg = {
                .url = put_url,
                .method = HTTP_METHOD_PUT,
                .timeout_ms = 20000,
                .crt_bundle_attach = esp_crt_bundle_attach,
                .buffer_size = 1024,
                .buffer_size_tx = HTTP_TX_BUF,   /* presigned URLs run to ~1 kB */
                .keep_alive_enable = true,
            };
            s_put = esp_http_client_init(&cfg);
            if (!s_put) {
                return ESP_FAIL;
            }
            strlcpy(s_put_host, host, sizeof(s_put_host));
        } else {
            esp_http_client_set_url(s_put, put_url);
            esp_http_client_set_method(s_put, HTTP_METHOD_PUT);
        }
        esp_http_client_set_header(s_put, "Content-Type", "image/jpeg");

        int64_t t0 = esp_timer_get_time();
        esp_err_t err = esp_http_client_open(s_put, len);
        int64_t t_open = esp_timer_get_time();
        if (err == ESP_OK) {
            size_t off = 0;
            while (off < len) {
                int w = esp_http_client_write(s_put, (const char *)data + off, len - off);
                if (w <= 0) {
                    err = ESP_FAIL;
                    break;
                }
                off += w;
            }
            int64_t t_written = esp_timer_get_time();
            if (err == ESP_OK) {
                esp_http_client_fetch_headers(s_put);
                int status = esp_http_client_get_status_code(s_put);
                ESP_LOGI(TAG, "put phases: open %" PRId32 " ms, write %" PRId32 " ms, response %" PRId32 " ms%s",
                         (int32_t)((t_open - t0) / 1000), (int32_t)((t_written - t_open) / 1000),
                         (int32_t)((esp_timer_get_time() - t_written) / 1000), attempt ? " (after reconnect)" : "");
                if (status <= 0) {
                    /* The warmed connection was closed by storage while idle
                     * and the write landed in a dead socket. Resume the TLS
                     * session on a new connection and send again. */
                    ESP_LOGW(TAG, "storage gave no response (%d)%s", status,
                             attempt == 0 ? ", retrying on a fresh connection" : "");
                    esp_http_client_close(s_put);
                    s_storage_warm_us = 0;
                    continue;
                }
                /* Drain so the connection is clean for the next shot. */
                char sink[128];
                while (esp_http_client_read(s_put, sink, sizeof(sink)) > 0) { }
                /* Storage closes its side after every presigned PUT. Close ours
                 * too, keeping the handle and its TLS session ticket, so the next
                 * shot resumes the session instead of first failing a write on a
                 * dead socket and only then reconnecting. */
                esp_http_client_close(s_put);
                s_storage_warm_us = 0;
                if (status >= 200 && status <= 299) {
                    return ESP_OK;
                }
                ESP_LOGE(TAG, "storage PUT HTTP %d", status);
                return ESP_FAIL;
            }
        }
        /* Close but keep the handle: esp_http_client saves the TLS session
         * ticket on it, so the next connection is an abbreviated handshake.
         * Destroying the handle throws that away. Object storage closes the
         * connection after every presigned PUT, so this path runs each shot. */
        ESP_LOGD(TAG, "storage connection closed by peer, resuming session");
        esp_http_client_close(s_put);
    }
    return ESP_FAIL;
}

/* Open (or re-open) the storage connection without sending a picture. A GET on
 * the presigned PUT URL is refused with 403, but the TCP and TLS session it
 * leaves behind is exactly what the next PUT needs, on a 310 ms path. */
static void storage_warm(const char *url)
{
    char host[128];
    url_host(url, host, sizeof(host));
    if (s_put && strcmp(host, s_put_host) != 0) {
        esp_http_client_cleanup(s_put);
        s_put = NULL;
    }
    if (!s_put) {
        esp_http_client_config_t cfg = {
            .url = url,
            .method = HTTP_METHOD_GET,
            .timeout_ms = 15000,
            .crt_bundle_attach = esp_crt_bundle_attach,
            .buffer_size = 1024,
            .buffer_size_tx = HTTP_TX_BUF,
            .keep_alive_enable = true,
        };
        s_put = esp_http_client_init(&cfg);
        if (!s_put) {
            return;
        }
        strlcpy(s_put_host, host, sizeof(s_put_host));
    } else {
        esp_http_client_set_url(s_put, url);
        esp_http_client_set_method(s_put, HTTP_METHOD_GET);
    }
    /* Two attempts: the first may ride a keep-alive socket the peer has since
     * closed. Such a socket accepts the request bytes and only fails when the
     * headers are read, so success is judged on the response, not the write. */
    bool had_socket = (s_storage_warm_us != 0);   /* a warmed socket was left open */
    for (int attempt = 0; attempt < 2; attempt++) {
        int64_t t0 = esp_timer_get_time();
        bool alive = false;
        if (esp_http_client_open(s_put, 0) == ESP_OK &&
            esp_http_client_fetch_headers(s_put) >= 0 &&
            esp_http_client_get_status_code(s_put) > 0) {
            char sink[256];
            while (esp_http_client_read(s_put, sink, sizeof(sink)) > 0) { }
            alive = true;
        }
        if (alive) {
            /* Connection intentionally left open for the PUT. */
            s_storage_warm_us = esp_timer_get_time();
            ESP_LOGI(TAG, "storage connection %s in %" PRId32 " ms", attempt ? "re-opened" : "alive",
                     (int32_t)((s_storage_warm_us - t0) / 1000));
            /* Keep re-warming on a timer only while the warmed socket survives the
             * interval. On this storage it almost never does (2784
             * re-opens to 103 alive), so the timer was a 2 s TLS handshake every 10 s
             * for nothing. Once a warmed socket is found dead, warm only after a URL
             * fetch (keeps the TLS ticket fresh) and let the PUT pay the handshake it
             * was paying anyway via its dead-socket retry. */
            if (attempt == 0 && had_socket) {
                s_storage_rewarm = true;
            } else if (attempt > 0 && s_storage_rewarm) {
                s_storage_rewarm = false;
                ESP_LOGI(TAG, "storage drops idle sockets; timed re-warm off until one survives");
            }
            return;
        }
        esp_http_client_close(s_put);   /* keep the handle and its TLS ticket */
    }
    s_storage_warm_us = 0;
}

static esp_err_t send_turn(const char *frame)
{
    if (!s_ws || !esp_websocket_client_is_connected(s_ws)) {
        return ESP_ERR_INVALID_STATE;
    }
    int len = (int)strlen(frame);
    int sent = esp_websocket_client_send_text(s_ws, frame, len, pdMS_TO_TICKS(5000));
    return sent == len ? ESP_OK : ESP_FAIL;
}

static esp_err_t wait_for_reply(const agent_callbacks_t *cb, agent_timing_t *t)
{
    if (xSemaphoreTake(s_done_sem, pdMS_TO_TICKS(REPLY_TIMEOUT_MS)) != pdTRUE) {
        ESP_LOGE(TAG, "no reply within %d ms", REPLY_TIMEOUT_MS);
        return ESP_ERR_TIMEOUT;
    }
    if (t) {
        t->first_token_us = s_first_token_us ? s_first_token_us - s_turn_start_us : 0;
        t->done_us = esp_timer_get_time() - s_turn_start_us;
        t->input_tokens = s_input_tokens;
    }
    if (s_reply_len == 0) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    if (cb && cb->on_final) {
        cb->on_final(s_reply, cb->ctx);
    }
    return ESP_OK;
}

static void begin_turn(const agent_callbacks_t *cb)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_reply[0] = '\0';
    s_reply_len = 0;
    xSemaphoreGive(s_lock);
    s_first_token_us = 0;
    s_turn_start_us = esp_timer_get_time();
    s_cb = cb;
    xSemaphoreTake(s_done_sem, 0);
    set_state(ST_BUSY);
}

static void end_turn(void)
{
    s_cb = NULL;
    s_last_turn_us = esp_timer_get_time();
    s_recycle_pending = true;
    cmd_t pf = CMD_PREFETCH;
    xQueueSend(s_cmds, &pf, 0);
    if (s_state == ST_BUSY) {
        set_state(ST_READY);
    }
    if (s_input_tokens > MAX_INPUT_TOKENS) {
        ESP_LOGI(TAG, "context at %d tokens, recycling now", s_input_tokens);
        cmd_t c = CMD_CONNECT;
        close_socket();
        set_state(ST_CONNECTING);
        xQueueSend(s_cmds, &c, 0);
    }
}

esp_err_t agent_client_analyze(const uint8_t *jpeg, size_t len,
                               const agent_callbacks_t *cb, agent_timing_t *timing)
{
    return agent_client_analyze_ex(jpeg, len, NULL, cb, timing);
}

esp_err_t agent_client_analyze_ex(const uint8_t *jpeg, size_t len, const char *prompt_text,
                                  const agent_callbacks_t *cb, agent_timing_t *timing)
{
    if (!jpeg || len == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    /* A press right after the screen opens, or during a recycle, must not fail:
     * the picture is already taken, so wait for the session (the worker retries
     * every few seconds) and tell the UI what is happening. */
    if (s_state != ST_READY) {
        if (cb && cb->on_stage) {
            cb->on_stage(AGENT_STAGE_CONNECTING, cb->ctx);
        }
        agent_client_request_connect();
        for (int waited = 0; s_state != ST_READY && waited < READY_WAIT_MS; waited += 100) {
            vTaskDelay(pdMS_TO_TICKS(100));
        }
    }
    if (xSemaphoreTake(s_turn_lock, pdMS_TO_TICKS(6000)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    if (s_state != ST_READY) {
        ESP_LOGW(TAG, "not ready (%s)", agent_client_state_name());
        xSemaphoreGive(s_turn_lock);
        return ESP_ERR_INVALID_STATE;
    }

    char *resp = malloc(UPLOAD_RESP_MAX);
    char *frame = NULL;
    if (!resp) {
        xSemaphoreGive(s_turn_lock);
        return ESP_ERR_NO_MEM;
    }
    begin_turn(cb);
    if (cb && cb->on_stage) {
        cb->on_stage(AGENT_STAGE_UPLOADING, cb->ctx);
    }

    /* Prefer the URL fetched while the user was framing the shot. */
    prefetched_url_t ref = {0};
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool have_pre = s_pre.valid && s_pre.url && strcmp(s_pre.conv, s_conv) == 0 &&
                    (esp_timer_get_time() - s_pre.fetched_us) < (14LL * 60 * 1000000);
    if (have_pre) {
        ref = s_pre;              /* takes ownership of s_pre.url */
        s_pre.url = NULL;
        s_pre.valid = false;
    }
    xSemaphoreGive(s_lock);

    esp_err_t err = ESP_OK;
    if (!have_pre) {
        ESP_LOGW(TAG, "no pre-fetched upload URL; requesting one now");
        err = request_upload_url(len, resp, UPLOAD_RESP_MAX);
        if (err != ESP_OK) {
            goto done;
        }
        if (!parse_upload_response(resp, &ref)) {
            ESP_LOGE(TAG, "upload-url response missing fields");
            free(ref.url);
            err = ESP_FAIL;
            goto done;
        }
    }
    if (timing) {
        timing->upload_url_us = esp_timer_get_time() - s_turn_start_us;
    }
    char *put_url = ref.url;
    const char *media_id = ref.media_id, *s3_key = ref.s3_key, *ctype = ref.ctype,
               *fname = ref.fname, *mtype = ref.mtype;
    int size_bytes = (int)len;   /* the real size, not the placeholder */

    int64_t t_url_done = esp_timer_get_time() - s_turn_start_us;
    err = put_to_storage(put_url, jpeg, len);
    free(put_url);
    if (err != ESP_OK) {
        goto done;
    }
    int64_t t_put_done = esp_timer_get_time() - s_turn_start_us;
    ESP_LOGI(TAG, "upload: url %" PRId32 " ms, put %" PRId32 " ms (%u bytes)",
             (int32_t)(t_url_done / 1000), (int32_t)((t_put_done - t_url_done) / 1000),
             (unsigned)len);
    if (timing) {
        timing->uploaded_us = t_put_done;
    }

    /* The prompt must not be empty: the gateway answers an empty one with a
     * bare transaction_end and no text at all. */
    char prompt[320];
    if (json_escape(prompt, sizeof(prompt), prompt_text && prompt_text[0] ? prompt_text
                                                                        : CONFIG_RMAKER_AGENT_PROMPT) < 0) {
        strlcpy(prompt, "Describe what the camera is pointed at.", sizeof(prompt));
    }

    frame = malloc(1024);
    if (!frame) {
        err = ESP_ERR_NO_MEM;
        goto done;
    }
    snprintf(frame, 1024,
             "{\"type\":\"user\",\"content_type\":\"multimodal\",\"content\":{"
             "\"text\":\"%s\",\"media\":[{"
             "\"type\":\"%s\",\"media_id\":\"%s\",\"s3_key\":\"%s\","
             "\"content_type\":\"%s\",\"filename\":\"%s\",\"size_bytes\":%d}]}}",
             prompt, mtype[0] ? mtype : "image", media_id, s3_key,
             ctype[0] ? ctype : "image/jpeg", fname[0] ? fname : "shot.jpg", size_bytes);

    err = send_turn(frame);
    if (err != ESP_OK) {
        goto done;
    }
    if (timing) {
        timing->sent_us = esp_timer_get_time() - s_turn_start_us;
    }
    if (cb && cb->on_stage) {
        cb->on_stage(AGENT_STAGE_WAITING, cb->ctx);
    }
    err = wait_for_reply(cb, timing);

done:
    free(frame);
    free(resp);
    end_turn();
    xSemaphoreGive(s_turn_lock);
    return err;
}

esp_err_t agent_client_ask(const char *question, const agent_callbacks_t *cb)
{
    if (!question || !*question) {
        return ESP_ERR_INVALID_ARG;
    }
    if (xSemaphoreTake(s_turn_lock, pdMS_TO_TICKS(6000)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    if (s_state != ST_READY) {
        xSemaphoreGive(s_turn_lock);
        return ESP_ERR_INVALID_STATE;
    }
    char esc[320];
    if (json_escape(esc, sizeof(esc), question) < 0) {
        xSemaphoreGive(s_turn_lock);
        return ESP_ERR_INVALID_SIZE;
    }
    char frame[512];
    snprintf(frame, sizeof(frame),
             "{\"type\":\"user\",\"content_type\":\"text\",\"content\":\"%s\"}", esc);
    begin_turn(cb);
    esp_err_t err = send_turn(frame);
    if (err == ESP_OK) {
        err = wait_for_reply(cb, NULL);
    }
    end_turn();
    xSemaphoreGive(s_turn_lock);
    return err;
}
