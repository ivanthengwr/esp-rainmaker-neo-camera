/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>
#include <stdio.h>
#include <ctype.h>
#include <sys/time.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "osal_timesync.h"
#include "video_capture.h"
#include "audio_out.h"
#include "agent_client.h"
#include "gesture_detect.h"
#include "gesture_flow.h"

static const char *TAG = "gesture_flow";

/* Internal-RAM stack size trimmed to ~2x the high-water mark measured after an
 * alert upload (these stacks are carved from the DMA-capable pool the SRTP AES path needs). */
#define FLOW_TASK_STACK     (8 * 1024)     /* internal RAM: HTTPS + WebSocket to the agent */
#define FLOW_TASK_PRIO      5
#define FLOW_JPEG_QUALITY   80              /* the trigger frame, 640x360: ~35 KB */
#define SIM_SNAP_TIMEOUT_MS 1500
#define IMAGE_SLOTS         2               /* JPEGs kept in RAM for det.photo */

typedef struct {
    char     id[GESTURE_ALERT_ID_MAX];
    uint8_t *jpeg;
    size_t   len;
} image_slot_t;

static SemaphoreHandle_t s_lock;            /* alerts, images, pending */
static SemaphoreHandle_t s_kick;
static gesture_flow_event_cb_t s_event_cb;
static void *s_event_ctx;
static gesture_flow_change_cb_t s_change_cb;
static void *s_change_ctx;
static bool s_detector_ok;
static volatile bool s_busy;

/* Trigger handed from the detector (or the console) to the flow task. */
static struct {
    bool     valid;
    uint8_t *jpeg;
    size_t   len;
    uint16_t w, h;
    char     gesture[16];
    float    score;
    int64_t  t_trigger_us;
} s_pending;

static gesture_alert_t s_alerts[GESTURE_ALERT_HISTORY];   /* ring, newest at s_alert_head-1 */
static int s_alert_head, s_alert_count;
static image_slot_t s_images[IMAGE_SLOTS];
static int s_image_next;

/* ---- helpers ---------------------------------------------------------------- */

static void make_id(char *out, size_t n, int64_t *ts_ms)
{
    uint64_t key = (uint64_t)(esp_timer_get_time() / 1000);
    *ts_ms = 0;
    if (osal_timesync_is_synced()) {
        struct timeval tv;
        gettimeofday(&tv, NULL);
        key = (uint64_t)tv.tv_sec * 1000 + tv.tv_usec / 1000;
        *ts_ms = (int64_t)key;
    }
    snprintf(out, n, "%013llu", (unsigned long long)key);
}

/* The text travels inside a device param the Neo reporter embeds unescaped
 * and inside JSON events: no quotes, backslashes or control
 * characters, and never cut inside a UTF-8 sequence. */
static void sanitise(char *dst, size_t cap, const char *src)
{
    size_t o = 0;
    if (!src) {
        dst[0] = '\0';
        return;
    }
    for (const unsigned char *p = (const unsigned char *)src; *p && o + 1 < cap; p++) {
        unsigned char c = *p;
        if (c == '"') c = '\'';
        else if (c == '\\') c = '/';
        else if (c < 0x20 || c == 0x7F) c = ' ';
        dst[o++] = (char)c;
    }
    /* Back off a truncated multibyte character. */
    while (o > 0 && ((unsigned char)dst[o - 1] & 0xC0) == 0x80) {
        o--;
    }
    if (o > 0 && ((unsigned char)dst[o - 1] & 0xC0) == 0xC0) {
        o--;
    }
    /* Collapse double spaces left by newlines. */
    size_t w = 0;
    for (size_t r = 0; r < o; r++) {
        if (dst[r] == ' ' && w > 0 && dst[w - 1] == ' ') {
            continue;
        }
        dst[w++] = dst[r];
    }
    while (w > 0 && dst[w - 1] == ' ') {
        w--;
    }
    dst[w] = '\0';
}

static void lower_copy(char *dst, size_t n, const char *src)
{
    size_t i = 0;
    for (; src && src[i] && i + 1 < n; i++) {
        dst[i] = (char)tolower((unsigned char)src[i]);
    }
    dst[i] = '\0';
}

static void keep_image(const char *id, uint8_t *jpeg, size_t len)
{
    image_slot_t *slot = &s_images[s_image_next];
    s_image_next = (s_image_next + 1) % IMAGE_SLOTS;
    free(slot->jpeg);
    slot->jpeg = jpeg;
    slot->len = len;
    strlcpy(slot->id, id, sizeof(slot->id));
}

static gesture_alert_t *push_alert(void)
{
    gesture_alert_t *a = &s_alerts[s_alert_head];
    s_alert_head = (s_alert_head + 1) % GESTURE_ALERT_HISTORY;
    if (s_alert_count < GESTURE_ALERT_HISTORY) {
        s_alert_count++;
    }
    memset(a, 0, sizeof(*a));
    return a;
}

static void emit(gesture_flow_stage_t stage, const gesture_alert_t *alert)
{
    if (s_event_cb) {
        s_event_cb(stage, alert, s_event_ctx);
    }
}

/* Short two-note chime: the camera acknowledges the gesture at once, before
 * the analysis (which takes seconds) comes back. */
static void chime(void)
{
    if (!audio_out_available()) {
        return;
    }
    audio_out_play_tone(880, 70, 6000, true);
    audio_out_play_tone(1175, 110, 6000, false);
}

/* ---- the flow ---------------------------------------------------------------- */

/* The alert lives in the ring that det.alerts / det.status copy from any
 * task: build the text aside and swap it in under the lock. */
static void set_text(gesture_alert_t *a, const char *src)
{
    char tmp[GESTURE_ALERT_TEXT_MAX];
    sanitise(tmp, sizeof(tmp), src);
    xSemaphoreTake(s_lock, portMAX_DELAY);
    memcpy(a->text, tmp, sizeof(a->text));
    xSemaphoreGive(s_lock);
}

static void on_delta(const char *text_so_far, void *ctx)
{
    gesture_alert_t *a = (gesture_alert_t *)ctx;
    static int64_t s_last_emit_us;
    int64_t now = esp_timer_get_time();
    /* Stream the first words to the listeners, at most ~3 updates a second. */
    if (now - s_last_emit_us < 300000 && a->text[0]) {
        return;
    }
    s_last_emit_us = now;
    set_text(a, text_so_far);
    emit(GESTURE_FLOW_ANALYZING, a);
}

static void on_final(const char *text, void *ctx)
{
    set_text((gesture_alert_t *)ctx, text);
}

static void run_flow(void)
{
    /* Take the pending trigger. */
    xSemaphoreTake(s_lock, portMAX_DELAY);
    uint8_t *jpeg = s_pending.jpeg;
    size_t len = s_pending.len;
    uint16_t w = s_pending.w, h = s_pending.h;
    char gesture[16];
    strlcpy(gesture, s_pending.gesture, sizeof(gesture));
    float score = s_pending.score;
    int64_t t0 = s_pending.t_trigger_us;
    s_pending.valid = false;
    s_pending.jpeg = NULL;

    gesture_alert_t *a = push_alert();
    make_id(a->id, sizeof(a->id), &a->ts_ms);
    strlcpy(a->gesture, gesture, sizeof(a->gesture));
    a->score_pct = (uint8_t)(score * 100.0f + 0.5f);
    a->w = w;
    a->h = h;
    a->bytes = (uint32_t)len;
    keep_image(a->id, jpeg, len);      /* the ring owns the JPEG from here */
    xSemaphoreGive(s_lock);

    /* A copy on the card so the picture outlives this boot and shows up in
     * the Photos list; silent (no shutter click) and best effort. */
    photo_item_t it;
    if (photo_store_put(jpeg, len, w, h, &it) == ESP_OK) {
        strlcpy(a->photo_id, it.id, sizeof(a->photo_id));
    }
    chime();
    ESP_LOGI(TAG, "alert %s: %s (%u%%), %u bytes, photo %s", a->id, gesture, a->score_pct,
             (unsigned)len, a->photo_id[0] ? a->photo_id : "-");
    emit(GESTURE_FLOW_TRIGGERED, a);

    /* Ask the agent. The prompt names the gesture so the description fits it. */
    char prompt[320];
    if (strcmp(gesture, "face") == 0) {
        strlcpy(prompt, CONFIG_RMAKER_FACE_PROMPT, sizeof(prompt));
    } else {
        char friendly[32];
        lower_copy(friendly, sizeof(friendly), gesture_detect_friendly_name(gesture));
        snprintf(prompt, sizeof(prompt), CONFIG_RMAKER_GESTURE_PROMPT, friendly);
    }
    const agent_callbacks_t cb = { .on_delta = on_delta, .on_final = on_final, .ctx = a };
    agent_timing_t timing = {0};
    esp_err_t err = agent_client_analyze_ex(jpeg, len, prompt, &cb, &timing);

    a->analysis_ms = (uint32_t)((esp_timer_get_time() - t0) / 1000);
    if (err != ESP_OK || !a->text[0]) {
        char why[96];
        snprintf(why, sizeof(why), "Analysis unavailable (%s)",
                 err != ESP_OK ? esp_err_to_name(err) : "empty reply");
        set_text(a, why);
        a->failed = true;
        a->done = true;
        ESP_LOGW(TAG, "alert %s: analysis failed: %s", a->id, a->text);
    } else {
        a->done = true;
        ESP_LOGI(TAG, "alert %s: %" PRIu32 " ms: %.120s", a->id, a->analysis_ms, a->text);
    }
    emit(GESTURE_FLOW_DONE, a);
}

static void flow_task(void *arg)
{
    (void)arg;
    while (true) {
        xSemaphoreTake(s_kick, portMAX_DELAY);
        if (!s_pending.valid) {
            continue;
        }
        s_busy = true;
        gesture_detect_set_paused(true);
        run_flow();
        gesture_detect_set_paused(false);
        s_busy = false;
    }
}

/* Hand a JPEG to the flow task. Takes ownership of @p jpeg on success. */
static esp_err_t submit(uint8_t *jpeg, size_t len, uint16_t w, uint16_t h, const char *gesture, float score)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_busy || s_pending.valid) {
        xSemaphoreGive(s_lock);
        return ESP_ERR_INVALID_STATE;
    }
    s_pending.jpeg = jpeg;
    s_pending.len = len;
    s_pending.w = w;
    s_pending.h = h;
    strlcpy(s_pending.gesture, gesture ? gesture : "like", sizeof(s_pending.gesture));
    s_pending.score = score;
    s_pending.t_trigger_us = esp_timer_get_time();
    s_pending.valid = true;
    xSemaphoreGive(s_lock);
    xSemaphoreGive(s_kick);
    return ESP_OK;
}

/* On the detector's sink task: encode the confirmed frame with the HW JPEG
 * engine (~10 ms) and get off the task. */
static void on_trigger(const video_raw_frame_t *frame, const char *gesture, float score, void *ctx)
{
    (void)ctx;
    uint8_t *jpeg = NULL;
    size_t len = 0;
    if (video_capture_jpeg_encode_rgb565(frame->buffer, frame->width, frame->height,
                                         FLOW_JPEG_QUALITY, &jpeg, &len) != ESP_OK || !jpeg) {
        ESP_LOGW(TAG, "trigger frame encode failed");
        return;
    }
    /* The encoder's buffer comes from video_capture; copy into a plain heap
     * block the alert ring can free() later. */
    uint8_t *copy = heap_caps_malloc(len, MALLOC_CAP_SPIRAM);
    if (copy) {
        memcpy(copy, jpeg, len);
    }
    video_capture_snapshot_free(jpeg);
    if (!copy) {
        return;
    }
    if (submit(copy, len, frame->width, frame->height, gesture, score) != ESP_OK) {
        free(copy);
    }
}

/* ---- public ------------------------------------------------------------------ */

esp_err_t gesture_flow_init(void)
{
    if (s_kick) {
        return ESP_OK;
    }
    s_lock = xSemaphoreCreateMutex();
    s_kick = xSemaphoreCreateBinary();
    if (!s_lock || !s_kick) {
        return ESP_ERR_NO_MEM;
    }
    if (xTaskCreate(flow_task, "gesture_flow", FLOW_TASK_STACK, NULL, FLOW_TASK_PRIO, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    gesture_detect_config_t cfg = GESTURE_DETECT_CONFIG_DEFAULT();
    s_detector_ok = (gesture_detect_init(&cfg) == ESP_OK);
    if (s_detector_ok) {
        gesture_detect_set_trigger_cb(on_trigger, NULL);
    } else {
        ESP_LOGW(TAG, "detector unavailable; only `gesture sim` works");
    }
    return ESP_OK;
}

void gesture_flow_set_event_cb(gesture_flow_event_cb_t cb, void *ctx)
{
    s_event_ctx = ctx;
    s_event_cb = cb;
}

void gesture_flow_set_change_cb(gesture_flow_change_cb_t cb, void *ctx)
{
    s_change_ctx = ctx;
    s_change_cb = cb;
}

esp_err_t gesture_flow_set_enabled(bool enabled)
{
    if (!s_detector_ok) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    bool was = gesture_detect_is_enabled();
    gesture_detect_set_enabled(enabled);
    if (enabled) {
        /* Keep the agent session warm so an alert does not pay for the
         * handshake; the client recycles it itself when idle. */
        agent_client_request_connect();
    }
    ESP_LOGI(TAG, "detection %s", enabled ? "on" : "off");
    if (was != enabled && s_change_cb) {
        s_change_cb(enabled, s_change_ctx);
    }
    return ESP_OK;
}

bool gesture_flow_is_enabled(void)
{
    return s_detector_ok && gesture_detect_is_enabled();
}

bool gesture_flow_is_busy(void)
{
    return s_busy;
}

esp_err_t gesture_flow_simulate(const char *gesture)
{
    if (!s_kick) {
        return ESP_ERR_INVALID_STATE;
    }
    if (s_busy) {
        return ESP_ERR_INVALID_STATE;
    }
    uint8_t *jpeg = NULL;
    size_t len = 0;
    uint16_t w = 0, h = 0;
    esp_err_t err = video_capture_get_snapshot_ex(&jpeg, &len, FLOW_JPEG_QUALITY, 640, 360,
                                                  SIM_SNAP_TIMEOUT_MS, &w, &h);
    if (err != ESP_OK || !jpeg) {
        return err == ESP_OK ? ESP_FAIL : err;
    }
    uint8_t *copy = heap_caps_malloc(len, MALLOC_CAP_SPIRAM);
    if (copy) {
        memcpy(copy, jpeg, len);
    }
    video_capture_snapshot_free(jpeg);
    if (!copy) {
        return ESP_ERR_NO_MEM;
    }
#if CONFIG_RMAKER_DETECT_FACE
    const char *kind = gesture && gesture[0] ? gesture : "face";
#else
    const char *kind = gesture && gesture[0] ? gesture : "like";
#endif
    err = submit(copy, len, w, h, kind, 0.99f);
    if (err != ESP_OK) {
        free(copy);
    }
    return err;
}

int gesture_flow_alerts(gesture_alert_t *out, int max)
{
    if (!out || max <= 0 || !s_lock) {
        return 0;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    int n = s_alert_count < max ? s_alert_count : max;
    for (int i = 0; i < n; i++) {
        int idx = (s_alert_head - 1 - i + GESTURE_ALERT_HISTORY) % GESTURE_ALERT_HISTORY;
        out[i] = s_alerts[idx];
    }
    xSemaphoreGive(s_lock);
    return n;
}

bool gesture_flow_last_alert(gesture_alert_t *out)
{
    return gesture_flow_alerts(out, 1) == 1;
}

esp_err_t gesture_flow_copy_image(const char *alert_id, uint8_t **buf, size_t *len)
{
    if (!alert_id || !buf || !len || !s_lock) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t err = ESP_ERR_NOT_FOUND;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (int i = 0; i < IMAGE_SLOTS; i++) {
        if (s_images[i].jpeg && strcmp(s_images[i].id, alert_id) == 0) {
            *buf = heap_caps_malloc(s_images[i].len, MALLOC_CAP_SPIRAM);
            if (*buf) {
                memcpy(*buf, s_images[i].jpeg, s_images[i].len);
                *len = s_images[i].len;
                err = ESP_OK;
            } else {
                err = ESP_ERR_NO_MEM;
            }
            break;
        }
    }
    xSemaphoreGive(s_lock);
    return err;
}

int gesture_flow_alert_param(char *buf, size_t cap)
{
    gesture_alert_t a;
    if (!buf || cap == 0) {
        return 0;
    }
    buf[0] = '\0';
    if (!gesture_flow_last_alert(&a) || !a.done) {
        return 0;
    }
    return snprintf(buf, cap, "%lld,%s,%s,%s,%u,%s", (long long)a.ts_ms, a.id, a.gesture,
                    a.photo_id, a.score_pct, a.text);
}
