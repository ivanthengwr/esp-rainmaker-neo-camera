/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file gesture_detect.h
 * @brief On-device hand gesture detection on the live camera frames.
 *
 * A converted raw-frame sink (640x360 RGB565, a few fps) runs the ESP-DL hand
 * detector (ESPDet-Pico 224x224) and, on each hand found, the HaGRID gesture
 * classifier (MobileNetV2-0.5 on the hand crop). A gesture from the target set
 * (Kconfig, default `like` = thumbs up) that is seen in N of the last M frames
 * is a confirmed trigger: the registered callback gets the frame it was
 * confirmed on, still on the sink task, so the caller can JPEG-encode it
 * before the buffer is recycled.
 *
 * The sink is only fed while detection is enabled (phone app), a viewer is
 * streaming (the camera pipeline runs for a session) and the models are
 * loaded. Models are loaded once, on the first enable, from the hand_det /
 * hand_gesture_cls flash partitions on a short-lived internal-RAM task
 * (flash reads never from a PSRAM stack); inference afterwards runs
 * from PSRAM copies on the bus task.
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "video_capture.h"

#ifdef __cplusplus
extern "C" {
#endif

#define GESTURE_NAME_MAX 16

/**
 * @brief Confirmed gesture. Runs on the detector's sink task; keep it short
 *        (a HW JPEG encode is fine, a network call is not). @p frame is only
 *        valid for the duration of the call.
 */
typedef void (*gesture_trigger_cb_t)(const video_raw_frame_t *frame, const char *gesture,
                                     float score, void *ctx);

/** One detection box, normalised to the full camera frame (0..1). */
typedef struct {
    float x, y, w, h;
    float score;
    char  label[8];            /*!< "face" or the gesture class */
} gesture_box_t;

/**
 * @brief Boxes of the last inferred frame (sink task), empty when nothing is in
 *        view after something was. The phone draws them over the live video.
 */
typedef void (*gesture_boxes_cb_t)(const gesture_box_t *boxes, int count, void *ctx);

typedef struct {
    uint8_t  fps;              /*!< frames per second offered to the models; 0 = per kind (faces 4, gestures 1) */
    uint8_t  hand_thr_pct;     /*!< hand detector score threshold, percent */
    uint8_t  gesture_thr_pct;  /*!< classifier score threshold, percent */
    uint8_t  confirm_hits;     /*!< N hits ... */
    uint8_t  confirm_window;   /*!< ... in the last M frames */
    uint32_t cooldown_ms;      /*!< no new trigger for this long after one */
    uint32_t absence_ms;       /*!< the target must have been gone this long before it triggers again */
    char     targets[64];      /*!< comma-separated HaGRID class names, e.g. "like" */
} gesture_detect_config_t;

#define GESTURE_DETECT_CONFIG_DEFAULT() {        \
    .fps = 0,                                    \
    .hand_thr_pct = CONFIG_RMAKER_GESTURE_HAND_THR,     \
    .gesture_thr_pct = CONFIG_RMAKER_GESTURE_CLS_THR,   \
    .confirm_hits = 2,                           \
    .confirm_window = 3,                         \
    .cooldown_ms = CONFIG_RMAKER_GESTURE_COOLDOWN_S * 1000u, \
    .absence_ms = CONFIG_RMAKER_DETECT_ABSENCE_S * 1000u, \
    .targets = CONFIG_RMAKER_GESTURE_TARGETS,    \
}

typedef struct {
    bool     available;        /*!< sink registered (models may still be loading) */
    bool     enabled;          /*!< switched on by the app / console */
    bool     streaming;        /*!< a viewer session is up */
    bool     loaded;           /*!< models in memory */
    bool     loading;
    bool     running;          /*!< frames are being delivered to the models */
    bool     paused;           /*!< caller hold-off (an alert flow in progress) */
    bool     armed;            /*!< the next confirmed detection raises an alert (target was absent long enough) */
    bool     face_mode;        /*!< built for faces (else hand gestures) */
    uint32_t frames;           /*!< frames inferred since boot */
    uint32_t hands;            /*!< hand boxes classified since boot */
    uint32_t triggers;
    uint32_t last_infer_ms;    /*!< detector + classifier(s) on the last frame */
    uint32_t avg_infer_ms;
    uint32_t load_ms;          /*!< model load time */
    uint32_t cooldown_left_ms;
    char     last_gesture[GESTURE_NAME_MAX];  /*!< best class on the last frame with a hand */
    float    last_score;
    float    last_hand_score;  /*!< best detector score on the last frame, threshold or not */
    uint32_t hands_seen;       /*!< frames with a detector score >= 0.2 */
    uint8_t  hand_thr_pct, gesture_thr_pct;
    uint32_t cooldown_ms;
    char     targets[64];
} gesture_detect_status_t;

/** @brief Register the raw sink (disabled) and keep the config. Idempotent. */
esp_err_t gesture_detect_init(const gesture_detect_config_t *cfg);

void gesture_detect_set_trigger_cb(gesture_trigger_cb_t cb, void *ctx);
void gesture_detect_set_boxes_cb(gesture_boxes_cb_t cb, void *ctx);

/**
 * @brief Load the models now if no viewer is streaming, else once the stream
 *        ends (10 s retry). Called ~30 s after boot so an enable from the
 *        phone, which usually arrives mid-stream, finds them ready.
 */
void gesture_detect_preload(void);

/** @brief App / console switch. Needs the models (see gesture_detect_preload). */
void gesture_detect_set_enabled(bool enabled);
bool gesture_detect_is_enabled(void);

/** @brief Viewer session up/down (camera_stream). Detection runs only while streaming. */
void gesture_detect_set_streaming(bool streaming);

/**
 * @brief Bench override: treat the camera as streaming whenever it delivers
 *        frames (e.g. the Image Analyzer preview), so the detector can be
 *        exercised from the console without a phone viewer.
 */
void gesture_detect_set_bench(bool bench);

/** @brief Hold detection while a trigger is being handled (no second trigger mid-flow). */
void gesture_detect_set_paused(bool paused);

/** Hold inference while the phone's camera feed is decoded for the LCD; independent of the flow's pause. */
void gesture_detect_set_hold(bool hold);

/** @brief Diagnostic: drop the models and load them again from flash (refused while a viewer streams). */
esp_err_t gesture_detect_reload_models(void);

/** @brief True while frames are delivered to the models. */
bool gesture_detect_is_running(void);

void gesture_detect_get_status(gesture_detect_status_t *out);

/** @brief Run-time tuning from the console. 0 keeps the current value. */
void gesture_detect_set_thresholds(uint8_t hand_thr_pct, uint8_t gesture_thr_pct);
void gesture_detect_set_cooldown(uint32_t cooldown_ms);

/** @brief Bench: JPEG-encode the next frame the models see (`gesture dump`). */
void gesture_detect_request_dump(void);
/** @brief Take the dumped JPEG (caller frees with free()). ESP_ERR_NOT_FOUND until a frame was seen. */
esp_err_t gesture_detect_take_dump(uint8_t **jpeg, size_t *len);

/** @brief Human-readable name for a HaGRID class ("like" -> "Thumbs up"). */
const char *gesture_detect_friendly_name(const char *cls);

#ifdef __cplusplus
}
#endif
