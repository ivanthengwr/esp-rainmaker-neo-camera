/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <ctype.h>
#include <errno.h>
#include <dirent.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/time.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "freertos/idf_additions.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "osal_timesync.h"
#include "video_capture.h"
#include "audio_out.h"
#include "shutter_click_pcm.h"
#include "rec_storage.h"
#include "rec_format.h"
#include "photo_store.h"

static const char *TAG = "photo_store";

/* Full-size photo: native stream resolution (0 = no downscale), quality 80
 * gives ~100 KB at 720p. Thumb: the storyboard size, the one PPA downscale the
 * P4 path accepts from 720p (see rec_format.h). */
#define PHOTO_QUALITY       80
#define PHOTO_THUMB_QUALITY REC_STORY_QUALITY
#define PHOTO_THUMB_W       REC_STORY_W
#define PHOTO_THUMB_H       REC_STORY_H
#define PHOTO_SNAP_TIMEOUT  1500
#define PHOTO_SCAN_MAX      256
/* Takes run on one long-lived worker, whoever asks (console 4 KB stack,
 * app_main, the data-channel worker): the snapshot path (PPA + HW JPEG +
 * FATFS) wants ~6 KB. Its stack is in PSRAM: nothing on the path touches
 * flash, and a per-take task with an internal stack starved the SD driver
 * of DMA RAM (freed stacks are only returned by the idle task, which gets
 * little CPU while streaming). */
#define PHOTO_TAKE_STACK    (8 * 1024)
#define PHOTO_TAKE_PRIO     4

static SemaphoreHandle_t s_lock;
static SemaphoreHandle_t s_take_kick;   /* request -> worker */
static SemaphoreHandle_t s_take_done;   /* worker -> requester */
static bool s_build_job;                /* the next worker wake-up builds the index, not a take */
static photo_change_cb_t s_change_cb;
static void *s_change_ctx;

/* In-RAM index of the directory, newest first. Listing used to open every
 * photo for its size and JPEG dimensions on each request: 64 photos (192 FAT
 * entries with thumbs and markers) took 7.5-8.5 s on the card while streaming,
 * which is the phone's 8 s request timeout ("camera did not respond" on the
 * Photos sheet). The directory is scanned once, by the worker at
 * boot or on the first list, and kept current by take/put/rm/cloud. */
static SemaphoreHandle_t s_idx_lock;
static photo_item_t *s_idx;             /* PSRAM, PHOTO_SCAN_MAX entries */
static int s_idx_n;
static bool s_idx_valid;

static void notify_changed(void)
{
    if (s_change_cb) {
        s_change_cb(s_change_ctx);
    }
}

void photo_store_set_change_cb(photo_change_cb_t cb, void *ctx)
{
    s_change_ctx = ctx;
    s_change_cb = cb;
}

bool photo_id_ok(const char *id)
{
    if (!id || !id[0] || strlen(id) >= PHOTO_ID_MAX) {
        return false;
    }
    for (; *id; id++) {
        if (!isdigit((unsigned char)*id)) {
            return false;
        }
    }
    return true;
}

void photo_path(const char *id, bool thumb, char *buf, size_t n)
{
    snprintf(buf, n, "%s/%s%s.jpg", PHOTO_ROOT, id, thumb ? "_t" : "");
}

static void marker_path(const char *id, char *buf, size_t n)
{
    snprintf(buf, n, "%s/%s.cloud", PHOTO_ROOT, id);
}

static bool file_size(const char *path, uint32_t *out)
{
    struct stat st;
    if (stat(path, &st) != 0) {
        return false;
    }
    *out = (uint32_t)st.st_size;
    return true;
}

/* Reads the frame size from the SOF0/SOF2 marker; 0/0 if not found. Buffers
 * live on the heap: callers include the 4 KB console task and app_main. */
#define JPEG_HDR_SCAN 4096
static void jpeg_dimensions(const char *path, uint16_t *w, uint16_t *h)
{
    *w = 0;
    *h = 0;
    FILE *f = fopen(path, "rb");
    if (!f) {
        return;
    }
    uint8_t *hdr = malloc(JPEG_HDR_SCAN);
    if (!hdr) {
        fclose(f);
        return;
    }
    size_t n = fread(hdr, 1, JPEG_HDR_SCAN, f);
    fclose(f);
    for (size_t i = 2; i + 9 < n; ) {
        if (hdr[i] != 0xFF) {
            i++;
            continue;
        }
        uint8_t m = hdr[i + 1];
        if (m == 0xC0 || m == 0xC2) {
            *h = (uint16_t)((hdr[i + 5] << 8) | hdr[i + 6]);
            *w = (uint16_t)((hdr[i + 7] << 8) | hdr[i + 8]);
            break;
        }
        if (m == 0xD8 || (m >= 0xD0 && m <= 0xD7) || m == 0x01 || m == 0xFF) {
            i += 2;
            continue;
        }
        size_t seg = ((size_t)hdr[i + 2] << 8) | hdr[i + 3];
        i += 2 + seg;
    }
    free(hdr);
}

esp_err_t photo_get(const char *id, photo_item_t *out)
{
    if (!photo_id_ok(id)) {
        return ESP_ERR_INVALID_ARG;
    }
    char path[96];
    photo_path(id, false, path, sizeof(path));
    uint32_t bytes = 0;
    if (!file_size(path, &bytes)) {
        return ESP_ERR_NOT_FOUND;
    }
    memset(out, 0, sizeof(*out));
    strlcpy(out->id, id, sizeof(out->id));
    out->bytes = bytes;
    /* Ids are epoch ms when the clock was synced at capture, boot ms otherwise. */
    unsigned long long key = strtoull(id, NULL, 10);
    out->ts_ms = key > 1000000000000ULL ? (int64_t)key : 0;
    jpeg_dimensions(path, &out->w, &out->h);
    marker_path(id, path, sizeof(path));
    struct stat st;
    out->cloud = stat(path, &st) == 0;
    return ESP_OK;
}

/* Full-size photo ids in the directory (names "<digits>.jpg"), newest first. */
static int cmp_desc(const void *a, const void *b)
{
    return strcmp(*(const char **)b, *(const char **)a);
}

static int scan_ids(char **ids, int max)
{
    DIR *d = opendir(PHOTO_ROOT);
    if (!d) {
        return 0;
    }
    int count = 0;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL && count < max) {
        const char *name = ent->d_name;
        size_t len = strlen(name);
        if (len < 5 || strcmp(name + len - 4, ".jpg") != 0 || len - 4 >= PHOTO_ID_MAX) {
            continue;
        }
        char id[PHOTO_ID_MAX];
        memcpy(id, name, len - 4);
        id[len - 4] = '\0';
        if (!photo_id_ok(id)) {         /* skips "<id>_t.jpg" */
            continue;
        }
        ids[count] = strdup(id);
        if (ids[count]) {
            count++;
        }
    }
    closedir(d);
    qsort(ids, count, sizeof(char *), cmp_desc);
    return count;
}

/* The slow path: walk the directory and open every photo. */
static int scan_all(photo_item_t *items, int max)
{
    char **ids = calloc(PHOTO_SCAN_MAX, sizeof(char *));
    if (!ids) {
        return 0;
    }
    int count = scan_ids(ids, PHOTO_SCAN_MAX);
    int n = 0;
    for (int i = 0; i < count; i++) {
        if (n < max && photo_get(ids[i], &items[n]) == ESP_OK) {
            n++;
        }
        free(ids[i]);
    }
    free(ids);
    return n;
}

/* s_idx_lock held. */
static void index_build_locked(void)
{
    if (!s_idx) {
        s_idx = heap_caps_calloc(PHOTO_SCAN_MAX, sizeof(photo_item_t), MALLOC_CAP_SPIRAM);
    }
    if (!s_idx) {
        return;
    }
    int64_t t0 = esp_timer_get_time();
    s_idx_n = scan_all(s_idx, PHOTO_SCAN_MAX);
    s_idx_valid = true;
    ESP_LOGI(TAG, "indexed %d photo(s) in %lld ms", s_idx_n, (long long)((esp_timer_get_time() - t0) / 1000));
}

/* Ids are zero-padded millisecond keys, so string order is time order. */
static void index_add(const photo_item_t *it)
{
    if (!s_idx_lock) {
        return;
    }
    xSemaphoreTake(s_idx_lock, portMAX_DELAY);
    if (s_idx_valid && s_idx) {
        if (s_idx_n == PHOTO_SCAN_MAX) {
            s_idx_n--;                  /* the list never showed more than this anyway */
        }
        int pos = 0;
        while (pos < s_idx_n && strcmp(s_idx[pos].id, it->id) > 0) {
            pos++;
        }
        memmove(&s_idx[pos + 1], &s_idx[pos], (size_t)(s_idx_n - pos) * sizeof(*s_idx));
        s_idx[pos] = *it;
        s_idx_n++;
    }
    xSemaphoreGive(s_idx_lock);
}

static int index_find_locked(const char *id)
{
    for (int i = 0; i < s_idx_n; i++) {
        if (strcmp(s_idx[i].id, id) == 0) {
            return i;
        }
    }
    return -1;
}

static void index_remove(const char *id)
{
    if (!s_idx_lock) {
        return;
    }
    xSemaphoreTake(s_idx_lock, portMAX_DELAY);
    int i = s_idx_valid && s_idx ? index_find_locked(id) : -1;
    if (i >= 0) {
        memmove(&s_idx[i], &s_idx[i + 1], (size_t)(s_idx_n - i - 1) * sizeof(*s_idx));
        s_idx_n--;
    }
    xSemaphoreGive(s_idx_lock);
}

static void index_set_cloud(const char *id, bool cloud)
{
    if (!s_idx_lock) {
        return;
    }
    xSemaphoreTake(s_idx_lock, portMAX_DELAY);
    int i = s_idx_valid && s_idx ? index_find_locked(id) : -1;
    if (i >= 0) {
        s_idx[i].cloud = cloud;
    }
    xSemaphoreGive(s_idx_lock);
}

int photo_list(photo_item_t *items, int max)
{
    if (max <= 0) {
        return 0;
    }
    if (!s_idx_lock) {
        return scan_all(items, max);    /* store not initialised: no card, or asked before init */
    }
    xSemaphoreTake(s_idx_lock, portMAX_DELAY);
    if (!s_idx_valid) {
        index_build_locked();
    }
    int n = 0;
    if (s_idx_valid && s_idx) {
        n = s_idx_n < max ? s_idx_n : max;
        memcpy(items, s_idx, (size_t)n * sizeof(*items));
    }
    xSemaphoreGive(s_idx_lock);
    if (!s_idx_valid) {
        return scan_all(items, max);    /* index buffer unavailable */
    }
    return n;
}

int photo_list_param(char *buf, size_t cap, int max_items)
{
    buf[0] = '\0';
    if (max_items <= 0) {
        return 0;
    }
    photo_item_t *items = calloc((size_t)max_items, sizeof(photo_item_t));
    if (!items) {
        return 0;
    }
    int n = photo_list(items, max_items);
    size_t pos = 0;
    for (int i = 0; i < n && cap - pos >= 64; i++) {
        const photo_item_t *it = &items[i];
        pos += snprintf(buf + pos, cap - pos, "%s%s,%lld,%lu,%d",
                        i ? ";" : "", it->id, (long long)it->ts_ms,
                        (unsigned long)it->bytes, it->cloud ? 1 : 0);
    }
    free(items);
    return (int)pos;
}

/*
 * Writes data to path, retrying a failed attempt. The SD card shares the SDMMC
 * controller with the Wi-Fi link (esp_hosted SDIO on slot 1), and
 * the card returned read timeouts (0x107, data CRC) for ~4 s as a two-way video
 * session wound down, which silently lost two photos. The bytes stay in RAM, so
 * a retry costs only time; the back-off (~4 s in all) keeps a take inside the
 * app's 8 s request timeout.
 */
static const uint16_t s_write_backoff_ms[] = { 300, 600, 1200, 2000 };

static bool write_file(const char *path, const uint8_t *data, size_t len)
{
    const int attempts = (int)(sizeof(s_write_backoff_ms) / sizeof(s_write_backoff_ms[0])) + 1;
    for (int i = 0; i < attempts; i++) {
        errno = 0;
        FILE *f = fopen(path, "wb");
        bool ok = f && fwrite(data, 1, len, f) == len;
        if (f && fclose(f) != 0) {
            ok = false;
        }
        if (ok) {
            if (i > 0) {
                ESP_LOGW(TAG, "%s written on attempt %d", path, i + 1);
            }
            return true;
        }
        ESP_LOGW(TAG, "write %s failed (attempt %d/%d, errno %d)", path, i + 1, attempts, errno);
        unlink(path);
        if (i + 1 < attempts) {
            vTaskDelay(pdMS_TO_TICKS(s_write_backoff_ms[i]));
        }
    }
    return false;
}

/* Grabs one JPEG from the live capture pipeline into path. */
static esp_err_t save_snapshot(const char *path, uint8_t q, uint16_t w, uint16_t h,
                               uint32_t *out_len, uint16_t *out_w, uint16_t *out_h)
{
    uint8_t *jpeg = NULL;
    size_t jlen = 0;
    esp_err_t err = video_capture_get_snapshot_ex(&jpeg, &jlen, q, w, h, PHOTO_SNAP_TIMEOUT, out_w, out_h);
    if (err != ESP_OK || !jpeg) {
        return err == ESP_OK ? ESP_FAIL : err;
    }
    bool ok = write_file(path, jpeg, jlen);
    video_capture_snapshot_free(jpeg);
    if (out_len) {
        *out_len = (uint32_t)jlen;
    }
    return ok ? ESP_OK : ESP_FAIL;
}

/* Capture on the caller's behalf; s_lock is held. */
static esp_err_t do_take(photo_item_t *out)
{
    esp_err_t ret = ESP_OK;
    photo_item_t it = {0};
    rec_storage_status_t sd;
    rec_storage_get_status(&sd);
    if (!sd.mounted) {
        return ESP_ERR_NOT_FOUND;
    }
    if (sd.free_mb < PHOTO_MIN_FREE_MB) {
        return ESP_ERR_NO_MEM;
    }
    /* Same id rule as recordings: epoch ms when synced, boot ms otherwise. */
    {
        uint64_t key = (uint64_t)(esp_timer_get_time() / 1000);
        if (osal_timesync_is_synced()) {
            struct timeval tv;
            gettimeofday(&tv, NULL);
            key = (uint64_t)tv.tv_sec * 1000 + tv.tv_usec / 1000;
            it.ts_ms = (int64_t)key;
        }
        snprintf(it.id, sizeof(it.id), "%013llu", (unsigned long long)key);
    }
    /* The click plays while the frame is being grabbed. */
    audio_out_play_clip(shutter_click_pcm, SHUTTER_CLICK_SAMPLES, false);

    char full[96], thumb[96];
    photo_path(it.id, false, full, sizeof(full));
    photo_path(it.id, true, thumb, sizeof(thumb));
    int64_t t0 = esp_timer_get_time();
    ret = save_snapshot(full, PHOTO_QUALITY, 0, 0, &it.bytes, &it.w, &it.h);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "photo %s not saved: %s", it.id, esp_err_to_name(ret));
        unlink(full);
        goto done;
    }
    /* The thumb is the next frame, ~70 ms later; fine for a list image. */
    if (save_snapshot(thumb, PHOTO_THUMB_QUALITY, PHOTO_THUMB_W, PHOTO_THUMB_H, NULL, NULL, NULL) != ESP_OK) {
        ESP_LOGW(TAG, "%s: thumbnail failed, keeping the photo", it.id);
        unlink(thumb);
    }
    ESP_LOGI(TAG, "photo %s: %ux%u, %lu bytes in %lld ms", it.id, it.w, it.h,
             (unsigned long)it.bytes, (long long)((esp_timer_get_time() - t0) / 1000));
    index_add(&it);
    if (out) {
        *out = it;
    }
done:
    return ret;
}

/* One job at a time (s_lock), so a single slot is enough. */
static struct {
    photo_item_t *out;
    esp_err_t ret;
} s_take_job;

static void take_worker(void *arg)
{
    (void)arg;
    while (true) {
        xSemaphoreTake(s_take_kick, portMAX_DELAY);
        if (s_build_job) {
            /* Boot-time index build. A take kicked meanwhile is counted and
             * runs on the next pass; photo_list() meanwhile waits on s_idx_lock. */
            s_build_job = false;
            xSemaphoreTake(s_idx_lock, portMAX_DELAY);
            if (!s_idx_valid) {
                index_build_locked();
            }
            xSemaphoreGive(s_idx_lock);
            continue;
        }
        s_take_job.ret = do_take(s_take_job.out);
        xSemaphoreGive(s_take_done);
    }
}

esp_err_t photo_take(photo_item_t *out)
{
    if (!s_lock) {
        return ESP_ERR_NOT_FOUND;   /* store never came up: no card at boot */
    }
    if (xSemaphoreTake(s_lock, 0) != pdTRUE) {
        return ESP_ERR_INVALID_STATE;
    }
    s_take_job.out = out;
    s_take_job.ret = ESP_FAIL;
    xSemaphoreGive(s_take_kick);
    xSemaphoreTake(s_take_done, portMAX_DELAY);
    esp_err_t ret = s_take_job.ret;
    xSemaphoreGive(s_lock);
    if (ret == ESP_OK) {
        notify_changed();
    }
    return ret;
}

esp_err_t photo_store_put(const uint8_t *jpeg, size_t len, uint16_t w, uint16_t h, photo_item_t *out)
{
    if (!jpeg || len == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_lock) {
        return ESP_ERR_NOT_FOUND;   /* store never came up: no card at boot */
    }
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(2000)) != pdTRUE) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t ret = ESP_OK;
    photo_item_t it = {0};
    rec_storage_status_t sd;
    rec_storage_get_status(&sd);
    if (!sd.mounted) {
        ret = ESP_ERR_NOT_FOUND;
    } else if (sd.free_mb < PHOTO_MIN_FREE_MB) {
        ret = ESP_ERR_NO_MEM;
    }
    if (ret == ESP_OK) {
        uint64_t key = (uint64_t)(esp_timer_get_time() / 1000);
        if (osal_timesync_is_synced()) {
            struct timeval tv;
            gettimeofday(&tv, NULL);
            key = (uint64_t)tv.tv_sec * 1000 + tv.tv_usec / 1000;
            it.ts_ms = (int64_t)key;
        }
        snprintf(it.id, sizeof(it.id), "%013llu", (unsigned long long)key);
        char full[96], thumb[96];
        photo_path(it.id, false, full, sizeof(full));
        photo_path(it.id, true, thumb, sizeof(thumb));
        if (!write_file(full, jpeg, len)) {
            unlink(full);
            ret = ESP_FAIL;
        } else {
            /* The trigger frame is thumbnail-sized already: the same bytes
             * serve the list, no second encode. */
            if (!write_file(thumb, jpeg, len)) {
                unlink(thumb);
            }
            it.bytes = (uint32_t)len;
            it.w = w;
            it.h = h;
            ESP_LOGI(TAG, "photo %s stored: %ux%u, %lu bytes", it.id, w, h, (unsigned long)len);
            index_add(&it);
            if (out) {
                *out = it;
            }
        }
    }
    xSemaphoreGive(s_lock);
    if (ret == ESP_OK) {
        notify_changed();
    }
    return ret;
}

esp_err_t photo_rm(const char *id)
{
    if (!photo_id_ok(id)) {
        return ESP_ERR_INVALID_ARG;
    }
    char path[96];
    photo_path(id, false, path, sizeof(path));
    int rc = unlink(path);
    photo_path(id, true, path, sizeof(path));
    unlink(path);
    marker_path(id, path, sizeof(path));
    unlink(path);
    index_remove(id);
    if (rc != 0) {
        return ESP_ERR_NOT_FOUND;
    }
    notify_changed();
    return ESP_OK;
}

esp_err_t photo_set_cloud(const char *id, bool uploaded)
{
    if (!photo_id_ok(id)) {
        return ESP_ERR_INVALID_ARG;
    }
    char path[96];
    marker_path(id, path, sizeof(path));
    if (uploaded) {
        FILE *f = fopen(path, "w");
        if (!f) {
            return ESP_FAIL;
        }
        fclose(f);
    } else {
        unlink(path);
    }
    index_set_cloud(id, uploaded);
    notify_changed();
    return ESP_OK;
}

/* Thumbs and markers without a full photo are leftovers of an interrupted
 * take or delete: drop them so the list never shows a broken entry. */
static void prune_orphans(void)
{
    DIR *d = opendir(PHOTO_ROOT);
    if (!d) {
        return;
    }
    char **names = calloc(PHOTO_SCAN_MAX, sizeof(char *));
    if (!names) {
        closedir(d);
        return;
    }
    int count = 0;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL && count < PHOTO_SCAN_MAX) {
        const char *sfx = NULL;
        size_t len = strlen(ent->d_name);
        if (len > 6 && strcmp(ent->d_name + len - 6, "_t.jpg") == 0) {
            sfx = "_t.jpg";
        } else if (len > 6 && strcmp(ent->d_name + len - 6, ".cloud") == 0) {
            sfx = ".cloud";
        }
        if (sfx) {
            names[count] = strdup(ent->d_name);
            if (names[count]) {
                count++;
            }
        }
    }
    closedir(d);
    for (int i = 0; i < count; i++) {
        char id[PHOTO_ID_MAX] = "";
        size_t idlen = strlen(names[i]) - 6;
        if (idlen < sizeof(id)) {
            memcpy(id, names[i], idlen);
            id[idlen] = '\0';
        }
        char full[96];
        struct stat st;
        photo_path(id, false, full, sizeof(full));
        if (!photo_id_ok(id) || stat(full, &st) != 0) {
            snprintf(full, sizeof(full), "%s/%s", PHOTO_ROOT, names[i]);
            ESP_LOGW(TAG, "removing orphan %s", names[i]);
            unlink(full);
        }
        free(names[i]);
    }
    free(names);
}

esp_err_t photo_store_init(void)
{
    rec_storage_status_t sd;
    rec_storage_get_status(&sd);
    if (!sd.mounted) {
        return ESP_ERR_NOT_FOUND;
    }
    if (!s_lock) {
        s_lock = xSemaphoreCreateMutex();
        s_take_kick = xSemaphoreCreateCounting(2, 0);   /* one take + one index build */
        s_take_done = xSemaphoreCreateBinary();
        s_idx_lock = xSemaphoreCreateMutex();
        if (!s_lock || !s_take_kick || !s_take_done || !s_idx_lock ||
            xTaskCreateWithCaps(take_worker, "photo_take", PHOTO_TAKE_STACK, NULL, PHOTO_TAKE_PRIO, NULL,
                                MALLOC_CAP_SPIRAM) != pdPASS) {
            ESP_LOGE(TAG, "photo worker unavailable");
            return ESP_ERR_NO_MEM;
        }
    }
    struct stat st;
    if (stat(PHOTO_ROOT, &st) != 0 && mkdir(PHOTO_ROOT, 0777) != 0) {
        ESP_LOGE(TAG, "cannot create %s", PHOTO_ROOT);
        return ESP_FAIL;
    }
    prune_orphans();
    /* Build the index off the boot path, on the worker. */
    s_build_job = true;
    xSemaphoreGive(s_take_kick);
    ESP_LOGI(TAG, "photos ready");
    return ESP_OK;
}
