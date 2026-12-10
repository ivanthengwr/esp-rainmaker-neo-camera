/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file gesture_flow.h
 * @brief Gesture trigger -> picture -> vision agent -> alert.
 *
 * Sits between the detector (gesture_detect.h) and the outside world. On a
 * confirmed gesture it keeps the trigger frame as a JPEG, saves it to the
 * photo store when a card is in, tells the listeners at once (the phone gets
 * `det.trigger`, the LCD a toast), asks the private agent to describe the
 * picture, and finishes with the alert text (`det.alert`, the `GestureAlert`
 * param and a push). Everything after the trigger runs on the flow's own
 * internal-RAM task; the detector is held while a flow is in progress.
 *
 * Nothing goes to the cloud except the picture to the agent gateway, as for
 * the Image Analyzer.
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "photo_store.h"

#ifdef __cplusplus
extern "C" {
#endif

#define GESTURE_ALERT_ID_MAX    20
#define GESTURE_ALERT_TEXT_MAX  480     /* fits the param reporter's MQTT buffer with room to spare */
#define GESTURE_ALERT_HISTORY   8

typedef enum {
    GESTURE_FLOW_TRIGGERED = 0,     /*!< picture taken, analysis starting */
    GESTURE_FLOW_ANALYZING,         /*!< first words of the reply are in (text so far) */
    GESTURE_FLOW_DONE,              /*!< reply complete, or failed (see alert->failed) */
} gesture_flow_stage_t;

typedef struct {
    char     id[GESTURE_ALERT_ID_MAX];   /*!< digits only (epoch ms, or boot ms when unsynced) */
    int64_t  ts_ms;                      /*!< epoch ms, 0 when the clock was unsynced */
    char     gesture[16];                /*!< HaGRID class, e.g. "like" */
    uint8_t  score_pct;
    char     photo_id[PHOTO_ID_MAX];     /*!< saved copy on the card, "" without a card */
    uint16_t w, h;
    uint32_t bytes;                      /*!< JPEG size */
    char     text[GESTURE_ALERT_TEXT_MAX]; /*!< agent reply (sanitised: no quotes, no control chars) */
    bool     done;
    bool     failed;
    uint32_t analysis_ms;                /*!< trigger -> reply complete */
} gesture_alert_t;

typedef void (*gesture_flow_event_cb_t)(gesture_flow_stage_t stage, const gesture_alert_t *alert, void *ctx);
typedef void (*gesture_flow_change_cb_t)(bool enabled, void *ctx);

/** @brief Create the flow task and hook the detector. Call after gesture_detect_init(). */
esp_err_t gesture_flow_init(void);

/** @brief Alert progress (flow task). One listener; rec_commands fans out. */
void gesture_flow_set_event_cb(gesture_flow_event_cb_t cb, void *ctx);

/** @brief Detection switched on/off by any path (param, data channel, console). */
void gesture_flow_set_change_cb(gesture_flow_change_cb_t cb, void *ctx);

/** @brief Switch detection. ESP_ERR_NOT_SUPPORTED when the detector failed to init. */
esp_err_t gesture_flow_set_enabled(bool enabled);
bool gesture_flow_is_enabled(void);

/** @brief True while a trigger is being handled. */
bool gesture_flow_is_busy(void);

/**
 * @brief Bench: run the whole flow on a fresh snapshot as if @p gesture had
 *        been seen (no detection needed). The camera must be delivering frames.
 */
esp_err_t gesture_flow_simulate(const char *gesture);

/** @brief Recent alerts, newest first (RAM only, since boot). @return count. */
int gesture_flow_alerts(gesture_alert_t *out, int max);

/** @brief The latest alert, or false when there is none yet. */
bool gesture_flow_last_alert(gesture_alert_t *out);

/**
 * @brief Copy of an alert's JPEG (only the most recent few are kept in RAM).
 *        Caller frees with free(). ESP_ERR_NOT_FOUND when it is gone.
 */
esp_err_t gesture_flow_copy_image(const char *alert_id, uint8_t **buf, size_t *len);

/**
 * @brief `GestureAlert` device param value for the latest finished alert:
 *        `<ts_ms>,<id>,<gesture>,<photo_id>,<score_pct>,<text>`. No quotes
 *        anywhere (the Neo reporter does not escape). @return bytes written.
 */
int gesture_flow_alert_param(char *buf, size_t cap);

#ifdef __cplusplus
}
#endif
