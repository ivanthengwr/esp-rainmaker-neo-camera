/*
 * SPDX-FileCopyrightText: 2025 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>
#include <stdlib.h>
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"

#include <esp_work_queue.h>

#include "rmaker_signaling_mux.h"
#include "kvs_signaling.h"

static const char *TAG = "signaling_mux";

#define LOCAL_PEER_PREFIX       "local-"
#define LOCAL_PEER_PREFIX_LEN   6
#define LOCAL_RESPONSE_QUEUE_SIZE  8

/* Context for the mux signaling client */
typedef struct {
    /* The underlying KVS signaling client interface and its data handle */
    const webrtc_signaling_client_if_t *kvs_if;
    void *kvs_client_data;

    /* Stored callbacks from app_webrtc (registered via set_callbacks) */
    uint64_t cb_custom_data;
    WEBRTC_STATUS (*on_msg_received)(uint64_t, webrtc_message_t *);
    WEBRTC_STATUS (*on_signaling_state_changed)(uint64_t, webrtc_signaling_state_t);
    WEBRTC_STATUS (*on_error)(uint64_t, WEBRTC_STATUS, char *, uint32_t);

    /* Queue for collecting outbound messages destined for local peers */
    QueueHandle_t local_response_queue;
    SemaphoreHandle_t mutex;

    /* Tracks which peer is currently being processed by inject_offer_sync
     * or inject_local_message. Used by ICE interface calls to skip refresh
     * for local peers. Only valid during the synchronous on_msg_received call chain. */
    char active_peer_id[APP_WEBRTC_MAX_SIGNALING_CLIENT_ID_LEN + 1];
} mux_ctx_t;

static mux_ctx_t s_mux_ctx;

/* Check if a peer ID corresponds to a local peer */
static bool is_local_peer(const char *peer_id)
{
    return (peer_id != NULL && strncmp(peer_id, LOCAL_PEER_PREFIX, LOCAL_PEER_PREFIX_LEN) == 0);
}

/* Deep-copy a webrtc_message_t (caller must free the copy's payload) */
static esp_err_t copy_message(webrtc_message_t *dst, const webrtc_message_t *src)
{
    memcpy(dst, src, sizeof(webrtc_message_t));
    if (src->payload && src->payload_len > 0) {
        dst->payload = heap_caps_malloc_prefer(src->payload_len + 1, 2,
                MALLOC_CAP_DEFAULT | MALLOC_CAP_SPIRAM, MALLOC_CAP_DEFAULT | MALLOC_CAP_INTERNAL);
        if (!dst->payload) {
            return ESP_ERR_NO_MEM;
        }
        memcpy(dst->payload, src->payload, src->payload_len);
        dst->payload[src->payload_len] = '\0';
    } else {
        dst->payload = NULL;
        dst->payload_len = 0;
    }
    return ESP_OK;
}

/* ---- Signaling client interface implementation ---- */

static WEBRTC_STATUS mux_init(void *signaling_cfg, void **ppSignalingClient)
{
    /* Initialize the underlying KVS signaling client */
    if (s_mux_ctx.kvs_if && s_mux_ctx.kvs_if->init) {
        WEBRTC_STATUS status = s_mux_ctx.kvs_if->init(signaling_cfg, &s_mux_ctx.kvs_client_data);
        if (status != WEBRTC_STATUS_SUCCESS) {
            return status;
        }
    }
    *ppSignalingClient = &s_mux_ctx;
    return WEBRTC_STATUS_SUCCESS;
}

static WEBRTC_STATUS mux_connect(void *pSignalingClient)
{
    if (s_mux_ctx.kvs_if && s_mux_ctx.kvs_if->connect) {
        return s_mux_ctx.kvs_if->connect(s_mux_ctx.kvs_client_data);
    }
    return WEBRTC_STATUS_SUCCESS;
}

static WEBRTC_STATUS mux_disconnect(void *pSignalingClient)
{
    if (s_mux_ctx.kvs_if && s_mux_ctx.kvs_if->disconnect) {
        return s_mux_ctx.kvs_if->disconnect(s_mux_ctx.kvs_client_data);
    }
    return WEBRTC_STATUS_SUCCESS;
}

static WEBRTC_STATUS mux_send_message(void *pSignalingClient, webrtc_message_t *pMessage)
{
    if (pMessage == NULL) {
        return WEBRTC_STATUS_NULL_ARG;
    }

    /* Check if this message is destined for a local peer */
    if (is_local_peer(pMessage->peer_client_id)) {
        ESP_LOGI(TAG, "Queuing outbound message (type=%d) for local peer %s",
                 (int)pMessage->message_type, pMessage->peer_client_id);

        /* Queue ALL messages (answer + ICE) for the CLI to poll */
        webrtc_message_t *queued_msg = heap_caps_malloc_prefer(sizeof(webrtc_message_t), 2,
                MALLOC_CAP_DEFAULT | MALLOC_CAP_SPIRAM, MALLOC_CAP_DEFAULT | MALLOC_CAP_INTERNAL);
        if (!queued_msg) {
            return WEBRTC_STATUS_NOT_ENOUGH_MEMORY;
        }
        if (copy_message(queued_msg, pMessage) != ESP_OK) {
            free(queued_msg);
            return WEBRTC_STATUS_NOT_ENOUGH_MEMORY;
        }

        if (xQueueSend(s_mux_ctx.local_response_queue, &queued_msg, pdMS_TO_TICKS(1000)) != pdTRUE) {
            free(queued_msg->payload);
            free(queued_msg);
            return WEBRTC_STATUS_INTERNAL_ERROR;
        }
        return WEBRTC_STATUS_SUCCESS;
    }

    /* Not a local peer - forward to KVS signaling */
    if (s_mux_ctx.kvs_if && s_mux_ctx.kvs_if->send_message) {
        return s_mux_ctx.kvs_if->send_message(s_mux_ctx.kvs_client_data, pMessage);
    }
    return WEBRTC_STATUS_INVALID_OPERATION;
}

static WEBRTC_STATUS mux_free(void *pSignalingClient)
{
    if (s_mux_ctx.kvs_if && s_mux_ctx.kvs_if->free) {
        return s_mux_ctx.kvs_if->free(s_mux_ctx.kvs_client_data);
    }
    return WEBRTC_STATUS_SUCCESS;
}

static WEBRTC_STATUS mux_set_callbacks(void *pSignalingClient,
                                        uint64_t customData,
                                        WEBRTC_STATUS (*on_msg_received)(uint64_t, webrtc_message_t *),
                                        WEBRTC_STATUS (*on_signaling_state_changed)(uint64_t, webrtc_signaling_state_t),
                                        WEBRTC_STATUS (*on_error)(uint64_t, WEBRTC_STATUS, char *, uint32_t))
{
    /* Store the callbacks so we can invoke on_msg_received for local messages */
    s_mux_ctx.cb_custom_data = customData;
    s_mux_ctx.on_msg_received = on_msg_received;
    s_mux_ctx.on_signaling_state_changed = on_signaling_state_changed;
    s_mux_ctx.on_error = on_error;

    /* Also register with KVS so cloud messages still work */
    if (s_mux_ctx.kvs_if && s_mux_ctx.kvs_if->set_callbacks) {
        return s_mux_ctx.kvs_if->set_callbacks(s_mux_ctx.kvs_client_data, customData,
                                                on_msg_received, on_signaling_state_changed, on_error);
    }
    return WEBRTC_STATUS_SUCCESS;
}

static WEBRTC_STATUS mux_set_role_type(void *pSignalingClient, webrtc_channel_role_type_t role_type)
{
    if (s_mux_ctx.kvs_if && s_mux_ctx.kvs_if->set_role_type) {
        return s_mux_ctx.kvs_if->set_role_type(s_mux_ctx.kvs_client_data, role_type);
    }
    return WEBRTC_STATUS_SUCCESS;
}

static WEBRTC_STATUS mux_get_ice_servers(void *pSignalingClient, uint32_t *pIceConfigCount, void *pIceServersArray)
{
    if (s_mux_ctx.kvs_if && s_mux_ctx.kvs_if->get_ice_servers) {
        return s_mux_ctx.kvs_if->get_ice_servers(s_mux_ctx.kvs_client_data, pIceConfigCount, pIceServersArray);
    }
    if (pIceConfigCount) {
        *pIceConfigCount = 0;
    }
    return WEBRTC_STATUS_SUCCESS;
}

static WEBRTC_STATUS mux_get_ice_server_by_idx(void *pSignalingClient, int index, bool useTurn,
                                                uint8_t **data, int *len, bool *have_more)
{
    /* Local peers get ICE servers too. "Host candidates on LAN are sufficient"
     * proved false in the field: on a phone hotspot the viewer app's sockets are
     * bound to the phone's default network (cellular), so direct UDP between the
     * app and the camera never flows even though they share a subnet — locally
     * signaled sessions failed with ICE_NO_CONNECTED_CANDIDATE_PAIR while
     * cloud-signaled ones connected via TURN. Host pairs still have the highest
     * ICE priority, so a genuine LAN connects directly just as fast; STUN/TURN
     * only kicks in when host pairing is impossible. The KVS fetch is safe to
     * forward: index 0 returns the STUN URL immediately and TURN refresh runs
     * on the work queue (progressive ICE), so nothing here blocks — the old
     * 22s+ blocking-refresh concern no longer applies. Without a KVS client
     * (offline LAN-only), fall through to the host-only behavior below. */
    if (s_mux_ctx.kvs_if && s_mux_ctx.kvs_if->get_ice_server_by_idx) {
        if (is_local_peer(s_mux_ctx.active_peer_id)) {
            ESP_LOGI(TAG, "Local session (%s): fetching ICE servers for STUN/TURN fallback", s_mux_ctx.active_peer_id);
        }
        return s_mux_ctx.kvs_if->get_ice_server_by_idx(s_mux_ctx.kvs_client_data, index, useTurn, data, len, have_more);
    }
    if (have_more) {
        *have_more = false;
    }
    return WEBRTC_STATUS_SUCCESS;
}

static WEBRTC_STATUS mux_is_ice_refresh_needed(void *pSignalingClient, bool *refreshNeeded)
{
    if (is_local_peer(s_mux_ctx.active_peer_id)) {
        if (refreshNeeded) {
            *refreshNeeded = false;
        }
        return WEBRTC_STATUS_SUCCESS;
    }
    if (s_mux_ctx.kvs_if && s_mux_ctx.kvs_if->is_ice_refresh_needed) {
        return s_mux_ctx.kvs_if->is_ice_refresh_needed(s_mux_ctx.kvs_client_data, refreshNeeded);
    }
    if (refreshNeeded) {
        *refreshNeeded = false;
    }
    return WEBRTC_STATUS_SUCCESS;
}

static WEBRTC_STATUS mux_refresh_ice_configuration(void *pSignalingClient)
{
    if (is_local_peer(s_mux_ctx.active_peer_id)) {
        ESP_LOGI(TAG, "Local session: skipping ICE config refresh");
        return WEBRTC_STATUS_SUCCESS;
    }
    if (s_mux_ctx.kvs_if && s_mux_ctx.kvs_if->refresh_ice_configuration) {
        return s_mux_ctx.kvs_if->refresh_ice_configuration(s_mux_ctx.kvs_client_data);
    }
    return WEBRTC_STATUS_SUCCESS;
}

static WEBRTC_STATUS mux_set_ice_update_callback(void *pSignalingClient,
                                                   uint64_t customData,
                                                   WEBRTC_STATUS (*on_ice_servers_updated)(uint64_t, uint32_t))
{
    if (s_mux_ctx.kvs_if && s_mux_ctx.kvs_if->set_ice_update_callback) {
        return s_mux_ctx.kvs_if->set_ice_update_callback(s_mux_ctx.kvs_client_data, customData, on_ice_servers_updated);
    }
    return WEBRTC_STATUS_SUCCESS;
}

static WEBRTC_STATUS mux_get_state(void *pSignalingClient, webrtc_signaling_state_t *pState)
{
    if (s_mux_ctx.kvs_if && s_mux_ctx.kvs_if->get_state) {
        return s_mux_ctx.kvs_if->get_state(s_mux_ctx.kvs_client_data, pState);
    }
    return WEBRTC_STATUS_SUCCESS;
}

/* Static interface struct */
/* Not const: app_webrtc_config_t takes a non-const interface pointer, the type
 * kvs_signaling_client_if_get() returns. */
static webrtc_signaling_client_if_t s_mux_if = {
    .init = mux_init,
    .connect = mux_connect,
    .disconnect = mux_disconnect,
    .send_message = mux_send_message,
    .free = mux_free,
    .set_callbacks = mux_set_callbacks,
    .set_role_type = mux_set_role_type,
    .get_ice_servers = mux_get_ice_servers,
    .get_ice_server_by_idx = mux_get_ice_server_by_idx,
    .is_ice_refresh_needed = mux_is_ice_refresh_needed,
    .refresh_ice_configuration = mux_refresh_ice_configuration,
    .set_ice_update_callback = mux_set_ice_update_callback,
    .get_state = mux_get_state,
};

/* ---- ICE pre-warm ---- */

/* One-shot guard so pre-warm runs at most once per boot. */
static bool s_ice_prewarmed = false;

/* Work-queue task: warms the KVS ICE-server cache so the first viewer's offer
 * doesn't pay the cold GetIceServerConfig round-trip (~4.6 s, measured) inline
 * on the answer path. Runs with an empty active_peer_id (non-local), so the
 * real KVS refresh executes. */
static void prewarm_ice_task(void *priv_data)
{
    if (s_mux_ctx.kvs_if && s_mux_ctx.kvs_if->refresh_ice_configuration) {
        ESP_LOGI(TAG, "Pre-warming ICE server configuration");
        s_mux_ctx.kvs_if->refresh_ice_configuration(s_mux_ctx.kvs_client_data);
    }
}

void rmaker_signaling_mux_prewarm_ice(void)
{
    if (s_ice_prewarmed) {
        return;
    }
    if (!s_mux_ctx.kvs_if || !s_mux_ctx.kvs_if->refresh_ice_configuration) {
        return;
    }
    s_ice_prewarmed = true;
    /* Dispatch on the work queue so this never blocks the caller (the WebRTC
     * event thread). Best-effort: on enqueue failure, allow a later retry. */
    if (esp_work_queue_add_task(prewarm_ice_task, NULL) != ESP_OK) {
        s_ice_prewarmed = false;
        ESP_LOGW(TAG, "Failed to schedule ICE pre-warm; will retry on next signaling-connected event");
    }
}

/* ---- Public API ---- */

webrtc_signaling_client_if_t *rmaker_signaling_mux_if_get(void)
{
    /* Initialize the mux context if not already done */
    if (s_mux_ctx.local_response_queue == NULL) {
        s_mux_ctx.kvs_if = kvs_signaling_client_if_get();
        s_mux_ctx.local_response_queue = xQueueCreate(LOCAL_RESPONSE_QUEUE_SIZE, sizeof(webrtc_message_t *));
        s_mux_ctx.mutex = xSemaphoreCreateMutex();
        if (!s_mux_ctx.local_response_queue || !s_mux_ctx.mutex) {
            ESP_LOGE(TAG, "Failed to create local signaling queue/mutex");
            return NULL;
        }
        ESP_LOGI(TAG, "Signaling mux initialized (KVS + local)");
    }
    return &s_mux_if;
}

/* Called from esp_work_queue (16KB stack) to inject an offer into the WebRTC engine. */
void rmaker_signaling_mux_inject_offer_sync(const webrtc_message_t *offer)
{
    if (!offer) return;

    if (!s_mux_ctx.on_msg_received) {
        ESP_LOGE(TAG, "No message callback - WebRTC not initialized");
        return;
    }

    /* Store active peer ID so mux ICE interface calls can check if the
     * current session is local (and skip blocking ICE config refresh). */
    strncpy(s_mux_ctx.active_peer_id, offer->peer_client_id, APP_WEBRTC_MAX_SIGNALING_CLIENT_ID_LEN);
    s_mux_ctx.active_peer_id[APP_WEBRTC_MAX_SIGNALING_CLIENT_ID_LEN] = '\0';

    ESP_LOGI(TAG, "Injecting message synchronously (type=%d, peer=%s)",
             (int)offer->message_type, offer->peer_client_id);
    WEBRTC_STATUS status = s_mux_ctx.on_msg_received(s_mux_ctx.cb_custom_data,
                                                      (webrtc_message_t *)offer);
    s_mux_ctx.active_peer_id[0] = '\0';

    if (status != WEBRTC_STATUS_SUCCESS) {
        ESP_LOGE(TAG, "Failed to inject offer: 0x%08x", (unsigned)status);
    }
}

esp_err_t rmaker_signaling_mux_inject_local_message(
    const webrtc_message_t *incoming,
    webrtc_message_t *outgoing,
    uint32_t timeout_ms)
{
    if (!incoming || !outgoing) {
        return ESP_ERR_INVALID_ARG;
    }

    if (!s_mux_ctx.on_msg_received) {
        ESP_LOGE(TAG, "No message callback registered - WebRTC not initialized?");
        return ESP_ERR_INVALID_STATE;
    }

    /* Drain any stale messages from the local response queue */
    webrtc_message_t *stale = NULL;
    while (xQueueReceive(s_mux_ctx.local_response_queue, &stale, 0) == pdTRUE) {
        if (stale) {
            free(stale->payload);
            free(stale);
        }
    }

    /* Store active peer ID for ICE skip logic (same as inject_offer_sync) */
    strncpy(s_mux_ctx.active_peer_id, incoming->peer_client_id, APP_WEBRTC_MAX_SIGNALING_CLIENT_ID_LEN);
    s_mux_ctx.active_peer_id[APP_WEBRTC_MAX_SIGNALING_CLIENT_ID_LEN] = '\0';

    /* Inject the incoming message into the WebRTC engine */
    ESP_LOGI(TAG, "Injecting local message: type=%d, peer=%s",
             (int)incoming->message_type, incoming->peer_client_id);

    WEBRTC_STATUS status = s_mux_ctx.on_msg_received(s_mux_ctx.cb_custom_data,
                                                      (webrtc_message_t *)incoming);
    s_mux_ctx.active_peer_id[0] = '\0';
    if (status != WEBRTC_STATUS_SUCCESS) {
        ESP_LOGE(TAG, "Failed to inject message: 0x%08x", (unsigned)status);
        return ESP_FAIL;
    }

    /* Wait for the response from the WebRTC engine (routed to local queue by mux_send_message) */
    webrtc_message_t *response = NULL;
    if (xQueueReceive(s_mux_ctx.local_response_queue, &response, pdMS_TO_TICKS(timeout_ms)) != pdTRUE) {
        ESP_LOGW(TAG, "Timeout waiting for local response after %"PRIu32" ms", timeout_ms);
        return ESP_ERR_TIMEOUT;
    }

    /* Copy the response to the caller's buffer */
    memcpy(outgoing, response, sizeof(webrtc_message_t));
    /* Transfer ownership of payload pointer - don't free it */
    free(response);

    ESP_LOGI(TAG, "Got local response: type=%d, payload_len=%"PRIu32,
             (int)outgoing->message_type, outgoing->payload_len);
    return ESP_OK;
}

void rmaker_signaling_mux_flush_local_responses(void)
{
    if (!s_mux_ctx.local_response_queue) {
        return;
    }
    webrtc_message_t *stale = NULL;
    int count = 0;
    while (xQueueReceive(s_mux_ctx.local_response_queue, &stale, 0) == pdTRUE) {
        if (stale) {
            free(stale->payload);
            free(stale);
            count++;
        }
    }
    if (count > 0) {
        ESP_LOGI(TAG, "Flushed %d stale messages from local response queue", count);
    }
}

esp_err_t rmaker_signaling_mux_drain_local_response(
    webrtc_message_t *outgoing,
    uint32_t timeout_ms)
{
    if (!outgoing) {
        return ESP_ERR_INVALID_ARG;
    }

    webrtc_message_t *response = NULL;
    if (xQueueReceive(s_mux_ctx.local_response_queue, &response, pdMS_TO_TICKS(timeout_ms)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }

    memcpy(outgoing, response, sizeof(webrtc_message_t));
    free(response);
    return ESP_OK;
}
