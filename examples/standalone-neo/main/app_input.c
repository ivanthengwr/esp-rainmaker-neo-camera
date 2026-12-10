/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>
#include <strings.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "bsp/esp-bsp.h"
#include "iot_button.h"
#include "iot_knob.h"

#include "app_input.h"

static const char *TAG = "app_input";

#define INPUT_QUEUE_DEPTH   16
/* Internal-RAM stack size trimmed to ~2x the high-water mark measured after an
 * alert upload (these stacks are carved from the DMA-capable pool the SRTP AES path needs). */
#define INPUT_TASK_STACK    (4 * 1024)   /* internal RAM; handlers may touch NVS/flash */
#define INPUT_TASK_PRIO     (6)

static QueueHandle_t s_queue = NULL;
static button_handle_t s_btns[BSP_BUTTON_NUM];
static app_input_cb_t s_cb = NULL;
static void *s_cb_ctx = NULL;
static bool s_initialized = false;

static const char *s_names[APP_INPUT_EVENT_MAX] = {
    [APP_INPUT_SHUTTER]      = "SHUTTER",
    [APP_INPUT_SHUTTER_LONG] = "SHUTTER_LONG",
    [APP_INPUT_BACK]         = "BACK",
    [APP_INPUT_TALK_DOWN]    = "TALK_DOWN",
    [APP_INPUT_TALK_UP]      = "TALK_UP",
    [APP_INPUT_AUX]          = "AUX",
    [APP_INPUT_KNOB_CW]      = "KNOB_CW",
    [APP_INPUT_KNOB_CCW]     = "KNOB_CCW",
};

const char *app_input_event_name(app_input_event_t event)
{
    return (event < APP_INPUT_EVENT_MAX && s_names[event]) ? s_names[event] : "?";
}

/* Runs in the button / knob timer context: only stamp and enqueue. */
static void post_event(app_input_event_t event)
{
    app_input_msg_t msg = {
        .event = event,
        .timestamp_us = esp_timer_get_time(),
    };
    if (xQueueSend(s_queue, &msg, 0) != pdTRUE) {
        ESP_LOGW(TAG, "Input queue full, dropped %s", app_input_event_name(event));
    }
}

static void button_cb(void *arg, void *data)
{
    post_event((app_input_event_t)(intptr_t)data);
}

static void knob_cb(void *arg, void *data)
{
    post_event((app_input_event_t)(intptr_t)data);
}

static void input_task(void *arg)
{
    app_input_msg_t msg;
    while (1) {
        if (xQueueReceive(s_queue, &msg, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        /* One line per physical event. Cheap, and the only way to tell a dead
         * button from a dead network when "nothing happens" on the screen. */
        ESP_LOGI(TAG, "%s", app_input_event_name(msg.event));
        if (s_cb) {
            s_cb(&msg, s_cb_ctx);
        }
    }
}

static esp_err_t register_button(bsp_button_t idx, button_event_t bev, app_input_event_t aev)
{
    return iot_button_register_cb(s_btns[idx], bev, NULL, button_cb, (void *)(intptr_t)aev);
}

esp_err_t app_input_init(void)
{
    if (s_initialized) {
        return ESP_OK;
    }

    s_queue = xQueueCreate(INPUT_QUEUE_DEPTH, sizeof(app_input_msg_t));
    if (!s_queue) {
        return ESP_ERR_NO_MEM;
    }

    int created = 0;
    esp_err_t ret = bsp_iot_button_create(s_btns, &created, BSP_BUTTON_NUM);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Button create failed after %d buttons: %s", created, esp_err_to_name(ret));
        return ret;
    }

    /* Encoder push = shutter. PRESS_DOWN fires immediately on contact; the
     * long-press start (default 1.5 s in the button component) is exposed
     * separately for hold gestures. */
    register_button(BSP_BUTTON_ED, BUTTON_PRESS_DOWN, APP_INPUT_SHUTTER);
    register_button(BSP_BUTTON_ED, BUTTON_LONG_PRESS_START, APP_INPUT_SHUTTER_LONG);
    /* Button 1: back / menu on release so a long-press can be added later. */
    register_button(BSP_BUTTON_1, BUTTON_PRESS_UP, APP_INPUT_BACK);
    /* Button 2: talk. app_main reads a tap as the mic switch, a hold as push-to-talk. */
    register_button(BSP_BUTTON_2, BUTTON_PRESS_DOWN, APP_INPUT_TALK_DOWN);
    register_button(BSP_BUTTON_2, BUTTON_PRESS_UP, APP_INPUT_TALK_UP);
    /* Button 3: spare. */
    register_button(BSP_BUTTON_3, BUTTON_PRESS_DOWN, APP_INPUT_AUX);

    ret = bsp_knob_init();
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "Knob init failed: %s (rotation disabled)", esp_err_to_name(ret));
    } else {
        bsp_knob_register_cb(KNOB_RIGHT, knob_cb, (void *)(intptr_t)APP_INPUT_KNOB_CW);
        bsp_knob_register_cb(KNOB_LEFT, knob_cb, (void *)(intptr_t)APP_INPUT_KNOB_CCW);
    }

    if (xTaskCreate(input_task, "app_input", INPUT_TASK_STACK, NULL, INPUT_TASK_PRIO, NULL) != pdPASS) {
        ESP_LOGE(TAG, "Failed to create input task");
        return ESP_ERR_NO_MEM;
    }

    s_initialized = true;
    ESP_LOGI(TAG, "Controls ready: shutter=GPIO%d back=GPIO%d talk=GPIO%d aux=GPIO%d knob=GPIO%d/%d",
             BSP_BUTTON_ENCODER, BSP_BUTTON_NUM1, BSP_BUTTON_NUM2, BSP_BUTTON_NUM3, BSP_KNOB_A, BSP_KNOB_B);
    return ESP_OK;
}

esp_err_t app_input_inject(app_input_event_t event)
{
    if (!s_queue || event >= APP_INPUT_EVENT_MAX) {
        return ESP_ERR_INVALID_ARG;
    }
    post_event(event);
    return ESP_OK;
}

app_input_event_t app_input_event_from_name(const char *name)
{
    if (!name) {
        return APP_INPUT_EVENT_MAX;
    }
    static const struct { const char *n; app_input_event_t e; } map[] = {
        { "shutter", APP_INPUT_SHUTTER }, { "long", APP_INPUT_SHUTTER_LONG },
        { "back", APP_INPUT_BACK }, { "talk_down", APP_INPUT_TALK_DOWN },
        { "talk_up", APP_INPUT_TALK_UP }, { "aux", APP_INPUT_AUX },
        { "cw", APP_INPUT_KNOB_CW }, { "ccw", APP_INPUT_KNOB_CCW },
    };
    for (size_t i = 0; i < sizeof(map) / sizeof(map[0]); i++) {
        if (strcasecmp(name, map[i].n) == 0) {
            return map[i].e;
        }
    }
    return APP_INPUT_EVENT_MAX;
}

void app_input_set_handler(app_input_cb_t cb, void *ctx)
{
    s_cb_ctx = ctx;
    s_cb = cb;
}
