/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <stddef.h>
#include "esp_err.h"
#include "rec_recorder.h"
#include "cloud_upload.h"
#include "gesture_flow.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Start the recording control server: bring up the recorder and register
 *        the WebRTC data-channel callbacks that serve the "rec.*" JSON protocol
 *        (docs/protocol.md). Call after WebRTC is initialised.
 */
esp_err_t rec_commands_init(void);

/**
 * @brief Register a callback fired whenever the set of recordings on the card
 *        changes (a recording finished, or one was deleted by any path).
 */
void rec_commands_set_change_cb(rec_change_cb_t cb, void *ctx);

/**
 * @brief Same for the photos on the card (taken, deleted or marked uploaded by
 *        any path). Connected viewers get a `snap.changed` event before this.
 */
void rec_commands_set_photo_change_cb(rec_change_cb_t cb, void *ctx);

/** @brief Upload progress / completion (from the worker task; viewers are told first). */
void rec_commands_set_cloud_cb(cloud_event_cb_t cb, void *ctx);

/**
 * @brief Register a callback fired when the recorder starts or stops by any
 *        path (data channel, Recording param, console, or the automatic stop
 *        when the viewer feeding it leaves). Viewers get `rec.recording` first;
 *        the app layer mirrors rec_recorder_is_active() into the Recording param.
 */
void rec_commands_set_recording_cb(rec_change_cb_t cb, void *ctx);

/**
 * @brief Gesture alert progress (gesture_flow task). Viewers get det.trigger /
 *        det.alert first; then whoever registered here (app_main: the
 *        GestureAlert param + push, the LCD toast).
 */
void rec_commands_set_gesture_cb(gesture_flow_event_cb_t cb, void *ctx);

/** @brief Gesture detection switched on/off by any path (app_main mirrors the GestureDetect param). */
void rec_commands_set_gesture_change_cb(gesture_flow_change_cb_t cb, void *ctx);

/** @brief Delete one recording directory. ESP_ERR_NOT_FOUND if absent. */
esp_err_t rec_commands_rm(const char *rec_id);

/** One recording as read from its manifest (for the on-device list). */
typedef struct {
    char     rec_id[40];
    int64_t  start_ms;     /* epoch ms, 0 when the clock was unsynced */
    uint32_t dur_ms;
    uint32_t bytes;
    bool     cloud;        /* a copy was uploaded to the cloud bucket */
} rec_list_item_t;

/**
 * @brief Recordings on the card, newest first. Reads up to `max` manifests.
 * @return Number of items filled.
 */
int rec_commands_list(rec_list_item_t *items, int max);

/** @brief Console probe: `count` binary messages of `bytes` to the first connected viewer. */
esp_err_t rec_commands_dc_test(uint32_t bytes, int count);

/**
 * @brief Compact newest-first list for the `Recordings` device param, so the
 *        app can browse the card with no stream up. Records are
 *        `<id>,<start_ms>,<dur_ms>,<bytes>` joined by `;`. Deliberately no
 *        quotes or braces: the RainMaker param reporter embeds string values
 *        unescaped, and a `"` inside would invalidate the whole shadow report.
 * @return Number of bytes written (excluding NUL).
 */
int rec_commands_list_param(char *buf, size_t cap, int max_items);

#ifdef __cplusplus
}
#endif
