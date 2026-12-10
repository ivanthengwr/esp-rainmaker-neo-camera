/*
 * SPDX-FileCopyrightText: 2025-2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "bsp/esp-bsp.h"
#include "lvgl.h"
#include "video_raw_sink.h"
#include "display_preview.h"
#include "app_ui.h"

static const char *TAG = "display_preview";

#define DISPLAY_W           BSP_LCD_H_RES   /* 240 */
#define DISPLAY_H           BSP_LCD_V_RES   /* 240 */

/* 4-6 fps was the old rate (every 4th frame at 15-25 fps). The PPA pass is now
 * the bus's, on this sink's task, so the encoder never waits for it either way. */
#define PREVIEW_FPS         6
#define PREVIEW_TASK_STACK  (6 * 1024)
#define PREVIEW_LOCK_MS     50

static video_raw_sink_handle_t s_sink;
static lv_obj_t *s_canvas;
static uint16_t *s_canvas_buf;
static bool s_attached = false;
static volatile bool s_visible = false;
static volatile bool s_paused = false;

/* The sink only runs while the canvas is on screen and live: a hidden or
 * frozen preview costs no PPA time and no camera-buffer loan. */
static void apply_gate(void)
{
    if (s_sink != NULL) {
        video_raw_sink_set_enabled(s_sink, s_visible && !s_paused);
    }
}

/* Converted-mode callback on the sink's own task: the frame is already a
 * 240x240 RGB565 centre crop, and the camera buffer was released before this
 * ran. The copy stays native little-endian RGB565, as LVGL 9 keeps it; the
 * ST7789 wants MSB-first, and esp_lvgl_port swaps the bytes at flush (the
 * BSP's swap_bytes, BSP_LCD_BIGENDIAN). */
static void on_preview_frame(const video_raw_frame_t *frame, void *user)
{
    (void) user;

    if (!s_visible || s_paused) {
        return;
    }
    if (frame->width != DISPLAY_W || frame->height != DISPLAY_H) {
        return;   /* Converter geometry disagrees with the canvas; nothing sane to draw. */
    }
    /* Never lv_refr_now() here: it blocks ~20 ms and starves the idle task.
     * Copy under the lock and let the LVGL task flush over SPI. */
    if (!bsp_display_lock(PREVIEW_LOCK_MS)) {
        return;   /* Display busy: drop this frame rather than stall the sink task. */
    }
    if (s_visible && !s_paused) {
        const uint16_t *src = (const uint16_t *) frame->buffer;
        const size_t px = (size_t) DISPLAY_W * DISPLAY_H;
        memcpy(s_canvas_buf, src, px * sizeof(uint16_t));
        lv_obj_invalidate(s_canvas);
    }
    bsp_display_unlock();
}

esp_err_t display_preview_attach(lv_obj_t *parent)
{
    if (s_attached) {
        return ESP_OK;
    }
    if (!parent) {
        return ESP_ERR_INVALID_ARG;
    }

    /* Canvas buffer in PSRAM. Start black. */
    size_t buf_size = (size_t) DISPLAY_W * DISPLAY_H * sizeof(uint16_t);
    s_canvas_buf = heap_caps_aligned_calloc(64, 1, buf_size, MALLOC_CAP_SPIRAM);
    if (!s_canvas_buf) {
        ESP_LOGE(TAG, "Failed to allocate canvas buffer (%d bytes)", (int) buf_size);
        return ESP_ERR_NO_MEM;
    }

    s_canvas = lv_canvas_create(parent);
    lv_obj_remove_style_all(s_canvas);
    lv_canvas_set_buffer(s_canvas, s_canvas_buf, DISPLAY_W, DISPLAY_H, LV_COLOR_FORMAT_RGB565);
    lv_obj_set_pos(s_canvas, 0, 0);
    lv_obj_set_size(s_canvas, DISPLAY_W, DISPLAY_H);
    lv_obj_clear_flag(s_canvas, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);

    /* The bus crops the camera frame to the canvas aspect (a centred square
     * here) and scales it with the PPA before calling on_preview_frame(). One
     * frame at a time, latest wins: a preview that falls behind should skip. */
    const video_raw_sink_config_t cfg = {
        .name        = "lcd-preview",
        .mode        = VIDEO_RAW_MODE_CONVERTED,
        .on_frame    = on_preview_frame,
        .task_stack  = PREVIEW_TASK_STACK,
        .queue_depth = 0,
        .overflow    = VIDEO_RAW_OVERFLOW_DROP_OLD,
        .fps_limit   = PREVIEW_FPS,
        .want_fourcc = VIDEO_FOURCC_RGB565,
        .want_width  = DISPLAY_W,
        .want_height = DISPLAY_H,
    };
    esp_err_t ret = video_raw_sink_register(&cfg, &s_sink);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Preview sink register failed: %s", esp_err_to_name(ret));
        s_sink = NULL;
        return ret;
    }

    s_attached = true;
    apply_gate();
    ESP_LOGI(TAG, "Preview canvas attached (%dx%d, raw sink at up to %d fps)",
             DISPLAY_W, DISPLAY_H, PREVIEW_FPS);
    return ESP_OK;
}

lv_obj_t *display_preview_get_canvas(void)
{
    return s_canvas;
}

void display_preview_set_visible(bool visible)
{
    s_visible = visible;
    apply_gate();
}

void display_preview_set_paused(bool paused)
{
    s_paused = paused;
    apply_gate();
}

void display_preview_set_streaming(bool active)
{
    app_ui_set_streaming(active);
}
