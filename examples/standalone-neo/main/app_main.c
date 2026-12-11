/*
 * SPDX-FileCopyrightText: 2025-2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * RainMaker Neo WebRTC camera, ESP32-P4X-EYE.
 *
 * Port of examples/standalone from ESP RainMaker Classic to the ESP RainMaker
 * Neo firmware SDK. The WebRTC/KVS pipeline (rmaker_camera, signaling mux,
 * local signaling, media_stream) is unchanged; what differs is the RainMaker
 * glue, following the Neo migration guide:
 *   - the node is created BEFORE provisioning, which registers its endpoints
 *     (ch_resp) from it (app_network_provision),
 *   - storage init is osal_storage_init(), the system service takes a
 *     network_reset_fn, OTA takes a single config argument,
 *   - no cloud cmd-resp channel on Neo yet, so the JSON command dispatcher is
 *     console-only for now (see rmaker_cli.c),
 *   - KVS credentials come from the AWS IoT credentials provider via the node
 *     certificate (components/rmaker_camera/src/credentials_provider.c).
 */

#include <ctype.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_err.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_heap_caps_init.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"

#include <osal_storage.h>
#include <app_network.h>
#include <app_network_neo.h>
#include <network_provisioning/manager.h>
#include <app_event_loop.h>
#include <app_button.h>
#include <esp_rmaker_core.h>
#include <esp_rmaker_ota.h>
#include <esp_rmaker_console.h>
#include <iot_button.h>
#include <button_gpio.h>

#if CONFIG_IDF_TARGET_ESP32P4
#include "esp_hosted.h"
#endif
#if CONFIG_ESP_HOSTED_HOST_FEAT_BT
#include "esp_hosted_bt_host_stack.h"
#endif
#ifdef CONFIG_SLAVE_FLASHER_ENABLE
#include "slave_flasher.h"
#endif

#include "main.h"
#include "agent_client.h"
#include "agent_cloud.h"
#include "agent_token.h"
#include "analyzer_flow.h"
#include "gesture_detect.h"
#include "gesture_flow.h"
#include "esp_timer.h"
#include "app_input.h"
#include "app_ui.h"
#include "audio_out.h"
#include "cam_sensor.h"
#include "camera_stream.h"
#include "display_preview.h"
#include "media_stream.h"
#include "rmaker_camera.h"
#include "cloud_upload.h"
#include "rmaker_cli.h"
#include "rmaker_local_signaling.h"
#include "esp_cli.h"
#include "kvs_peer_connection.h"
#include "app_webrtc.h"
#include "rec_commands.h"
#include "photo_store.h"
#include "rec_recorder.h"
#include "rec_http.h"
#include "esp_rmaker_standard_types.h"

static const char *TAG = "app_main";

/* Camera device (owned by the node once added). */
static esp_rmaker_device_t *g_camera_device = NULL;
static esp_rmaker_param_t *g_recording_param = NULL;
static esp_rmaker_param_t *g_recordings_param = NULL;   /* read: list JSON */
static esp_rmaker_param_t *g_rec_cmd_param = NULL;      /* write: {"op":"rm",...} */
static esp_rmaker_param_t *g_photos_param = NULL;       /* read: photo list */
static esp_rmaker_param_t *g_photo_cmd_param = NULL;    /* write: take | rm:<id> */
static esp_rmaker_param_t *g_cloud_files_param = NULL;  /* read: where cloud copies are kept, see report_cloud_files() */
static esp_rmaker_param_t *g_gesture_detect_param = NULL;  /* read/write, persisted: detection on/off */
static esp_rmaker_param_t *g_gesture_alert_param = NULL;   /* read: latest alert, see gesture_flow_alert_param */
static bool s_gesture_restored_on = false;                 /* persisted GestureDetect, replayed at boot */
static esp_rmaker_param_t *g_mic_param = NULL;             /* read/write, persisted: camera mic on/off */
static volatile bool s_mic_enabled = true;                 /* the Microphone switch */
static volatile bool s_talk_held = false;                  /* talk button down (push-to-talk) */
static int64_t s_talk_down_us;
static void mic_set_enabled(bool enabled);

#ifdef CONFIG_SLAVE_FLASHER_ENABLE
static vprintf_like_t s_original_vprintf = NULL;

/* Prefix host logs so they are distinguishable from the C6 image flashing output. */
static int custom_vprintf(const char *fmt, va_list args)
{
    printf("\033[1;36m[HOST]\033[0m ");
    return s_original_vprintf ? s_original_vprintf(fmt, args) : vprintf(fmt, args);
}
#endif

/* ---- RainMaker glue ------------------------------------------------------------ */

/* OTA diagnostics: invoked during OTA enable, and again after MQTT connects when
 * CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE is set. Returning failure triggers a rollback. */
static esp_rmaker_ota_diag_status_t ota_diag_fn(esp_rmaker_ota_diag_priv_t *ota_diag_priv, void *priv)
{
    (void)priv;
    switch (ota_diag_priv->state) {
    case OTA_DIAG_STATE_INIT:
    case OTA_DIAG_STATE_POST_MQTT:
        return OTA_DIAG_STATUS_SUCCESS;
    default:
        ESP_LOGE(TAG, "Unknown OTA diagnostic state: %d", ota_diag_priv->state);
        return OTA_DIAG_STATUS_FAIL;
    }
}

/* Creates the node and the camera device (name + channel + control params). */
/* Neo param write callback: only the Recording toggle is writable. */
static esp_rmaker_error_t camera_write_cb(const esp_rmaker_device_t *device,
                                          const esp_rmaker_param_t *param,
                                          const esp_rmaker_param_val_t val,
                                          void *priv_data, esp_rmaker_write_ctx_t *ctx)
{
    (void)priv_data; (void)ctx; (void)device;
    if (agent_cloud_handle_device_write(param, val, ctx)) {
        return ESP_RMAKER_OK;
    }
    if (param == g_recording_param) {
        /* On success the recorder's state callback reports the param (see
         * report_recording_state); a refused write snaps the toggle back here. */
        esp_err_t err = val.val.b ? rec_recorder_start(NULL, 0) : rec_recorder_stop(NULL);
        /* start: NOT_FOUND is "no card" (refused); stop: NOT_FOUND is "nothing kept" (fine). */
        bool refused = val.val.b ? err != ESP_OK : (err != ESP_OK && err != ESP_ERR_NOT_FOUND);
        if (refused) {
            esp_rmaker_param_update_and_report(param, esp_rmaker_bool(rec_recorder_is_active()));
        }
        return ESP_RMAKER_OK;
    }
    if (param == g_rec_cmd_param && val.type == RMAKER_VAL_TYPE_STRING && val.val.s) {
        /* "rm:<id>": delete with no stream up. The list param is re-reported
         * by the change callback. Plain text, not JSON: see rec_commands.h. */
        if (strncmp(val.val.s, "rm:", 3) == 0) {
            esp_err_t err = rec_commands_rm(val.val.s + 3);
            if (err != ESP_OK) {
                ESP_LOGW(TAG, "RecordingCmd %s: %s", val.val.s, esp_err_to_name(err));
            }
        }
        return ESP_RMAKER_OK;
    }
    if (param == g_gesture_detect_param && val.type == RMAKER_VAL_TYPE_BOOLEAN) {
        if (ctx && ctx->src == ESP_RMAKER_REQ_SRC_INIT) {
            /* The SDK replays the persisted value through this callback while
             * the device is being built, long before the detector exists.
             * Remember it; app_main resumes detection once the boot settles.
             * (Snapping the toggle back here overwrote the stored value.) */
            s_gesture_restored_on = val.val.b;
            return ESP_RMAKER_OK;
        }
        /* The change callback (report_gesture_state) reports the param on
         * success; a refused write (no detector) snaps the toggle back. */
        if (gesture_flow_set_enabled(val.val.b) != ESP_OK) {
            esp_rmaker_param_update_and_report(param, esp_rmaker_bool(gesture_flow_is_enabled()));
        } else if (gesture_flow_is_enabled() == val.val.b) {
            esp_rmaker_param_update_and_report(param, esp_rmaker_bool(val.val.b));
        }
        return ESP_RMAKER_OK;
    }
    if (param == g_mic_param && val.type == RMAKER_VAL_TYPE_BOOLEAN) {
        if (ctx && ctx->src == ESP_RMAKER_REQ_SRC_INIT) {
            /* Persisted value replayed while the device is built: just adopt
             * it. Mute is a flag, so it is safe before the encoder exists. */
            s_mic_enabled = val.val.b;
            opus_frame_grabber_set_mute(!val.val.b);
            app_ui_set_mic_enabled(val.val.b, false);
            return ESP_RMAKER_OK;
        }
        mic_set_enabled(val.val.b);
        return ESP_RMAKER_OK;
    }
    if (param == g_photo_cmd_param && val.type == RMAKER_VAL_TYPE_STRING && val.val.s) {
        /* "take" / "rm:<id>": photos with no stream up. The list param is
         * re-reported by the change callback. */
        esp_err_t err = ESP_OK;
        if (strcmp(val.val.s, "take") == 0) {
            err = photo_take(NULL);
        } else if (strncmp(val.val.s, "rm:", 3) == 0) {
            err = photo_rm(val.val.s + 3);
        }
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "PhotoCmd %s: %s", val.val.s, esp_err_to_name(err));
        }
        return ESP_RMAKER_OK;
    }
    return ESP_RMAKER_OK;
}

/* Recordings and photos on the card, newest first, as compact string params
 * so the app can list them without a WebRTC session. Kept under ~3 KB
 * (40 items) to fit the MQTT payload buffer. */
#define REC_LIST_PARAM_CAP   3072
#define REC_LIST_PARAM_ITEMS 40
#define REPORT_RECORDINGS    (1u << 0)
#define REPORT_PHOTOS        (1u << 1)
#define REPORT_RECORDING     (1u << 2)   /* the Recording toggle follows the recorder */
#define REPORT_GESTURE       (1u << 3)   /* the GestureDetect toggle follows the detector */
#define REPORT_GESTURE_ALERT (1u << 4)   /* a gesture alert finished: param + push */
#define REPORT_MIC           (1u << 5)   /* the Microphone toggle follows the switch */

static TaskHandle_t s_rec_report_task;

/* Runs on its own internal-RAM stack: the report path can touch NVS (flash),
 * which asserts when called from a PSRAM-stack task such as the WebRTC data
 * channel thread that delivers rec.stop / rec.rm. */
static void rec_report_task(void *arg)
{
    (void)arg;
    char *buf = malloc(REC_LIST_PARAM_CAP);
    for (;;) {
        uint32_t bits = 0;
        xTaskNotifyWait(0, UINT32_MAX, &bits, portMAX_DELAY);
        if (!buf) {
            continue;
        }
        if ((bits & REPORT_RECORDINGS) && g_recordings_param) {
            rec_commands_list_param(buf, REC_LIST_PARAM_CAP, REC_LIST_PARAM_ITEMS);
            esp_rmaker_param_update_and_report(g_recordings_param, esp_rmaker_str(buf));
            app_ui_on_recordings_changed();
        }
        if ((bits & REPORT_PHOTOS) && g_photos_param) {
            photo_list_param(buf, REC_LIST_PARAM_CAP, REC_LIST_PARAM_ITEMS);
            esp_rmaker_param_update_and_report(g_photos_param, esp_rmaker_str(buf));
            app_ui_on_photos_changed();
        }
        if ((bits & REPORT_RECORDING) && g_recording_param) {
            esp_rmaker_param_update_and_report(g_recording_param,
                                               esp_rmaker_bool(rec_recorder_is_active()));
        }
        if ((bits & REPORT_GESTURE) && g_gesture_detect_param) {
            esp_rmaker_param_update_and_report(g_gesture_detect_param,
                                               esp_rmaker_bool(gesture_flow_is_enabled()));
        }
        if ((bits & REPORT_MIC) && g_mic_param) {
            esp_rmaker_param_update_and_report(g_mic_param, esp_rmaker_bool(s_mic_enabled));
        }
        if ((bits & REPORT_GESTURE_ALERT) && g_gesture_alert_param) {
            /* update_and_notify: the shadow update plus a push to the user's
             * phones ("<node> has an alert" on Neo; the details are in the
             * param, which the app reads when it opens the camera). */
            gesture_flow_alert_param(buf, REC_LIST_PARAM_CAP);
            esp_rmaker_param_update_and_notify(g_gesture_alert_param, esp_rmaker_str(buf));
        }
    }
}

/* Change callbacks from the recorder / photo / command layer (any task):
 * just poke the report task. */
static void report_recordings_list(void *ctx)
{
    (void)ctx;
    if (s_rec_report_task) {
        xTaskNotify(s_rec_report_task, REPORT_RECORDINGS, eSetBits);
    }
}

static void report_photos_list(void *ctx)
{
    (void)ctx;
    if (s_rec_report_task) {
        xTaskNotify(s_rec_report_task, REPORT_PHOTOS, eSetBits);
    }
}

/* Recorder started or stopped by any path (data channel, param, console,
 * auto-stop): the app's panel reads this param whenever its rec channel is
 * down, so it has to follow the recorder, not just writes to the toggle. */
static void report_recording_state(void *ctx)
{
    (void)ctx;
    if (s_rec_report_task) {
        xTaskNotify(s_rec_report_task, REPORT_RECORDING, eSetBits);
    }
}

/* Camera microphone switch, from the app (param) or the talk button. Muting
 * drops audio before the Opus encoder, which frees 30-45% of core 0 - the
 * core the LCD shares during two-way video. A held talk button keeps the mic
 * open until it is released. */
static void mic_set_enabled(bool enabled)
{
    s_mic_enabled = enabled;
    if (!s_talk_held) {
        opus_frame_grabber_set_mute(!enabled);
    }
    app_ui_set_mic_enabled(enabled, true);
    if (s_rec_report_task) {
        xTaskNotify(s_rec_report_task, REPORT_MIC, eSetBits);
    }
}

/* Gesture detection switched by any path (param, data channel, console). */
static void report_gesture_state(bool enabled, void *ctx)
{
    (void)enabled; (void)ctx;
    if (s_rec_report_task) {
        xTaskNotify(s_rec_report_task, REPORT_GESTURE, eSetBits);
    }
    app_ui_set_gesture_active(enabled);
}

/* Gesture alert progress (gesture_flow task): the LCD at every stage, the
 * param + push once the analysis is in. The viewers were told first. */
static void on_gesture_alert(gesture_flow_stage_t stage, const gesture_alert_t *alert, void *ctx)
{
    (void)ctx;
    app_ui_on_gesture_event(stage, alert);
    if (stage == GESTURE_FLOW_DONE && s_rec_report_task) {
        xTaskNotify(s_rec_report_task, REPORT_GESTURE_ALERT, eSetBits);
    }
}

/* 30 s after boot: load the gesture models while nothing streams (loading
 * them under a live stream is slow and once reset the board), and switch
 * detection back on if it was on before the reboot. */
#define GESTURE_RESUME_DELAY_MS 30000
static void gesture_resume_cb(void *arg)
{
    (void)arg;
    gesture_detect_preload();
    if (s_gesture_restored_on) {
        gesture_flow_set_enabled(true);
    }
}

/* Upload progress for the LCD (the viewers and the list params are already
 * handled in rec_commands). */
static void on_cloud_upload_event(const cloud_status_t *st, bool done, esp_err_t err, void *ctx)
{
    (void)ctx;
    app_ui_on_cloud_event(st, done, err);
}

/* Tells the phone app where this camera's cloud copies live: the bucket, its
 * region and the key prefix, as the deployment gave them. The app has no
 * other way to learn the bucket of the deployment it signed in to, and reads
 * this with the camera offline too, to list what was uploaded earlier.
 * "bucket=<name>;region=<region>;prefix=<prefix>"; empty when the deployment
 * offers no file storage. No quotes: the node reporter embeds a string param
 * unescaped, and these three are plain names (letters, digits, '.', '-', '_',
 * '/'). */
static void report_cloud_files(void)
{
    if (!g_cloud_files_param) {
        return;
    }
    const char *bucket = rmaker_camera_get_files_bucket();
    const char *region = rmaker_camera_get_aws_region();
    char buf[200] = "";
    if (bucket[0] && region) {
        snprintf(buf, sizeof(buf), "bucket=%s;region=%s;prefix=%s", bucket, region, cloud_upload_get_prefix());
    }
    esp_rmaker_param_update_and_report(g_cloud_files_param, esp_rmaker_str(buf));
}

static esp_err_t initialize_rainmaker_node(void)
{
    esp_rmaker_config_t rainmaker_cfg = {
        .enable_time_sync = true,
    };
    esp_rmaker_node_t *node = esp_rmaker_node_init(&rainmaker_cfg, "Camera", "camera");
    if (!node) {
        ESP_LOGE(TAG, "Failed to initialize RainMaker node");
        return ESP_FAIL;
    }

    /* Device name carries the chip target, e.g. "ESP32P4 Camera". */
    char dev_name[32] = {0};
    strlcpy(dev_name, CONFIG_IDF_TARGET, sizeof(dev_name));
    for (int i = 0; dev_name[i]; i++) {
        dev_name[i] = (char)toupper((unsigned char)dev_name[i]);
    }
    strlcat(dev_name, " Camera", sizeof(dev_name));

    /* rmaker_camera adds the Name, Channel and Control parameters itself. */
    g_camera_device = esp_rmaker_camera_device_create(dev_name, NULL);
    if (!g_camera_device) {
        ESP_LOGE(TAG, "Failed to create camera device");
        return ESP_FAIL;
    }
    if (esp_rmaker_node_add_device(node, g_camera_device) != ESP_RMAKER_OK) {
        ESP_LOGE(TAG, "Failed to add camera device to node");
        return ESP_FAIL;
    }

    /* Recording toggle: writable so the app can start/stop from the panel even
     * with no stream up. Live control also flows over the data channel; both
     * end at rec_recorder_start/stop and report back through this param. */
    g_recording_param = esp_rmaker_param_create(
        "Recording", ESP_RMAKER_PARAM_TOGGLE, esp_rmaker_bool(false),
        PROP_FLAG_READ | PROP_FLAG_WRITE);
    if (g_recording_param) {
        esp_rmaker_param_add_ui_type(g_recording_param, ESP_RMAKER_UI_TOGGLE);
        esp_rmaker_device_add_param(g_camera_device, g_recording_param);
        esp_rmaker_device_add_cb(g_camera_device, camera_write_cb, NULL);
    }
    /* Recording list (read) and delete command (write). Typed "hidden" so the
     * generic param renderer skips them; only the camera panel reads them. */
    g_recordings_param = esp_rmaker_param_create(
        "Recordings", ESP_RMAKER_UI_HIDDEN, esp_rmaker_str(""), PROP_FLAG_READ);
    if (g_recordings_param) {
        esp_rmaker_device_add_param(g_camera_device, g_recordings_param);
    }
    g_rec_cmd_param = esp_rmaker_param_create(
        "RecordingCmd", ESP_RMAKER_UI_HIDDEN, esp_rmaker_str(""), PROP_FLAG_WRITE);
    if (g_rec_cmd_param) {
        esp_rmaker_device_add_param(g_camera_device, g_rec_cmd_param);
    }
    /* Photos: same pair for the SD photo store. */
    g_photos_param = esp_rmaker_param_create(
        "Photos", ESP_RMAKER_UI_HIDDEN, esp_rmaker_str(""), PROP_FLAG_READ);
    if (g_photos_param) {
        esp_rmaker_device_add_param(g_camera_device, g_photos_param);
    }
    g_photo_cmd_param = esp_rmaker_param_create(
        "PhotoCmd", ESP_RMAKER_UI_HIDDEN, esp_rmaker_str(""), PROP_FLAG_WRITE);
    if (g_photo_cmd_param) {
        esp_rmaker_device_add_param(g_camera_device, g_photo_cmd_param);
    }
    /* Where this camera keeps its cloud copies. Empty until the deployment's
     * settings are known, and when it offers no file storage. */
    g_cloud_files_param = esp_rmaker_param_create(
        "CloudFiles", ESP_RMAKER_UI_HIDDEN, esp_rmaker_str(""), PROP_FLAG_READ);
    if (g_cloud_files_param) {
        esp_rmaker_device_add_param(g_camera_device, g_cloud_files_param);
    }
    /* Gesture alerts: the detection switch (persisted, so a camera resumes
     * detecting after a reboot) and the latest alert. Both hidden from the
     * generic param list; the camera panel renders them. */
    g_gesture_detect_param = esp_rmaker_param_create(
        "GestureDetect", ESP_RMAKER_UI_HIDDEN, esp_rmaker_bool(false),
        PROP_FLAG_READ | PROP_FLAG_WRITE | PROP_FLAG_PERSIST);
    if (g_gesture_detect_param) {
        esp_rmaker_device_add_param(g_camera_device, g_gesture_detect_param);
    }
    g_gesture_alert_param = esp_rmaker_param_create(
        "GestureAlert", ESP_RMAKER_UI_HIDDEN, esp_rmaker_str(""), PROP_FLAG_READ);
    if (g_gesture_alert_param) {
        esp_rmaker_device_add_param(g_camera_device, g_gesture_alert_param);
    }
    /* Camera microphone on/off (persisted). Hidden from the generic list;
     * the camera panel renders it. Also toggled by a tap on the talk button. */
    g_mic_param = esp_rmaker_param_create(
        "Microphone", ESP_RMAKER_UI_HIDDEN, esp_rmaker_bool(true),
        PROP_FLAG_READ | PROP_FLAG_WRITE | PROP_FLAG_PERSIST);
    if (g_mic_param) {
        esp_rmaker_device_add_param(g_camera_device, g_mic_param);
    }
    /* Agent credentials from the phone app: the agent-auth service takes the
     * signed-in user's token, "Agent ID" the agent picked in the camera's
     * settings. Without them the analyzer waits for `agent-token`. */
    if (agent_cloud_register(node, g_camera_device) != ESP_OK) {
        ESP_LOGW(TAG, "Agent credentials can only be set on the console");
    }

    /* Optional services. */
#if CONFIG_ESP_RMAKER_NEO_ON_NETWORK_CHAL_RESP_ENABLE
    esp_rmaker_chal_resp_service_enable();
#else
    /* Local control also carries the LAN WebRTC signaling endpoint. */
    esp_rmaker_local_ctrl_service_enable();
#endif
    esp_rmaker_timezone_service_enable();

    esp_rmaker_system_serv_config_t system_serv_config = {
        .flags = SYSTEM_SERV_FLAGS_ALL,
        .reboot_seconds = 2,
        .reset_seconds = 2,
        .reset_reboot_seconds = 2,
        .network_reset_fn = app_network_reset_credentials,
    };
    esp_rmaker_system_service_enable(&system_serv_config);

    esp_rmaker_ota_config_t ota_config = {
        .ota_cb = NULL,
        .ota_diag = ota_diag_fn,
        .priv = NULL,
    };
    esp_rmaker_ota_enable(&ota_config);
    return ESP_OK;
}

/* ---- platform glue ----------------------------------------------------------- */

#if CONFIG_ESP_HOSTED_HOST_FEAT_BT
/* The BT controller lives on the C6. esp_hosted_bt_host_stack_setup() (esp_hosted 3.x)
 * starts it and binds NimBLE to the hosted HCI pipe; it must run before BLE
 * provisioning starts NimBLE (else BLE_HS_ETIMEOUT_HCI). */
static void app_hosted_bt_start(void)
{
    esp_hosted_bt_host_stack_cfg_t cfg = ESP_HOSTED_BT_HOST_STACK_CONFIG_DEFAULT();
    esp_err_t err = esp_hosted_bt_host_stack_setup(&cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to bring up the co-processor BT controller: %s", esp_err_to_name(err));
        return;
    }
    ESP_LOGI(TAG, "Co-processor BT controller enabled");
}

/* Provisioning is over once app_network_provision() returns; release the C6 radio. */
static void app_hosted_bt_stop(void)
{
    if (esp_hosted_bt_host_stack_teardown() != ESP_OK) {
        ESP_LOGW(TAG, "Failed to tear down the co-processor BT controller");
    }
}
#else
static void app_hosted_bt_start(void) { }
static void app_hosted_bt_stop(void) { }
#endif

/* Boot button: app_button registers the hold-to-reset thresholds itself
 * (5 s network reset, 10 s factory reset via app_reset). Short press unused. */
static void initialize_reset_button(void)
{
    app_button_config_t btn_cfg = {
        .callbacks = { .on_short_press = NULL, .on_long_press = NULL },
    };
    if (app_button_init(&btn_cfg) != OSAL_ERR_OK) {
        ESP_LOGW(TAG, "Boot button init failed; hold-to-reset unavailable");
    }
}

/* Talk button: a tap (released within this) toggles the Microphone switch;
 * a longer hold is push-to-talk - the mic is open while held and returns to
 * the switch's state on release. */
#define TALK_TAP_MAX_MS 400

/* Physical controls (see app_input.h for the mapping). Runs on the input task.
 * Navigation and the shutter go to the UI; the talk button is global. */
static void app_input_handler(const app_input_msg_t *msg, void *ctx)
{
    (void)ctx;
    switch (msg->event) {
    case APP_INPUT_TALK_DOWN:
        /* Open the mic at once, so push-to-talk loses no syllable; a tap is
         * only known on release. */
        s_talk_held = true;
        s_talk_down_us = msg->timestamp_us;
        opus_frame_grabber_set_mute(false);
        break;
    case APP_INPUT_TALK_UP: {
        s_talk_held = false;
        int64_t held_ms = (msg->timestamp_us - s_talk_down_us) / 1000;
        if (held_ms < TALK_TAP_MAX_MS) {
            mic_set_enabled(!s_mic_enabled);
        } else {
            opus_frame_grabber_set_mute(!s_mic_enabled);
        }
        break;
    }
    default:
        app_ui_handle_input(msg);
        break;
    }
}

/* Wi-Fi / IP events -> status bar icons. */
static void link_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    (void)data;
    if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        app_ui_set_link_state(true, false);
        app_ui_set_boot_status("Connected", false);
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        app_ui_set_link_state(false, false);
    }
}

/* Provisioning lifecycle -> boot screen. After a Wi-Fi or factory reset the
 * node boots unprovisioned: app_network posts the QR payload, the LCD shows it,
 * and the phone app takes it from there. Once the network is up app_main
 * switches to Home. */
static void prov_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    if (base == APP_NETWORK_EVENT) {
        switch (id) {
        case APP_NETWORK_EVENT_QR_DISPLAY:
            app_ui_show_provisioning((const char *)data);
            break;
        case APP_NETWORK_EVENT_PROV_TIMEOUT:
            app_ui_set_boot_status("Setup timed out, restarting", true);
            break;
        case APP_NETWORK_EVENT_PROV_RESTART:
            app_ui_set_boot_status("Scan the QR code in ESP RainMaker", false);
            break;
        case APP_NETWORK_EVENT_PROV_CRED_MISMATCH:
            app_ui_set_boot_status("Wrong proof of possession", true);
            break;
        default:
            break;
        }
    } else if (base == NETWORK_PROV_EVENT) {
        switch (id) {
        case NETWORK_PROV_START:
            app_ui_set_boot_status("Scan the QR code in ESP RainMaker", false);
            break;
        case NETWORK_PROV_WIFI_CRED_RECV: {
            const wifi_sta_config_t *cfg = (const wifi_sta_config_t *)data;
            char msg[64];
            snprintf(msg, sizeof(msg), "Joining %.*s", 32, cfg ? (const char *)cfg->ssid : "Wi-Fi");
            app_ui_set_boot_status(msg, false);
            break;
        }
        case NETWORK_PROV_WIFI_CRED_FAIL:
            app_ui_set_boot_status("Wi-Fi join failed, check password", true);
            break;
        case NETWORK_PROV_WIFI_CRED_SUCCESS:
            app_ui_set_boot_status("Wi-Fi joined", false);
            break;
        default:
            break;
        }
    }
}

/* Creates a static task with its stack in PSRAM. */
static TaskHandle_t create_psram_task(TaskFunction_t func, const char *name, uint32_t stack_size, UBaseType_t priority)
{
    void *task_buffer = heap_caps_calloc(1, sizeof(StaticTask_t), MALLOC_CAP_INTERNAL);
    void *task_stack = heap_caps_malloc_prefer(stack_size, 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT, MALLOC_CAP_INTERNAL);
    assert(task_buffer && task_stack);

    TaskHandle_t handle = xTaskCreateStatic(func, name, stack_size, NULL, priority, task_stack, task_buffer);
    if (!handle) {
        ESP_LOGE(TAG, "Failed to create task: %s", name);
    }
    return handle;
}

/* ---- entry ------------------------------------------------------------------ */

static const char *reset_reason_name(esp_reset_reason_t r)
{
    switch (r) {
    case ESP_RST_POWERON:   return "power-on";
    case ESP_RST_EXT:       return "external pin";
    case ESP_RST_SW:        return "software";
    case ESP_RST_PANIC:     return "panic";
    case ESP_RST_INT_WDT:   return "interrupt watchdog";
    case ESP_RST_TASK_WDT:  return "task watchdog";
    case ESP_RST_WDT:       return "other watchdog";
    case ESP_RST_DEEPSLEEP: return "deep sleep";
    case ESP_RST_BROWNOUT:  return "brownout";
    case ESP_RST_SDIO:      return "SDIO";
    case ESP_RST_USB:       return "USB";
    case ESP_RST_JTAG:      return "JTAG";
    case ESP_RST_EFUSE:     return "efuse";
    case ESP_RST_PWR_GLITCH: return "power glitch";
    case ESP_RST_CPU_LOCKUP: return "CPU lockup";
    default:                return "unknown";
    }
}

/* Internal RAM held back for allocations that must be internal or DMA-capable:
 * the hosted link's SDIO packet buffers, lwIP, AES/SD/SPI DMA buffers, task stacks.
 *
 * IDF does this itself from CONFIG_SPIRAM_MALLOC_RESERVE_INTERNAL, but since v6.1 it
 * registers the pool with MALLOC_CAP_DEFAULT, so every malloc() up to
 * CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL lands in it once the ordinary internal heap is
 * full - which on this firmware is always. Measured: 2 s into
 * a session the 192 KB pool had 7 bytes free, 820 blocks of mostly 12-112 bytes; SDIO
 * packet buffers could not be allocated, so ICE never connected, TCP connects aborted
 * and MQTT timed out. Up to v6.0 the pool had no DEFAULT cap and those small mallocs
 * spilled to PSRAM instead, which is what this firmware's memory budget was tuned
 * for. So CONFIG_SPIRAM_MALLOC_RESERVE_INTERNAL is 0 and the pool is made here with
 * the pre-6.1 capabilities. First thing in app_main(): the internal heap is still
 * nearly empty, so the pool comes out as one block like IDF's own. */
#define INTERNAL_DMA_POOL_BYTES     (192 * 1024)

static void reserve_internal_dma_pool(void)
{
    size_t left = INTERNAL_DMA_POOL_BYTES;
    while (left > 0) {
        size_t chunk = heap_caps_get_largest_free_block(MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
        if (chunk > left) {
            chunk = left;
        }
        void *mem = (chunk >= 4096) ? heap_caps_malloc(chunk, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL) : NULL;
        if (mem == NULL) {
            break;
        }
        /* No MALLOC_CAP_DEFAULT: only explicit INTERNAL / DMA requests may use it. */
        uint32_t caps[] = {0, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL, MALLOC_CAP_8BIT | MALLOC_CAP_32BIT};
        if (heap_caps_add_region_with_caps(caps, (intptr_t)mem, (intptr_t)mem + chunk - 1) != ESP_OK) {
            heap_caps_free(mem);
            break;
        }
        left -= chunk;
    }
    if (left > 0) {
        ESP_LOGE(TAG, "Internal DMA pool: only %u of %u bytes reserved",
                 (unsigned)(INTERNAL_DMA_POOL_BYTES - left), (unsigned)INTERNAL_DMA_POOL_BYTES);
    } else {
        ESP_LOGI(TAG, "Internal DMA pool: %u KB reserved (INTERNAL/DMA requests only)",
                 (unsigned)(INTERNAL_DMA_POOL_BYTES / 1024));
    }
}

void app_main(void)
{
    reserve_internal_dma_pool();
    ESP_LOGI(TAG, "RainMaker Neo WebRTC Camera");
    /* The ROM prints the reset cause before the host UART is readable by a
     * late-attaching logger, so repeat it here where it can be captured. */
    ESP_LOGW(TAG, "Reset reason: %s (%d)", reset_reason_name(esp_reset_reason()), (int)esp_reset_reason());

#ifdef CONFIG_SLAVE_FLASHER_ENABLE
    s_original_vprintf = esp_log_set_vprintf(custom_vprintf);
    esp_err_t fret = flash_slave();
    if (fret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to flash slave: %s", esp_err_to_name(fret));
        return;
    }
#endif

    /* Event loop before anything posts to it (hosted, network, RainMaker). */
    esp_err_t ret = esp_event_loop_create_default();
    if (ret != ESP_OK && ret != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "Failed to create default event loop: %s", esp_err_to_name(ret));
    }

#if CONFIG_IDF_TARGET_ESP32P4
    /* Bring up the link to the C6 co-processor explicitly (Wi-Fi + BT). */
    esp_hosted_init();
    esp_hosted_connect_to_slave();
    esp_hosted_coprocessor_fwver_t fwver;
    if (esp_hosted_get_coprocessor_fwversion(&fwver) == ESP_OK) {
        ESP_LOGI(TAG, "C6 firmware version: %" PRIu32 ".%" PRIu32 ".%" PRIu32,
                 fwver.major1, fwver.minor1, fwver.patch1);
    } else {
        ESP_LOGW(TAG, "Failed to read C6 firmware version");
    }
#endif

    /* Console: esp_cli_start() creates the REPL on the configured console
     * (USB Serial/JTAG here); the RainMaker Neo commands join the same REPL. */
    esp_cli_start();
    esp_rmaker_register_commands();
    rmaker_register_cli();

    /* Storage + network stack. TCP/IP init first: with hosted Wi-Fi the SNTP
     * client can otherwise start before esp_netif is ready. */
    osal_storage_init(NULL);
    esp_netif_init();
    app_network_init();

    /* Hold-to-reset on BOOT must be live during provisioning too. */
    initialize_reset_button();

    /* LCD first: the boot screen shows "Connecting", or the provisioning QR
     * code when the node has no Wi-Fi credentials (after a Wi-Fi/factory reset). */
    bool ui_ok = (app_ui_init() == ESP_OK);
    if (ui_ok) {
        esp_event_handler_register(APP_NETWORK_EVENT, ESP_EVENT_ANY_ID, prov_event_handler, NULL);
        esp_event_handler_register(NETWORK_PROV_EVENT, ESP_EVENT_ANY_ID, prov_event_handler, NULL);
        esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, link_event_handler, NULL);
        esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, link_event_handler, NULL);
    }

    /* Logs RainMaker / OTA / network events. */
    app_event_loop_register_default_handler();

    /* Neo: the node exists before provisioning, which registers its endpoints
     * (ch_resp) from it; app_network_provision() refuses to run without it. */
    if (initialize_rainmaker_node() != ESP_OK) {
        return;
    }

    /* Provisioning blocks until the network is up. */
    app_hosted_bt_start();
    if (app_network_provision(NEO_MFG_DATA_DEVICE_TYPE_NONE, NEO_MFG_DATA_DEVICE_SUBTYPE_NONE) != OSAL_ERR_OK) {
        ESP_LOGE(TAG, "Provisioning / network bring-up failed. Aborting!");
        vTaskDelay(pdMS_TO_TICKS(5000));
        abort();
    }
    app_hosted_bt_stop();
    ESP_LOGI(TAG, "Network connection established");
    if (ui_ok) {
        esp_event_handler_unregister(APP_NETWORK_EVENT, ESP_EVENT_ANY_ID, prov_event_handler);
        esp_event_handler_unregister(NETWORK_PROV_EVENT, ESP_EVENT_ANY_ID, prov_event_handler);
        app_ui_set_link_state(true, false);
        app_ui_show_home();
    }

    /* LAN WebRTC signaling endpoint on the local control service. Attached now
     * (local control was enabled in node init) and again on every restart. */
    rmaker_local_signaling_init();

    if (esp_rmaker_start() != ESP_RMAKER_OK) {
        ESP_LOGE(TAG, "Failed to start RainMaker");
        return;
    }

    /* On the network with no identity: the camera was given Wi-Fi by an app
     * that did not claim it (or its credentials were erased while the radio
     * kept the Wi-Fi settings). It would sit here for ever, because a node
     * with network credentials does not enter provisioning on its own. Clear
     * them and start again, so the LCD shows the QR code for the app. */
    char *claimed_id = esp_rmaker_get_node_id();
    if (!claimed_id) {
#if CONFIG_ESP_RMAKER_NEO_ASSISTED_CLAIM
        ESP_LOGE(TAG, "On the network but not claimed (no node identity). Clearing the Wi-Fi credentials "
                 "and restarting into provisioning: add the camera again from the app.");
        if (app_network_reset_credentials() != OSAL_ERR_OK) {
            ESP_LOGE(TAG, "Could not clear the Wi-Fi credentials; use `reset-to-factory` on the console");
        }
        vTaskDelay(pdMS_TO_TICKS(3000));
        esp_restart();
#else
        ESP_LOGE(TAG, "No node credentials: flash this node's factory partition (fctry). "
                 "Streaming and cloud features stay off.");
#endif
    }
    free(claimed_id);

    /* Disable Wi-Fi modem power save for real-time streaming: WIFI_PS_MIN_MODEM
     * adds latency/jitter under sustained RTP load and drops keepalives. */
    esp_err_t ps_ret = esp_wifi_set_ps(WIFI_PS_NONE);
    /* With esp_hosted the setting lives on the C6, so read it back: a C6 whose BT
     * controller is still enabled keeps modem sleep (Wi-Fi/BT coexistence), and a
     * hotspot that buffers badly for dozing stations then drops most packets. */
    wifi_ps_type_t ps_now = WIFI_PS_MIN_MODEM;
    esp_err_t get_ret = esp_wifi_get_ps(&ps_now);
    if (ps_ret == ESP_OK && get_ret == ESP_OK && ps_now != WIFI_PS_NONE) {
        vTaskDelay(pdMS_TO_TICKS(500));
        ps_ret = esp_wifi_set_ps(WIFI_PS_NONE);
        get_ret = esp_wifi_get_ps(&ps_now);
    }
    if (ps_ret != ESP_OK) {
        ESP_LOGW(TAG, "Failed to disable Wi-Fi power save: %s", esp_err_to_name(ps_ret));
    } else if (get_ret != ESP_OK) {
        ESP_LOGW(TAG, "Wi-Fi power save set to NONE, read-back failed: %s", esp_err_to_name(get_ret));
    } else if (ps_now != WIFI_PS_NONE) {
        ESP_LOGW(TAG, "Wi-Fi power save is still %d on the co-processor after set_ps(NONE)", (int)ps_now);
    } else {
        ESP_LOGI(TAG, "Wi-Fi power save disabled (WIFI_PS_NONE, confirmed on the co-processor)");
    }

    /* Hand gesture detection on the live frames -> picture -> agent -> alert.
     * Before WebRTC: the detector's raw sink is registered while DMA RAM is
     * free, and the models (1.5 MB flash -> PSRAM) load right now, while no
     * viewer can be connected yet. A phone with the panel open streams within
     * seconds of boot, and loading under a live stream was slow and once
     * reset the board. Plain mallocs are routed to PSRAM during the load, so
     * the boot-time TLS handshakes keep their internal RAM. The persisted
     * switch is applied 30 s in, once the boot has settled. */
    if (gesture_flow_init() != ESP_OK) {
        ESP_LOGW(TAG, "Gesture alerts unavailable");
    } else {
        gesture_detect_preload();
        const esp_timer_create_args_t args = {
            .callback = gesture_resume_cb,
            .name = "gesture_resume",
        };
        esp_timer_handle_t t = NULL;
        if (esp_timer_create(&args, &t) == ESP_OK) {
            esp_timer_start_once(t, GESTURE_RESUME_DELAY_MS * 1000ULL);
            if (s_gesture_restored_on) {
                ESP_LOGI(TAG, "Gesture alerts were on: resuming in %d s", GESTURE_RESUME_DELAY_MS / 1000);
            }
        }
    }

    /* WebRTC master over KVS (cloud) + local signaling (LAN). */
    ESP_LOGI(TAG, "Starting WebRTC...");
    rmaker_webrtc_camera_config_t app_webrtc_config = {
        .peer_connection_if = kvs_peer_connection_if_get(),
        .video_capture = camera_stream_get_video_capture(),
        .audio_capture = media_stream_get_audio_capture_if(),
        .video_player = media_stream_get_video_player_if(),
        .audio_player = media_stream_get_audio_player_if(),
        .init_callback = NULL,
        .init_callback_user_data = NULL,
    };
    bool webrtc_ok = (rmaker_webrtc_camera_init(&app_webrtc_config) == ESP_OK);
    if (!webrtc_ok) {
        ESP_LOGE(TAG, "WebRTC did not start: no live view, recording or phone commands until the next boot");
    }
    /* Watches the sensor's own white balance once frames arrive; see cam_sensor.h. */
    cam_sensor_wb_guard_start();
    report_cloud_files();
    /* KVS SDK log level: DEBUG routes DLOGD through the blocking console from
     * the sender/ICE threads and degrades FPS - keep at WARN. */
    app_webrtc_set_log_level(4);
    vTaskDelay(pdMS_TO_TICKS(2000));

    /* SD recording + playback: mount the card, tap the outbound media, and
     * register the rec.* data-channel server. After webrtc init so the
     * peer-connection client's locks exist. */
    if (!webrtc_ok) {
        /* The recorder taps the WebRTC media path and its command server
         * registers with the WebRTC application: neither exists. */
        ESP_LOGW(TAG, "Recording subsystem not started (it needs WebRTC)");
    } else if (rec_commands_init() != ESP_OK) {
        ESP_LOGW(TAG, "Recording subsystem unavailable");
    } else {
        /* 8 KB: the photo report also redraws the LCD viewer (JPEG decode + scale). */
        if (xTaskCreate(rec_report_task, "rec_report", 6144 /* hwm 5000 free of 8192 */, NULL, 3, &s_rec_report_task) == pdPASS) {
            rec_commands_set_change_cb(report_recordings_list, NULL);
            rec_commands_set_photo_change_cb(report_photos_list, NULL);
            rec_commands_set_recording_cb(report_recording_state, NULL);
            rec_commands_set_cloud_cb(on_cloud_upload_event, NULL);
            rec_commands_set_gesture_cb(on_gesture_alert, NULL);
            rec_commands_set_gesture_change_cb(report_gesture_state, NULL);
            report_recordings_list(NULL);
            report_photos_list(NULL);
        } else {
            ESP_LOGW(TAG, "Recording list reporter unavailable");
        }
    }
    /* LAN file server for recordings, gated by the local-control PoP. */
    if (rec_http_start(NULL) != ESP_OK) {
        ESP_LOGW(TAG, "Recordings file server unavailable");
    }

    /* Speaker (ES8311 subboard) shared by WebRTC talkback, UI sounds and TTS.
     * Opened at boot so the first shutter click has no codec start-up delay. */
    if (audio_out_init() != ESP_OK) {
        ESP_LOGW(TAG, "Speaker unavailable; UI sounds and voice replies disabled");
    }

    /* Vision agent client. Connects only while the Analyzer screen is open. */
    if (agent_client_init() != ESP_OK) {
        ESP_LOGE(TAG, "Agent client init failed");
    } else if (agent_token_available()) {
        /* Token exchange plus WebSocket handshake takes several seconds on this
         * link; do it now so the first shutter press does not wait for it. */
        agent_client_request_connect();
    }

    /* Shutter -> snapshot -> agent flow, driven by the physical controls. */
    analyzer_config_t analyzer_cfg = ANALYZER_CONFIG_DEFAULT();
    analyzer_flow_init(&analyzer_cfg);
    analyzer_flow_set_event_handler(app_ui_on_analyzer_event, NULL);
    app_input_set_handler(app_input_handler, NULL);
    if (app_input_init() != ESP_OK) {
        ESP_LOGE(TAG, "Physical controls unavailable");
    }

    /* Camera capture task with a PSRAM stack. */
#define CAMERA_STREAM_TASK_STACK_SIZE   (6 * 1024)
    create_psram_task(camera_stream_task, "camera_stream_task", CAMERA_STREAM_TASK_STACK_SIZE, 5);

    ESP_LOGI(TAG, "Camera ready");
}
