/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * SD-card video+audio recorder. Frames are teed from the KVS outbound senders
 * (kvs_media_set_frame_sink), queued to a low-priority writer task, and written
 * as Annex-B H.264 / raw Opus segments with a per-frame index and a manifest.
 * The tap runs on the sender threads, so it only copies into a ring and never
 * touches the card; SD latency cannot back-pressure the WebRTC path.
 */

#include <string.h>
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/idf_additions.h"
#include "freertos/ringbuf.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "osal_timesync.h"
#include <sys/time.h>
#include "kvs_media_ext.h"
#include "video_capture.h"
#include "video_raw_sink.h"
#include "rec_storage.h"
#include "rec_format.h"
#include "rec_recorder.h"

static const char *TAG = "rec_recorder";

/* Encoded frame size, for the manifest (the app's MP4 export reads it). The
 * stream and the recording share one encoder: CONFIG_VIDEO_ENC_* when the
 * encode is PPA-scaled, else the 720p camera frame. */
#if CONFIG_VIDEO_ENC_WIDTH > 0 && CONFIG_VIDEO_ENC_HEIGHT > 0
#define REC_ENC_WIDTH   CONFIG_VIDEO_ENC_WIDTH
#define REC_ENC_HEIGHT  CONFIG_VIDEO_ENC_HEIGHT
#else
#define REC_ENC_WIDTH   1280
#define REC_ENC_HEIGHT  720
#endif

/* Ring holds ~2 s of 1 Mbps video + audio so a FAT allocation stall (64 KB
 * clusters) cannot drop frames. Each item is a small header + payload. */
#define REC_RING_BYTES     (512 * 1024)
#define REC_WRITER_STACK   6144
#define REC_WRITER_PRIO    3          /* below media (encoder 4, players); above idle */
#define REC_MAX_FRAME      (256 * 1024)
#define REC_PARAMSET_MAX   256        /* cached SPS+PPS bytes */

typedef struct {
    uint32_t len;
    uint64_t pts_us;
    uint8_t  is_video;
    uint8_t  keyframe;
} rec_item_hdr_t;

typedef struct {
    /* lifecycle */
    volatile bool     recording;   /* accept frames into the ring */
    volatile bool     run;         /* writer task alive */
    RingbufHandle_t   ring;
    TaskHandle_t      writer;
    SemaphoreHandle_t lock;        /* guards start/stop + the fields below */
    SemaphoreHandle_t drained;     /* writer -> stop: ring empty, segment closed */

    char     id[40];
    char     dir[64];
    uint64_t start_us;             /* esp_timer at start, for pts and elapsed */
    int64_t  start_wall_ms;        /* wall clock at start, 0 if unsynced */

    /* current segment (writer task only) */
    FILE    *vseg, *vidx, *aseg, *aidx;
    uint32_t seg;                  /* current segment number */
    uint32_t vseg_off, aseg_off;   /* write offset within the segment files */
    uint64_t seg_base_us;          /* pts of the first frame in this segment */

    uint8_t  paramsets[REC_PARAMSET_MAX];
    uint32_t paramsets_len;        /* cached SPS+PPS from the first IDR seen */
    bool     have_paramsets;
    bool     waiting_first_idr;    /* drop video until the first keyframe */

    uint32_t frames_written;
    uint32_t frames_dropped;
    uint32_t bytes_written;
    uint32_t v_count;              /* video frames in the whole recording */
    bool     poster_done;
} rec_ctx_t;

static rec_ctx_t s_rec;
static rec_change_cb_t s_change_cb;
static void *s_change_ctx;
static rec_change_cb_t s_state_cb;
static void *s_state_ctx;

/* ---- helpers -------------------------------------------------------------- */

/* Extract SPS(7)+PPS(8) NALs (with their start codes) from an Annex-B access
 * unit into the cache, so any segment can be made self-contained. */
static void cache_paramsets(const uint8_t *data, uint32_t len)
{
    if (s_rec.have_paramsets || len < 5) {
        return;
    }
    uint32_t out = 0;
    size_t i = 0;
    while (i + 4 < len) {
        /* find a 3- or 4-byte start code */
        if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1) {
            size_t sc = 3;
            size_t nal = i + sc;
            uint8_t type = data[nal] & 0x1F;
            /* find next start code to bound this NAL */
            size_t j = nal + 1;
            while (j + 3 < len && !(data[j] == 0 && data[j + 1] == 0 && data[j + 2] == 1)) {
                j++;
            }
            size_t end = (j + 3 < len) ? j : len;
            if (type == 7 || type == 8) {
                size_t seg = end - i;   /* include the start code */
                if (out + seg <= sizeof(s_rec.paramsets)) {
                    memcpy(s_rec.paramsets + out, data + i, seg);
                    out += seg;
                }
            }
            i = end;
        } else {
            i++;
        }
    }
    if (out > 0) {
        s_rec.paramsets_len = out;
        s_rec.have_paramsets = true;
        ESP_LOGI(TAG, "cached SPS/PPS (%" PRIu32 " bytes)", out);
    }
}

static bool au_has_paramsets(const uint8_t *data, uint32_t len)
{
    size_t i = 0;
    bool sps = false, pps = false;
    while (i + 4 < len) {
        if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1) {
            uint8_t type = data[i + 3] & 0x1F;
            if (type == 7) sps = true;
            if (type == 8) pps = true;
            i += 4;
        } else {
            i++;
        }
    }
    return sps && pps;
}

static void close_segment(void)
{
    if (s_rec.vseg) { fclose(s_rec.vseg); s_rec.vseg = NULL; }
    if (s_rec.vidx) { fclose(s_rec.vidx); s_rec.vidx = NULL; }
    if (s_rec.aseg) { fclose(s_rec.aseg); s_rec.aseg = NULL; }
    if (s_rec.aidx) { fclose(s_rec.aidx); s_rec.aidx = NULL; }
}

static bool open_segment(uint32_t seg)
{
    char path[96];
    close_segment();
    /* vseg is the writer's "segment open" gate, so publish it last. */
    snprintf(path, sizeof(path), "%s/v_%03" PRIu32 ".h264", s_rec.dir, seg);
    FILE *vseg = fopen(path, "wb");
    snprintf(path, sizeof(path), "%s/v_%03" PRIu32 ".idx", s_rec.dir, seg);
    s_rec.vidx = fopen(path, "wb");
    snprintf(path, sizeof(path), "%s/a_%03" PRIu32 ".opus", s_rec.dir, seg);
    s_rec.aseg = fopen(path, "wb");
    snprintf(path, sizeof(path), "%s/a_%03" PRIu32 ".idx", s_rec.dir, seg);
    s_rec.aidx = fopen(path, "wb");
    if (!vseg || !s_rec.vidx || !s_rec.aseg || !s_rec.aidx) {
        ESP_LOGE(TAG, "segment %" PRIu32 " open failed", seg);
        if (vseg) {
            fclose(vseg);
        }
        close_segment();
        return false;
    }
    s_rec.seg = seg;
    s_rec.vseg_off = 0;
    s_rec.aseg_off = 0;
    s_rec.vseg = vseg;
    return true;
}

static void write_index(FILE *idx, uint32_t off, uint32_t size, uint32_t flags,
                        uint32_t seg, uint64_t pts_us)
{
    rec_index_entry_t e = { .offset = off, .size = size, .flags = flags, .seg = seg, .pts_us = pts_us };
    fwrite(&e, sizeof(e), 1, idx);
}

/* One dequeued frame -> current segment. Handles segment rotation (on video
 * keyframes) and prepends cached SPS/PPS to any IDR that lacks them. */
static void writer_handle(const rec_item_hdr_t *h, const uint8_t *payload)
{
    uint64_t rel_us = h->pts_us - s_rec.start_us;

    if (h->is_video) {
        if (s_rec.waiting_first_idr) {
            if (!h->keyframe) {
                return;                 /* a recording must begin on an IDR */
            }
            s_rec.waiting_first_idr = false;
            s_rec.seg_base_us = h->pts_us;
        }
        /* Rotate on a keyframe once the segment is long enough. */
        if (h->keyframe && s_rec.vseg &&
            (h->pts_us - s_rec.seg_base_us) >= (uint64_t)REC_SEGMENT_MS * 1000) {
            if (open_segment(s_rec.seg + 1)) {
                s_rec.seg_base_us = h->pts_us;
            }
        }
        if (!s_rec.vseg) {
            return;
        }
        uint32_t flags = h->keyframe ? REC_FLAG_KEYFRAME : 0;
        bool prepend = h->keyframe && s_rec.have_paramsets && !au_has_paramsets(payload, h->len);
        uint32_t off = s_rec.vseg_off;
        if (prepend) {
            fwrite(s_rec.paramsets, 1, s_rec.paramsets_len, s_rec.vseg);
            s_rec.vseg_off += s_rec.paramsets_len;
            flags |= REC_FLAG_PARAMSETS;
        } else if (h->keyframe && au_has_paramsets(payload, h->len)) {
            flags |= REC_FLAG_PARAMSETS;
        }
        fwrite(payload, 1, h->len, s_rec.vseg);
        write_index(s_rec.vidx, off, h->len + (prepend ? s_rec.paramsets_len : 0),
                    flags, s_rec.seg, rel_us);
        s_rec.vseg_off += h->len;
        s_rec.v_count++;
    } else {
        if (s_rec.waiting_first_idr || !s_rec.aseg) {
            return;                     /* no audio before the first video IDR */
        }
        uint32_t off = s_rec.aseg_off;
        fwrite(payload, 1, h->len, s_rec.aseg);
        write_index(s_rec.aidx, off, h->len, 0, s_rec.seg, rel_us);
        s_rec.aseg_off += h->len;
    }
    s_rec.frames_written++;
    s_rec.bytes_written += h->len;
}

static void writer_task(void *arg)
{
    (void)arg;
    while (s_rec.run) {
        size_t item_size = 0;
        void *item = xRingbufferReceive(s_rec.ring, &item_size, pdMS_TO_TICKS(200));
        if (!item) {
            /* Ring empty. If a stop is pending, the writer (the only task that
             * touches the FILEs) finalises the segment and hands over. */
            if (!s_rec.recording && s_rec.vseg) {
                close_segment();
                xSemaphoreGive(s_rec.drained);
            }
            continue;
        }
        if (item_size >= sizeof(rec_item_hdr_t)) {
            const rec_item_hdr_t *h = (const rec_item_hdr_t *)item;
            const uint8_t *payload = (const uint8_t *)item + sizeof(*h);
            if (s_rec.vseg) {           /* keep draining after stop */
                writer_handle(h, payload);
            }
        }
        vRingbufferReturnItem(s_rec.ring, item);
        /* Periodic flush + fsync so a power cut or reset loses at most a few
         * seconds; FAT only updates the directory entry (file size) on sync. */
        if ((s_rec.frames_written & 0x3F) == 0 && s_rec.vseg) {
            fflush(s_rec.vseg);  fsync(fileno(s_rec.vseg));
            fflush(s_rec.vidx);  fsync(fileno(s_rec.vidx));
            fflush(s_rec.aseg);  fsync(fileno(s_rec.aseg));
            fflush(s_rec.aidx);  fsync(fileno(s_rec.aidx));
        }
    }
    vTaskDelete(NULL);
}

/* ---- media tap (runs on the KVS sender threads) --------------------------- */

static void frame_sink(bool is_video, const uint8_t *data, uint32_t len,
                       bool keyframe, uint64_t pts_us, void *ctx)
{
    (void)ctx;
    if (!s_rec.recording || len == 0 || len > REC_MAX_FRAME) {
        return;
    }
    /* Cache parameter sets from the first keyframe regardless of ring state. */
    if (is_video && keyframe && !s_rec.have_paramsets) {
        cache_paramsets(data, len);
    }
    rec_item_hdr_t h = { .len = len, .pts_us = pts_us,
                         .is_video = is_video, .keyframe = keyframe };
    /* Two-part send would need a reserve; instead stage into a small stack copy
     * header + payload via a scratch. Use SendFromISR-free path: allocate on
     * the ring in one shot by composing into a temp only if it fits. */
    UBaseType_t ok = pdFALSE;
    void *slot = NULL;
    size_t total = sizeof(h) + len;
    if (xRingbufferSendAcquire(s_rec.ring, &slot, total, 0) == pdTRUE) {
        memcpy(slot, &h, sizeof(h));
        memcpy((uint8_t *)slot + sizeof(h), data, len);
        ok = xRingbufferSendComplete(s_rec.ring, slot);
    }
    if (ok != pdTRUE) {
        s_rec.frames_dropped++;
    }
}

/* ---- poster + storyboard ---------------------------------------------------- */

/* Grabs a REC_STORY_W x REC_STORY_H JPEG from the live capture pipeline into path. */
static bool save_snapshot(const char *path, size_t *out_len)
{
    uint8_t *jpeg = NULL;
    size_t jlen = 0;
    if (video_capture_get_snapshot_scaled(&jpeg, &jlen, REC_STORY_QUALITY, REC_STORY_W,
                                          REC_STORY_H, 1500) != ESP_OK || !jpeg) {
        return false;
    }
    FILE *f = fopen(path, "wb");
    bool ok = f && fwrite(jpeg, 1, jlen, f) == jlen;
    if (f) {
        fclose(f);
    }
    video_capture_snapshot_free(jpeg);
    if (out_len) {
        *out_len = jlen;
    }
    return ok;
}

/* Storyboard: a converted raw sink (the bus crops and PPA-scales each camera
 * frame to the LCD size on the sink's own task, like the live preview), JPEG
 * encoded with the HW engine and appended to s_000.bin while recording. The
 * sink is registered once at init while DMA RAM is free and only enabled
 * between start and stop. s_story.lock orders the sink task against stop,
 * which closes the files; the sink is disabled first so nothing new queues. */
static struct {
    video_raw_sink_handle_t sink;
    SemaphoreHandle_t lock;
    FILE    *bin, *idx;
    uint32_t off, count, failed;
} s_story;

static void story_on_frame(const video_raw_frame_t *frame, void *user)
{
    (void)user;
    if (!s_rec.recording || frame->fourcc != VIDEO_FOURCC_RGB565) {
        return;
    }
    uint64_t pts_us = frame->timestamp_us > s_rec.start_us ? frame->timestamp_us - s_rec.start_us : 0;
    uint8_t *jpeg = NULL;
    size_t jlen = 0;
    if (video_capture_jpeg_encode_rgb565(frame->buffer, frame->width, frame->height,
                                         REC_STORY_IMG_QUALITY, &jpeg, &jlen) != ESP_OK || !jpeg) {
        s_story.failed++;
        return;
    }
    xSemaphoreTake(s_story.lock, portMAX_DELAY);
    if (s_rec.recording && s_story.bin && s_story.idx) {
        if (fwrite(jpeg, 1, jlen, s_story.bin) == jlen) {
            rec_index_entry_t e = { .offset = s_story.off, .size = (uint32_t)jlen, .flags = 0,
                                    .seg = 0, .pts_us = pts_us };
            fwrite(&e, sizeof(e), 1, s_story.idx);
            s_story.off += (uint32_t)jlen;
            s_story.count++;
            if (s_story.count % REC_STORY_SYNC_EVERY == 0) {
                fflush(s_story.bin);  fsync(fileno(s_story.bin));
                fflush(s_story.idx);  fsync(fileno(s_story.idx));
            }
        } else {
            s_story.failed++;
        }
    }
    xSemaphoreGive(s_story.lock);
    video_capture_snapshot_free(jpeg);
}

/* Called with s_rec.lock held, before recording=true. */
static void story_open(void)
{
    if (!s_story.sink) {
        return;
    }
    char path[96];
    xSemaphoreTake(s_story.lock, portMAX_DELAY);
    snprintf(path, sizeof(path), "%s/s_000.bin", s_rec.dir);
    s_story.bin = fopen(path, "wb");
    snprintf(path, sizeof(path), "%s/s_000.idx", s_rec.dir);
    s_story.idx = fopen(path, "wb");
    s_story.off = 0;
    s_story.count = 0;
    s_story.failed = 0;
    if (!s_story.bin || !s_story.idx) {
        ESP_LOGW(TAG, "storyboard files unavailable; device playback will have no images");
    }
    xSemaphoreGive(s_story.lock);
    video_raw_sink_set_enabled(s_story.sink, true);
}

/* Called with s_rec.lock held, after recording=false. */
static void story_close(void)
{
    if (!s_story.sink) {
        return;
    }
    video_raw_sink_set_enabled(s_story.sink, false);
    xSemaphoreTake(s_story.lock, portMAX_DELAY);
    if (s_story.bin) { fclose(s_story.bin); s_story.bin = NULL; }
    if (s_story.idx) { fclose(s_story.idx); s_story.idx = NULL; }
    xSemaphoreGive(s_story.lock);
    ESP_LOGI(TAG, "storyboard: %" PRIu32 " images, %" PRIu32 " KB, %" PRIu32 " failed",
             s_story.count, s_story.off / 1024, s_story.failed);
}

static void story_init(void)
{
    s_story.lock = xSemaphoreCreateMutex();
    if (!s_story.lock) {
        return;
    }
    const video_raw_sink_config_t cfg = {
        .name        = "rec-story",
        .mode        = VIDEO_RAW_MODE_CONVERTED,
        .on_frame    = story_on_frame,
        .task_stack  = 8 * 1024,            /* HW JPEG encode + FATFS write */
        .task_prio   = 2,
        .queue_depth = 0,
        .overflow    = VIDEO_RAW_OVERFLOW_DROP_OLD,
        .fps_limit   = REC_STORY_FPS,
        .want_fourcc = VIDEO_FOURCC_RGB565,
        .want_width  = REC_STORY_IMG_W,
        .want_height = REC_STORY_IMG_H,
    };
    esp_err_t err = video_raw_sink_register(&cfg, &s_story.sink);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "storyboard sink unavailable (%s); device playback will have no images",
                 esp_err_to_name(err));
        s_story.sink = NULL;
    }
}

static void write_poster(void)
{
    char path[96];
    snprintf(path, sizeof(path), "%s/poster.jpg", s_rec.dir);
    s_rec.poster_done = save_snapshot(path, NULL);
}

static void write_manifest(uint32_t dur_ms)
{
    char path[96];
    snprintf(path, sizeof(path), "%s/manifest.json", s_rec.dir);
    FILE *f = fopen(path, "w");
    if (!f) {
        return;
    }
    fprintf(f,
            "{\"id\":\"%s\",\"start_ms\":%lld,\"dur_ms\":%" PRIu32
            ",\"segments\":%" PRIu32 ",\"frames\":%" PRIu32 ",\"bytes\":%" PRIu32
            ",\"w\":%d,\"h\":%d,\"fps\":15,\"has_audio\":true,\"poster\":%s}\n",
            s_rec.id, (long long)s_rec.start_wall_ms, dur_ms, s_rec.seg + 1,
            s_rec.v_count, s_rec.bytes_written, REC_ENC_WIDTH, REC_ENC_HEIGHT,
            s_rec.poster_done ? "true" : "false");
    fclose(f);
}

/* ---- public API ----------------------------------------------------------- */

esp_err_t rec_recorder_init(void)
{
    if (s_rec.ring) {
        return ESP_OK;
    }
    esp_err_t err = rec_storage_init();
    /* Not fatal: the card may be inserted later; recording just fails until then. */
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "storage not ready (%s); recorder will refuse until a card is present",
                 esp_err_to_name(err));
    }
    s_rec.lock = xSemaphoreCreateMutex();
    s_rec.drained = xSemaphoreCreateBinary();
    /* Explicitly in PSRAM: internal RAM is needed by Wi-Fi/LWIP/DTLS. */
    s_rec.ring = xRingbufferCreateWithCaps(REC_RING_BYTES, RINGBUF_TYPE_NOSPLIT, MALLOC_CAP_SPIRAM);
    if (!s_rec.lock || !s_rec.drained || !s_rec.ring) {
        ESP_LOGE(TAG, "recorder alloc failed");
        return ESP_ERR_NO_MEM;
    }
    s_rec.run = true;
    /* PSRAM stacks: these tasks never touch flash, and internal RAM is what
     * the LCD flush and Wi-Fi need while streaming. */
    if (xTaskCreateWithCaps(writer_task, "rec_writer", REC_WRITER_STACK, NULL,
                            REC_WRITER_PRIO, &s_rec.writer, MALLOC_CAP_SPIRAM) != pdPASS) {
        s_rec.run = false;
        return ESP_ERR_NO_MEM;
    }
    kvs_media_set_frame_sink(frame_sink, NULL);
    /* Poster/storyboard JPEGs: get the encoder engine while RAM is free. */
    if (video_capture_jpeg_encoder_prepare() != ESP_OK) {
        ESP_LOGW(TAG, "JPEG encoder unavailable; recordings will have no posters/storyboard");
    }
    story_init();
    ESP_LOGI(TAG, "recorder ready");
    return ESP_OK;
}

esp_err_t rec_recorder_start(char *out_id, size_t out_id_size)
{
    xSemaphoreTake(s_rec.lock, portMAX_DELAY);
    esp_err_t ret = ESP_OK;
    if (s_rec.recording) {
        ret = ESP_ERR_INVALID_STATE;
        goto done;
    }
    rec_storage_status_t sd;
    rec_storage_get_status(&sd);
    if (!sd.mounted) {
        ret = ESP_ERR_NOT_FOUND;   /* no card */
        goto done;
    }
    if (sd.free_mb < REC_MIN_FREE_MB) {
        ret = ESP_ERR_NO_MEM;   /* below the free-space floor */
        goto done;
    }
    s_rec.start_us = esp_timer_get_time();
    s_rec.start_wall_ms = osal_timesync_is_synced() ? (int64_t)(esp_timer_get_time() / 1000) : 0;
    /* Prefer a wall-clock-derived id when synced, else boot-ms; both sort by time. */
    {
        int64_t epoch_ms = 0;
        if (osal_timesync_is_synced()) {
            struct timeval tv; gettimeofday(&tv, NULL);
            epoch_ms = (int64_t)tv.tv_sec * 1000 + tv.tv_usec / 1000;
            s_rec.start_wall_ms = epoch_ms;
        }
        uint64_t key = epoch_ms ? (uint64_t)epoch_ms : (uint64_t)(s_rec.start_us / 1000);
        snprintf(s_rec.id, sizeof(s_rec.id), "%013llu", (unsigned long long)key);
    }
    snprintf(s_rec.dir, sizeof(s_rec.dir), "%s/%s", REC_ROOT, s_rec.id);
    if (mkdir(s_rec.dir, 0777) != 0) {
        ret = ESP_FAIL;
        goto done;
    }
    s_rec.seg = 0;
    s_rec.frames_written = 0;
    s_rec.frames_dropped = 0;
    s_rec.bytes_written = 0;
    s_rec.v_count = 0;
    s_rec.poster_done = false;
    s_rec.have_paramsets = false;
    s_rec.paramsets_len = 0;
    s_rec.waiting_first_idr = true;
    write_poster();
    story_open();
    /* recording=true before the segment is published: the writer only closes
     * files when !recording, so this order can never race it. Frames that
     * arrive in the few ms before vseg is set are dropped pre-IDR anyway. */
    s_rec.recording = true;
    if (!open_segment(0)) {
        ESP_LOGE(TAG, "segment 0 open failed; discarding %s", s_rec.id);
        s_rec.recording = false;
        story_close();
        rec_storage_remove_dir(s_rec.dir);
        ret = ESP_FAIL;
        goto done;
    }
    /* Force the encoder to emit an IDR now so the recording starts promptly. */
    video_capture_request_keyframe();
    if (out_id && out_id_size) {
        strlcpy(out_id, s_rec.id, out_id_size);
    }
    ESP_LOGI(TAG, "recording started: %s", s_rec.id);
done:
    xSemaphoreGive(s_rec.lock);
    if (ret == ESP_OK && s_state_cb) {
        s_state_cb(s_state_ctx);
    }
    return ret;
}

esp_err_t rec_recorder_stop(uint32_t *out_dur_ms)
{
    xSemaphoreTake(s_rec.lock, portMAX_DELAY);
    esp_err_t ret = ESP_OK;
    if (!s_rec.recording) {
        ret = ESP_ERR_INVALID_STATE;
        goto done;
    }
    uint32_t dur_ms = (uint32_t)((esp_timer_get_time() - s_rec.start_us) / 1000);
    s_rec.recording = false;
    story_close();
    /* The writer drains the ring and closes the files; never touch the FILEs
     * from here while it may still be inside fwrite (an SD stall can hold it
     * for hundreds of ms). */
    if (xSemaphoreTake(s_rec.drained, pdMS_TO_TICKS(5000)) != pdTRUE) {
        ESP_LOGW(TAG, "writer did not drain in time");
    }
    if (s_rec.v_count == 0) {
        /* Started with no viewer streaming (the tap only sees frames a
         * session is sending): nothing to keep, do not leave a 0:01 entry. */
        ESP_LOGW(TAG, "recording %s has no video frames; discarding", s_rec.id);
        rec_storage_remove_dir(s_rec.dir);
        ret = ESP_ERR_NOT_FOUND;
        goto done;
    }
    write_manifest(dur_ms);
    ESP_LOGI(TAG, "recording stopped: %s (%" PRIu32 " ms, %" PRIu32 " frames, %" PRIu32 " dropped)",
             s_rec.id, dur_ms, s_rec.frames_written, s_rec.frames_dropped);
    if (out_dur_ms) {
        *out_dur_ms = dur_ms;
    }
done:
    xSemaphoreGive(s_rec.lock);
    if (ret == ESP_OK || ret == ESP_ERR_NOT_FOUND) {
        if (s_change_cb) {
            s_change_cb(s_change_ctx);
        }
        if (s_state_cb) {
            s_state_cb(s_state_ctx);
        }
    }
    return ret;
}

void rec_recorder_set_change_cb(rec_change_cb_t cb, void *ctx)
{
    s_change_ctx = ctx;
    s_change_cb = cb;
}

void rec_recorder_set_state_cb(rec_change_cb_t cb, void *ctx)
{
    s_state_ctx = ctx;
    s_state_cb = cb;
}

void rec_recorder_get_state(rec_recorder_state_t *out)
{
    if (!out) {
        return;
    }
    memset(out, 0, sizeof(*out));
    out->recording = s_rec.recording;
    if (s_rec.recording) {
        strlcpy(out->rec_id, s_rec.id, sizeof(out->rec_id));
        out->elapsed_ms = (uint32_t)((esp_timer_get_time() - s_rec.start_us) / 1000);
        out->frames_written = s_rec.frames_written;
        out->frames_dropped = s_rec.frames_dropped;
    }
}

bool rec_recorder_is_active(void)
{
    return s_rec.recording;
}
