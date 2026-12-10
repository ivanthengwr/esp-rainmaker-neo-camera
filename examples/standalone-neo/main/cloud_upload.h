/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * On-demand copies of photos and recordings to the deployment's S3 files
 * bucket (docs/protocol.md, "Cloud copies"). The node signs its own PUTs
 * (SigV4, UNSIGNED-PAYLOAD) with temporary credentials from the file role
 * alias; nothing is uploaded unless asked. Keys:
 *   <prefix>/<node id>/photos/<id>.jpg, <id>_t.jpg
 *   <prefix>/<node id>/rec/<rec id>/<manifest.json|poster.jpg|v_NNN.*|a_NNN.*>
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    CLOUD_KIND_PHOTO = 0,
    CLOUD_KIND_REC,
} cloud_kind_t;

typedef struct {
    bool         busy;
    cloud_kind_t kind;
    char         id[40];
    uint32_t     done_bytes;
    uint32_t     total_bytes;
    bool         creds;        /* valid file-role credentials in hand */
} cloud_status_t;

/**
 * @brief Progress and completion. Progress calls come about once a second
 *        from the upload worker; `done` is true exactly once per job, with
 *        `err` telling how it ended (ESP_OK = every object stored).
 */
typedef void (*cloud_event_cb_t)(const cloud_status_t *st, bool done, esp_err_t err, void *ctx);

/** @brief Start the upload worker. Uploads stay disabled without a bucket in Kconfig. */
esp_err_t cloud_upload_init(void);

/** @brief True when a bucket is configured. */
bool cloud_upload_enabled(void);

/**
 * @brief Queue one photo or recording. One job at a time.
 * @return ESP_ERR_NOT_SUPPORTED when disabled, ESP_ERR_INVALID_STATE while a
 *         job runs, ESP_ERR_NOT_FOUND when the item does not exist.
 */
esp_err_t cloud_upload_start(cloud_kind_t kind, const char *id);

void cloud_upload_get_status(cloud_status_t *out);

void cloud_upload_set_event_cb(cloud_event_cb_t cb, void *ctx);

/**
 * @brief Key prefix in use (CONFIG_RMAKER_CAMERA_FILES_PREFIX unless overridden).
 *        The override is a bench tool for finding the prefix the file role's
 *        policy allows without a reflash; RAM only, "" = bucket root.
 */
const char *cloud_upload_get_prefix(void);
void cloud_upload_set_prefix(const char *prefix);

/** Longest path accepted by cloud_upload_presign_put() (after the node folder). */
#define CLOUD_PRESIGN_PATH_MAX   96
#define CLOUD_PRESIGN_DEFAULT_S  900     /* 15 min */
#define CLOUD_PRESIGN_MAX_S      3000    /* under the 1 h credential lifetime */

/**
 * @brief Presigned S3 PUT URL for `<prefix>/<node id>/<rel>`, signed with the
 *        camera's file-role credentials, so the phone can upload a file it holds
 *        straight to the bucket (the app's own S3 session is
 *        read-only). `rel` must start with `photos/` or `rec/`.
 * @param expires_s URL validity; 0 = CLOUD_PRESIGN_DEFAULT_S.
 * @param[out] out_url Heap string, caller frees.
 * @param[out] out_key Full object key (optional).
 * @return ESP_ERR_NOT_SUPPORTED without a bucket, ESP_ERR_INVALID_ARG for a
 *         path outside the allowed shape, ESP_ERR_INVALID_STATE before time
 *         sync or the node id, or the credentials fetch error.
 */
esp_err_t cloud_upload_presign_put(const char *rel, uint32_t expires_s, char **out_url,
                                   char *out_key, size_t key_size);

/** @brief Marker file for an uploaded recording (inside its directory). */
#define REC_CLOUD_MARK "cloud.mark"

/** @brief True when the recording carries the uploaded marker. */
bool cloud_upload_rec_marked(const char *rec_id);

#ifdef __cplusplus
}
#endif
