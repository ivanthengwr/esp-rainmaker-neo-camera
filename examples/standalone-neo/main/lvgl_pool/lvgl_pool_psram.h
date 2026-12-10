/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

/* LVGL object pool allocator: PSRAM instead of the default static internal-RAM
 * array. Wired in through LVGL's LV_MEM_POOL_INCLUDE / LV_MEM_POOL_ALLOC hooks
 * from the project CMakeLists.txt (they must be object-like macros: CMake drops
 * function-style compile definitions). */

#include <stddef.h>
#include "esp_heap_caps.h"

static inline void *lvgl_pool_psram_alloc(size_t size)
{
    return heap_caps_malloc(size, MALLOC_CAP_SPIRAM);
}
