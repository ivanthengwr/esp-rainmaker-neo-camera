/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Per-viewer recorded playback. A player task walks the video and audio index
 * files, reads each frame from its segment, and writes it to one session's
 * transceivers via kvs_media_session_write_frame at the recorded cadence.
 * The session is flagged playback_active so the live fan-out skips it; on stop
 * or end it returns to live.
 */

#include <string.h>
#include <stdio.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/idf_additions.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "json_parser.h"
#include "kvs_media_ext.h"
#include "rec_storage.h"
#include "rec_format.h"
#include "rec_playback.h"

static const char *TAG = "rec_playback";

#define PB_TASK_STACK   8192      /* writes frames + data-channel events (DTLS) */
#define PB_TASK_PRIO    4
#define PB_MAX_FRAME    (256 * 1024)

typedef struct {
    volatile rec_pb_state_t state;
    volatile bool  run;              /* task should keep going */
    volatile bool  seek_req;
    volatile uint32_t seek_ms;
    char     peer_id[64];
    char     rec_id[40];
    char     dir[64];
    uint32_t dur_ms;
    volatile uint32_t pos_ms;
    TaskHandle_t task;
    SemaphoreHandle_t lock;
    rec_playback_evt_cb_t evt_cb;
    void    *evt_ctx;
    bool     local;                  /* on-device sink instead of a WebRTC viewer */
    volatile bool keep_session;      /* stopping to switch recordings: stay off live */
    rec_local_sink_t sink;
} pb_ctx_t;

static pb_ctx_t s_pb;

/* ---- manifest / index readers -------------------------------------------- */

esp_err_t rec_playback_duration(const char *rec_id, uint32_t *out_dur_ms)
{
    if (!rec_id || !out_dur_ms) {
        return ESP_ERR_INVALID_ARG;
    }
    char path[96];
    snprintf(path, sizeof(path), "%s/%s/manifest.json", REC_ROOT, rec_id);
    FILE *f = fopen(path, "r");
    if (!f) {
        return ESP_ERR_NOT_FOUND;
    }
    char buf[512];
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = '\0';
    jparse_ctx_t jctx;
    if (json_parse_start(&jctx, buf, (int)n) != OS_SUCCESS) {
        return ESP_FAIL;
    }
    int dur = 0;
    json_obj_get_int(&jctx, "dur_ms", &dur);
    json_parse_end(&jctx);
    *out_dur_ms = (uint32_t)dur;
    return ESP_OK;
}

/* Count segments present (v_%03u.idx exists). */
static uint32_t count_segments(const char *dir)
{
    uint32_t seg = 0;
    char path[96];
    for (;;) {
        snprintf(path, sizeof(path), "%s/v_%03" PRIu32 ".idx", dir, seg);
        FILE *f = fopen(path, "rb");
        if (!f) {
            break;
        }
        fclose(f);
        seg++;
    }
    return seg;
}

/* Read one frame's bytes from a segment file into buf. */
static bool read_frame(const char *dir, char kind, uint32_t seg,
                       const rec_index_entry_t *e, uint8_t *buf, uint32_t buf_size)
{
    if (e->size == 0 || e->size > buf_size) {
        return false;
    }
    char path[96];
    snprintf(path, sizeof(path), "%s/%c_%03" PRIu32 "%s", dir, kind, seg,
             kind == 'v' ? ".h264" : ".opus");
    FILE *f = fopen(path, "rb");
    if (!f) {
        return false;
    }
    bool ok = (fseek(f, e->offset, SEEK_SET) == 0 &&
               fread(buf, 1, e->size, f) == e->size);
    fclose(f);
    return ok;
}

/* Storyboard image. Current recordings keep every image in s_000.bin
 * (s_bin, opened for the whole playback) at e->offset; older ones have one
 * s_NNNNN.jpg per index entry with seg = image number. */
static FILE *s_bin;

static bool read_story(const char *dir, const rec_index_entry_t *e, uint8_t *buf, uint32_t buf_size)
{
    if (e->size == 0 || e->size > buf_size) {
        return false;
    }
    if (s_bin) {
        return fseek(s_bin, e->offset, SEEK_SET) == 0 && fread(buf, 1, e->size, s_bin) == e->size;
    }
    char path[96];
    snprintf(path, sizeof(path), "%s/s_%05" PRIu32 ".jpg", dir, e->seg);
    FILE *f = fopen(path, "rb");
    if (!f) {
        return false;
    }
    bool ok = fread(buf, 1, e->size, f) == e->size;
    fclose(f);
    return ok;
}

/* ---- player task ---------------------------------------------------------- */

typedef struct {
    FILE   *idx;
    uint32_t seg;        /* segment whose .idx is open */
    uint32_t nsegs;
    rec_index_entry_t cur;
    bool     have;
    bool     eof;
} track_reader_t;

static void tr_open_seg(track_reader_t *tr, const char *dir, char kind, uint32_t seg)
{
    if (tr->idx) {
        fclose(tr->idx);
        tr->idx = NULL;
    }
    char path[96];
    snprintf(path, sizeof(path), "%s/%c_%03" PRIu32 ".idx", dir, kind, seg);
    tr->idx = fopen(path, "rb");
    tr->seg = seg;
}

/* Advance to the next index entry, rolling to the next segment at EOF. */
static bool tr_next(track_reader_t *tr, const char *dir, char kind)
{
    while (tr->seg < tr->nsegs) {
        if (!tr->idx) {
            tr_open_seg(tr, dir, kind, tr->seg);
            if (!tr->idx) {
                tr->seg++;
                continue;
            }
        }
        if (fread(&tr->cur, sizeof(tr->cur), 1, tr->idx) == 1) {
            tr->have = true;
            return true;
        }
        fclose(tr->idx);
        tr->idx = NULL;
        tr->seg++;
    }
    tr->eof = true;
    tr->have = false;
    return false;
}

/* Seek video to the last keyframe at or before pos_us; align audio to pos_us. */
static void tr_seek(track_reader_t *tr, const char *dir, char kind, uint64_t pos_us, bool video)
{
    if (tr->idx) {
        fclose(tr->idx);
        tr->idx = NULL;
    }
    tr->seg = 0;
    tr->eof = false;
    tr->have = false;
    rec_index_entry_t best = {0};
    bool found = false;
    bool overshot = false;
    uint32_t best_seg = 0;
    for (uint32_t seg = 0; seg < tr->nsegs && !overshot; seg++) {
        char path[96];
        snprintf(path, sizeof(path), "%s/%c_%03" PRIu32 ".idx", dir, kind, seg);
        FILE *f = fopen(path, "rb");
        if (!f) {
            continue;
        }
        rec_index_entry_t e;
        while (fread(&e, sizeof(e), 1, f) == 1) {
            if (e.pts_us > pos_us) {
                overshot = true;   /* everything past here is later; stop */
                break;
            }
            if (!video || (e.flags & REC_FLAG_KEYFRAME)) {
                best = e;
                best_seg = seg;
                found = true;
            }
        }
        fclose(f);
    }
    if (found) {
        /* Re-open the chosen segment and fast-forward to best. */
        tr_open_seg(tr, dir, kind, best_seg);
        if (tr->idx) {
            rec_index_entry_t e;
            while (fread(&e, sizeof(e), 1, tr->idx) == 1) {
                if (e.offset == best.offset && e.pts_us == best.pts_us) {
                    tr->cur = e;
                    tr->have = true;
                    break;
                }
            }
        }
    } else {
        tr_next(tr, dir, kind);
    }
}


static void emit_event(bool ended)
{
    if (s_pb.local) {
        if (s_pb.sink.on_progress) {
            s_pb.sink.on_progress(s_pb.state, s_pb.pos_ms, s_pb.dur_ms, ended, s_pb.sink.ctx);
        }
        return;
    }
    if (s_pb.evt_cb) {
        s_pb.evt_cb(s_pb.peer_id, s_pb.rec_id, s_pb.state, s_pb.pos_ms, s_pb.dur_ms,
                    ended, s_pb.evt_ctx);
    }
}

/* On-device playback: the clock is wall time from the start position; audio
 * frames go to the sink ~60 ms ahead of their pts (the Opus player buffers),
 * storyboard images exactly at theirs. Ends when the manifest duration is
 * reached, so a recording with no images still plays its audio to the end. */
#define LOCAL_AUDIO_LEAD_US 60000
#define LOCAL_SEEK_STEP_MS  20

static void local_loop(uint8_t *ibuf, uint8_t *abuf, track_reader_t *st, track_reader_t *at)
{
    uint64_t base_us = (uint64_t)s_pb.pos_ms * 1000;
    uint64_t play_start_us = (uint64_t)esp_timer_get_time();
    uint32_t last_evt_ms = 0;
    tr_seek(st, s_pb.dir, 's', base_us, false);
    tr_seek(at, s_pb.dir, 'a', base_us, false);

    while (s_pb.run) {
        if (s_pb.seek_req) {
            s_pb.seek_req = false;
            base_us = (uint64_t)s_pb.seek_ms * 1000;
            play_start_us = (uint64_t)esp_timer_get_time();
            tr_seek(st, s_pb.dir, 's', base_us, false);
            tr_seek(at, s_pb.dir, 'a', base_us, false);
            /* Show the image at (or before) the new position right away. */
            if (st->have && read_story(s_pb.dir, &st->cur, ibuf, PB_MAX_FRAME) && s_pb.sink.on_image) {
                s_pb.sink.on_image(ibuf, st->cur.size, (uint32_t)(st->cur.pts_us / 1000), s_pb.sink.ctx);
                st->have = false;
            }
        }
        if (s_pb.state == REC_PB_PAUSED) {
            vTaskDelay(pdMS_TO_TICKS(50));
            play_start_us = (uint64_t)esp_timer_get_time() - ((uint64_t)s_pb.pos_ms * 1000 - base_us);
            continue;
        }
        uint64_t now_us = base_us + ((uint64_t)esp_timer_get_time() - play_start_us);

        while ((at->have || tr_next(at, s_pb.dir, 'a')) && at->cur.pts_us <= now_us + LOCAL_AUDIO_LEAD_US) {
            if (read_frame(s_pb.dir, 'a', at->cur.seg, &at->cur, abuf, 4096) && s_pb.sink.on_audio) {
                s_pb.sink.on_audio(abuf, at->cur.size, s_pb.sink.ctx);
            }
            at->have = false;
        }
        if ((st->have || tr_next(st, s_pb.dir, 's')) && st->cur.pts_us <= now_us) {
            if (read_story(s_pb.dir, &st->cur, ibuf, PB_MAX_FRAME) && s_pb.sink.on_image) {
                s_pb.sink.on_image(ibuf, st->cur.size, (uint32_t)(st->cur.pts_us / 1000), s_pb.sink.ctx);
            }
            st->have = false;
        }

        s_pb.pos_ms = (uint32_t)(now_us / 1000);
        if (s_pb.pos_ms >= s_pb.dur_ms || (at->eof && st->eof)) {
            s_pb.pos_ms = s_pb.dur_ms;
            break;
        }
        if (s_pb.pos_ms - last_evt_ms >= 1000) {
            last_evt_ms = s_pb.pos_ms;
            emit_event(false);
        }
        vTaskDelay(pdMS_TO_TICKS(LOCAL_SEEK_STEP_MS));
    }
}

static void player_task(void *arg)
{
    (void)arg;
    uint8_t *vbuf = heap_caps_malloc(PB_MAX_FRAME, MALLOC_CAP_SPIRAM);
    uint8_t *abuf = heap_caps_malloc(4096, MALLOC_CAP_SPIRAM);
    track_reader_t vt = {0}, at = {0};
    vt.nsegs = at.nsegs = count_segments(s_pb.dir);

    if (s_pb.local) {
        if (vbuf && abuf) {
            track_reader_t st = {0};
            st.nsegs = 1;                       /* single s_000.idx */
            char path[96];
            snprintf(path, sizeof(path), "%s/s_000.bin", s_pb.dir);
            s_bin = fopen(path, "rb");          /* NULL for a per-file storyboard */
            local_loop(vbuf, abuf, &st, &at);
            if (st.idx) fclose(st.idx);
            if (s_bin) { fclose(s_bin); s_bin = NULL; }
        } else {
            ESP_LOGE(TAG, "playback alloc failed");
        }
        goto cleanup;
    }

    uint64_t start_pos_us = (uint64_t)s_pb.pos_ms * 1000;
    tr_seek(&vt, s_pb.dir, 'v', start_pos_us, true);
    tr_seek(&at, s_pb.dir, 'a', start_pos_us, false);

    /* Anchor: recording pts `anchor_pts` was sent at wall time `anchor_wall` and
     * carried media-clock stamp `anchor_media`. Frames are paced and stamped
     * relative to it, so the RTP timeline the viewer sees is wall time and
     * stays continuous across seeks and pauses: only the content changes,
     * never the clock. A jump in RTP time (the old code restarted the stamps
     * from the new file position) broke the viewer's audio/video sync and
     * its playout buffer. */
    uint64_t anchor_pts_us = vt.have ? vt.cur.pts_us : start_pos_us;
    uint64_t anchor_media_100ns = kvs_media_now_100ns();
    uint64_t anchor_wall_us = (uint64_t)esp_timer_get_time();
    uint32_t last_evt_ms = 0;
    bool first_frame = true;

    if (!vbuf || !abuf) {
        ESP_LOGE(TAG, "playback alloc failed");
        goto cleanup;
    }

    while (s_pb.run) {
        if (s_pb.seek_req) {
            s_pb.seek_req = false;
            uint64_t sp = (uint64_t)s_pb.seek_ms * 1000;
            tr_seek(&vt, s_pb.dir, 'v', sp, true);
            tr_seek(&at, s_pb.dir, 'a', sp, false);
            anchor_pts_us = vt.have ? vt.cur.pts_us : sp;
            anchor_wall_us = (uint64_t)esp_timer_get_time();
            anchor_media_100ns = kvs_media_now_100ns();
        }
        if (s_pb.state == REC_PB_PAUSED) {
            vTaskDelay(pdMS_TO_TICKS(50));
            /* Slide the anchor along so the next frame resumes at "now". */
            uint64_t played_us = (s_pb.pos_ms * 1000ULL) - anchor_pts_us;
            anchor_wall_us = (uint64_t)esp_timer_get_time() - played_us;
            anchor_media_100ns = kvs_media_now_100ns() - played_us * 10;
            continue;
        }
        if (!vt.have && !tr_next(&vt, s_pb.dir, 'v')) {
            break;   /* end of video = end of recording */
        }
        /* Pace to the video frame's presentation time. */
        uint64_t target_us = vt.cur.pts_us - anchor_pts_us;
        uint64_t elapsed_us = (uint64_t)esp_timer_get_time() - anchor_wall_us;
        if (target_us > elapsed_us) {
            uint64_t wait = target_us - elapsed_us;
            vTaskDelay(pdMS_TO_TICKS(wait > 200000 ? 200 : (wait / 1000) + 1));
            if (s_pb.seek_req || !s_pb.run || s_pb.state == REC_PB_PAUSED) {
                continue;
            }
        }
        /* Send any audio due up to this video pts. Audio behind the anchor
         * (a seek lands audio on the target, video on the keyframe before it)
         * is skipped rather than stamped into the past. */
        while (at.have && at.cur.pts_us <= vt.cur.pts_us) {
            if (at.cur.pts_us >= anchor_pts_us &&
                read_frame(s_pb.dir, 'a', at.cur.seg, &at.cur, abuf, 4096)) {
                kvs_media_session_write_frame(s_pb.peer_id, false, abuf, at.cur.size, false,
                                              anchor_media_100ns + (at.cur.pts_us - anchor_pts_us) * 10);
            }
            tr_next(&at, s_pb.dir, 'a');
        }
        /* Send the video frame. */
        if (read_frame(s_pb.dir, 'v', vt.cur.seg, &vt.cur, vbuf, PB_MAX_FRAME)) {
            esp_err_t w = kvs_media_session_write_frame(
                s_pb.peer_id, true, vbuf, vt.cur.size,
                (vt.cur.flags & REC_FLAG_KEYFRAME) != 0,
                anchor_media_100ns + (vt.cur.pts_us - anchor_pts_us) * 10);
            if (w == ESP_ERR_NOT_FOUND) {
                ESP_LOGW(TAG, "viewer gone, stopping playback");
                break;
            }
            if (first_frame) {
                first_frame = false;
                ESP_LOGI(TAG, "first frame to %s after %lld ms (key=%d, %" PRIu32 " B)", s_pb.peer_id,
                         (long long)((esp_timer_get_time() - anchor_wall_us) / 1000),
                         (vt.cur.flags & REC_FLAG_KEYFRAME) != 0, vt.cur.size);
            }
        }
        s_pb.pos_ms = (uint32_t)(vt.cur.pts_us / 1000);
        vt.have = false;
        if (s_pb.pos_ms - last_evt_ms >= 1000) {
            last_evt_ms = s_pb.pos_ms;
            emit_event(false);
        }
    }

cleanup:
    if (vbuf) heap_caps_free(vbuf);
    if (abuf) heap_caps_free(abuf);
    if (vt.idx) fclose(vt.idx);
    if (at.idx) fclose(at.idx);
    bool natural_end = s_pb.run;   /* run still set == fell out of loop at EOF */
    s_pb.state = REC_PB_IDLE;
    if (!s_pb.local && !s_pb.keep_session) {
        kvs_media_session_set_playback(s_pb.peer_id, false);
    }
    /* Both a natural end and a stop are "ended" for a local sink (UI leaves
     * the playback screen either way); WebRTC viewers only get natural ends. */
    emit_event(s_pb.local ? true : natural_end);
    s_pb.task = NULL;
    s_pb.run = false;
    vTaskDelete(NULL);
}

/* ---- public API ----------------------------------------------------------- */

static void ensure_lock(void)
{
    if (!s_pb.lock) {
        s_pb.lock = xSemaphoreCreateMutex();
        kvs_media_set_playback_buffer_ms(REC_PLAYBACK_BUFFER_MS);
    }
}

void rec_playback_set_event_cb(rec_playback_evt_cb_t cb, void *ctx)
{
    s_pb.evt_cb = cb;
    s_pb.evt_ctx = ctx;
}

esp_err_t rec_playback_start(const char *peer_id, const char *rec_id, uint32_t pos_ms)
{
    if (!peer_id || !rec_id) {
        return ESP_ERR_INVALID_ARG;
    }
    ensure_lock();
    xSemaphoreTake(s_pb.lock, portMAX_DELAY);
    esp_err_t ret = ESP_OK;
    if (s_pb.task != NULL) {
        /* One player. Another viewer's (or the device's own) playback stays;
         * the same viewer picking a different recording switches to it. */
        if (s_pb.local || strcmp(s_pb.peer_id, peer_id) != 0) {
            ret = ESP_ERR_INVALID_STATE;
            goto done;
        }
        /* Keep the session off live while the old task winds down so no live
         * frame slips in between the two recordings. */
        s_pb.keep_session = true;
        s_pb.run = false;
        for (int i = 0; i < 50 && s_pb.task != NULL; i++) {
            vTaskDelay(pdMS_TO_TICKS(20));
        }
        s_pb.keep_session = false;
        if (s_pb.task != NULL) {
            ret = ESP_ERR_TIMEOUT;
            goto done;
        }
    }
    uint32_t dur = 0;
    if (rec_playback_duration(rec_id, &dur) != ESP_OK) {
        ret = ESP_ERR_NOT_FOUND;
        goto done;
    }
    strlcpy(s_pb.peer_id, peer_id, sizeof(s_pb.peer_id));
    strlcpy(s_pb.rec_id, rec_id, sizeof(s_pb.rec_id));
    snprintf(s_pb.dir, sizeof(s_pb.dir), "%s/%s", REC_ROOT, rec_id);
    s_pb.dur_ms = dur;
    s_pb.pos_ms = (pos_ms < dur) ? pos_ms : 0;
    s_pb.seek_req = false;
    s_pb.local = false;
    s_pb.state = REC_PB_PLAYING;
    s_pb.run = true;
    /* Take this viewer off live before the first recorded frame goes out. */
    esp_err_t sp = kvs_media_session_set_playback(peer_id, true);
    if (sp != ESP_OK) {
        s_pb.state = REC_PB_IDLE;
        s_pb.run = false;
        ret = sp;
        goto done;
    }
    if (xTaskCreateWithCaps(player_task, "rec_player", PB_TASK_STACK, NULL, PB_TASK_PRIO,
                            &s_pb.task, MALLOC_CAP_SPIRAM) != pdPASS) {
        kvs_media_session_set_playback(peer_id, false);
        s_pb.state = REC_PB_IDLE;
        s_pb.run = false;
        ret = ESP_ERR_NO_MEM;
    }
done:
    xSemaphoreGive(s_pb.lock);
    return ret;
}

esp_err_t rec_playback_start_local(const char *rec_id, uint32_t pos_ms, const rec_local_sink_t *sink)
{
    if (!rec_id || !sink) {
        return ESP_ERR_INVALID_ARG;
    }
    ensure_lock();
    xSemaphoreTake(s_pb.lock, portMAX_DELAY);
    esp_err_t ret = ESP_OK;
    if (s_pb.task != NULL) {
        ret = ESP_ERR_INVALID_STATE;   /* a phone viewer (or we) are already playing */
        goto done;
    }
    uint32_t dur = 0;
    if (rec_playback_duration(rec_id, &dur) != ESP_OK) {
        ret = ESP_ERR_NOT_FOUND;
        goto done;
    }
    strlcpy(s_pb.peer_id, "local", sizeof(s_pb.peer_id));
    strlcpy(s_pb.rec_id, rec_id, sizeof(s_pb.rec_id));
    snprintf(s_pb.dir, sizeof(s_pb.dir), "%s/%s", REC_ROOT, rec_id);
    s_pb.dur_ms = dur;
    s_pb.pos_ms = (pos_ms < dur) ? pos_ms : 0;
    s_pb.seek_req = false;
    s_pb.local = true;
    s_pb.sink = *sink;
    s_pb.state = REC_PB_PLAYING;
    s_pb.run = true;
    if (xTaskCreateWithCaps(player_task, "rec_player", PB_TASK_STACK, NULL, PB_TASK_PRIO,
                            &s_pb.task, MALLOC_CAP_SPIRAM) != pdPASS) {
        s_pb.state = REC_PB_IDLE;
        s_pb.run = false;
        ret = ESP_ERR_NO_MEM;
    }
done:
    xSemaphoreGive(s_pb.lock);
    return ret;
}

esp_err_t rec_playback_pause(void)
{
    if (s_pb.state != REC_PB_PLAYING) {
        return ESP_ERR_INVALID_STATE;
    }
    s_pb.state = REC_PB_PAUSED;
    emit_event(false);
    return ESP_OK;
}

esp_err_t rec_playback_resume(void)
{
    if (s_pb.state != REC_PB_PAUSED) {
        return ESP_ERR_INVALID_STATE;
    }
    s_pb.state = REC_PB_PLAYING;
    emit_event(false);
    return ESP_OK;
}

esp_err_t rec_playback_seek(uint32_t pos_ms, uint32_t *out_pos_ms)
{
    if (s_pb.task == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    s_pb.seek_ms = (pos_ms < s_pb.dur_ms) ? pos_ms : 0;
    s_pb.seek_req = true;
    if (out_pos_ms) {
        *out_pos_ms = s_pb.seek_ms;
    }
    return ESP_OK;
}

void rec_playback_request_stop(void)
{
    if (s_pb.task != NULL) {
        s_pb.run = false;
    }
}

esp_err_t rec_playback_stop(void)
{
    ensure_lock();
    xSemaphoreTake(s_pb.lock, portMAX_DELAY);
    if (s_pb.task != NULL) {
        s_pb.run = false;
        /* Wait for the task to exit and restore live. */
        for (int i = 0; i < 50 && s_pb.task != NULL; i++) {
            vTaskDelay(pdMS_TO_TICKS(20));
        }
    }
    xSemaphoreGive(s_pb.lock);
    return ESP_OK;
}

void rec_playback_get_status(rec_playback_status_t *out)
{
    if (!out) {
        return;
    }
    memset(out, 0, sizeof(*out));
    out->state = s_pb.state;
    out->pos_ms = s_pb.pos_ms;
    out->dur_ms = s_pb.dur_ms;
    if (s_pb.state != REC_PB_IDLE) {
        strlcpy(out->rec_id, s_pb.rec_id, sizeof(out->rec_id));
        strlcpy(out->peer_id, s_pb.peer_id, sizeof(out->peer_id));
    }
}

bool rec_playback_is_active(void)
{
    return s_pb.task != NULL;
}
