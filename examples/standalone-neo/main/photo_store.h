/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Photos on the SD card (docs/protocol.md, "Photos"). A photo is two JPEGs taken
 * back to back from the live encoder input: /sdcard/photos/<id>.jpg at the
 * stream resolution and <id>_t.jpg, a 640x360 thumbnail for lists. A
 * <id>.cloud marker means a copy was uploaded to the deployment's S3 bucket.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define PHOTO_ROOT          "/sdcard/photos"
#define PHOTO_ID_MAX        24
#define PHOTO_MIN_FREE_MB   64      /* refuse to take a photo below this */

typedef struct {
    char     id[PHOTO_ID_MAX];
    int64_t  ts_ms;        /* epoch ms from the id, 0 when the clock was unsynced */
    uint32_t bytes;        /* full-size JPEG */
    uint16_t w, h;
    bool     cloud;        /* uploaded marker present */
} photo_item_t;

typedef void (*photo_change_cb_t)(void *ctx);

/** @brief Create the photos directory (card must be mounted); prune half-written pairs. */
esp_err_t photo_store_init(void);

/**
 * @brief Take a photo now: full-size + thumbnail, ~300 ms. One at a time.
 * @return ESP_ERR_NO_MEM below the free-space floor or with no card,
 *         ESP_ERR_INVALID_STATE while another take is in progress.
 */
esp_err_t photo_take(photo_item_t *out);

/**
 * @brief Store an already-encoded JPEG as a photo (the gesture trigger frame).
 *        Written as both the full photo and the thumbnail when the picture is
 *        already thumbnail-sized; silent. Same errors as photo_take().
 */
esp_err_t photo_store_put(const uint8_t *jpeg, size_t len, uint16_t w, uint16_t h, photo_item_t *out);

/** @brief Photos on the card, newest first. */
int photo_list(photo_item_t *items, int max);

/** @brief One photo's metadata. ESP_ERR_NOT_FOUND if absent. */
esp_err_t photo_get(const char *id, photo_item_t *out);

/** @brief Delete a photo (all its files). ESP_ERR_INVALID_ARG on a bad id. */
esp_err_t photo_rm(const char *id);

/** @brief True for ids this module generates (digits only); keeps "../" out of paths. */
bool photo_id_ok(const char *id);

/** @brief Path of a photo's full JPEG (thumb=false) or thumbnail (thumb=true). */
void photo_path(const char *id, bool thumb, char *buf, size_t n);

/** @brief Set or clear the uploaded marker. */
esp_err_t photo_set_cloud(const char *id, bool uploaded);

/**
 * @brief Compact newest-first list for the `Photos` device param:
 *        `<id>,<ts_ms>,<bytes>,<cloud 0|1>` joined by `;`, no quotes (the Neo
 *        reporter embeds strings unescaped).
 * @return Bytes written, excluding NUL.
 */
int photo_list_param(char *buf, size_t cap, int max_items);

/** @brief Fired (any task) after a take, delete or marker change. */
void photo_store_set_change_cb(photo_change_cb_t cb, void *ctx);

#ifdef __cplusplus
}
#endif
