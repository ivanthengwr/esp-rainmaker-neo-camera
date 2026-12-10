/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_timer.h"

#include "agent_client.h"
#include "audio_out.h"
#include "video_capture.h"
#include "shutter_click_pcm.h"
#include "analyzer_flow.h"

static const char *TAG = "analyzer";

/* Internal-RAM stack size trimmed to ~2x the high-water mark measured after an
 * alert upload (these stacks are carved from the DMA-capable pool the SRTP AES path needs). */
#define FLOW_TASK_STACK     (8 * 1024)  /* internal RAM: HTTPS/NVS later run here */
#define FLOW_TASK_PRIO      (5)
#define SNAPSHOT_TIMEOUT_MS (1500)

static analyzer_config_t s_cfg;
static analyzer_event_cb_t s_cb = NULL;
static void *s_cb_ctx = NULL;
static SemaphoreHandle_t s_trigger = NULL;
static volatile analyzer_state_t s_state = ANALYZER_IDLE;
static analyzer_shot_t s_shot;
static uint32_t s_shot_count = 0;
static uint8_t *s_jpeg = NULL;
static size_t s_jpeg_len = 0;
static int64_t s_pending_press_us = 0;

static inline int32_t ms_since_press(int64_t t)
{
    return t ? (int32_t)((t - s_shot.t_press_us) / 1000) : -1;
}

static void set_state(analyzer_state_t st, const char *text)
{
    s_state = st;
    if (s_cb) {
        s_cb(st, &s_shot, text, s_cb_ctx);
    }
}

static void log_summary(void)
{
    ESP_LOGI(TAG, "shot#%" PRIu32 " %s jpeg=%uB %ux%u | click=%" PRId32 " jpeg=%" PRId32
             " upload=%" PRId32 " first_token=%" PRId32 " first_audio=%" PRId32 " total=%" PRId32 " ms in_tok=%d",
             s_shot.shot, s_shot.result == ESP_OK ? "OK" : esp_err_to_name(s_shot.result),
             (unsigned)s_shot.jpeg_bytes, s_shot.jpeg_w, s_shot.jpeg_h,
             ms_since_press(s_shot.t_click_us), ms_since_press(s_shot.t_jpeg_us),
             ms_since_press(s_shot.t_upload_us), ms_since_press(s_shot.t_first_token_us),
             ms_since_press(s_shot.t_first_audio_us), ms_since_press(s_shot.t_done_us),
             s_shot.input_tokens);
}

static esp_err_t stage_capture(void)
{
    set_state(ANALYZER_CAPTURING, NULL);

    if (s_cfg.play_shutter_sound) {
        /* Async: the click plays while the frame is being grabbed. */
        audio_out_play_clip(shutter_click_pcm, SHUTTER_CLICK_SAMPLES, false);
        s_shot.t_click_us = esp_timer_get_time();
    }

    if (s_jpeg) {
        video_capture_snapshot_free(s_jpeg);
        s_jpeg = NULL;
        s_jpeg_len = 0;
    }

    uint16_t w = 0, h = 0;
    esp_err_t ret = video_capture_get_snapshot_ex(&s_jpeg, &s_jpeg_len, s_cfg.jpeg_quality,
                                                  s_cfg.jpeg_width, s_cfg.jpeg_height,
                                                  SNAPSHOT_TIMEOUT_MS, &w, &h);
    if (ret != ESP_OK || !s_jpeg) {
        ESP_LOGE(TAG, "Snapshot failed: %s", esp_err_to_name(ret));
        return ret == ESP_OK ? ESP_FAIL : ret;
    }
    s_shot.t_jpeg_us = esp_timer_get_time();
    s_shot.jpeg_bytes = s_jpeg_len;
    s_shot.jpeg_w = w;
    s_shot.jpeg_h = h;
    return ESP_OK;
}

static void agent_on_stage(agent_stage_t stage, void *ctx)
{
    (void)ctx;
    switch (stage) {
    case AGENT_STAGE_CONNECTING: set_state(ANALYZER_CONNECTING, NULL); break;
    case AGENT_STAGE_UPLOADING:  set_state(ANALYZER_UPLOADING, NULL);  break;
    default:                     set_state(ANALYZER_WAITING, NULL);    break;
    }
}

static void agent_on_delta(const char *text, void *ctx)
{
    (void)ctx;
    if (s_shot.t_first_token_us == 0) {
        s_shot.t_first_token_us = esp_timer_get_time();
    }
    set_state(ANALYZER_REPLYING, text);
}

static void agent_on_final(const char *text, void *ctx)
{
    (void)ctx;
    ESP_LOGI(TAG, "reply: %.200s", text ? text : "");
    set_state(ANALYZER_REPLYING, text);
}

/* Upload the snapshot and stream the description back. */
static esp_err_t stage_ask_agent(void)
{
    const agent_callbacks_t cb = {
        .on_stage = agent_on_stage,
        .on_delta = agent_on_delta,
        .on_final = agent_on_final,
    };
    agent_timing_t t = {0};
    esp_err_t ret = agent_client_analyze(s_jpeg, s_jpeg_len, &cb, &t);
    if (ret == ESP_OK) {
        /* Timings come back relative to the network call; rebase on the press. */
        int64_t base = s_shot.t_jpeg_us;
        s_shot.t_upload_us = base + t.uploaded_us;
        s_shot.input_tokens = t.input_tokens;
    }
    return ret;
}

static void flow_task(void *arg)
{
    while (1) {
        if (xSemaphoreTake(s_trigger, portMAX_DELAY) != pdTRUE) {
            continue;
        }

        memset(&s_shot, 0, sizeof(s_shot));
        s_shot.shot = ++s_shot_count;
        s_shot.t_press_us = s_pending_press_us ? s_pending_press_us : esp_timer_get_time();

        esp_err_t ret = stage_capture();
        if (ret == ESP_OK) {
            ret = stage_ask_agent();
        }

        s_shot.t_done_us = esp_timer_get_time();
        s_shot.result = ret;
        log_summary();
        if (ret == ESP_OK) {
            set_state(ANALYZER_DONE, NULL);
        } else {
            set_state(ANALYZER_ERROR, esp_err_to_name(ret));
        }
        s_state = ANALYZER_IDLE;
    }
}

esp_err_t analyzer_flow_init(const analyzer_config_t *cfg)
{
    if (s_trigger) {
        return ESP_OK;
    }
    if (cfg) {
        s_cfg = *cfg;
    } else {
        analyzer_config_t def = ANALYZER_CONFIG_DEFAULT();
        s_cfg = def;
    }
    s_trigger = xSemaphoreCreateBinary();
    if (!s_trigger) {
        return ESP_ERR_NO_MEM;
    }
    if (xTaskCreate(flow_task, "analyzer", FLOW_TASK_STACK, NULL, FLOW_TASK_PRIO, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "Ready: jpeg %ux%u q%u, shutter sound %s", s_cfg.jpeg_width, s_cfg.jpeg_height,
             s_cfg.jpeg_quality, s_cfg.play_shutter_sound ? "on" : "off");
    return ESP_OK;
}

void analyzer_flow_set_event_handler(analyzer_event_cb_t cb, void *ctx)
{
    s_cb_ctx = ctx;
    s_cb = cb;
}

esp_err_t analyzer_flow_trigger(int64_t t_press_us)
{
    if (!s_trigger) {
        return ESP_ERR_INVALID_STATE;
    }
    if (s_state != ANALYZER_IDLE) {
        ESP_LOGW(TAG, "Shot in progress (state %d), press ignored", s_state);
        return ESP_ERR_INVALID_STATE;
    }
    s_pending_press_us = t_press_us;
    xSemaphoreGive(s_trigger);
    return ESP_OK;
}

analyzer_state_t analyzer_flow_get_state(void)
{
    return s_state;
}

const uint8_t *analyzer_flow_last_jpeg(size_t *len)
{
    if (len) {
        *len = s_jpeg_len;
    }
    return s_jpeg;
}
