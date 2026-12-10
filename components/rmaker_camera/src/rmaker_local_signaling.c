/*
 * SPDX-FileCopyrightText: 2025 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>
#include <stdlib.h>
#include <inttypes.h>
#include "esp_log.h"
#include <esp_rmaker_core.h>
#include <esp_rmaker_event_loop.h>
#include <esp_work_queue.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/queue.h"
#include "esp_heap_caps.h"
#include <json_parser.h>

#include "rmaker_local_signaling.h"
#include "rmaker_signaling_mux.h"
#include "app_webrtc_if.h"
#include "rmaker_webrtc_signal.pb-c.h"

/* PSRAM-preferring allocators (classic RainMaker provided these in
 * esp_rmaker_utils.h; the Neo SDK has no equivalent public header). */
#ifndef MEM_ALLOC_EXTRAM
#define MEM_ALLOC_EXTRAM(size) \
    heap_caps_malloc_prefer((size), 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)
#endif
#ifndef MEM_CALLOC_EXTRAM
#define MEM_CALLOC_EXTRAM(n, size) \
    heap_caps_calloc_prefer((n), (size), 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)
#endif

static const char *TAG = "local_signaling";

#define LOCAL_SIGNALING_ENDPOINT    "webrtc_signal"
#define MAX_ICE_CANDIDATES          20
#define SESSION_TIMEOUT_MS          30000
/* How long the offer response may wait for the SDK's answer before returning
 * without it (the phone then picks it up by poll). */
#define OFFER_ANSWER_WAIT_MS        1000
#define PROTOCOL_VERSION            1
/* Max protobuf payload per HTTP round-trip. protocomm_httpd accepts bodies up
 * to 4096 bytes (MAX_REQ_BODY_LEN) and Security2 adds a few dozen; 3800 lets a
 * trimmed offer with host candidates, and the answer with our candidates, each
 * cross in one round trip. Keep in step with WEBRTC_SIGNAL_FRAGMENT_SIZE in the
 * app's webrtcSignalProto.ts. */
#define FRAGMENT_SIZE               3800

/* Inbound message queue: ICE candidates from CLI → device */
#define INBOUND_QUEUE_SIZE 16
static QueueHandle_t s_inbound_queue;  /* Queue of heap-allocated webrtc_message_t* */

/* Fragmentation state — protected by s_frag_mutex (accessed from concurrent httpd handlers) */
static SemaphoreHandle_t s_frag_mutex;
static struct {
    /* Inbound reassembly: accumulates fragments from CLI into a complete protobuf message */
    uint8_t *inbound_buf;
    uint32_t inbound_total_len;
    uint32_t inbound_received;

    /* Outbound cache: stores a serialized response for chunked delivery to CLI */
    uint8_t *outbound_buf;
    uint32_t outbound_total_len;
    uint32_t outbound_sent;
} s_frag;

/* Simple session: just tracks whether we have a pending offer */
static struct {
    bool active;
    char peer_id[APP_WEBRTC_MAX_SIGNALING_CLIENT_ID_LEN + 1];
    char *offer_sdp;    /* Raw SDP string from SessionDescription */
    char *offer_type;   /* "offer" */
    int64_t timestamp;
    SemaphoreHandle_t mutex;
} s_session;

/* Coalesces process_inbound_work scheduling. The worker is idempotent — it
 * injects the pending offer and drains ALL queued ICE candidates in one pass —
 * so at most one job ever needs to be queued. Previously every offer AND every
 * ICE candidate enqueued its own job (~16 per session), and across retries
 * these redundant jobs flooded the 48-slot esp_work_queue faster than the slow
 * (cold-cache) offer inject could drain them, producing permanent
 * "Failed to add work task" wedges until reboot. The flag caps in-flight jobs
 * at one. Guarded by a spinlock (set from httpd tasks, cleared from the worker
 * on either core). */
static portMUX_TYPE s_work_lock = portMUX_INITIALIZER_UNLOCKED;
static bool s_work_pending = false;
static void process_inbound_work(void *priv_data);

/* Schedule the inbound worker unless one is already queued. On enqueue failure
 * the flag is cleared so a later offer/ICE can retry. */
static void schedule_inbound_work(void)
{
    bool need_schedule = false;
    taskENTER_CRITICAL(&s_work_lock);
    if (!s_work_pending) {
        s_work_pending = true;
        need_schedule = true;
    }
    taskEXIT_CRITICAL(&s_work_lock);

    if (!need_schedule) {
        return;  /* A job is already pending; it will drain this work too. */
    }

    if (esp_work_queue_add_task(process_inbound_work, NULL) != ESP_OK) {
        ESP_LOGW(TAG, "Failed to schedule inbound work; will retry on next message");
        taskENTER_CRITICAL(&s_work_lock);
        s_work_pending = false;
        taskEXIT_CRITICAL(&s_work_lock);
    }
}

/* strdup with SPIRAM preference to avoid consuming scarce internal SRAM */
static char *strdup_prefer_spiram(const char *s)
{
    if (!s) return NULL;
    size_t len = strlen(s) + 1;
    char *copy = MEM_ALLOC_EXTRAM(len);
    if (copy) {
        memcpy(copy, s, len);
    }
    return copy;
}

static int64_t get_time_ms(void)
{
    return (int64_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
}

/**
 * @brief Construct a KVS-compatible JSON string from SDP fields.
 *
 * The KVS SDK's jsmn parser works on raw JSON text and expects literal
 * \r\n escape sequences (not actual CR/LF bytes) in the SDP value.
 * This function manually escapes the SDP string to produce output
 * byte-identical to Python's json.dumps({"sdp": sdp, "type": type}).
 *
 * @param sdp   Raw SDP string (may contain actual CR/LF bytes)
 * @param type  SDP type string ("offer" or "answer")
 * @return Heap-allocated JSON string, or NULL on OOM. Caller must free().
 */
static char *kvs_json_from_sdp(const char *sdp, const char *type)
{
    if (!sdp || !type) {
        return NULL;
    }

    /* Calculate escaped SDP length */
    size_t escaped_len = 0;
    for (const char *p = sdp; *p; p++) {
        if (*p == '\r' || *p == '\n' || *p == '"' || *p == '\\') {
            escaped_len += 2;
        } else {
            escaped_len += 1;
        }
    }

    /* {"sdp": "<escaped>", "type": "<type>"} + NUL */
    size_t buf_size = 32 + escaped_len + strlen(type);
    char *json = MEM_ALLOC_EXTRAM(buf_size);
    if (!json) {
        return NULL;
    }

    char *dst = json;
    dst += sprintf(dst, "{\"sdp\": \"");
    for (const char *p = sdp; *p; p++) {
        switch (*p) {
            case '\r': *dst++ = '\\'; *dst++ = 'r'; break;
            case '\n': *dst++ = '\\'; *dst++ = 'n'; break;
            case '"':  *dst++ = '\\'; *dst++ = '"'; break;
            case '\\': *dst++ = '\\'; *dst++ = '\\'; break;
            default:   *dst++ = *p; break;
        }
    }
    dst += sprintf(dst, "\", \"type\": \"%s\"}", type);
    return json;
}

/* Work queue function: process inbound messages from CLI (offer + ICE candidates).
 * Runs on esp_work_queue (16KB stack). */
static void process_inbound_work(void *priv_data)
{
    /* Clear the coalescing flag up front: any offer/ICE that arrives while we
     * drain below will schedule a fresh job rather than being dropped. */
    taskENTER_CRITICAL(&s_work_lock);
    s_work_pending = false;
    taskEXIT_CRITICAL(&s_work_lock);

    /* 1. Inject offer if pending */
    xSemaphoreTake(s_session.mutex, portMAX_DELAY);
    if (s_session.active && s_session.offer_sdp) {
        /* Construct KVS-compatible JSON from structured SDP fields */
        char *payload_str = kvs_json_from_sdp(
            s_session.offer_sdp,
            s_session.offer_type ? s_session.offer_type : "offer"
        );

        webrtc_message_t offer_msg = {0};
        offer_msg.message_type = WEBRTC_MESSAGE_TYPE_OFFER;
        memcpy(offer_msg.peer_client_id, s_session.peer_id, sizeof(offer_msg.peer_client_id) - 1);
        offer_msg.peer_client_id[sizeof(offer_msg.peer_client_id) - 1] = '\0';
        offer_msg.payload = payload_str;
        offer_msg.payload_len = payload_str ? strlen(payload_str) : 0;

        char peer_id[APP_WEBRTC_MAX_SIGNALING_CLIENT_ID_LEN + 1];
        strncpy(peer_id, s_session.peer_id, sizeof(peer_id) - 1);
        peer_id[sizeof(peer_id) - 1] = '\0';

        free(s_session.offer_sdp);
        s_session.offer_sdp = NULL;
        free(s_session.offer_type);
        s_session.offer_type = NULL;
        xSemaphoreGive(s_session.mutex);

        if (payload_str) {
            ESP_LOGI(TAG, "Injecting offer (peer=%s, %d bytes)", peer_id, (int)offer_msg.payload_len);
            ESP_LOGI(TAG, "Offer JSON[0..200]: %.200s", payload_str);
            rmaker_signaling_mux_inject_offer_sync(&offer_msg);
            free(payload_str);
        }
    } else {
        xSemaphoreGive(s_session.mutex);
    }

    /* 2. Drain and inject any queued ICE candidates from CLI */
    webrtc_message_t *ice_msg = NULL;
    while (xQueueReceive(s_inbound_queue, &ice_msg, 0) == pdTRUE) {
        if (ice_msg) {
            ESP_LOGI(TAG, "Injecting ICE candidate (peer=%s)", ice_msg->peer_client_id);
            rmaker_signaling_mux_inject_offer_sync(ice_msg);
            free(ice_msg->payload);
            free(ice_msg);
        }
    }
}

/**
 * @brief Send a fragment chunk from the outbound cache.
 *
 * Wraps the chunk in a WebrtcSignalPayload with only fragment info set
 * (no payload oneof). CLI reassembles all chunks, then unpacks the
 * full protobuf message.
 */
static esp_err_t send_outbound_fragment(uint32_t offset, uint8_t **outbuf, ssize_t *outlen)
{
    if (!s_frag.outbound_buf || offset >= s_frag.outbound_total_len) {
        return ESP_ERR_INVALID_STATE;
    }

    uint32_t remaining = s_frag.outbound_total_len - offset;
    uint32_t chunk_len = (remaining > FRAGMENT_SIZE) ? FRAGMENT_SIZE : remaining;

    RmakerWebrtcSignal__WebrtcSignalPayload frag_resp = RMAKER_WEBRTC_SIGNAL__WEBRTC_SIGNAL_PAYLOAD__INIT;
    frag_resp.version = PROTOCOL_VERSION;

    RmakerWebrtcSignal__FragmentInfo frag_info = RMAKER_WEBRTC_SIGNAL__FRAGMENT_INFO__INIT;
    frag_info.offset = offset;
    frag_info.total_len = s_frag.outbound_total_len;
    frag_info.data.data = s_frag.outbound_buf + offset;
    frag_info.data.len = chunk_len;
    /* proto3 bytes fields don't need has_ flag */
    frag_resp.fragment = &frag_info;

    size_t packed_len = rmaker_webrtc_signal__webrtc_signal_payload__get_packed_size(&frag_resp);
    *outbuf = (uint8_t *)MEM_ALLOC_EXTRAM(packed_len);
    if (!*outbuf) {
        return ESP_ERR_NO_MEM;
    }
    rmaker_webrtc_signal__webrtc_signal_payload__pack(&frag_resp, *outbuf);
    *outlen = packed_len;

    s_frag.outbound_sent = offset + chunk_len;
    bool is_last = (s_frag.outbound_sent >= s_frag.outbound_total_len);
    ESP_LOGI(TAG, "Fragment out: offset=%lu, chunk=%lu, total=%lu%s",
             (unsigned long)offset, (unsigned long)chunk_len,
             (unsigned long)s_frag.outbound_total_len, is_last ? " [LAST]" : "");

    /* Free cache after last fragment */
    if (is_last) {
        free(s_frag.outbound_buf);
        s_frag.outbound_buf = NULL;
        s_frag.outbound_total_len = 0;
        s_frag.outbound_sent = 0;
    }

    return ESP_OK;
}

/**
 * @brief Pack a protobuf response with automatic outbound fragmentation.
 *
 * If the packed response fits in FRAGMENT_SIZE, sends it directly.
 * Otherwise, caches the full response and returns the first fragment.
 */
static esp_err_t pack_response(RmakerWebrtcSignal__WebrtcSignalPayload *resp,
                                uint8_t **outbuf, ssize_t *outlen)
{
    size_t resp_len = rmaker_webrtc_signal__webrtc_signal_payload__get_packed_size(resp);

    if (resp_len <= FRAGMENT_SIZE) {
        /* Fits in one message — send directly */
        *outbuf = (uint8_t *)MEM_ALLOC_EXTRAM(resp_len);
        if (!*outbuf) {
            return ESP_ERR_NO_MEM;
        }
        rmaker_webrtc_signal__webrtc_signal_payload__pack(resp, *outbuf);
        *outlen = resp_len;
        return ESP_OK;
    }

    /* Response too large — serialize fully into outbound cache */
    ESP_LOGI(TAG, "Response %d bytes > %d, fragmenting", (int)resp_len, FRAGMENT_SIZE);

    free(s_frag.outbound_buf);
    s_frag.outbound_buf = (uint8_t *)MEM_ALLOC_EXTRAM(resp_len);
    if (!s_frag.outbound_buf) {
        return ESP_ERR_NO_MEM;
    }
    rmaker_webrtc_signal__webrtc_signal_payload__pack(resp, s_frag.outbound_buf);
    s_frag.outbound_total_len = resp_len;
    s_frag.outbound_sent = 0;

    /* Return first fragment */
    return send_outbound_fragment(0, outbuf, outlen);
}

/**
 * @brief Drain queued signaling messages into protobuf arrays for piggybacking.
 *
 * Populates msg_ptrs/msgs/answer_descs arrays. Returns count.
 * Caller must call drain_ctx_cleanup() after packing to free payloads.
 */
typedef struct {
    RmakerWebrtcSignal__SignalingMessage *msg_ptrs[MAX_ICE_CANDIDATES + 1];
    RmakerWebrtcSignal__SignalingMessage msgs[MAX_ICE_CANDIDATES + 1];
    RmakerWebrtcSignal__SessionDescription answer_descs[MAX_ICE_CANDIDATES + 1];
    char *payload_ptrs[MAX_ICE_CANDIDATES + 1];
    char *parsed_sdp[MAX_ICE_CANDIDATES + 1];
    char *parsed_type[MAX_ICE_CANDIDATES + 1];
    int count;
} drain_ctx_t;

/* Drain whatever is queued. With wait_for_answer_ms > 0 the drain blocks until
 * an SDP answer has been collected or the deadline passes (candidates queued
 * before the answer are collected on the way); afterwards it empties the rest
 * without waiting. Used by the offer response so the phone gets the answer in
 * the same round trip instead of discovering it on a later poll. */
static void drain_queued_messages_wait(drain_ctx_t *ctx, uint32_t wait_for_answer_ms)
{
    ctx->count = 0;
    memset(ctx->parsed_sdp, 0, sizeof(ctx->parsed_sdp));
    memset(ctx->parsed_type, 0, sizeof(ctx->parsed_type));
    memset(ctx->payload_ptrs, 0, sizeof(ctx->payload_ptrs));

    int64_t deadline_ms = get_time_ms() + wait_for_answer_ms;
    bool have_answer = false;

    for (int i = 0; i < MAX_ICE_CANDIDATES + 1; i++) {
        webrtc_message_t wmsg = {0};
        uint32_t timeout_ms = 0;
        if (wait_for_answer_ms > 0 && !have_answer) {
            int64_t left = deadline_ms - get_time_ms();
            timeout_ms = left > 0 ? (uint32_t)left : 0;
        }
        if (rmaker_signaling_mux_drain_local_response(&wmsg, timeout_ms) != ESP_OK) {
            break;
        }
        if (wmsg.message_type == WEBRTC_MESSAGE_TYPE_ANSWER) {
            have_answer = true;
        }

        ctx->payload_ptrs[ctx->count] = wmsg.payload;
        rmaker_webrtc_signal__signaling_message__init(&ctx->msgs[ctx->count]);

        if (wmsg.message_type == WEBRTC_MESSAGE_TYPE_ANSWER) {
            ctx->msgs[ctx->count].type = RMAKER_WEBRTC_SIGNAL__WEBRTC_SIGNAL_MSG_TYPE__TypeAnswer;
            rmaker_webrtc_signal__session_description__init(&ctx->answer_descs[ctx->count]);

            if (wmsg.payload) {
                jparse_ctx_t jctx;
                if (json_parse_start(&jctx, wmsg.payload, strlen(wmsg.payload)) == OS_SUCCESS) {
                    int sdp_len = 0, type_len = 0;
                    if (json_obj_get_strlen(&jctx, "sdp", &sdp_len) == OS_SUCCESS && sdp_len > 0) {
                        ctx->parsed_sdp[ctx->count] = MEM_ALLOC_EXTRAM(sdp_len + 1);
                        if (ctx->parsed_sdp[ctx->count]) {
                            /* json_parser 2.x returns the value decoded: the SDP has real CR/LF. */
                            json_obj_get_string(&jctx, "sdp", ctx->parsed_sdp[ctx->count], sdp_len + 1);
                        }
                    }
                    if (json_obj_get_strlen(&jctx, "type", &type_len) == OS_SUCCESS && type_len > 0) {
                        ctx->parsed_type[ctx->count] = MEM_ALLOC_EXTRAM(type_len + 1);
                        if (ctx->parsed_type[ctx->count]) {
                            json_obj_get_string(&jctx, "type", ctx->parsed_type[ctx->count], type_len + 1);
                        }
                    }
                    json_parse_end(&jctx);
                    ctx->answer_descs[ctx->count].sdp = ctx->parsed_sdp[ctx->count] ? ctx->parsed_sdp[ctx->count] : (char *)"";
                    ctx->answer_descs[ctx->count].type = ctx->parsed_type[ctx->count] ? ctx->parsed_type[ctx->count] : (char *)"answer";
                } else {
                    ctx->answer_descs[ctx->count].sdp = wmsg.payload;
                    ctx->answer_descs[ctx->count].type = (char *)"answer";
                }
            } else {
                ctx->answer_descs[ctx->count].sdp = (char *)"";
                ctx->answer_descs[ctx->count].type = (char *)"answer";
            }
            ctx->msgs[ctx->count].content_case = RMAKER_WEBRTC_SIGNAL__SIGNALING_MESSAGE__CONTENT_SESSION_DESC;
            ctx->msgs[ctx->count].session_desc = &ctx->answer_descs[ctx->count];

        } else if (wmsg.message_type == WEBRTC_MESSAGE_TYPE_ICE_CANDIDATE) {
            ctx->msgs[ctx->count].type = RMAKER_WEBRTC_SIGNAL__WEBRTC_SIGNAL_MSG_TYPE__TypeIceCandidateMsg;
            ctx->msgs[ctx->count].content_case = RMAKER_WEBRTC_SIGNAL__SIGNALING_MESSAGE__CONTENT_ICE_CANDIDATE_JSON;
            ctx->msgs[ctx->count].ice_candidate_json = wmsg.payload ? wmsg.payload : "";
        }

        ctx->msg_ptrs[ctx->count] = &ctx->msgs[ctx->count];
        ctx->count++;
    }

    if (ctx->count > 0) {
        ESP_LOGI(TAG, "Drained %d queued messages for piggybacking", ctx->count);
    }
}

static void drain_queued_messages(drain_ctx_t *ctx)
{
    drain_queued_messages_wait(ctx, 0);
}

static void drain_ctx_cleanup(drain_ctx_t *ctx)
{
    for (int i = 0; i < ctx->count; i++) {
        free(ctx->parsed_sdp[i]);
        free(ctx->parsed_type[i]);
        free(ctx->payload_ptrs[i]);
    }
}

/* Handle CmdOffer — packs response internally to avoid dangling pointers */
static void handle_offer(RmakerWebrtcSignal__CmdOffer *cmd,
                          RmakerWebrtcSignal__WebrtcSignalPayload *resp,
                          uint8_t **outbuf, ssize_t *outlen)
{
    RmakerWebrtcSignal__RespOffer resp_offer = RMAKER_WEBRTC_SIGNAL__RESP_OFFER__INIT;
    drain_ctx_t *dctx = NULL;

    if (!cmd->peer_id || !cmd->offer || !cmd->offer->sdp) {
        resp_offer.status = RMAKER_WEBRTC_SIGNAL__WEBRTC_SIGNAL_STATUS__InvalidParam;
        goto pack;
    }

    xSemaphoreTake(s_session.mutex, portMAX_DELAY);

    /* Expire stale session */
    if (s_session.active && (get_time_ms() - s_session.timestamp) > SESSION_TIMEOUT_MS) {
        ESP_LOGW(TAG, "Session expired, resetting");
        free(s_session.offer_sdp);
        s_session.offer_sdp = NULL;
        free(s_session.offer_type);
        s_session.offer_type = NULL;
        s_session.active = false;
    }

    /* Reset any existing session */
    if (s_session.active) {
        free(s_session.offer_sdp);
        s_session.offer_sdp = NULL;
        free(s_session.offer_type);
        s_session.offer_type = NULL;
    }

    /* Flush stale messages from previous session before starting new one */
    rmaker_signaling_mux_flush_local_responses();
    /* Also flush stale inbound ICE candidates */
    webrtc_message_t *stale_ice = NULL;
    while (xQueueReceive(s_inbound_queue, &stale_ice, 0) == pdTRUE) {
        if (stale_ice) {
            free(stale_ice->payload);
            free(stale_ice);
        }
    }

    strncpy(s_session.peer_id, cmd->peer_id, APP_WEBRTC_MAX_SIGNALING_CLIENT_ID_LEN);
    s_session.peer_id[APP_WEBRTC_MAX_SIGNALING_CLIENT_ID_LEN] = '\0';
    s_session.offer_sdp = strdup_prefer_spiram(cmd->offer->sdp);
    s_session.offer_type = strdup_prefer_spiram(cmd->offer->type ? cmd->offer->type : "offer");

    /* #S3: Check strdup succeeded — OOM means we can't process this offer */
    if (!s_session.offer_sdp || !s_session.offer_type) {
        ESP_LOGE(TAG, "OOM: failed to allocate SDP/type for offer");
        free(s_session.offer_sdp);
        s_session.offer_sdp = NULL;
        free(s_session.offer_type);
        s_session.offer_type = NULL;
        s_session.active = false;
        xSemaphoreGive(s_session.mutex);
        resp_offer.status = RMAKER_WEBRTC_SIGNAL__WEBRTC_SIGNAL_STATUS__Fail;
        goto pack;
    }

    s_session.active = true;
    s_session.timestamp = get_time_ms();

    ESP_LOGI(TAG, "Offer from %s (%d bytes), dispatching to work queue",
             cmd->peer_id, (int)strlen(s_session.offer_sdp));

    xSemaphoreGive(s_session.mutex);

    /* Dispatch to work queue (16KB stack) for offer injection. Coalesced so a
     * burst of offer + trickled ICE candidates share one job. */
    schedule_inbound_work();

    resp_offer.status = RMAKER_WEBRTC_SIGNAL__WEBRTC_SIGNAL_STATUS__Success;
    resp_offer.peer_id = cmd->peer_id;

    /* Hold this response until the answer is queued (the SDK answers in
     * ~300-400 ms) and piggyback it. Measured on the LAN: without
     * this the answer waited for the phone's next poll, each a ~170 ms secure
     * round trip, and landed ~550 ms after it was ready. The httpd task blocks
     * for at most OFFER_ANSWER_WAIT_MS; a late answer still goes out by poll. */
    dctx = MEM_ALLOC_EXTRAM(sizeof(drain_ctx_t));
    if (dctx) {
        drain_queued_messages_wait(dctx, OFFER_ANSWER_WAIT_MS);
        if (dctx->count > 0) {
            resp_offer.n_messages = dctx->count;
            resp_offer.messages = dctx->msg_ptrs;
        }
    }

pack:
    resp->msg = RMAKER_WEBRTC_SIGNAL__WEBRTC_SIGNAL_MSG_TYPE__TypeRespOffer;
    resp->payload_case = RMAKER_WEBRTC_SIGNAL__WEBRTC_SIGNAL_PAYLOAD__PAYLOAD_RESP_OFFER;
    resp->resp_offer = &resp_offer;
    pack_response(resp, outbuf, outlen);
    if (dctx) {
        drain_ctx_cleanup(dctx);
        free(dctx);
    }
}

/* Handle CmdPoll */
static void handle_poll(RmakerWebrtcSignal__CmdPoll *cmd,
                         RmakerWebrtcSignal__WebrtcSignalPayload *resp,
                         uint8_t **outbuf, ssize_t *outlen)
{
    /* #S2: Renew session timestamp on poll activity */
    if (s_session.active) {
        s_session.timestamp = get_time_ms();
    }

    RmakerWebrtcSignal__RespPoll resp_poll = RMAKER_WEBRTC_SIGNAL__RESP_POLL__INIT;
    drain_ctx_t *dctx = MEM_ALLOC_EXTRAM(sizeof(drain_ctx_t));
    if (!dctx) {
        resp_poll.status = RMAKER_WEBRTC_SIGNAL__WEBRTC_SIGNAL_STATUS__Fail;
        resp->msg = RMAKER_WEBRTC_SIGNAL__WEBRTC_SIGNAL_MSG_TYPE__TypeRespPoll;
        resp->payload_case = RMAKER_WEBRTC_SIGNAL__WEBRTC_SIGNAL_PAYLOAD__PAYLOAD_RESP_POLL;
        resp->resp_poll = &resp_poll;
        pack_response(resp, outbuf, outlen);
        return;
    }

    drain_queued_messages(dctx);

    if (dctx->count > 0) {
        resp_poll.status = RMAKER_WEBRTC_SIGNAL__WEBRTC_SIGNAL_STATUS__Success;
        resp_poll.n_messages = dctx->count;
        resp_poll.messages = dctx->msg_ptrs;
        ESP_LOGI(TAG, "Poll: returning %d messages", dctx->count);
    } else {
        resp_poll.status = RMAKER_WEBRTC_SIGNAL__WEBRTC_SIGNAL_STATUS__Pending;
    }

    resp->msg = RMAKER_WEBRTC_SIGNAL__WEBRTC_SIGNAL_MSG_TYPE__TypeRespPoll;
    resp->payload_case = RMAKER_WEBRTC_SIGNAL__WEBRTC_SIGNAL_PAYLOAD__PAYLOAD_RESP_POLL;
    resp->resp_poll = &resp_poll;

    pack_response(resp, outbuf, outlen);
    drain_ctx_cleanup(dctx);
    free(dctx);
}

/* Handle CmdIceCandidate — packs response internally to avoid dangling pointers */
static void handle_ice(RmakerWebrtcSignal__CmdIceCandidate *cmd,
                        RmakerWebrtcSignal__WebrtcSignalPayload *resp,
                        uint8_t **outbuf, ssize_t *outlen)
{
    /* #S2: Renew session timestamp on ICE activity */
    if (s_session.active) {
        s_session.timestamp = get_time_ms();
    }

    RmakerWebrtcSignal__RespIceCandidate resp_ice = RMAKER_WEBRTC_SIGNAL__RESP_ICE_CANDIDATE__INIT;

    if (!cmd->peer_id || !cmd->payload) {
        resp_ice.status = RMAKER_WEBRTC_SIGNAL__WEBRTC_SIGNAL_STATUS__InvalidParam;
        goto pack;
    }

    /* Queue ICE candidate JSON for work queue to inject */
    webrtc_message_t *queued = MEM_CALLOC_EXTRAM(1, sizeof(webrtc_message_t));
    if (queued) {
        queued->message_type = WEBRTC_MESSAGE_TYPE_ICE_CANDIDATE;
        strncpy(queued->peer_client_id, cmd->peer_id, APP_WEBRTC_MAX_SIGNALING_CLIENT_ID_LEN);
        queued->peer_client_id[APP_WEBRTC_MAX_SIGNALING_CLIENT_ID_LEN] = '\0';
        queued->payload = strdup_prefer_spiram(cmd->payload);
        queued->payload_len = strlen(cmd->payload);
        if (xQueueSend(s_inbound_queue, &queued, 0) != pdTRUE) {
            free(queued->payload);
            free(queued);
            resp_ice.status = RMAKER_WEBRTC_SIGNAL__WEBRTC_SIGNAL_STATUS__Fail;
        } else {
            ESP_LOGI(TAG, "Queued ICE candidate from %s", cmd->peer_id);
            schedule_inbound_work();
            resp_ice.status = RMAKER_WEBRTC_SIGNAL__WEBRTC_SIGNAL_STATUS__Success;
        }
    } else {
        resp_ice.status = RMAKER_WEBRTC_SIGNAL__WEBRTC_SIGNAL_STATUS__Fail;
    }

pack:
    /* Piggyback any queued messages onto the ICE response */
    {
        drain_ctx_t *dctx = MEM_ALLOC_EXTRAM(sizeof(drain_ctx_t));
        if (dctx) {
            drain_queued_messages(dctx);
            if (dctx->count > 0) {
                resp_ice.n_messages = dctx->count;
                resp_ice.messages = dctx->msg_ptrs;
            }
        }
        resp->msg = RMAKER_WEBRTC_SIGNAL__WEBRTC_SIGNAL_MSG_TYPE__TypeRespIceCandidate;
        resp->payload_case = RMAKER_WEBRTC_SIGNAL__WEBRTC_SIGNAL_PAYLOAD__PAYLOAD_RESP_ICE_CANDIDATE;
        resp->resp_ice_candidate = &resp_ice;
        pack_response(resp, outbuf, outlen);
        if (dctx) {
            drain_ctx_cleanup(dctx);
            free(dctx);
        }
    }
}

/**
 * @brief Protocomm handler - runs in httpd task. Blocks only while the offer
 * response waits for the answer (OFFER_ANSWER_WAIT_MS at most).
 *
 * Uses protobuf (WebrtcSignalPayload) for serialization.
 */
static esp_err_t local_signaling_handler(uint32_t session_id,
                                          const uint8_t *inbuf, ssize_t inlen,
                                          uint8_t **outbuf, ssize_t *outlen,
                                          void *priv_data)
{
    if (!inbuf || inlen <= 0) {
        return ESP_ERR_INVALID_ARG;
    }

    /* #S1: Serialize handler — s_frag is shared state accessed from concurrent httpd requests */
    if (xSemaphoreTake(s_frag_mutex, pdMS_TO_TICKS(5000)) != pdTRUE) {
        ESP_LOGE(TAG, "Failed to acquire frag mutex (timeout)");
        return ESP_ERR_TIMEOUT;
    }

    esp_err_t ret = ESP_OK;

    RmakerWebrtcSignal__WebrtcSignalPayload *msg =
        rmaker_webrtc_signal__webrtc_signal_payload__unpack(NULL, inlen, inbuf);
    if (!msg) {
        ESP_LOGE(TAG, "Failed to unpack protobuf message");
        ret = ESP_ERR_INVALID_ARG;
        goto out;
    }

    /* Handle inbound fragment assembly */
    if (msg->fragment && msg->fragment->total_len > 0 && msg->fragment->data.len > 0) {
        uint32_t offset = msg->fragment->offset;
        uint32_t total_len = msg->fragment->total_len;
        uint32_t data_len = msg->fragment->data.len;

        if (offset == 0) {
            /* First fragment — allocate reassembly buffer */
            free(s_frag.inbound_buf);
            s_frag.inbound_buf = (uint8_t *)MEM_ALLOC_EXTRAM(total_len);
            s_frag.inbound_total_len = total_len;
            s_frag.inbound_received = 0;
        }

        if (s_frag.inbound_buf && offset == s_frag.inbound_received &&
            offset + data_len <= s_frag.inbound_total_len) {
            memcpy(s_frag.inbound_buf + offset, msg->fragment->data.data, data_len);
            s_frag.inbound_received = offset + data_len;
            ESP_LOGI(TAG, "Fragment in: offset=%lu, len=%lu, total=%lu",
                     (unsigned long)offset, (unsigned long)data_len, (unsigned long)total_len);
        }

        rmaker_webrtc_signal__webrtc_signal_payload__free_unpacked(msg, NULL);

        if (s_frag.inbound_received < s_frag.inbound_total_len) {
            /* Not complete yet — send ack with status Success */
            RmakerWebrtcSignal__WebrtcSignalPayload ack = RMAKER_WEBRTC_SIGNAL__WEBRTC_SIGNAL_PAYLOAD__INIT;
            ack.version = PROTOCOL_VERSION;
            RmakerWebrtcSignal__FragmentInfo ack_frag = RMAKER_WEBRTC_SIGNAL__FRAGMENT_INFO__INIT;
            ack_frag.offset = s_frag.inbound_received;
            ack_frag.total_len = s_frag.inbound_total_len;
            ack.fragment = &ack_frag;
            size_t ack_len = rmaker_webrtc_signal__webrtc_signal_payload__get_packed_size(&ack);
            *outbuf = (uint8_t *)MEM_ALLOC_EXTRAM(ack_len);
            if (*outbuf) {
                rmaker_webrtc_signal__webrtc_signal_payload__pack(&ack, *outbuf);
                *outlen = ack_len;
            }
            ret = ESP_OK;
            goto out;
        }

        /* Reassembly complete — unpack the full message and process */
        ESP_LOGI(TAG, "Inbound reassembly complete: %lu bytes", (unsigned long)s_frag.inbound_total_len);
        msg = rmaker_webrtc_signal__webrtc_signal_payload__unpack(
            NULL, s_frag.inbound_total_len, s_frag.inbound_buf);
        free(s_frag.inbound_buf);
        s_frag.inbound_buf = NULL;
        s_frag.inbound_total_len = 0;
        s_frag.inbound_received = 0;

        if (!msg) {
            ESP_LOGE(TAG, "Failed to unpack reassembled message");
            ret = ESP_ERR_INVALID_ARG;
            goto out;
        }
    }

    /* Handle outbound fragment continuation (CLI requesting next chunk) */
    if (msg->fragment && msg->fragment->offset > 0 &&
        s_frag.outbound_buf && msg->fragment->offset < s_frag.outbound_total_len) {
        uint32_t offset = msg->fragment->offset;
        rmaker_webrtc_signal__webrtc_signal_payload__free_unpacked(msg, NULL);
        ret = send_outbound_fragment(offset, outbuf, outlen);
        goto out;
    }

    /* Version check */
    if (msg->version > PROTOCOL_VERSION) {
        ESP_LOGW(TAG, "Unsupported protocol version %u (max %d)", (unsigned)msg->version, PROTOCOL_VERSION);
        RmakerWebrtcSignal__WebrtcSignalPayload resp = RMAKER_WEBRTC_SIGNAL__WEBRTC_SIGNAL_PAYLOAD__INIT;
        resp.version = PROTOCOL_VERSION;
        RmakerWebrtcSignal__RespOffer resp_offer = RMAKER_WEBRTC_SIGNAL__RESP_OFFER__INIT;
        resp_offer.status = RMAKER_WEBRTC_SIGNAL__WEBRTC_SIGNAL_STATUS__Fail;
        resp.msg = RMAKER_WEBRTC_SIGNAL__WEBRTC_SIGNAL_MSG_TYPE__TypeRespOffer;
        resp.payload_case = RMAKER_WEBRTC_SIGNAL__WEBRTC_SIGNAL_PAYLOAD__PAYLOAD_RESP_OFFER;
        resp.resp_offer = &resp_offer;
        pack_response(&resp, outbuf, outlen);
        rmaker_webrtc_signal__webrtc_signal_payload__free_unpacked(msg, NULL);
        ret = ESP_OK;
        goto out;
    }

    RmakerWebrtcSignal__WebrtcSignalPayload resp = RMAKER_WEBRTC_SIGNAL__WEBRTC_SIGNAL_PAYLOAD__INIT;
    resp.version = PROTOCOL_VERSION;

    switch (msg->msg) {
    case RMAKER_WEBRTC_SIGNAL__WEBRTC_SIGNAL_MSG_TYPE__TypeCmdOffer:
        if (msg->cmd_offer) {
            handle_offer(msg->cmd_offer, &resp, outbuf, outlen);
        }
        break;

    case RMAKER_WEBRTC_SIGNAL__WEBRTC_SIGNAL_MSG_TYPE__TypeCmdPoll:
        if (msg->cmd_poll) {
            handle_poll(msg->cmd_poll, &resp, outbuf, outlen);
        }
        break;

    case RMAKER_WEBRTC_SIGNAL__WEBRTC_SIGNAL_MSG_TYPE__TypeCmdIceCandidate:
        if (msg->cmd_ice_candidate) {
            handle_ice(msg->cmd_ice_candidate, &resp, outbuf, outlen);
        }
        break;

    default:
        ESP_LOGW(TAG, "Unknown message type: %d", (int)msg->msg);
        break;
    }

    rmaker_webrtc_signal__webrtc_signal_payload__free_unpacked(msg, NULL);

out:
    xSemaphoreGive(s_frag_mutex);
    return ret;
}

static bool s_started_handler_registered;

static void attach_endpoint(void)
{
    esp_rmaker_error_t err = esp_rmaker_local_ctrl_add_endpoint(LOCAL_SIGNALING_ENDPOINT,
                                                                 local_signaling_handler, NULL);
    if (err == ESP_RMAKER_OK) {
        ESP_LOGI(TAG, "Local WebRTC signaling endpoint registered: %s", LOCAL_SIGNALING_ENDPOINT);
    } else if (err != ESP_RMAKER_INVALID_STATE) {
        /* INVALID_STATE: local control not running yet, the STARTED event attaches it */
        ESP_LOGW(TAG, "Failed to register endpoint '%s': %d", LOCAL_SIGNALING_ENDPOINT, (int)err);
    }
}

static void local_ctrl_started_handler(void *arg, osal_event_base_t event_base, int32_t event_id,
                                       void *event_data)
{
    attach_endpoint();
}

esp_err_t rmaker_local_signaling_init(void)
{
    if (!s_frag_mutex) {
        s_frag_mutex = xSemaphoreCreateMutex();
        if (!s_frag_mutex) return ESP_ERR_NO_MEM;
    }
    if (!s_session.mutex) {
        s_session.mutex = xSemaphoreCreateMutex();
        if (!s_session.mutex) return ESP_ERR_NO_MEM;
    }
    if (!s_inbound_queue) {
        s_inbound_queue = xQueueCreate(INBOUND_QUEUE_SIZE, sizeof(webrtc_message_t *));
        if (!s_inbound_queue) return ESP_ERR_NO_MEM;
    }

    /* Neo drops application endpoints when local control stops and only accepts
     * them while it runs, so (re)attach on every RMAKER_EVENT_LOCAL_CTRL_STARTED. */
    if (!s_started_handler_registered) {
        if (osal_event_handler_register(RMAKER_EVENT, RMAKER_EVENT_LOCAL_CTRL_STARTED,
                                        local_ctrl_started_handler, NULL) != OSAL_ERR_OK) {
            ESP_LOGE(TAG, "Failed to register local control started handler");
            return ESP_FAIL;
        }
        s_started_handler_registered = true;
    }

    /* Local control may already be running (enabled during node init) */
    attach_endpoint();
    return ESP_OK;
}
