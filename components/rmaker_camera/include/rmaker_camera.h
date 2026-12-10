/*
 * SPDX-FileCopyrightText: 2025-2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include <esp_rmaker_core.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ESP_RMAKER_DEF_CONTROL_NAME "Control"
#define ESP_RMAKER_PARAM_CAMERA_CONTROL "esp.param.camera-control"
#define ESP_RMAKER_UI_CAMERA_CONTROL "esp.ui.camera-controls"

/* RainMaker device and parameter definitions */
#define ESP_RMAKER_DEF_CHANNEL_NAME "Channel"
#define ESP_RMAKER_DEVICE_CAMERA "esp.device.camera"
#define ESP_RMAKER_PARAM_CHANNEL "esp.param.channel"

/**
 * @brief Optional initialization callback function type
 *
 * This callback is called during rmaker_webrtc_camera_init() to allow
 * mode-specific initialization (e.g., work queue setup, sleep command registration).
 *
 * @param user_data User data passed during config setup
 * @return 0 on success, non-zero on failure
 */
typedef int (*rmaker_webrtc_camera_init_callback_t)(void *user_data);

/**
 * @brief Configuration structure for WebRTC camera initialization
 */
typedef struct {
    void *peer_connection_if;                          /*!< Required: Peer connection interface implementation (opaque handle) */
    void *video_capture;                                /*!< Optional: Video capture interface (NULL for signaling-only mode) */
    void *audio_capture;                                /*!< Optional: Audio capture interface (NULL for signaling-only mode) */
    void *video_player;                                 /*!< Optional: Video player interface (NULL for signaling-only mode) */
    void *audio_player;                                 /*!< Optional: Audio player interface (NULL for signaling-only mode) */
    rmaker_webrtc_camera_init_callback_t init_callback; /*!< Optional: Mode-specific initialization callback */
    void *init_callback_user_data;                      /*!< Optional: User data passed to init_callback */
} rmaker_webrtc_camera_config_t;

/**
 * @brief Create a RainMaker camera device with name and channel parameters
 *
 * This function creates a camera device and automatically adds the name
 * parameter and channel parameter (based on node ID) to it.
 *
 * @param dev_name Device name
 * @param priv_data Private data to associate with the device
 * @return Pointer to the created device, or NULL on failure
 */
esp_rmaker_device_t *esp_rmaker_camera_device_create(const char *dev_name, void *priv_data);

/**
 * @brief Initialize and start the WebRTC stack
 *
 * This function initializes the WebRTC stack with RainMaker credentials
 * and starts the WebRTC application in a separate task. It first waits for
 * the deployment's settings (rmaker_camera_resolve_deployment()), so call it
 * after esp_rmaker_start() from an application task; it returns once they are
 * known and the WebRTC application has been started.
 *
 * @param config Configuration structure containing peer connection and media interfaces
 * @return ESP_OK when the WebRTC application is running.
 */
esp_err_t rmaker_webrtc_camera_init(rmaker_webrtc_camera_config_t *config);

/**
 * @brief KVS signaling channel name for this node: CONFIG_RMAKER_CAMERA_CHANNEL_PREFIX + node id.
 * @return Static string (owned by the component), or NULL before the node id is known.
 */
const char *rmaker_camera_get_channel_name(void);

/**
 * @brief Find out where this camera's cloud lives: credentials endpoint, region, the IoT role
 *        aliases for video and files, and the files bucket.
 *
 * Each value comes from its Kconfig override (CONFIG_RMAKER_CAMERA_*) if one is set, else from the
 * deployment's server config (requested by the RainMaker Neo SDK once it is connected). Call from
 * an application task after esp_rmaker_start(), never from a param callback or a RainMaker event
 * handler: the answer is delivered on the SDK's work queue, so a wait there cannot succeed.
 *
 * @param wait_ms How long to wait for the server config if it has not arrived yet.
 * @param accept_fallbacks When the server config has not arrived: false returns ESP_ERR_TIMEOUT so
 *        the caller can try again; true settles for what an older or self-hosted deployment
 *        offers (the factory key `mqtt_cred_host`, the standard role alias names, the region
 *        read from a host name) and leaves cloud copies off if no bucket is known.
 * @return ESP_OK once resolved (and on every later call); ESP_ERR_TIMEOUT; ESP_ERR_NOT_FOUND when
 *         no source has the credentials endpoint or the region; ESP_ERR_NO_MEM.
 */
esp_err_t rmaker_camera_resolve_deployment(uint32_t wait_ms, bool accept_fallbacks);

/**
 * @brief AWS region of the deployment.
 * @return Static string, or NULL before rmaker_camera_resolve_deployment() succeeded.
 */
const char *rmaker_camera_get_aws_region(void);

/**
 * @brief AWS IoT credentials-provider host used to obtain temporary AWS credentials.
 * @return Static string, or NULL before rmaker_camera_resolve_deployment() succeeded.
 */
const char *rmaker_camera_get_iot_cred_endpoint(void);

/**
 * @brief IoT role alias for KVS signaling and TURN (video).
 * @return Static string, or NULL before rmaker_camera_resolve_deployment() succeeded.
 */
const char *rmaker_camera_get_kvs_role_alias(void);

/**
 * @brief IoT role alias for the node's file storage (S3).
 * @return Static string, or NULL before rmaker_camera_resolve_deployment() succeeded.
 */
const char *rmaker_camera_get_file_role_alias(void);

/**
 * @brief S3 bucket for the node's files, in the deployment's region.
 * @return Static string; empty when the deployment offers none (cloud copies are off) or before
 *         rmaker_camera_resolve_deployment() succeeded.
 */
const char *rmaker_camera_get_files_bucket(void);

/** Temporary AWS credentials owned by the caller (see rmaker_camera_aws_creds_free). */
typedef struct {
    char *access_key;
    char *secret_key;
    char *session_token;
    uint32_t expires_in_s;   /* seconds from now, refresh margin already applied */
} rmaker_aws_creds_t;

/**
 * @brief Fetch temporary AWS credentials for any IoT role alias, through the
 *        credentials provider with the node's certificate (mTLS). Blocking;
 *        runs the TLS exchange on an internal-RAM stack so any task may call it.
 * @param role_alias e.g. rmaker_camera_get_file_role_alias() for S3 uploads
 * @param out Filled on success; release with rmaker_camera_aws_creds_free()
 */
esp_err_t rmaker_camera_fetch_aws_credentials(const char *role_alias, rmaker_aws_creds_t *out);

/** @brief Free credentials returned by rmaker_camera_fetch_aws_credentials(). */
void rmaker_camera_aws_creds_free(rmaker_aws_creds_t *creds);

#ifdef __cplusplus
}
#endif
