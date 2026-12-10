/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Hand gesture detection on the raw-frame bus (see gesture_detect.h). C++
 * because the ESP-DL model wrappers are; everything exported is extern "C".
 */

#include <string.h>
#include <string>
#include <list>
#include <vector>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#if CONFIG_RMAKER_DETECT_FACE
#include "human_face_detect.hpp"
#else
#include "hand_detect.hpp"
#include "hand_gesture_recognition.hpp"
#endif
#include "dl_image_define.hpp"
#include "video_raw_sink.h"
#include "gesture_detect.h"

static const char *TAG = "gesture";

/* 640x360 is the 1/2 PPA step from 720p and the size the Image
 * Analyzer already uses; the hand detector letterboxes it to 224x224 itself
 * and the classifier crops the hand box from the full frame, so a larger
 * frame gives it a better crop than the 224 input would. RGB565 halves the
 * PPA output versus RGB888 (460 KB in PSRAM); ESP-DL converts per pixel. */
#if CONFIG_RMAKER_DETECT_FACE
/* Faces: the whole frame at the 1/2 PPA step, so the boxes sent to the phone
 * cover the full live picture. MSR+MNP is 25 ms idle, 65-100 ms under a stream
 * (memory-bound); 4 fps measured +17% of core 1 and -1..2 fps of video. The PPA
 * pass is ~22 ms whatever the output size (it reads the full 1280x720), and
 * 640x360 is the only 1/16 step whose sides are multiples of 16: 480x270 cut
 * inference by only ~10 ms and the HW JPEG of the trigger frame came out torn
 * even when padded to 480x272. */
#define DET_W               640
#define DET_H               360
#define DET_FPS_DEFAULT     4
#else
/* A square centre crop: the hand detector letterboxes to 224x224 by the long
 * side, so a 16:9 frame wasted 44% of the model input and a hand at 1 m was
 * ~13 px. 720x720 out of the 1280x720 frame, PPA-scaled 1/2, makes the same
 * hand ~22 px. The outer 28% of the width on each side is not watched. */
#define DET_W               360
#define DET_H               360
#define DET_FPS_DEFAULT     1
#endif
#define DET_TASK_STACK      (12 * 1024)     /* ESP-DL preprocessing uses std::vector locals */
/* Below the WebRTC pthreads (5): the models take what the stream leaves.
 * Inference is memory-bound, not priority-bound: 108 ms per frame with no
 * viewer and ~540 ms with one at any priority, and at 6 it starved the Opus
 * encoder (video 25 -> 15 fps). Hence 1 fps and a 2-of-3 confirm (bench
 * measurement). */
#define DET_TASK_PRIO       3               /* below every media task (4-5): the model takes
                                             * what core 1 has left and video stays at 25 fps */
#define DET_YIELD_MS        20              /* idle time per frame so IDLE1 feeds the task WDT */
#define DET_MAX_BOX_FRAC    0.6f            /* a "hand" wider/taller than this is a face or a body */
#define PRELOAD_RETRY_MS    10000
#define DET_MAX_HANDS       2               /* classify the two best boxes at most */
#define DET_MAX_BOXES       4               /* boxes sent to the phone per frame */
#define DET_WINDOW_MAX      8
#define LOAD_TASK_STACK     (12 * 1024)     /* internal RAM: partition mmap + flash reads; freed after the load */

static gesture_detect_config_t s_cfg;
static video_raw_sink_handle_t s_sink;
static SemaphoreHandle_t s_lock;            /* status + config fields written from several tasks */
static gesture_trigger_cb_t s_cb;
static void *s_cb_ctx;

#if CONFIG_RMAKER_DETECT_FACE
static HumanFaceDetect *s_face;
#else
static HandDetect *s_det;
static HandGestureCls *s_cls;
#endif
static gesture_boxes_cb_t s_boxes_cb;
static void *s_boxes_ctx;
static int s_last_box_count = -1;
static int64_t s_last_present_us;
static bool s_armed = true;
static uint16_t s_cap_w = 1280, s_cap_h = 720;   /* full frame the boxes are normalised to */
static volatile bool s_loaded, s_loading, s_load_failed;
static volatile bool s_enabled, s_streaming, s_paused, s_bench, s_hold;
static gesture_detect_status_t s_st;
static uint64_t s_infer_total_us;
static int64_t s_last_trigger_us;
static volatile bool s_infer_busy;   /* an inference is on the sink task right now */

/* ESP-IDF v5.5.1's lazy PIE (SIMD) context switch on the ESP32-P4 skips the q3
 * vector register and restores SAR and FFT_BIT_WIDTH into each other
 * (portasm.S pie_save_regs/pie_restore_regs; fixed upstream on release/v5.5 by
 * "fix(freertos): fix xesppie registers save/restore", in no 5.5.x tag up to
 * v5.5.6 - see patches/idf-v5.5.1-freertos-pie-context-save.patch). A task
 * taking PIE for the first time also inherits whatever the previous owner
 * left in the registers. The tinyh264 decoder for the phone's camera feed
 * shares core 1 with this task, so after every two-way session the models
 * ran on a corrupted register state and scored every frame 0.00 until reboot
 *. Put the registers back to their reset values before each
 * inference: that is the state the detector had at boot, and the ESP-DL
 * kernels set everything they need themselves. */
static inline void pie_reset_state(void)
{
#if CONFIG_IDF_TARGET_ESP32P4
    /* t6: the scalar register ESP-DL's own kernels pass to these (the
     * assembler rejects some others). CFG is not part of the IDF save/restore
     * at all, so it is reset here as well. */
    __asm__ volatile(
        "li   t6, 0\n"
        "esp.movx.w.cfg t6\n"
        "esp.movx.w.sar t6\n"
        "esp.movx.w.sar.bytes t6\n"
        "esp.movx.w.fft.bit.width t6\n"
        "esp.zero.qacc\n"
        "esp.zero.xacc\n"
        "esp.zero.q q0\n"
        "esp.zero.q q1\n"
        "esp.zero.q q2\n"
        "esp.zero.q q3\n"
        "esp.zero.q q4\n"
        "esp.zero.q q5\n"
        "esp.zero.q q6\n"
        "esp.zero.q q7\n"
        ::: "t6", "memory");
#endif
}

/* Confirmation window: one entry per inferred frame, the target class index
 * seen on it (or -1). A trigger needs confirm_hits entries of the same class
 * in the last confirm_window. */
static int8_t s_window[DET_WINDOW_MAX];
static uint8_t s_window_pos;

/* Diagnostics: the next frame is JPEG-encoded for `gesture dump`, and the
 * best detector score of every frame is kept (even below the threshold). */
static volatile bool s_dump_req;
static uint8_t *s_dump_jpeg;
static size_t s_dump_len;
static int64_t s_last_hand_log_us;

/* Parsed target set. */
static char s_targets[6][GESTURE_NAME_MAX];
static int s_target_count;

static const struct { const char *cls; const char *name; } k_names[] = {
    { "face",       "Person" },
    { "like",       "Thumbs up" },
    { "dislike",    "Thumbs down" },
    { "two",        "Peace sign" },
    { "ok",         "OK sign" },
    { "five",       "Open hand" },
    { "one",        "One finger" },
    { "three",      "Three fingers" },
    { "four",       "Four fingers" },
    { "call",       "Call me" },
    { "no_gesture", "Hand" },
};

extern "C" const char *gesture_detect_friendly_name(const char *cls)
{
    for (size_t i = 0; cls && i < sizeof(k_names) / sizeof(k_names[0]); i++) {
        if (strcmp(k_names[i].cls, cls) == 0) {
            return k_names[i].name;
        }
    }
    return cls ? cls : "Gesture";
}

static void parse_targets(const char *list)
{
    s_target_count = 0;
    const char *p = list ? list : "";
    while (*p && s_target_count < 6) {
        while (*p == ',' || *p == ' ') p++;
        const char *e = p;
        while (*e && *e != ',' && *e != ' ') e++;
        size_t n = (size_t)(e - p);
        if (n > 0 && n < GESTURE_NAME_MAX) {
            memcpy(s_targets[s_target_count], p, n);
            s_targets[s_target_count][n] = '\0';
            s_target_count++;
        }
        p = e;
    }
}

static int target_index(const char *cls)
{
    for (int i = 0; cls && i < s_target_count; i++) {
        if (strcmp(s_targets[i], cls) == 0) {
            return i;
        }
    }
    return -1;
}

static void apply_gate(void)
{
    if (!s_sink) {
        return;
    }
    bool run = s_enabled && (s_streaming || s_bench) && s_loaded && !s_paused && !s_hold;
    s_st.running = run;
    video_raw_sink_set_enabled(s_sink, run);
    if (!run) {
        memset(s_window, -1, sizeof(s_window));
    }
}

/* One-shot loader: flash partition mmap and the copy to PSRAM happen here,
 * on an internal-RAM stack, never on the bus task. ~1.5 MB of PSRAM stays
 * allocated for the life of the firmware; a disable keeps the models so the
 * next enable is instant. */
static void load_task(void *arg)
{
    (void)arg;
    int64_t t0 = esp_timer_get_time();
    size_t psram_before = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    size_t internal_before = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    size_t internal_min_before = heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL);
    /* Parsing a model graph is thousands of small C++ allocations, which the
     * default allocator keeps in internal RAM below
     * CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL. On this firmware that drained
     * internal RAM to a few bytes for the duration of the load (bench
     * measurement), which is where TLS and DMA allocations fail. Send every
     * plain malloc to PSRAM while the models load; caps-specific allocations
     * (DMA, internal) are not affected. */
    heap_caps_malloc_extmem_enable(0);
#if CONFIG_RMAKER_DETECT_FACE
    HumanFaceDetect *face = new HumanFaceDetect(HumanFaceDetect::MSRMNP_S8_V1, false);
    face->set_score_thr(s_cfg.hand_thr_pct / 100.0f, 0);
#else
    HandDetect *det = new HandDetect(HandDetect::ESPDET_PICO_224_224_HAND, false);
    HandGestureCls *cls = new HandGestureCls(HandGestureCls::MOBILENETV2_0_5_S8_V1, false);
#endif
    heap_caps_malloc_extmem_enable(CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL);
#if CONFIG_RMAKER_DETECT_FACE
    s_face = face;
#else
    s_det = det;
    s_cls = cls;
#endif
    ESP_LOGI(TAG, "internal RAM min-free during load: %u KB (was %u KB)",
             (unsigned)(heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL) / 1024),
             (unsigned)(internal_min_before / 1024));
    s_st.load_ms = (uint32_t)((esp_timer_get_time() - t0) / 1000);
    ESP_LOGI(TAG, "models loaded in %" PRIu32 " ms (PSRAM %u KB, internal %u KB used)", s_st.load_ms,
             (unsigned)((psram_before - heap_caps_get_free_size(MALLOC_CAP_SPIRAM)) / 1024),
             (unsigned)((internal_before - heap_caps_get_free_size(MALLOC_CAP_INTERNAL)) / 1024));
    s_loaded = true;
    s_loading = false;
    s_st.loaded = true;
    s_st.loading = false;
    apply_gate();
    vTaskDelete(NULL);
}

/* The load mmaps flash and copies 1.5 MB into PSRAM; done under a live
 * stream it took 4.8 s instead of 0.3 and once ended in a hardware watchdog
 * reset. So the models are loaded only while no viewer is
 * connected: at boot (gesture_detect_preload, 30 s in) and, if a stream was
 * up then, on a 10 s retry timer until it is not. */
static esp_timer_handle_t s_preload_timer;

static void ensure_loaded(void)
{
    if (s_loaded || s_loading || s_load_failed || s_streaming) {
        return;
    }
    s_loading = true;
    s_st.loading = true;
    if (xTaskCreate(load_task, "gesture_load", LOAD_TASK_STACK, NULL, 3, NULL) != pdPASS) {
        ESP_LOGE(TAG, "model loader task unavailable");
        s_loading = false;
        s_st.loading = false;
        s_load_failed = true;
    }
}

/* On the sink task: the frame is a private 640x360 RGB565 buffer, the camera
 * buffer was released by the bus before this ran. */
static void preload_timer_cb(void *arg)
{
    (void)arg;
    if (s_loaded || s_load_failed) {
        esp_timer_stop(s_preload_timer);
        return;
    }
    ensure_loaded();
}

extern "C" void gesture_detect_preload(void)
{
    if (!s_sink || s_loaded || s_preload_timer) {
        return;
    }
    ensure_loaded();
    if (s_loaded || s_loading) {
        return;
    }
    const esp_timer_create_args_t args = { .callback = preload_timer_cb, .arg = NULL,
                                           .dispatch_method = ESP_TIMER_TASK, .name = "gesture_preload",
                                           .skip_unhandled_events = true };
    if (esp_timer_create(&args, &s_preload_timer) == ESP_OK) {
        esp_timer_start_periodic(s_preload_timer, (uint64_t)PRELOAD_RETRY_MS * 1000);
        ESP_LOGI(TAG, "a viewer is streaming; models will load once it leaves");
    }
}

static void on_frame(const video_raw_frame_t *frame, void *user)
{
    /* At prio 3 the model runs back to back when a frame costs more than its
     * period; give the idle task (and the console) a slice every frame. */
    vTaskDelay(pdMS_TO_TICKS(DET_YIELD_MS));
    (void)user;
#if CONFIG_RMAKER_DETECT_FACE
    bool models_ok = s_loaded && s_face;
#else
    bool models_ok = s_loaded && s_det && s_cls;
#endif
    if (!models_ok || frame->fourcc != VIDEO_FOURCC_RGB565 ||
        frame->width != DET_W || frame->height != DET_H) {
        return;
    }
    struct BusyGuard {
        BusyGuard() { s_infer_busy = true; }
        ~BusyGuard() { s_infer_busy = false; }
    } busy_guard;
    pie_reset_state();
    int64_t t0 = esp_timer_get_time();
    if (s_st.frames == 0) {
        video_resolution_t res;
        if (video_capture_get_active_resolution(&res) == ESP_OK && res.width && res.height) {
            s_cap_w = res.width;
            s_cap_h = res.height;
        }
    }
    dl::image::img_t img = {
        .data = frame->buffer,
        .width = frame->width,
        .height = frame->height,
        .pix_type = dl::image::DL_IMAGE_PIX_TYPE_RGB565LE,
    };

    if (s_dump_req) {
        s_dump_req = false;
        uint8_t *jpeg = NULL;
        size_t len = 0;
        if (video_capture_jpeg_encode_rgb565(frame->buffer, frame->width, frame->height, 80, &jpeg, &len) == ESP_OK) {
            xSemaphoreTake(s_lock, portMAX_DELAY);
            free(s_dump_jpeg);
            s_dump_jpeg = (uint8_t *)heap_caps_malloc(len, MALLOC_CAP_SPIRAM);
            if (s_dump_jpeg) {
                memcpy(s_dump_jpeg, jpeg, len);
                s_dump_len = len;
            }
            xSemaphoreGive(s_lock);
            video_capture_snapshot_free(jpeg);
        }
    }

    /* Box geometry: the bus centre-crops the capture to this sink's aspect
     * and scales it, so a sink pixel maps back to the full frame through the
     * crop offset and one scale factor. */
    float crop_w = s_cap_w, crop_h = s_cap_h;
    if ((float)s_cap_w / s_cap_h > (float)frame->width / frame->height) {
        crop_w = (float)s_cap_h * frame->width / frame->height;
    } else {
        crop_h = (float)s_cap_w * frame->height / frame->width;
    }
    const float scale = crop_w / frame->width;
    const float off_x = (s_cap_w - crop_w) / 2, off_y = (s_cap_h - crop_h) / 2;
    gesture_box_t boxes[DET_MAX_BOXES];
    int nboxes = 0;

    float hand_thr = s_cfg.hand_thr_pct / 100.0f;
    int hit = -1;
    float hit_score = 0;
    const char *best_name = NULL;
    float best_score = 0;
    int classified = 0;
    float best_hand = 0;
    int best_w = 0, best_h = 0;

#if CONFIG_RMAKER_DETECT_FACE
    std::list<dl::detect::result_t> &faces = s_face->run(img);
    for (const auto &f : faces) {
        if (f.box.size() < 4) {
            continue;
        }
        if (f.score > best_hand) {
            best_hand = f.score;
            best_w = f.box[2] - f.box[0];
            best_h = f.box[3] - f.box[1];
        }
        if (f.score < hand_thr) {
            continue;
        }
        classified++;
        if (nboxes < DET_MAX_BOXES) {
            gesture_box_t *b = &boxes[nboxes++];
            b->x = (off_x + f.box[0] * scale) / s_cap_w;
            b->y = (off_y + f.box[1] * scale) / s_cap_h;
            b->w = (f.box[2] - f.box[0]) * scale / s_cap_w;
            b->h = (f.box[3] - f.box[1]) * scale / s_cap_h;
            b->score = f.score;
            strlcpy(b->label, "face", sizeof(b->label));
        }
        if (f.score > hit_score) {
            hit = 0;                 /* the one target: "face" */
            hit_score = f.score;
            best_name = "face";
            best_score = f.score;
        }
    }
#else
    float cls_thr = s_cfg.gesture_thr_pct / 100.0f;
    std::list<dl::detect::result_t> &hands = s_det->run(img);
    for (const auto &h : hands) {
        if (h.score > best_hand && h.box.size() >= 4) {
            best_hand = h.score;
            best_w = h.box[2] - h.box[0];
            best_h = h.box[3] - h.box[1];
        }
    }
    for (const auto &h : hands) {
        if (h.score < hand_thr || h.box.size() < 4 || classified >= DET_MAX_HANDS) {
            continue;
        }
        if ((h.box[2] - h.box[0]) > DET_MAX_BOX_FRAC * frame->width ||
            (h.box[3] - h.box[1]) > DET_MAX_BOX_FRAC * frame->height) {
            continue;   /* faces and torsos score as hands at 0.6-0.8; a real hand is far smaller */
        }
        std::vector<int> crop = { h.box[0], h.box[1], h.box[2], h.box[3] };
        std::vector<dl::cls::result_t> res = s_cls->run_crop(img, crop);
        classified++;
        if (res.empty() || !res[0].cat_name) {
            continue;
        }
        if (res[0].score > best_score) {
            best_score = res[0].score;
            best_name = res[0].cat_name;
        }
        int ti = target_index(res[0].cat_name);
        if (ti >= 0 && res[0].score >= cls_thr) {
            if (nboxes < DET_MAX_BOXES) {
                gesture_box_t *b = &boxes[nboxes++];
                b->x = (off_x + h.box[0] * scale) / s_cap_w;
                b->y = (off_y + h.box[1] * scale) / s_cap_h;
                b->w = (h.box[2] - h.box[0]) * scale / s_cap_w;
                b->h = (h.box[3] - h.box[1]) * scale / s_cap_h;
                b->score = res[0].score;
                strlcpy(b->label, res[0].cat_name, sizeof(b->label));
            }
            if (res[0].score > hit_score) {
                hit = ti;
                hit_score = res[0].score;
            }
        }
    }
#endif
    s_st.last_hand_score = best_hand;
    if (best_hand >= 0.2f) {
        s_st.hands_seen++;
    }

    /* Boxes to the phone: every frame with something in view, plus one empty
     * frame when it leaves, so the overlay clears. */
    if (s_boxes_cb && (nboxes > 0 || s_last_box_count != 0)) {
        s_boxes_cb(boxes, nboxes, s_boxes_ctx);
    }
    s_last_box_count = nboxes;

    uint32_t infer_ms = (uint32_t)((esp_timer_get_time() - t0) / 1000);
    s_st.frames++;
    s_st.hands += classified;
    s_st.last_infer_ms = infer_ms;
    s_infer_total_us += (uint64_t)infer_ms * 1000;
    s_st.avg_infer_ms = (uint32_t)(s_infer_total_us / 1000 / s_st.frames);
    if (best_name) {
        strlcpy(s_st.last_gesture, best_name, sizeof(s_st.last_gesture));
        s_st.last_score = best_score;
    }
    /* One line a second whenever something is in view, so thresholds can be
     * tuned from the console log (`gesture thr`). */
    if (best_hand >= 0.2f && t0 - s_last_hand_log_us > 1000000) {
        s_last_hand_log_us = t0;
        ESP_LOGI(TAG, "%s %.2f (%dx%d px) -> %s %.2f%s, %" PRIu32 " ms", s_st.face_mode ? "face" : "hand",
                 best_hand, best_w, best_h, best_name ? best_name : "-", best_score, hit >= 0 ? " HIT" : "", infer_ms);
    }

    /* Presence: a target that stays in view raises one alert; it has to be
     * gone for absence_ms before the next confirmed detection alerts again. */
    int64_t now = esp_timer_get_time();
    if (hit >= 0) {
        s_last_present_us = now;
    } else if (!s_armed && (now - s_last_present_us) > (int64_t)s_cfg.absence_ms * 1000) {
        s_armed = true;
        memset(s_window, -1, sizeof(s_window));
    }
    s_st.armed = s_armed;

    /* Confirmation window. */
    uint8_t win = s_cfg.confirm_window > DET_WINDOW_MAX ? DET_WINDOW_MAX : s_cfg.confirm_window;
    if (win == 0) {
        win = 1;
    }
    s_window[s_window_pos % win] = (int8_t)hit;
    s_window_pos++;
    if (hit < 0) {
        return;
    }
    int votes = 0;
    for (int i = 0; i < win; i++) {
        if (s_window[i] == hit) {
            votes++;
        }
    }
    if (votes < s_cfg.confirm_hits) {
        return;
    }
    if (!s_armed) {
        return;
    }
    if (s_last_trigger_us && (now - s_last_trigger_us) < (int64_t)s_cfg.cooldown_ms * 1000) {
        return;
    }
    s_last_trigger_us = now;
    s_armed = false;
    s_st.armed = false;
    s_st.triggers++;
    memset(s_window, -1, sizeof(s_window));
    ESP_LOGI(TAG, "trigger: %s (%s) score %.2f, %d/%d frames, infer %" PRIu32 " ms",
             s_targets[hit], gesture_detect_friendly_name(s_targets[hit]), hit_score, votes, win, infer_ms);
    if (s_cb) {
        s_cb(frame, s_targets[hit], hit_score, s_cb_ctx);
    }
}

extern "C" esp_err_t gesture_detect_init(const gesture_detect_config_t *cfg)
{
    if (s_sink) {
        return ESP_OK;
    }
    if (cfg) {
        s_cfg = *cfg;
    } else {
        gesture_detect_config_t def = GESTURE_DETECT_CONFIG_DEFAULT();
        s_cfg = def;
    }
    if (s_cfg.confirm_window > DET_WINDOW_MAX) {
        s_cfg.confirm_window = DET_WINDOW_MAX;
    }
    if (s_cfg.confirm_hits > s_cfg.confirm_window) {
        s_cfg.confirm_hits = s_cfg.confirm_window;
    }
#if CONFIG_RMAKER_DETECT_FACE
    strlcpy(s_cfg.targets, "face", sizeof(s_cfg.targets));
    s_st.face_mode = true;
#endif
    if (s_cfg.fps == 0) {
        s_cfg.fps = DET_FPS_DEFAULT;
    }
    parse_targets(s_cfg.targets);
    memset(s_window, -1, sizeof(s_window));
    s_st.armed = true;
    video_resolution_t res;
    if (video_capture_get_active_resolution(&res) == ESP_OK && res.width && res.height) {
        s_cap_w = res.width;
        s_cap_h = res.height;
    }
    s_lock = xSemaphoreCreateMutex();
    if (!s_lock) {
        return ESP_ERR_NO_MEM;
    }

    video_raw_sink_config_t sc;
    memset(&sc, 0, sizeof(sc));
    sc.name = "gesture";
    sc.mode = VIDEO_RAW_MODE_CONVERTED;
    sc.on_frame = on_frame;
    sc.task_stack = DET_TASK_STACK;
    sc.task_prio = DET_TASK_PRIO;
    /* Core 1 with the video path. Unpinned, the model landed on core 0 next to the
     * Opus encoder (~60% of that core) and the two filled it: the idle watchdog
     * fired every 15 s and the console and the data channel worker (prio 3)
     * never ran while a viewer streamed, so no boxes reached the phone. */
    sc.task_core = 2;
    sc.queue_depth = 0;                       /* one frame at a time, latest wins */
    sc.overflow = VIDEO_RAW_OVERFLOW_DROP_OLD;
    sc.fps_limit = s_cfg.fps;
    sc.want_fourcc = VIDEO_FOURCC_RGB565;
    sc.want_width = DET_W;
    sc.want_height = DET_H;
    esp_err_t err = video_raw_sink_register(&sc, &s_sink);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "raw sink register failed: %s (check CAM_BUFFER_COUNT)", esp_err_to_name(err));
        s_sink = NULL;
        return err;
    }
    s_st.available = true;
    ESP_LOGI(TAG, "ready: %dx%d @ %u fps, targets '%s', hand>=%u%% cls>=%u%%, %u/%u confirm, cooldown %" PRIu32 " s",
             DET_W, DET_H, s_cfg.fps, s_cfg.targets, s_cfg.hand_thr_pct, s_cfg.gesture_thr_pct,
             s_cfg.confirm_hits, s_cfg.confirm_window, s_cfg.cooldown_ms / 1000);
    return ESP_OK;
}

extern "C" void gesture_detect_set_trigger_cb(gesture_trigger_cb_t cb, void *ctx)
{
    s_cb_ctx = ctx;
    s_cb = cb;
}

extern "C" void gesture_detect_set_boxes_cb(gesture_boxes_cb_t cb, void *ctx)
{
    s_boxes_ctx = ctx;
    s_boxes_cb = cb;
}

extern "C" void gesture_detect_set_enabled(bool enabled)
{
    s_enabled = enabled;
    s_st.enabled = enabled;
    if (enabled) {
        ensure_loaded();
    }
    apply_gate();
}

extern "C" bool gesture_detect_is_enabled(void)
{
    return s_enabled;
}

extern "C" void gesture_detect_set_streaming(bool streaming)
{
    s_streaming = streaming;
    s_st.streaming = streaming;
    if (!streaming && s_enabled) {
        ensure_loaded();
    }
    apply_gate();
}

extern "C" void gesture_detect_set_bench(bool bench)
{
    s_bench = bench;
    if (bench) {
        ensure_loaded();
    }
    apply_gate();
}

extern "C" void gesture_detect_set_paused(bool paused)
{
    s_paused = paused;
    s_st.paused = paused;
    apply_gate();
}

/* Hold while the phone's camera feed is being decoded for the LCD:
 * inference ran every frame at 27% of core 1 next to the video sender's 21%, and
 * the software H.264 decoder got 2% - 5-12 fps shown of a 15 fps feed. Separate
 * from the flow's own pause so the two cannot undo each other. */
extern "C" void gesture_detect_set_hold(bool hold)
{
    if (s_hold == hold) {
        return;
    }
    s_hold = hold;
    ESP_LOGI(TAG, "inference %s (phone feed on the LCD)", hold ? "held" : "resumed");
    apply_gate();
}

/* Diagnostic (`gesture reload`): drop the models and load them again from
 * flash. Separates "model memory corrupted" from "register state corrupted":
 * the PIE reset above fixes the latter, only a reload fixes the former. The
 * loader refuses under a live stream (see ensure_loaded), so stop the viewer
 * first. */
extern "C" esp_err_t gesture_detect_reload_models(void)
{
    if (!s_loaded) {
        return ESP_ERR_INVALID_STATE;
    }
    if (s_streaming) {
        ESP_LOGW(TAG, "reload refused while a viewer streams; stop the stream first");
        return ESP_ERR_INVALID_STATE;
    }
    s_loaded = false;
    s_st.loaded = false;
    apply_gate();
    for (int i = 0; i < 60 && s_infer_busy; i++) {
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    if (s_infer_busy) {
        s_loaded = true;
        s_st.loaded = true;
        apply_gate();
        return ESP_ERR_TIMEOUT;
    }
#if CONFIG_RMAKER_DETECT_FACE
    delete s_face;
    s_face = NULL;
#else
    delete s_det;
    delete s_cls;
    s_det = NULL;
    s_cls = NULL;
#endif
    ESP_LOGI(TAG, "models released; reloading from flash");
    ensure_loaded();
    return ESP_OK;
}

extern "C" bool gesture_detect_is_running(void)
{
    return s_st.running;
}

extern "C" void gesture_detect_get_status(gesture_detect_status_t *out)
{
    if (!out) {
        return;
    }
    *out = s_st;
    out->hand_thr_pct = s_cfg.hand_thr_pct;
    out->gesture_thr_pct = s_cfg.gesture_thr_pct;
    out->cooldown_ms = s_cfg.cooldown_ms;
    strlcpy(out->targets, s_cfg.targets, sizeof(out->targets));
    int64_t now = esp_timer_get_time();
    int64_t left = s_last_trigger_us ? (int64_t)s_cfg.cooldown_ms * 1000 - (now - s_last_trigger_us) : 0;
    out->cooldown_left_ms = left > 0 ? (uint32_t)(left / 1000) : 0;
}

extern "C" void gesture_detect_request_dump(void)
{
    s_dump_req = true;
}

extern "C" esp_err_t gesture_detect_take_dump(uint8_t **jpeg, size_t *len)
{
    if (!jpeg || !len || !s_lock) {
        return ESP_ERR_INVALID_ARG;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *jpeg = s_dump_jpeg;
    *len = s_dump_len;
    s_dump_jpeg = NULL;
    s_dump_len = 0;
    xSemaphoreGive(s_lock);
    return *jpeg ? ESP_OK : ESP_ERR_NOT_FOUND;
}

extern "C" void gesture_detect_set_thresholds(uint8_t hand_thr_pct, uint8_t gesture_thr_pct)
{
    if (hand_thr_pct) {
        s_cfg.hand_thr_pct = hand_thr_pct > 100 ? 100 : hand_thr_pct;
#if CONFIG_RMAKER_DETECT_FACE
        if (s_face) {
            s_face->set_score_thr(s_cfg.hand_thr_pct / 100.0f, 0);
        }
#endif
    }
    if (gesture_thr_pct) {
        s_cfg.gesture_thr_pct = gesture_thr_pct > 100 ? 100 : gesture_thr_pct;
    }
}

extern "C" void gesture_detect_set_cooldown(uint32_t cooldown_ms)
{
    s_cfg.cooldown_ms = cooldown_ms;
}
