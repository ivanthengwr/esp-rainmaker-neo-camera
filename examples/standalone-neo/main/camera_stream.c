/*
 * SPDX-FileCopyrightText: 2025 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
#include "camera_stream.h"
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/idf_additions.h"
#include "freertos/projdefs.h"
#include "main.h"
#include "media_stream.h"
#include "display_preview.h"
#include "gesture_detect.h"
#include "video_capture.h"
#include "video_player.h"

#define TAG     "CAMERA_STREAM"

#define WEBRTC_QUEUE_DEPTH      8   /* frames buffered for WebRTC sender (was 3) */
#define FRAME_STATS_INTERVAL_US (30 * 1000 * 1000)  /* log stats every 30s */

static QueueHandle_t webrtc_queue_handle      = NULL;
static QueueHandle_t capture_mode_queue       = NULL;
static media_stream_video_capture_t *camera_video_capture = NULL;
static capture_mode_t capture_mode            = LIVE_MODE;
static SemaphoreHandle_t webrtc_queue_mutex   = NULL;

/* Frame statistics (#Q2) */
static uint32_t s_frames_captured = 0;
static uint32_t s_frames_queued   = 0;
static uint32_t s_frames_dropped  = 0;
static uint64_t s_stats_last_log  = 0;

void camera_stream_set_mode(capture_mode_t mode)
{
    if (!capture_mode_queue) {
        ESP_LOGE(TAG, "camera_stream task not created!");
        return;
    }

    ESP_LOGI(TAG, "Capture Mode: %d", mode);
    xQueueOverwrite(capture_mode_queue, &mode);
}

static void video_frame_free(video_frame_t *frame)
{
    if (frame) {
        free(frame->buffer);
        free(frame);
        frame = NULL;
    }
}

static esp_err_t get_frame(video_capture_handle_t handle, video_frame_t **frame, uint32_t timeout_ms)
{
    if (!camera_video_capture) {
        ESP_LOGE(TAG, "Camera video capture is not initialized");
        vTaskDelay(pdMS_TO_TICKS(20));
        return ESP_ERR_INVALID_STATE;
    }

    return camera_video_capture->get_frame(handle, frame, timeout_ms);
}

static esp_err_t release_frame(video_capture_handle_t handle, video_frame_t *frame)
{
    return camera_video_capture->release_frame(handle, frame);
}

/* The queue mutex is created by whoever needs it first. It used to be created at the
 * top of camera_stream_task(), but a viewer that reconnects straight after a reboot
 * reaches webrtc_capture_init() first (17 s after boot, before the stream
 * task had run) and took a NULL semaphore - an assert in xQueueSemaphoreTake and a
 * second reboot. A pointer store is atomic; both callers run before any frame flows. */
static void webrtc_queue_mutex_ensure(void)
{
    if (webrtc_queue_mutex == NULL) {
        webrtc_queue_mutex = xSemaphoreCreateMutex();
    }
}

void camera_stream_task(void *pvParameters)
{
    (void) pvParameters; /* Unused parameter */
    webrtc_queue_mutex_ensure();
    capture_mode_queue = xQueueCreate(1, sizeof(capture_mode_t));
    assert(webrtc_queue_mutex != NULL);
    assert(capture_mode_queue != NULL);

    video_frame_t *video_frame = NULL;
    video_capture_handle_t video_capture_handle = NULL;
    uint64_t last_frame_time;

    camera_video_capture = media_stream_get_video_capture_if();

    if (!camera_video_capture) {
        ESP_LOGE(TAG, "Could not get camera");
        return;
    }

    ESP_LOGD(TAG, "Rmaker Camera video thread started");
    ESP_LOGD(TAG, "Initializing camera video capture");

    /* 720p15. 1080p20 overran the P4↔companion-Wi-Fi (ESP-Hosted) link (~71%
     * of packets dropped host→slave), so the viewer decoded <1 fps. 640x480@15
     * proved the link carries a fitted stream cleanly (H2S fail 0); 720p15
     * raises resolution while the encoder's qp bounds and the now-wired
     * WebRTC/TWCC adaptive path (set_bitrate/get_bitrate below) keep the
     * bitrate within the link budget and trim it under congestion. */
    video_capture_config_t video_config = {
        .codec = VIDEO_CODEC_H264,
        .resolution = {
            .width  = 1280,
            .height = 720,
            .fps    = 15,
        },
        .quality         = 80,
        .bitrate         = 500,
        /* The LCD preview is a raw-frame sink of its own (display_preview.c);
         * nothing hooks the encoder's frame path here any more. */
        .codec_specific  = NULL,
    };

    if (camera_video_capture->init(&video_config, &video_capture_handle) != ESP_OK ||
        camera_video_capture->start(video_capture_handle) != ESP_OK) {
        ESP_LOGE(TAG, "Failed to initialize video capture - falling back to samples");
        camera_video_capture = NULL;
    }

    last_frame_time = esp_timer_get_time();

    while (true) {
        bool frame_available = false;

        xQueueReceive(capture_mode_queue, &capture_mode, 1);

        if (get_frame(video_capture_handle, &video_frame, 0) == ESP_OK && video_frame != NULL) {
            frame_available = true;
        }

        if (!frame_available) {
            continue;
        }

        if (video_frame != NULL) {
            s_frames_captured++;

            xSemaphoreTake(webrtc_queue_mutex, portMAX_DELAY);
            if (webrtc_queue_handle && uxQueueSpacesAvailable(webrtc_queue_handle) > 0) {
                video_frame_t frame_copy;
                memcpy(&frame_copy, video_frame, sizeof(video_frame_t));
                frame_copy.buffer = heap_caps_malloc_prefer(frame_copy.len, 2,
                                                            MALLOC_CAP_SPIRAM, MALLOC_CAP_INTERNAL);
                if (frame_copy.buffer) {
                    memcpy(frame_copy.buffer, video_frame->buffer, frame_copy.len);
                    xQueueSend(webrtc_queue_handle, &frame_copy, 0);
                    s_frames_queued++;
                } else {
                    /* Allocation failed (heap exhausted) — drop the frame
                     * rather than queueing a NULL buffer that the consumer
                     * would crash on. */
                    s_frames_dropped++;
                }
            } else {
                s_frames_dropped++;
            }
            xSemaphoreGive(webrtc_queue_mutex);

            release_frame(video_capture_handle, video_frame);

            last_frame_time = esp_timer_get_time();
            video_frame = NULL;

            /* Periodic stats logging (#Q2) — only when streaming active */
            if (webrtc_queue_handle && (last_frame_time - s_stats_last_log > FRAME_STATS_INTERVAL_US)) {
                uint32_t elapsed_s = (uint32_t)((last_frame_time - s_stats_last_log) / 1000000);
                if (elapsed_s > 0) {
                    ESP_LOGI(TAG, "Stats (%lus): captured=%lu (%lu fps), queued=%lu, dropped=%lu (%lu%%)",
                             (unsigned long)elapsed_s,
                             (unsigned long)s_frames_captured,
                             (unsigned long)(s_frames_captured / elapsed_s),
                             (unsigned long)s_frames_queued,
                             (unsigned long)s_frames_dropped,
                             s_frames_captured > 0 ? (unsigned long)(s_frames_dropped * 100 / s_frames_captured) : 0UL);
                }
                s_frames_captured = 0;
                s_frames_queued = 0;
                s_frames_dropped = 0;
                s_stats_last_log = last_frame_time;
            }
        }
    }

    /* Release camera frame if used */
    if (video_frame != NULL) {
        release_frame(video_capture_handle, video_frame);
        video_frame = NULL;
    }

    /* Cleanup */
    if (camera_video_capture != NULL && video_capture_handle != NULL) {
        camera_video_capture->stop(video_capture_handle);
        camera_video_capture->deinit(video_capture_handle);
        video_capture_handle = NULL;
    }

    ESP_LOGD(TAG, "Rmaker camera video thread stoped");
}

static int webrtc_capture_handle_dummy = 1;

/* Drain any queued frames and free their heap buffers. Caller must hold
 * webrtc_queue_mutex. */
static void drain_webrtc_queue_locked(void)
{
    if (!webrtc_queue_handle) return;
    video_frame_t entry;
    while (xQueueReceive(webrtc_queue_handle, &entry, 0) == pdTRUE) {
        if (entry.buffer) {
            heap_caps_free(entry.buffer);
        }
    }
}

static esp_err_t webrtc_capture_init(video_capture_config_t *config, video_capture_handle_t *handle)
{
    /* Create the queue once and keep it persistent across start/stop cycles.
     * Previously the queue was created in start() and vQueueDeleted() in stop(),
     * which (a) leaked the heap buffer of every queued frame on each stop and
     * (b) raced with consumer / producer tasks still touching the handle. */
    webrtc_queue_mutex_ensure();
    if (webrtc_queue_mutex == NULL) {
        return ESP_ERR_NO_MEM;
    }
    xSemaphoreTake(webrtc_queue_mutex, portMAX_DELAY);
    if (!webrtc_queue_handle) {
        webrtc_queue_handle = xQueueCreate(WEBRTC_QUEUE_DEPTH, sizeof(video_frame_t));
    }
    esp_err_t res = (webrtc_queue_handle != NULL) ? ESP_OK : ESP_ERR_NO_MEM;
    xSemaphoreGive(webrtc_queue_mutex);

    if (handle != NULL) {
        *handle = (video_capture_handle_t)&webrtc_capture_handle_dummy;
    }
    return res;
}

static esp_err_t webrtc_capture_start(video_capture_handle_t handle)
{
    xSemaphoreTake(webrtc_queue_mutex, portMAX_DELAY);
    if (!webrtc_queue_handle) {
        webrtc_queue_handle = xQueueCreate(WEBRTC_QUEUE_DEPTH, sizeof(video_frame_t));
    } else {
        /* Clean slate for the new session — free any stale frames sitting in
         * the queue from a previous session. */
        drain_webrtc_queue_locked();
    }
    esp_err_t res = (webrtc_queue_handle != NULL) ? ESP_OK : ESP_ERR_NO_MEM;
    xSemaphoreGive(webrtc_queue_mutex);

    display_preview_set_streaming(true);
    gesture_detect_set_streaming(true);
    return res;
}

static esp_err_t webrtc_capture_stop(video_capture_handle_t handle)
{
    xSemaphoreTake(webrtc_queue_mutex, portMAX_DELAY);
    /* Drain + free heap buffers, but keep the queue itself alive so that
     * any consumer task currently blocked in xQueueReceive() doesn't
     * dereference a freed queue handle. */
    drain_webrtc_queue_locked();
    xSemaphoreGive(webrtc_queue_mutex);

    display_preview_set_streaming(false);
    gesture_detect_set_streaming(false);
    camera_stream_set_mode(LIVE_MODE);
    return ESP_OK;
}

static esp_err_t webrtc_capture_deinit(video_capture_handle_t handle)
{
    return ESP_OK;
}

/* Hardware H.264 encoder runtime bitrate control (implemented in the
 * media_stream component; declared here to avoid pulling its private src
 * header). Bitrate is in bits/sec and the encoder clamps to its own
 * [500 kbps, 2 Mbps] range. */
extern esp_err_t esp_h264_hw_enc_set_bitrate(uint32_t bitrate_bps);
extern uint32_t esp_h264_hw_enc_get_bitrate(void);

/* Apply a WebRTC/TWCC congestion-control bitrate target (kbps) to the encoder.
 * Previously a no-op, which silently discarded the phone's packet-loss
 * feedback — the encoder kept flooding a link it was overrunning. The
 * send-duration heuristic (video_rate_ctrl) can't see host→slave drops, so
 * this TWCC-driven path is what actually reacts to real end-to-end loss. */
static esp_err_t webrtc_capture_set_bitrate(video_capture_handle_t handle, uint32_t bitrate_kbps)
{
    (void)handle;
    return esp_h264_hw_enc_set_bitrate(bitrate_kbps * 1000);
}

/* Report the encoder's current target bitrate (kbps) so the TWCC controller
 * can step from the real value. */
static esp_err_t webrtc_capture_get_bitrate(video_capture_handle_t handle, uint32_t *bitrate_kbps)
{
    (void)handle;
    if (!bitrate_kbps) {
        return ESP_ERR_INVALID_ARG;
    }
    *bitrate_kbps = esp_h264_hw_enc_get_bitrate() / 1000;
    return ESP_OK;
}

static esp_err_t webrtc_capture_get_frame(video_capture_handle_t handle, video_frame_t **frame, uint32_t timeout_ms)
{
    if (webrtc_queue_handle == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    *frame = malloc(sizeof(video_frame_t));
    if (xQueueReceive(webrtc_queue_handle, *frame, pdMS_TO_TICKS(100)) == pdTRUE) {
        return ESP_OK;
    } else {
        free(*frame);
        *frame = NULL;
        return ESP_ERR_NOT_FOUND;
    }
}

static esp_err_t webrtc_capture_release_frame(video_capture_handle_t handle, video_frame_t *frame)
{
    video_frame_free(frame);
    return ESP_OK;
}

static media_stream_video_capture_t webrtc_video_capture = {
    .set_bitrate       = webrtc_capture_set_bitrate,
    .get_bitrate       = webrtc_capture_get_bitrate,
    .get_frame         = webrtc_capture_get_frame,
    .init              = webrtc_capture_init,
    .release_frame     = webrtc_capture_release_frame,
    .deinit            = webrtc_capture_deinit,
    .start             = webrtc_capture_start,
    .stop              = webrtc_capture_stop,
};

media_stream_video_capture_t *camera_stream_get_video_capture(void)
{
    return &webrtc_video_capture;
}
