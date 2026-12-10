/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file app_ui.h
 * @brief LVGL screen manager for the P4X-EYE 240x240 LCD.
 *
 * Screens: Home (app list), Image Analyzer (live preview + shot flow),
 * Settings. Navigation comes from app_input events; state from the
 * analyzer flow and the network. All LVGL access happens under
 * bsp_display_lock(), so every entry point here may be called from any task.
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "app_input.h"
#include "cloud_upload.h"
#include "analyzer_flow.h"
#include "gesture_flow.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Start the display and build the screens. Shows the "Connecting"
 *        splash; call app_ui_show_home() once the network is up. Safe to call
 *        before Wi-Fi / provisioning start.
 */
esp_err_t app_ui_init(void);

/** @brief Provisioning needed: show the QR code the phone app scans. */
void app_ui_show_provisioning(const char *qr_payload);

/** @brief One-line status under the QR / on the splash ("Phone connected", ...). */
void app_ui_set_boot_status(const char *text, bool is_error);

/** @brief Network up: leave the splash / QR screen for Home. */
void app_ui_show_home(void);

/** @brief Route a physical control event to the active screen. */
void app_ui_handle_input(const app_input_msg_t *msg);

/** @brief Analyzer flow state changes (register with analyzer_flow_set_event_handler). */
void app_ui_on_analyzer_event(analyzer_state_t state, const analyzer_shot_t *shot,
                              const char *text, void *ctx);

/** @brief Network / agent link indicators in the status bars. */
void app_ui_set_link_state(bool wifi_connected, bool agent_linked);

/** @brief "LIVE" badge while a WebRTC viewer is connected. */
void app_ui_set_streaming(bool active);

/** @brief The set of recordings on the card changed (any task): refresh the list if shown. */
void app_ui_on_recordings_changed(void);

/** @brief The set of photos on the card changed (any task): refresh the viewer if shown. */
void app_ui_on_photos_changed(void);

/** @brief Cloud upload progress / result (upload worker task): toast on the list screens. */
void app_ui_on_cloud_event(const cloud_status_t *st, bool done, esp_err_t err);

/**
 * @brief Camera microphone switch changed (any task): mute glyph in the status
 *        cluster while off, and with @p announce a short "Mic on/off" toast over
 *        whatever screen is up (the talk-button tap has no other feedback).
 */
void app_ui_set_mic_enabled(bool enabled, bool announce);

/** @brief Gesture detection on/off (any task): hand glyph in the status cluster. */
void app_ui_set_gesture_active(bool active);

/**
 * @brief Gesture alert progress (gesture_flow task): a toast over whatever
 *        screen is up ("Thumbs up - analysing", then the first line of the
 *        description).
 */
void app_ui_on_gesture_event(gesture_flow_stage_t stage, const gesture_alert_t *alert);

/** @brief Print UI diagnostics (screen, mode, LVGL lock availability) to the console. */
void app_ui_print_status(void);

/**
 * @brief JPEG screenshot of the current screen (for the ui-dump console command).
 *        Free with video_capture_snapshot_free().
 */
esp_err_t app_ui_screenshot_jpeg(uint8_t **jpeg, size_t *len);

#ifdef __cplusplus
}
#endif
