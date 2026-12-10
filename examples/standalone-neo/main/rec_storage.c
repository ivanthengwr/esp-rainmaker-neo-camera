/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <sys/stat.h>
#include <dirent.h>
#include <unistd.h>
#include <stdio.h>
#include "esp_vfs_fat.h"
#include <string.h>
#include "esp_log.h"
#include "bsp/esp-bsp.h"
#include "rec_storage.h"

static const char *TAG = "rec_storage";
static bool s_mounted;
static bool s_detect_armed;

esp_err_t rec_storage_init(void)
{
    if (s_mounted) {
        return ESP_OK;
    }
    /* The detect line must be armed before is_present() reports anything. */
    if (!s_detect_armed) {
        bsp_sdcard_detect_init();
        s_detect_armed = true;
    }
    if (!bsp_sdcard_is_present()) {
        ESP_LOGW(TAG, "no SD card present");
        return ESP_ERR_NOT_FOUND;
    }
    esp_err_t err = bsp_sdcard_mount();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "SD mount failed: %s", esp_err_to_name(err));
        return err;
    }
    s_mounted = true;
    mkdir(REC_ROOT, 0777);
    rec_storage_status_t st;
    rec_storage_get_status(&st);
    ESP_LOGI(TAG, "SD mounted at %s: %" PRIu32 " MB free of %" PRIu32 " MB",
             BSP_SD_MOUNT_POINT, st.free_mb, st.total_mb);
    return ESP_OK;
}

void rec_storage_get_status(rec_storage_status_t *out)
{
    if (!out) {
        return;
    }
    memset(out, 0, sizeof(*out));
    out->present = bsp_sdcard_is_present();
    out->mounted = s_mounted;
    if (!s_mounted) {
        return;
    }
    uint64_t total = 0, freeb = 0;
    if (esp_vfs_fat_info(BSP_SD_MOUNT_POINT, &total, &freeb) == ESP_OK) {
        out->total_mb = (uint32_t)(total / (1024 * 1024));
        out->free_mb = (uint32_t)(freeb / (1024 * 1024));
    }
}

bool rec_storage_has_space(uint32_t min_mb)
{
    rec_storage_status_t st;
    rec_storage_get_status(&st);
    return st.mounted && st.free_mb >= min_mb;
}

esp_err_t rec_storage_remove_dir(const char *dir)
{
    DIR *d = opendir(dir);
    if (!d) {
        return ESP_ERR_NOT_FOUND;
    }
    struct dirent *ent;
    char path[384];
    while ((ent = readdir(d)) != NULL) {
        if (ent->d_name[0] == '.') {
            continue;
        }
        snprintf(path, sizeof(path), "%s/%s", dir, ent->d_name);
        unlink(path);
    }
    closedir(d);
    return rmdir(dir) == 0 ? ESP_OK : ESP_FAIL;
}
