/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Root of all recordings on the card. */
#define REC_ROOT "/sdcard/rec"

/** @brief Mount the SD card if a card is present. Idempotent. */
esp_err_t rec_storage_init(void);

/** @brief Current card state. free/total are 0 when not mounted. */
typedef struct {
    bool present;
    bool mounted;
    uint32_t free_mb;
    uint32_t total_mb;
} rec_storage_status_t;

void rec_storage_get_status(rec_storage_status_t *out);

/** @brief True when the card is mounted and has at least min_mb free. */
bool rec_storage_has_space(uint32_t min_mb);

/** @brief Delete every file in a recording directory, then the directory. */
esp_err_t rec_storage_remove_dir(const char *dir);

#ifdef __cplusplus
}
#endif
