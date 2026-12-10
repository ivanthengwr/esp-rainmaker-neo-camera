/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Recording control server over the WebRTC data channel (docs/protocol.md).
 * Parses {"id","cmd","args"} JSON, drives the recorder / playback / storage,
 * and pushes rec.progress / rec.ended / rec.recording events back to the viewer.
 * Every command also has a console form via rmaker_cli.
 */

#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <ctype.h>
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/idf_additions.h"
#include "freertos/queue.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "json_parser.h"
#include "json_generator.h"
#include "app_webrtc.h"
#include "kvs_media_ext.h"
#include "rec_storage.h"
#include "rec_recorder.h"
#include "rec_playback.h"
#include "rec_format.h"
#include "photo_store.h"
#include "cloud_upload.h"
#include "gesture_detect.h"
#include "gesture_flow.h"
#include "rec_commands.h"

static const char *TAG = "rec_commands";

/* Largest data-channel message the device sends (reply or fetch chunk).
 * Measured with `rec dctest`. */
#define REC_DC_MAX_MSG 8000

/* Peer -> data channel registry so events can be pushed to the right viewer.
 * Slots are released when the peer disconnects (app_webrtc events); if that
 * event is missed the oldest slot is recycled, so a long-running camera never
 * runs out of slots and silently drops rec.progress for the fifth viewer. */
#define REC_MAX_PEERS 4
typedef struct {
    bool     used;
    uint32_t seq;      /* registration order, lowest is evicted first */
    char     peer_id[64];
    void    *dc;
} peer_slot_t;
static peer_slot_t s_peers[REC_MAX_PEERS];
static SemaphoreHandle_t s_peers_lock;
static uint32_t s_peer_seq;

static void peer_register(const char *peer_id, void *dc)
{
    xSemaphoreTake(s_peers_lock, portMAX_DELAY);
    peer_slot_t *slot = NULL;
    for (int i = 0; i < REC_MAX_PEERS; i++) {
        if (s_peers[i].used && strcmp(s_peers[i].peer_id, peer_id) == 0) {
            s_peers[i].dc = dc;
            s_peers[i].seq = ++s_peer_seq;
            xSemaphoreGive(s_peers_lock);
            return;
        }
        if (!s_peers[i].used) {
            if (!slot || slot->used) {
                slot = &s_peers[i];
            }
        } else if (!slot || (slot->used && s_peers[i].seq < slot->seq)) {
            slot = &s_peers[i];
        }
    }
    if (slot->used) {
        ESP_LOGW(TAG, "peer table full; recycling slot of %s", slot->peer_id);
    }
    slot->used = true;
    slot->dc = dc;
    slot->seq = ++s_peer_seq;
    strlcpy(slot->peer_id, peer_id, sizeof(slot->peer_id));
    xSemaphoreGive(s_peers_lock);
}

static void peer_unregister(const char *peer_id)
{
    xSemaphoreTake(s_peers_lock, portMAX_DELAY);
    for (int i = 0; i < REC_MAX_PEERS; i++) {
        if (s_peers[i].used && strcmp(s_peers[i].peer_id, peer_id) == 0) {
            s_peers[i].used = false;
            s_peers[i].dc = NULL;
            break;
        }
    }
    xSemaphoreGive(s_peers_lock);
}

static void *peer_dc(const char *peer_id)
{
    void *dc = NULL;
    xSemaphoreTake(s_peers_lock, portMAX_DELAY);
    for (int i = 0; i < REC_MAX_PEERS; i++) {
        if (s_peers[i].used && strcmp(s_peers[i].peer_id, peer_id) == 0) {
            dc = s_peers[i].dc;
            break;
        }
    }
    xSemaphoreGive(s_peers_lock);
    return dc;
}

static void reply_ok_or_err(const char *peer, void *dc, int id, esp_err_t e);
static void queue_command(const char *peer_id, void *dc, const char *json);

static void send_to_peer(const char *peer_id, void *dc, const char *json)
{
    if (!dc) {
        dc = peer_dc(peer_id);
    }
    if (!dc) {
        ESP_LOGW(TAG, "no data channel for %s; dropping %.40s", peer_id, json);
        return;
    }
    ESP_LOGD(TAG, "%s -> %.80s", peer_id, json);
    WEBRTC_STATUS st = app_webrtc_send_data_channel_message(peer_id, dc, false,
                                                            (const uint8_t *)json, (uint32_t)strlen(json));
    if (st != WEBRTC_STATUS_SUCCESS) {
        ESP_LOGW(TAG, "reply to %s failed: 0x%x (%.*s)", peer_id, (unsigned)st, 60, json);
    }
}

/* ---- response helpers ----------------------------------------------------- */

static void reply_error(const char *peer, void *dc, int id, const char *code, const char *msg)
{
    char buf[192];
    snprintf(buf, sizeof(buf),
             "{\"id\":%d,\"ok\":false,\"error\":\"%s\",\"message\":\"%s\"}",
             id, code, msg ? msg : "");
    send_to_peer(peer, dc, buf);
}

/* result_json is the object body without braces, may be empty. Replies over
 * REC_DC_MAX_MSG are refused: one oversized SCTP message wedged the channel. */
static void reply_ok(const char *peer, void *dc, int id, const char *result_json)
{
    char stackbuf[256];
    size_t need = strlen(result_json) + 48;
    if (need > REC_DC_MAX_MSG) {
        reply_error(peer, dc, id, "internal", "reply too large");
        return;
    }
    char *buf = (need <= sizeof(stackbuf)) ? stackbuf : malloc(need);
    if (!buf) {
        return;
    }
    snprintf(buf, need, "{\"id\":%d,\"ok\":true,\"result\":{%s}}", id, result_json);
    send_to_peer(peer, dc, buf);
    if (buf != stackbuf) {
        free(buf);
    }
}

/* Playback is per session: a viewer only hears about its own (another
 * viewer's, or the device's local one, reads as idle), so a fresh session
 * never inherits the playback bar of the session it replaced. */
static void status_body(char *out, size_t out_size, const char *peer)
{
    rec_storage_status_t sd;
    rec_recorder_state_t rec;
    rec_playback_status_t pb;
    rec_storage_get_status(&sd);
    rec_recorder_get_state(&rec);
    rec_playback_get_status(&pb);
    if (pb.state != REC_PB_IDLE && (!peer || strcmp(pb.peer_id, peer) != 0)) {
        pb.state = REC_PB_IDLE;
        pb.pos_ms = 0;
        pb.dur_ms = 0;
    }
    const char *pbstate = pb.state == REC_PB_PLAYING ? "playing" :
                          pb.state == REC_PB_PAUSED ? "paused" : "idle";
    snprintf(out, out_size,
             "\"recording\":%s,\"rec_id\":%s%s%s,\"elapsed_ms\":%" PRIu32
             ",\"sd\":{\"present\":%s,\"mounted\":%s,\"free_mb\":%" PRIu32 ",\"total_mb\":%" PRIu32 "}"
             ",\"playback\":{\"state\":\"%s\",\"rec_id\":%s%s%s,\"pos_ms\":%" PRIu32 ",\"dur_ms\":%" PRIu32 "}",
             rec.recording ? "true" : "false",
             rec.recording ? "\"" : "", rec.recording ? rec.rec_id : "null", rec.recording ? "\"" : "",
             rec.elapsed_ms,
             sd.present ? "true" : "false", sd.mounted ? "true" : "false", sd.free_mb, sd.total_mb,
             pbstate,
             pb.state != REC_PB_IDLE ? "\"" : "", pb.state != REC_PB_IDLE ? pb.rec_id : "null",
             pb.state != REC_PB_IDLE ? "\"" : "",
             pb.pos_ms, pb.dur_ms);
}

/* ---- recordings listing --------------------------------------------------- */

/* Read a few manifest fields for one recording id. Returns false if unreadable. */
static bool read_manifest(const char *rec_id, int64_t *start_ms, int *dur_ms,
                          int *bytes, int *w, int *h, bool *has_audio, bool *poster)
{
    char path[96];
    snprintf(path, sizeof(path), "%s/%s/manifest.json", REC_ROOT, rec_id);
    FILE *f = fopen(path, "r");
    if (!f) {
        return false;
    }
    char buf[512];
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = '\0';
    jparse_ctx_t jctx;
    if (json_parse_start(&jctx, buf, (int)n) != OS_SUCCESS) {
        return false;
    }
    int64_t sm = 0; int d = 0, b = 0, ww = 0, hh = 0; bool a = false, p = false;
    json_obj_get_int64(&jctx, "start_ms", &sm);
    json_obj_get_int(&jctx, "dur_ms", &d);
    json_obj_get_int(&jctx, "bytes", &b);
    json_obj_get_int(&jctx, "w", &ww);
    json_obj_get_int(&jctx, "h", &hh);
    json_obj_get_bool(&jctx, "has_audio", &a);
    json_obj_get_bool(&jctx, "poster", &p);
    json_parse_end(&jctx);
    *start_ms = sm; *dur_ms = d; *bytes = b; *w = ww; *h = hh; *has_audio = a; *poster = p;
    return true;
}

static int cmp_str_desc(const void *a, const void *b)
{
    return strcmp(*(const char **)b, *(const char **)a);   /* newest id first */
}

static int scan_ids(char **ids, int max);

static void cmd_list(const char *peer, void *dc, int id, int offset, int limit)
{
    char *ids[128];
    int count = scan_ids(ids, 128);
    if (limit <= 0 || limit > 50) {
        limit = 50;
    }
    /* Build the items array. Each item is small; cap the buffer generously. */
    size_t cap = 256 + (size_t)limit * 224;
    char *buf = malloc(cap);
    if (!buf) {
        for (int i = 0; i < count; i++) free(ids[i]);
        reply_error(peer, dc, id, "internal", "oom");
        return;
    }
    /* total must count what the pages can deliver: entries without a
     * manifest (interrupted recordings) are skipped, and a total above the
     * reachable item count made the app page forever. Offsets index the
     * valid recordings, not the directories. */
    int total = 0;
    for (int i = 0; i < count; i++) {
        int64_t sm; int dur, bytes, w, h; bool a, p;
        if (read_manifest(ids[i], &sm, &dur, &bytes, &w, &h, &a, &p)) {
            total++;
        }
    }
    size_t pos = 0;
    pos += snprintf(buf + pos, cap - pos, "\"total\":%d,\"items\":[", total);
    int emitted = 0, seen = 0;
    for (int i = 0; i < count && emitted < limit; i++) {
        int64_t sm; int dur, bytes, w, h; bool a, p;
        if (!read_manifest(ids[i], &sm, &dur, &bytes, &w, &h, &a, &p)) {
            continue;
        }
        if (seen++ < offset) {
            continue;
        }
        pos += snprintf(buf + pos, cap - pos,
                        "%s{\"rec_id\":\"%s\",\"start_ms\":%lld,\"dur_ms\":%d,\"bytes\":%d,"
                        "\"w\":%d,\"h\":%d,\"has_audio\":%s,\"poster\":%s,\"cloud\":%s}",
                        emitted ? "," : "", ids[i], (long long)sm, dur, bytes, w, h,
                        a ? "true" : "false", p ? "true" : "false",
                        cloud_upload_rec_marked(ids[i]) ? "true" : "false");
        emitted++;
    }
    snprintf(buf + pos, cap - pos, "]");
    for (int i = 0; i < count; i++) {
        free(ids[i]);
    }
    reply_ok(peer, dc, id, buf);
    free(buf);
}

/* Sorted recording ids (newest first). Caller frees each entry. */
static int scan_ids(char **ids, int max)
{
    DIR *d = opendir(REC_ROOT);
    if (!d) {
        return 0;
    }
    int count = 0;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL && count < max) {
        if (ent->d_name[0] == '.') {
            continue;
        }
        ids[count] = strdup(ent->d_name);
        if (ids[count]) {
            count++;
        }
    }
    closedir(d);
    qsort(ids, count, sizeof(char *), cmp_str_desc);
    return count;
}

int rec_commands_list_param(char *buf, size_t cap, int max_items)
{
    char *ids[128];
    int count = scan_ids(ids, 128);
    size_t pos = 0;
    int emitted = 0;
    buf[0] = '\0';
    for (int i = 0; i < count && emitted < max_items; i++) {
        int64_t sm; int dur, bytes, w, h; bool a, p;
        if (!read_manifest(ids[i], &sm, &dur, &bytes, &w, &h, &a, &p)) {
            continue;
        }
        if (cap - pos < 80) {           /* room for one more record */
            break;
        }
        pos += snprintf(buf + pos, cap - pos, "%s%s,%lld,%d,%d,%d",
                        emitted ? ";" : "", ids[i], (long long)sm, dur, bytes,
                        cloud_upload_rec_marked(ids[i]) ? 1 : 0);
        emitted++;
    }
    for (int i = 0; i < count; i++) {
        free(ids[i]);
    }
    return (int)pos;
}

int rec_commands_list(rec_list_item_t *items, int max)
{
    char *ids[128];
    int count = scan_ids(ids, 128);
    int n = 0;
    for (int i = 0; i < count && n < max; i++) {
        int64_t sm; int dur, bytes, w, h; bool a, p;
        if (read_manifest(ids[i], &sm, &dur, &bytes, &w, &h, &a, &p)) {
            strlcpy(items[n].rec_id, ids[i], sizeof(items[n].rec_id));
            items[n].start_ms = sm;
            items[n].dur_ms = (uint32_t)dur;
            items[n].bytes = (uint32_t)bytes;
            items[n].cloud = cloud_upload_rec_marked(ids[i]);
            n++;
        }
    }
    for (int i = 0; i < count; i++) {
        free(ids[i]);
    }
    return n;
}

static rec_change_cb_t s_change_cb;
static void *s_change_ctx;

static void notify_changed(void)
{
    if (s_change_cb) {
        s_change_cb(s_change_ctx);
    }
}

static void on_recorder_changed(void *ctx)
{
    (void)ctx;
    notify_changed();
}

void rec_commands_set_change_cb(rec_change_cb_t cb, void *ctx)
{
    s_change_ctx = ctx;
    s_change_cb = cb;
}

/* ---- recorder state ------------------------------------------------------- */

static TaskHandle_t s_hb_task;
static rec_change_cb_t s_recording_cb;
static void *s_recording_ctx;

/* Runs on whichever task started or stopped the recorder (any path). */
static void on_recorder_state(void *ctx)
{
    (void)ctx;
    if (s_hb_task) {
        xTaskNotifyGive(s_hb_task);   /* rec.recording to the viewers now, not at the next tick */
    }
    if (s_recording_cb) {
        s_recording_cb(s_recording_ctx);
    }
}

void rec_commands_set_recording_cb(rec_change_cb_t cb, void *ctx)
{
    s_recording_ctx = ctx;
    s_recording_cb = cb;
}

/* ---- playback follows its viewer ------------------------------------------- */

/* Playback is per session. When the viewer it was started for goes away, the
 * player only finds out on its next frame write (never, while paused), so the
 * device would keep reporting that playback and refuse the next viewer's
 * rec.play as "busy". Called on the WebRTC event thread; the stop waits for
 * the player task, so it is queued to the command task. */
static void playback_peer_gone_check(const char *peer_id)
{
    rec_playback_status_t pb;
    rec_playback_get_status(&pb);
    if (pb.state != REC_PB_IDLE && strcmp(pb.peer_id, peer_id) == 0) {
        queue_command(peer_id, NULL, "{\"cmd\":\"rec.peergone\",\"id\":0}");
    }
}

/* Command task: stop the playback if that peer still owns it. */
static void playback_peer_gone(const char *peer_id)
{
    rec_playback_status_t pb;
    rec_playback_get_status(&pb);
    if (pb.state == REC_PB_IDLE || strcmp(pb.peer_id, peer_id) != 0) {
        return;
    }
    ESP_LOGI(TAG, "playback of %s stopped: viewer %s left", pb.rec_id, peer_id);
    rec_playback_stop();
}

/* Only ids the recorder itself generates (digits) and plain file names; keeps
 * any "../" out of the paths built below. */
static bool safe_name(const char *s, bool allow_dot)
{
    if (!s || !s[0] || s[0] == '.') {
        return false;
    }
    for (; *s; s++) {
        if (!(isalnum((unsigned char)*s) || *s == '_' || (allow_dot && *s == '.'))) {
            return false;
        }
    }
    return true;
}

esp_err_t rec_commands_rm(const char *rec_id)
{
    if (!safe_name(rec_id, false)) {
        return ESP_ERR_INVALID_ARG;
    }
    /* A viewer watching this recording goes back to live first. */
    rec_playback_status_t pb;
    rec_playback_get_status(&pb);
    if (pb.state != REC_PB_IDLE && strcmp(pb.rec_id, rec_id) == 0) {
        rec_playback_stop();
    }
    char dir[128];
    snprintf(dir, sizeof(dir), "%s/%s", REC_ROOT, rec_id);
    esp_err_t ret = rec_storage_remove_dir(dir);
    notify_changed();
    return ret;
}

/* ---- file fetch (export to the phone) -------------------------------------- */

/* One transfer at a time. Chunks go out as binary data-channel messages with a
 * 12-byte little-endian header {request id, offset, total size}; the JSON
 * reply follows the last chunk so the phone knows the transfer completed. */
#define REC_FETCH_CHUNK     REC_DC_MAX_MSG
#define REC_FETCH_HDR       12
#define REC_FETCH_RETRIES   400     /* x 10 ms: how long a full SCTP buffer may stall us */

typedef struct {
    volatile bool busy;
    int      id;
    char     peer[64];
    void    *dc;
    char     path[160];
    uint32_t off, len;              /* len 0 = to end of file */
    uint8_t *mem;                   /* RAM source instead of a file (freed after the send) */
    uint32_t mem_len;
} fetch_req_t;

static fetch_req_t s_fetch;
static SemaphoreHandle_t s_fetch_sem;

static bool send_binary_retry(const char *peer, void *dc, const uint8_t *data, uint32_t len)
{
    for (int i = 0; i < REC_FETCH_RETRIES; i++) {
        if (app_webrtc_send_data_channel_message(peer, dc, true, data, len) == WEBRTC_STATUS_SUCCESS) {
            return true;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    return false;
}

static void fetch_task(void *arg)
{
    (void)arg;
    uint8_t *buf = heap_caps_malloc(REC_FETCH_HDR + REC_FETCH_CHUNK, MALLOC_CAP_SPIRAM);
    if (!buf) {
        ESP_LOGE(TAG, "fetch buffer alloc failed");
        vTaskDelete(NULL);
        return;
    }
    while (true) {
        xSemaphoreTake(s_fetch_sem, portMAX_DELAY);
        fetch_req_t req = s_fetch;
        FILE *f = NULL;
        uint32_t total;
        if (req.mem) {
            total = req.mem_len;
        } else {
            f = fopen(req.path, "rb");
            if (!f) {
                reply_error(req.peer, req.dc, req.id, "not_found", "no such file");
                s_fetch.busy = false;
                continue;
            }
            fseek(f, 0, SEEK_END);
            total = (uint32_t)ftell(f);
        }
        uint32_t off = req.off < total ? req.off : total;
        uint32_t end = (req.len == 0 || off + req.len > total) ? total : off + req.len;
        if (f) {
            fseek(f, off, SEEK_SET);
        }
        bool ok = true;
        uint32_t sent = 0;
        int64_t t_start = esp_timer_get_time();
        while (off < end) {
            uint32_t n = end - off < REC_FETCH_CHUNK ? end - off : REC_FETCH_CHUNK;
            if (req.mem) {
                memcpy(buf + REC_FETCH_HDR, req.mem + off, n);
            } else if (fread(buf + REC_FETCH_HDR, 1, n, f) != n) {
                ok = false;
                break;
            }
            uint32_t hdr[3] = { (uint32_t)req.id, off, total };
            memcpy(buf, hdr, sizeof(hdr));
            if (!send_binary_retry(req.peer, req.dc, buf, REC_FETCH_HDR + n)) {
                ok = false;
                break;
            }
            off += n;
            sent += n;
        }
        if (f) {
            fclose(f);
        }
        free(req.mem);
        ESP_LOGI(TAG, "fetch #%d %s: %" PRIu32 "/%" PRIu32 " bytes in %" PRId32 " ms%s", req.id,
                 req.mem ? "(ram)" : strrchr(req.path, '/') ? strrchr(req.path, '/') + 1 : req.path,
                 sent, total, (int32_t)((esp_timer_get_time() - t_start) / 1000), ok ? "" : " ABORTED");
        if (ok) {
            char body[80];
            snprintf(body, sizeof(body), "\"size\":%" PRIu32 ",\"off\":%" PRIu32 ",\"len\":%" PRIu32,
                     total, req.off, sent);
            reply_ok(req.peer, req.dc, req.id, body);
        } else {
            reply_error(req.peer, req.dc, req.id, "internal", "transfer aborted");
        }
        s_fetch.busy = false;
    }
}

/* Hand an already-validated path to the fetch worker. */
static void cmd_fetch_path(const char *peer, void *dc, int id, const char *path, int off, int len)
{
    if (s_fetch.busy) {
        reply_error(peer, dc, id, "busy", "transfer in progress");
        return;
    }
    s_fetch.busy = true;
    s_fetch.id = id;
    strlcpy(s_fetch.peer, peer, sizeof(s_fetch.peer));
    s_fetch.dc = dc;
    strlcpy(s_fetch.path, path, sizeof(s_fetch.path));
    s_fetch.mem = NULL;
    s_fetch.mem_len = 0;
    s_fetch.off = off > 0 ? (uint32_t)off : 0;
    s_fetch.len = len > 0 ? (uint32_t)len : 0;
    xSemaphoreGive(s_fetch_sem);
}

/* Same transfer from a heap buffer (a gesture alert picture kept in RAM).
 * Takes ownership of @p mem. */
static void cmd_fetch_mem(const char *peer, void *dc, int id, uint8_t *mem, uint32_t mem_len)
{
    if (s_fetch.busy) {
        free(mem);
        reply_error(peer, dc, id, "busy", "transfer in progress");
        return;
    }
    s_fetch.busy = true;
    s_fetch.id = id;
    strlcpy(s_fetch.peer, peer, sizeof(s_fetch.peer));
    s_fetch.dc = dc;
    s_fetch.path[0] = '\0';
    s_fetch.mem = mem;
    s_fetch.mem_len = mem_len;
    s_fetch.off = 0;
    s_fetch.len = 0;
    xSemaphoreGive(s_fetch_sem);
}

static void cmd_fetch(const char *peer, void *dc, int id, const char *rec_id,
                      const char *file, int off, int len)
{
    if (!safe_name(rec_id, false) || !safe_name(file, true)) {
        reply_error(peer, dc, id, "bad_args", "rec_id/file");
        return;
    }
    char path[160];
    snprintf(path, sizeof(path), "%s/%s/%s", REC_ROOT, rec_id, file);
    cmd_fetch_path(peer, dc, id, path, off, len);
}

/* ---- photos ------------------------------------------------------------------ */

static void cmd_snap_list(const char *peer, void *dc, int id, int offset, int limit)
{
    if (limit <= 0 || limit > 50) {
        limit = 50;
    }
    photo_item_t *items = malloc(sizeof(photo_item_t) * 128);
    size_t cap = 128 + (size_t)limit * 112;
    char *buf = malloc(cap);
    if (!items || !buf) {
        free(items);
        free(buf);
        reply_error(peer, dc, id, "internal", "oom");
        return;
    }
    int total = photo_list(items, 128);
    size_t pos = 0;
    pos += snprintf(buf + pos, cap - pos, "\"total\":%d,\"items\":[", total);
    int emitted = 0;
    for (int i = offset > 0 ? offset : 0; i < total && emitted < limit; i++) {
        const photo_item_t *it = &items[i];
        pos += snprintf(buf + pos, cap - pos,
                        "%s{\"photo_id\":\"%s\",\"ts_ms\":%lld,\"bytes\":%lu,\"w\":%u,\"h\":%u,\"cloud\":%s}",
                        emitted ? "," : "", it->id, (long long)it->ts_ms, (unsigned long)it->bytes,
                        it->w, it->h, it->cloud ? "true" : "false");
        emitted++;
    }
    snprintf(buf + pos, cap - pos, "]");
    reply_ok(peer, dc, id, buf);
    free(buf);
    free(items);
}

static void cmd_snap_take(const char *peer, void *dc, int id)
{
    photo_item_t it;
    esp_err_t e = photo_take(&it);
    if (e == ESP_OK) {
        char body[96];
        snprintf(body, sizeof(body), "\"photo_id\":\"%s\",\"bytes\":%lu,\"w\":%u,\"h\":%u",
                 it.id, (unsigned long)it.bytes, it.w, it.h);
        reply_ok(peer, dc, id, body);
    } else if (e == ESP_ERR_NOT_FOUND) {
        reply_error(peer, dc, id, "no_sd", "no SD card in the camera");
    } else if (e == ESP_ERR_NO_MEM) {
        reply_error(peer, dc, id, "full", "below the free-space floor");
    } else if (e == ESP_ERR_INVALID_STATE) {
        reply_error(peer, dc, id, "busy", "a photo is being taken");
    } else {
        reply_error(peer, dc, id, "internal", esp_err_to_name(e));
    }
}

/* Photo list changes come from any task (the app over the data channel, the
 * console, the device buttons, the PhotoCmd param on the MQTT task). The
 * viewers are told from the command worker, the one task with a stack sized
 * for a data-channel send; then whoever else registered (app_main: the Photos
 * param and the LCD list) is called. */
static rec_change_cb_t s_photo_cb;
static void *s_photo_ctx;
static void queue_command(const char *peer_id, void *dc, const char *json);

static void on_photos_changed(void *ctx)
{
    (void)ctx;
    queue_command("*", NULL, "{\"id\":0,\"cmd\":\"snap.changed\"}");
    if (s_photo_cb) {
        s_photo_cb(s_photo_ctx);
    }
}

void rec_commands_set_photo_change_cb(rec_change_cb_t cb, void *ctx)
{
    s_photo_ctx = ctx;
    s_photo_cb = cb;
}

/* Console probe, run on the command worker (a data-channel send needs an
 * 8 KB stack; the console task has 4 KB and stack-faulted). */
static void run_dc_test(const char *peer, void *dc, uint32_t bytes, int count)
{
    if (bytes < REC_FETCH_HDR || bytes > 200 * 1024) {
        return;
    }
    uint8_t *buf = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM);
    if (!buf) {
        return;
    }
    for (int n = 0; n < count; n++) {
        uint32_t hdr[3] = { 0xFFFFFFFFu, (uint32_t)n, bytes };
        memset(buf, 0xA5, bytes);
        memcpy(buf, hdr, sizeof(hdr));
        uint64_t t0 = esp_timer_get_time();
        WEBRTC_STATUS st = app_webrtc_send_data_channel_message(peer, dc, true, buf, bytes);
        ESP_LOGI(TAG, "dctest %d/%d: %" PRIu32 " B -> 0x%x in %lld us", n + 1, count, bytes,
                 (unsigned)st, (long long)(esp_timer_get_time() - t0));
    }
    free(buf);
}

esp_err_t rec_commands_dc_test(uint32_t bytes, int count)
{
    char peer[64] = "";
    void *dc = NULL;
    xSemaphoreTake(s_peers_lock, portMAX_DELAY);
    for (int i = 0; i < REC_MAX_PEERS; i++) {
        if (s_peers[i].used && s_peers[i].dc) {
            strlcpy(peer, s_peers[i].peer_id, sizeof(peer));
            dc = s_peers[i].dc;
            break;
        }
    }
    xSemaphoreGive(s_peers_lock);
    if (!dc) {
        return ESP_ERR_NOT_FOUND;
    }
    char json[96];
    snprintf(json, sizeof(json), "{\"id\":0,\"cmd\":\"rec.dctest\",\"args\":{\"bytes\":%" PRIu32 ",\"count\":%d}}",
             bytes, count);
    queue_command(peer, dc, json);
    return ESP_OK;
}

/* ---- cloud uploads ---------------------------------------------------------- */

static void broadcast_event(const char *json);

/* `"busy":..,"kind":..,"id":..,"done_bytes":..,"total_bytes":..,"creds":..` */
static void cloud_status_body(const cloud_status_t *st, char *out, size_t out_size)
{
    snprintf(out, out_size,
             "\"busy\":%s,\"kind\":\"%s\",\"id\":%s%s%s,\"done_bytes\":%" PRIu32
             ",\"total_bytes\":%" PRIu32 ",\"creds\":%s",
             st->busy ? "true" : "false", st->kind == CLOUD_KIND_REC ? "rec" : "photo",
             st->id[0] ? "\"" : "", st->id[0] ? st->id : "null", st->id[0] ? "\"" : "",
             st->done_bytes, st->total_bytes, st->creds ? "true" : "false");
}

static cloud_event_cb_t s_cloud_cb;
static void *s_cloud_ctx;

/* From the upload worker (internal-RAM stack, large enough for a channel
 * send): tell the viewers, refresh the recordings list when one was marked,
 * then whoever else registered (app_main: the LCD toast). */
static void on_cloud_event(const cloud_status_t *st, bool done, esp_err_t err, void *ctx)
{
    (void)ctx;
    char body[192], buf[256];
    cloud_status_body(st, body, sizeof(body));
    if (!done) {
        snprintf(buf, sizeof(buf), "{\"evt\":\"cloud.progress\",%s}", body);
    } else if (err == ESP_OK) {
        snprintf(buf, sizeof(buf), "{\"evt\":\"cloud.done\",%s}", body);
    } else {
        snprintf(buf, sizeof(buf), "{\"evt\":\"cloud.error\",%s,\"error\":\"%s\"}", body,
                 esp_err_to_name(err));
    }
    broadcast_event(buf);
    if (done && err == ESP_OK && st->kind == CLOUD_KIND_REC) {
        notify_changed();       /* photos refresh through photo_set_cloud() */
    }
    if (s_cloud_cb) {
        s_cloud_cb(st, done, err, s_cloud_ctx);
    }
}

void rec_commands_set_cloud_cb(cloud_event_cb_t cb, void *ctx)
{
    s_cloud_ctx = ctx;
    s_cloud_cb = cb;
}

/* ---- gesture alerts ----------------------------------------------------------- */
#define DET_BOXES_JSON_MAX 512

static gesture_flow_event_cb_t s_gesture_cb;
static void *s_gesture_ctx;
static gesture_flow_change_cb_t s_gesture_change_cb;
static void *s_gesture_change_ctx;
static void broadcast_event_async(const char *json);

/* `"alert_id":..,"ts_ms":..,"gesture":..,"name":..,"score":..,"photo_id":..` */
static int alert_body(const gesture_alert_t *a, char *out, size_t cap)
{
    return snprintf(out, cap,
                    "\"alert_id\":\"%s\",\"ts_ms\":%lld,\"gesture\":\"%s\",\"name\":\"%s\","
                    "\"score\":%u,\"photo_id\":%s%s%s,\"w\":%u,\"h\":%u,\"bytes\":%" PRIu32,
                    a->id, (long long)a->ts_ms, a->gesture, gesture_detect_friendly_name(a->gesture),
                    a->score_pct, a->photo_id[0] ? "\"" : "", a->photo_id[0] ? a->photo_id : "null",
                    a->photo_id[0] ? "\"" : "", a->w, a->h, a->bytes);
}

/* From the gesture flow task (internal-RAM stack, 12 KB: fine for a send,
 * but the broadcast goes through the command worker anyway so a slow SCTP
 * buffer never delays the analysis). The alert text is already free of
 * quotes, backslashes and control characters (gesture_flow sanitises it). */
static void on_gesture_event(gesture_flow_stage_t stage, const gesture_alert_t *a, void *ctx)
{
    (void)ctx;
    const size_t cap = GESTURE_ALERT_TEXT_MAX + 512;
    char *buf = malloc(cap);
    if (buf) {
        char body[256];
        alert_body(a, body, sizeof(body));
        if (stage == GESTURE_FLOW_TRIGGERED) {
            snprintf(buf, cap, "{\"evt\":\"det.trigger\",%s}", body);
        } else if (stage == GESTURE_FLOW_ANALYZING) {
            snprintf(buf, cap, "{\"evt\":\"det.partial\",%s,\"text\":\"%s\"}", body, a->text);
        } else {
            snprintf(buf, cap,
                     "{\"evt\":\"det.alert\",%s,\"ok\":%s,\"analysis_ms\":%" PRIu32 ",\"text\":\"%s\"}",
                     body, a->failed ? "false" : "true", a->analysis_ms, a->text);
        }
        broadcast_event_async(buf);
        free(buf);
    }
    if (s_gesture_cb) {
        s_gesture_cb(stage, a, s_gesture_ctx);
    }
}

/* Live boxes from the detector's sink task, a few times a second while
 * something is in view: `{"evt":"det.boxes","boxes":[{x,y,w,h,s,l}]}` with
 * coordinates normalised to the full frame. */
static void on_gesture_boxes(const gesture_box_t *boxes, int count, void *ctx)
{
    (void)ctx;
    char buf[64 + DET_BOXES_JSON_MAX];
    size_t pos = (size_t)snprintf(buf, sizeof(buf), "{\"evt\":\"det.boxes\",\"n\":%d,\"boxes\":[", count);
    for (int i = 0; i < count && pos < sizeof(buf) - 96; i++) {
        pos += (size_t)snprintf(buf + pos, sizeof(buf) - pos,
                                "%s{\"x\":%.3f,\"y\":%.3f,\"w\":%.3f,\"h\":%.3f,\"s\":%.2f,\"l\":\"%s\"}",
                                i ? "," : "", boxes[i].x, boxes[i].y, boxes[i].w, boxes[i].h, boxes[i].score,
                                boxes[i].label);
    }
    snprintf(buf + pos, sizeof(buf) - pos, "]}");
    broadcast_event_async(buf);
}

static void on_gesture_change(bool enabled, void *ctx)
{
    (void)ctx;
    char json[64];
    snprintf(json, sizeof(json), "{\"evt\":\"det.enabled\",\"enabled\":%s}", enabled ? "true" : "false");
    broadcast_event_async(json);
    if (s_gesture_change_cb) {
        s_gesture_change_cb(enabled, s_gesture_change_ctx);
    }
}

void rec_commands_set_gesture_cb(gesture_flow_event_cb_t cb, void *ctx)
{
    s_gesture_ctx = ctx;
    s_gesture_cb = cb;
}

void rec_commands_set_gesture_change_cb(gesture_flow_change_cb_t cb, void *ctx)
{
    s_gesture_change_ctx = ctx;
    s_gesture_change_cb = cb;
}

static void cmd_det_status(const char *peer, void *dc, int id)
{
    gesture_detect_status_t st;
    gesture_detect_get_status(&st);
    gesture_alert_t last;
    bool have_last = gesture_flow_last_alert(&last);
    const size_t cap = GESTURE_ALERT_TEXT_MAX + 768;
    char *buf = malloc(cap);
    if (!buf) {
        reply_error(peer, dc, id, "internal", "no memory");
        return;
    }
    size_t pos = (size_t)snprintf(buf, cap,
                                  "\"kind\":\"%s\",\"available\":%s,\"enabled\":%s,\"running\":%s,\"loaded\":%s,\"busy\":%s,"
                                  "\"targets\":\"%s\",\"frames\":%" PRIu32 ",\"triggers\":%" PRIu32
                                  ",\"infer_ms\":%" PRIu32 ",\"cooldown_left_ms\":%" PRIu32,
                                  st.face_mode ? "face" : "gesture",
                                  st.available ? "true" : "false", st.enabled ? "true" : "false",
                                  st.running ? "true" : "false", st.loaded ? "true" : "false",
                                  gesture_flow_is_busy() ? "true" : "false", st.targets, st.frames,
                                  st.triggers, st.avg_infer_ms, st.cooldown_left_ms);
    if (have_last) {
        char body[256];
        alert_body(&last, body, sizeof(body));
        snprintf(buf + pos, cap - pos,
                 ",\"last\":{%s,\"done\":%s,\"ok\":%s,\"text\":\"%s\"}", body,
                 last.done ? "true" : "false", last.failed ? "false" : "true", last.text);
    }
    reply_ok(peer, dc, id, buf);
    free(buf);
}

static void cmd_det_alerts(const char *peer, void *dc, int id, int limit)
{
    gesture_alert_t *items = calloc(GESTURE_ALERT_HISTORY, sizeof(gesture_alert_t));
    size_t cap = GESTURE_ALERT_HISTORY * (GESTURE_ALERT_TEXT_MAX + 320) + 64;
    char *buf = malloc(cap);
    if (!items || !buf) {
        free(items);
        free(buf);
        reply_error(peer, dc, id, "internal", "no memory");
        return;
    }
    int n = gesture_flow_alerts(items, GESTURE_ALERT_HISTORY);
    if (limit > 0 && limit < n) {
        n = limit;
    }
    size_t pos = (size_t)snprintf(buf, cap, "\"items\":[");
    for (int i = 0; i < n; i++) {
        char body[256];
        alert_body(&items[i], body, sizeof(body));
        pos += (size_t)snprintf(buf + pos, cap - pos, "%s{%s,\"done\":%s,\"ok\":%s,\"text\":\"%s\"}",
                                i ? "," : "", body, items[i].done ? "true" : "false",
                                items[i].failed ? "false" : "true", items[i].text);
    }
    snprintf(buf + pos, cap - pos, "]");
    reply_ok(peer, dc, id, buf);
    free(buf);
    free(items);
}

static void cmd_det_photo(const char *peer, void *dc, int id, const char *alert_id)
{
    uint8_t *mem = NULL;
    size_t len = 0;
    esp_err_t e = gesture_flow_copy_image(alert_id, &mem, &len);
    if (e == ESP_OK) {
        cmd_fetch_mem(peer, dc, id, mem, (uint32_t)len);
    } else if (e == ESP_ERR_NOT_FOUND) {
        reply_error(peer, dc, id, "not_found", "picture no longer in memory");
    } else {
        reply_error(peer, dc, id, "internal", esp_err_to_name(e));
    }
}

/* ---- dispatch ------------------------------------------------------------- */

static void handle_command(const char *peer, void *dc, const char *json, int len)
{
    jparse_ctx_t jctx;
    if (json_parse_start(&jctx, json, len) != OS_SUCCESS) {
        return;   /* not our JSON; ignore */
    }
    int id = 0;
    char cmd[24] = {0};
    if (json_obj_get_int(&jctx, "id", &id) != OS_SUCCESS ||
        json_obj_get_string(&jctx, "cmd", cmd, sizeof(cmd)) != OS_SUCCESS) {
        json_parse_end(&jctx);
        return;
    }
    /* args (optional) */
    char rec_id[40] = {0};
    char file[32] = {0};
    char photo_id[PHOTO_ID_MAX] = {0};
    char kind[8] = {0};
    char item_id[40] = {0};
    char rel_path[CLOUD_PRESIGN_PATH_MAX + 8] = {0};
    int expires_s = 0;
    int pos_ms = 0, offset = 0, limit = 50, foff = 0, flen = 0, test_bytes = 0, test_count = 1;
    bool have_pos = false;
    bool on = false, have_on = false;
    char alert_id[GESTURE_ALERT_ID_MAX] = {0};
    if (json_obj_get_object(&jctx, "args") == OS_SUCCESS) {
        json_obj_get_string(&jctx, "alert_id", alert_id, sizeof(alert_id));
        if (json_obj_get_bool(&jctx, "on", &on) == OS_SUCCESS) {
            have_on = true;
        }
        json_obj_get_string(&jctx, "rec_id", rec_id, sizeof(rec_id));
        json_obj_get_string(&jctx, "file", file, sizeof(file));
        json_obj_get_string(&jctx, "photo_id", photo_id, sizeof(photo_id));
        json_obj_get_string(&jctx, "kind", kind, sizeof(kind));
        json_obj_get_string(&jctx, "id", item_id, sizeof(item_id));
        json_obj_get_string(&jctx, "path", rel_path, sizeof(rel_path));
        json_obj_get_int(&jctx, "expires_s", &expires_s);
        if (json_obj_get_int(&jctx, "pos_ms", &pos_ms) == OS_SUCCESS) {
            have_pos = true;
        }
        json_obj_get_int(&jctx, "offset", &offset);
        json_obj_get_int(&jctx, "limit", &limit);
        json_obj_get_int(&jctx, "off", &foff);
        json_obj_get_int(&jctx, "len", &flen);
        json_obj_get_int(&jctx, "bytes", &test_bytes);
        json_obj_get_int(&jctx, "count", &test_count);
        json_obj_leave_object(&jctx);
    }
    json_parse_end(&jctx);

    if (strcmp(cmd, "rec.peergone") == 0) {
        /* Internal only (queued by playback_peer_gone_check with no channel). */
        if (dc == NULL) {
            playback_peer_gone(peer);
        } else {
            reply_error(peer, dc, id, "bad_args", "unknown command");
        }
    } else if (strcmp(cmd, "rec.status") == 0) {
        char body[384];
        status_body(body, sizeof(body), peer);
        reply_ok(peer, dc, id, body);
    } else if (strcmp(cmd, "rec.start") == 0) {
        char new_id[40];
        esp_err_t e = rec_recorder_start(new_id, sizeof(new_id));
        if (e == ESP_OK) {
            char body[64];
            snprintf(body, sizeof(body), "\"rec_id\":\"%s\"", new_id);
            reply_ok(peer, dc, id, body);
        } else if (e == ESP_ERR_NOT_FOUND) {
            reply_error(peer, dc, id, "no_sd", "no SD card in the camera");
        } else if (e == ESP_ERR_NO_MEM) {
            reply_error(peer, dc, id, "full", "below the free-space floor");
        } else if (e == ESP_ERR_INVALID_STATE) {
            reply_error(peer, dc, id, "busy", "already recording");
        } else {
            reply_error(peer, dc, id, "internal", esp_err_to_name(e));
        }
    } else if (strcmp(cmd, "rec.stop") == 0) {
        rec_recorder_state_t st;
        rec_recorder_get_state(&st);
        char saved_id[40];
        strlcpy(saved_id, st.rec_id, sizeof(saved_id));
        uint32_t dur = 0;
        esp_err_t e = rec_recorder_stop(&dur);
        if (e == ESP_OK || e == ESP_ERR_NOT_FOUND) {
            /* NOT_FOUND: nothing was captured (no viewer was streaming) and
             * the empty recording was discarded; still a clean stop. */
            char body[96];
            snprintf(body, sizeof(body), "\"rec_id\":\"%s\",\"dur_ms\":%" PRIu32 ",\"discarded\":%s",
                     saved_id, dur, e == ESP_ERR_NOT_FOUND ? "true" : "false");
            reply_ok(peer, dc, id, body);
        } else {
            reply_error(peer, dc, id, "bad_args", "not recording");
        }
    } else if (strcmp(cmd, "rec.list") == 0) {
        cmd_list(peer, dc, id, offset, limit);
    } else if (strcmp(cmd, "rec.poster") == 0) {
        /* Same chunked binary path as any file: a poster is ~25 KB and one
         * SCTP message that size stalled the channel for good. */
        cmd_fetch(peer, dc, id, rec_id, "poster.jpg", 0, 0);
    } else if (strcmp(cmd, "rec.rm") == 0) {
        esp_err_t e = rec_commands_rm(rec_id);
        if (e == ESP_OK) { reply_ok(peer, dc, id, ""); }
        else if (e == ESP_ERR_INVALID_ARG) { reply_error(peer, dc, id, "bad_args", "rec_id"); }
        else { reply_error(peer, dc, id, "not_found", "no such recording"); }
    } else if (strcmp(cmd, "rec.fetch") == 0) {
        cmd_fetch(peer, dc, id, rec_id, file, foff, flen);
    } else if (strcmp(cmd, "rec.dctest") == 0 && id == 0) {
        run_dc_test(peer, dc, (uint32_t)test_bytes, test_count);   /* console only (id 0) */
    } else if (strcmp(cmd, "rec.play") == 0) {
        if (!rec_id[0]) {
            reply_error(peer, dc, id, "bad_args", "rec_id");
        } else {
            esp_err_t e = rec_playback_start(peer, rec_id, have_pos ? (uint32_t)pos_ms : 0);
            if (e == ESP_OK) {
                uint32_t dur = 0;
                rec_playback_duration(rec_id, &dur);
                /* buffer_ms: how long the viewer holds video before showing
                 * it, so the app can wait for the picture before its clock. */
                char body[64];
                snprintf(body, sizeof(body), "\"dur_ms\":%" PRIu32 ",\"buffer_ms\":%" PRIu32,
                         dur, kvs_media_session_playback_buffer_ms(peer));
                reply_ok(peer, dc, id, body);
            } else if (e == ESP_ERR_INVALID_STATE) {
                reply_error(peer, dc, id, "busy", "another viewer is playing a recording");
            } else if (e == ESP_ERR_NOT_FOUND) {
                reply_error(peer, dc, id, "not_found", "no such recording or viewer");
            } else {
                reply_error(peer, dc, id, "internal", esp_err_to_name(e));
            }
        }
    } else if (strcmp(cmd, "rec.pause") == 0) {
        reply_ok_or_err(peer, dc, id, rec_playback_pause());
    } else if (strcmp(cmd, "rec.resume") == 0) {
        reply_ok_or_err(peer, dc, id, rec_playback_resume());
    } else if (strcmp(cmd, "rec.seek") == 0) {
        uint32_t np = 0;
        if (rec_playback_seek(have_pos ? (uint32_t)pos_ms : 0, &np) == ESP_OK) {
            char body[64];
            snprintf(body, sizeof(body), "\"pos_ms\":%" PRIu32 ",\"buffer_ms\":%" PRIu32,
                     np, kvs_media_session_playback_buffer_ms(peer));
            reply_ok(peer, dc, id, body);
        } else {
            reply_error(peer, dc, id, "bad_args", "not playing");
        }
    } else if (strcmp(cmd, "rec.live") == 0) {
        rec_playback_stop();
        reply_ok(peer, dc, id, "");
    } else if (strcmp(cmd, "snap.take") == 0) {
        cmd_snap_take(peer, dc, id);
    } else if (strcmp(cmd, "snap.list") == 0) {
        cmd_snap_list(peer, dc, id, offset, limit);
    } else if (strcmp(cmd, "snap.thumb") == 0 || strcmp(cmd, "snap.fetch") == 0) {
        if (!photo_id_ok(photo_id)) {
            reply_error(peer, dc, id, "bad_args", "photo_id");
        } else {
            char path[96];
            photo_path(photo_id, cmd[5] == 't', path, sizeof(path));
            cmd_fetch_path(peer, dc, id, path, foff, flen);
        }
    } else if (strcmp(cmd, "snap.rm") == 0) {
        esp_err_t e = photo_rm(photo_id);
        if (e == ESP_OK) { reply_ok(peer, dc, id, ""); }
        else if (e == ESP_ERR_INVALID_ARG) { reply_error(peer, dc, id, "bad_args", "photo_id"); }
        else { reply_error(peer, dc, id, "not_found", "no such photo"); }
    } else if (strcmp(cmd, "snap.changed") == 0 && id == 0) {
        broadcast_event("{\"evt\":\"snap.changed\"}");   /* internal, see on_photos_changed */
    } else if (strcmp(cmd, "det.status") == 0) {
        cmd_det_status(peer, dc, id);
    } else if (strcmp(cmd, "det.enable") == 0) {
        if (!have_on) {
            reply_error(peer, dc, id, "bad_args", "on");
        } else {
            esp_err_t e = gesture_flow_set_enabled(on);
            if (e == ESP_OK) {
                char body[32];
                snprintf(body, sizeof(body), "\"enabled\":%s", gesture_flow_is_enabled() ? "true" : "false");
                reply_ok(peer, dc, id, body);
            } else {
                reply_error(peer, dc, id, "unsupported", "gesture detection unavailable on this camera");
            }
        }
    } else if (strcmp(cmd, "det.alerts") == 0) {
        cmd_det_alerts(peer, dc, id, limit);
    } else if (strcmp(cmd, "det.photo") == 0) {
        if (!alert_id[0]) {
            reply_error(peer, dc, id, "bad_args", "alert_id");
        } else {
            cmd_det_photo(peer, dc, id, alert_id);
        }
    } else if (strcmp(cmd, "det.sim") == 0) {
        /* Bench: the whole alert flow from a fresh snapshot, no hand needed. */
        reply_ok_or_err(peer, dc, id, gesture_flow_simulate(NULL));
    } else if (strcmp(cmd, "cloud.upload") == 0) {
        cloud_kind_t k = strcmp(kind, "rec") == 0 ? CLOUD_KIND_REC : CLOUD_KIND_PHOTO;
        esp_err_t e = cloud_upload_start(k, item_id);
        if (e == ESP_OK) { reply_ok(peer, dc, id, ""); }
        else if (e == ESP_ERR_NOT_SUPPORTED) { reply_error(peer, dc, id, "no_cloud", "no files bucket configured"); }
        else if (e == ESP_ERR_INVALID_STATE) { reply_error(peer, dc, id, "busy", "an upload is in progress"); }
        else if (e == ESP_ERR_NOT_FOUND) { reply_error(peer, dc, id, "not_found", "no such item"); }
        else { reply_error(peer, dc, id, "bad_args", "kind/id"); }
    } else if (strcmp(cmd, "cloud.presign") == 0) {
        char *url = NULL;
        char key[160];
        esp_err_t e = cloud_upload_presign_put(rel_path, expires_s > 0 ? (uint32_t)expires_s : 0,
                                               &url, key, sizeof(key));
        if (e == ESP_OK) {
            size_t n = strlen(url) + strlen(key) + 64;
            char *body = malloc(n);
            if (body) {
                snprintf(body, n, "\"url\":\"%s\",\"key\":\"%s\"", url, key);
                reply_ok(peer, dc, id, body);
                free(body);
            } else {
                reply_error(peer, dc, id, "internal", "oom");
            }
            free(url);
        } else if (e == ESP_ERR_NOT_SUPPORTED) {
            reply_error(peer, dc, id, "no_cloud", "no files bucket configured");
        } else if (e == ESP_ERR_INVALID_ARG) {
            reply_error(peer, dc, id, "bad_args", "path");
        } else {
            reply_error(peer, dc, id, "internal", esp_err_to_name(e));
        }
    } else if (strcmp(cmd, "cloud.status") == 0) {
        cloud_status_t st;
        cloud_upload_get_status(&st);
        char body[192];
        cloud_status_body(&st, body, sizeof(body));
        reply_ok(peer, dc, id, body);
    } else {
        reply_error(peer, dc, id, "bad_args", "unknown cmd");
    }
}

static void reply_ok_or_err(const char *peer, void *dc, int id, esp_err_t e)
{
    if (e == ESP_OK) {
        reply_ok(peer, dc, id, "");
    } else {
        reply_error(peer, dc, id, "bad_args", "invalid state");
    }
}

/* ---- events --------------------------------------------------------------- */

static void playback_event(const char *peer_id, const char *rec_id, rec_pb_state_t state,
                           uint32_t pos_ms, uint32_t dur_ms, bool ended, void *ctx)
{
    (void)ctx;
    char buf[192];
    if (ended) {
        ESP_LOGI(TAG, "playback of %s ended for %s", rec_id, peer_id);
        snprintf(buf, sizeof(buf), "{\"evt\":\"rec.ended\",\"rec_id\":\"%s\"}", rec_id);
    } else {
        const char *s = state == REC_PB_PAUSED ? "paused" : "playing";
        snprintf(buf, sizeof(buf),
                 "{\"evt\":\"rec.progress\",\"state\":\"%s\",\"rec_id\":\"%s\",\"pos_ms\":%" PRIu32
                 ",\"dur_ms\":%" PRIu32 "}", s, rec_id, pos_ms, dur_ms);
    }
    send_to_peer(peer_id, NULL, buf);
}

/* Send one event to every connected viewer. Caller needs an 8 KB stack. */
static void broadcast_event(const char *json)
{
    xSemaphoreTake(s_peers_lock, portMAX_DELAY);
    for (int i = 0; i < REC_MAX_PEERS; i++) {
        if (s_peers[i].used && s_peers[i].dc) {
            app_webrtc_send_data_channel_message(s_peers[i].peer_id, s_peers[i].dc, false,
                                                 (const uint8_t *)json, (uint32_t)strlen(json));
        }
    }
    xSemaphoreGive(s_peers_lock);
}

/* Broadcast record start/stop and a 5 s heartbeat while recording. Woken
 * early by on_recorder_state so a start or stop reaches the viewers at once. */
static void recording_heartbeat(void *arg)
{
    (void)arg;
    bool last = false;
    while (true) {
        bool now = rec_recorder_is_active();
        rec_recorder_state_t st;
        rec_recorder_get_state(&st);
        if (now != last || now) {
            char buf[128];
            snprintf(buf, sizeof(buf),
                     "{\"evt\":\"rec.recording\",\"recording\":%s,\"rec_id\":%s%s%s,\"elapsed_ms\":%" PRIu32 "}",
                     now ? "true" : "false",
                     now ? "\"" : "", now ? st.rec_id : "null", now ? "\"" : "", st.elapsed_ms);
            broadcast_event(buf);
        }
        last = now;
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(5000));
    }
}

/* ---- data-channel callbacks ----------------------------------------------- */

static void on_dc_open(uint64_t custom_data, void *dc, const char *peer_id)
{
    (void)custom_data;
    ESP_LOGI(TAG, "rec data channel open: %s", peer_id ? peer_id : "?");
    if (peer_id) {
        peer_register(peer_id, dc);
    }
}

/* The session is gone with the peer: drop its slot so events stop being
 * addressed to a dead channel and the slot is free for the next viewer. */
static void on_webrtc_event(app_webrtc_event_data_t *ev, void *ctx)
{
    (void)ctx;
    if (!ev || ev->peer_id[0] == '\0') {
        return;
    }
    if (ev->event_id == APP_WEBRTC_EVENT_PEER_DISCONNECTED ||
        ev->event_id == APP_WEBRTC_EVENT_STREAMING_STOPPED) {
        peer_unregister(ev->peer_id);
        playback_peer_gone_check(ev->peer_id);
    }
}

/* Commands run on their own task, never on the WebRTC listener thread that
 * delivers them: rec.list reads tens of manifests and rec.poster ~35 KB from
 * the card, and rec.play takes the player lock, all of which would stall RTP,
 * RTCP and ICE for the connection (and, blocked, every later request). */
#define REC_CMD_QUEUE_LEN 8
#define REC_CMD_MAX_LEN   512                       /* inbound commands */
#define REC_MSG_MAX_LEN   (GESTURE_ALERT_TEXT_MAX + 512)  /* outbound events carry the alert text */
typedef struct {
    char  peer_id[64];
    void *dc;
    uint32_t len;
    bool  is_event;                               /* broadcast as-is instead of parsing */
    char  msg[REC_MSG_MAX_LEN];
} rec_cmd_msg_t;
static QueueHandle_t s_cmd_queue;

static void queue_item(const char *peer_id, void *dc, const char *json, bool is_event)
{
    size_t len = strlen(json);
    if (len == 0 || len >= REC_MSG_MAX_LEN || !s_cmd_queue) {
        return;
    }
    rec_cmd_msg_t *item = heap_caps_malloc(sizeof(*item), MALLOC_CAP_SPIRAM);
    if (!item) {
        return;
    }
    strlcpy(item->peer_id, peer_id, sizeof(item->peer_id));
    item->dc = dc;
    item->len = (uint32_t)len;
    item->is_event = is_event;
    memcpy(item->msg, json, len + 1);
    if (xQueueSend(s_cmd_queue, &item, 0) != pdTRUE) {
        ESP_LOGW(TAG, "command queue full, dropping: %.60s", json);
        free(item);
    }
}

static void queue_command(const char *peer_id, void *dc, const char *json)
{
    queue_item(peer_id, dc, json, false);
}

/* Broadcast from any task: the send itself runs on the command worker. */
static void broadcast_event_async(const char *json)
{
    queue_item("*", NULL, json, true);
}

static void on_dc_message(uint64_t custom_data, void *dc, const char *peer_id,
                          bool is_binary, uint8_t *msg, uint32_t len)
{
    (void)custom_data;
    if (is_binary || !peer_id || !msg || len == 0 || len >= REC_CMD_MAX_LEN) {
        return;
    }
    peer_register(peer_id, dc);
    char json[REC_CMD_MAX_LEN];
    memcpy(json, msg, len);
    json[len] = '\0';
    /* id 0 is reserved for console- and device-originated commands. */
    if (strstr(json, "\"rec.dctest\"") || strstr(json, "\"snap.changed\"")) {
        return;
    }
    queue_command(peer_id, dc, json);
}

static void cmd_task(void *arg)
{
    (void)arg;
    rec_cmd_msg_t *item = NULL;
    for (;;) {
        if (xQueueReceive(s_cmd_queue, &item, portMAX_DELAY) != pdTRUE || !item) {
            continue;
        }
        if (item->is_event) {
            ESP_LOGD(TAG, "* -> %.*s", (int)(item->len > 96 ? 96 : item->len), item->msg);
            broadcast_event(item->msg);
        } else {
            ESP_LOGI(TAG, "%s <- %.*s", item->peer_id, (int)(item->len > 96 ? 96 : item->len), item->msg);
            handle_command(item->peer_id, item->dc, item->msg, (int)item->len);
        }
        free(item);
    }
}

/* Directories without a manifest are recordings cut short by a reset (or
 * from before empty ones were discarded): drop them so the card only holds
 * playable entries. */
static void prune_incomplete(void)
{
    char *ids[128];
    int count = scan_ids(ids, 128);
    for (int i = 0; i < count; i++) {
        int64_t sm; int dur, bytes, w, h; bool a, p;
        if (!read_manifest(ids[i], &sm, &dur, &bytes, &w, &h, &a, &p)) {
            char dir[128];
            snprintf(dir, sizeof(dir), "%s/%s", REC_ROOT, ids[i]);
            ESP_LOGW(TAG, "removing incomplete recording %s", ids[i]);
            rec_storage_remove_dir(dir);
        }
        free(ids[i]);
    }
}

/* Everything that needs the card mounted: at boot when it is in, otherwise
 * from sd_watch_task once it is inserted. */
static void storage_ready(void)
{
    prune_incomplete();
    if (photo_store_init() != ESP_OK) {
        ESP_LOGW(TAG, "photo store unavailable");
    }
    if (cloud_upload_init() == ESP_OK) {
        cloud_upload_set_event_cb(on_cloud_event, NULL);
    }
}

/* Card inserted after boot: mount it and bring the stores up, then exit.
 * Until this ran, rec.start / snap.take answer no_sd. Internal-RAM stack:
 * cloud_upload_init() reads NVS (never from a task whose stack is in PSRAM). A card pulled at runtime is
 * not handled; the FATFS mount stays until reboot. */
#define SD_WATCH_PERIOD_MS  2000
#define SD_WATCH_RETRY_MS   10000   /* card seen but the mount failed */
static void sd_watch_task(void *arg)
{
    (void)arg;
    while (true) {
        rec_storage_status_t sd;
        rec_storage_get_status(&sd);
        if (sd.present && rec_storage_init() == ESP_OK) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(sd.present ? SD_WATCH_RETRY_MS : SD_WATCH_PERIOD_MS));
    }
    ESP_LOGI(TAG, "SD card inserted: recorder and photo store ready");
    storage_ready();
    notify_changed();           /* Recordings param: the card's list */
    on_photos_changed(NULL);    /* Photos param + snap.changed to viewers */
    vTaskDelete(NULL);
}

esp_err_t rec_commands_init(void)
{
    s_peers_lock = xSemaphoreCreateMutex();
    if (!s_peers_lock) {
        return ESP_ERR_NO_MEM;
    }
    esp_err_t err = rec_recorder_init();
    if (err != ESP_OK && err != ESP_ERR_NOT_FOUND) {
        return err;
    }
    /* Registered before the store exists so a late init reports through it too. */
    photo_store_set_change_cb(on_photos_changed, NULL);
    rec_storage_status_t sd;
    rec_storage_get_status(&sd);
    if (sd.mounted) {
        storage_ready();
    } else if (xTaskCreate(sd_watch_task, "sd_watch", 6144, NULL, 2, NULL) != pdPASS) {
        ESP_LOGW(TAG, "no SD watcher: a card inserted later needs a reboot");
    }
    rec_playback_set_event_cb(playback_event, NULL);
    gesture_flow_set_event_cb(on_gesture_event, NULL);
    gesture_flow_set_change_cb(on_gesture_change, NULL);
    gesture_detect_set_boxes_cb(on_gesture_boxes, NULL);
    rec_recorder_set_change_cb(on_recorder_changed, NULL);
    rec_recorder_set_state_cb(on_recorder_state, NULL);
    s_cmd_queue = xQueueCreate(REC_CMD_QUEUE_LEN, sizeof(rec_cmd_msg_t *));
    if (!s_cmd_queue ||
        /* Core 0: the inference sink owns core 1 at this priority, and events
         * (boxes 4/s, alerts) and replies must not wait behind a model pass. */
        /* 16 KB: the 8 KB stack overflowed (stack protection fault) in the
         * float formatting of a face-alert event under a det.boxes burst. PSRAM, so it
         * costs no internal RAM. */
        xTaskCreatePinnedToCoreWithCaps(cmd_task, "rec_cmd", 16384, NULL, 3, NULL, 0, MALLOC_CAP_SPIRAM) != pdPASS) {
        ESP_LOGE(TAG, "command worker unavailable");
        return ESP_ERR_NO_MEM;
    }
    /* Register for all future peers (early registration is supported). */
    app_webrtc_set_data_channel_callbacks("*", on_dc_open, on_dc_message, 0);
    if (app_webrtc_register_event_callback(on_webrtc_event, NULL) != 0) {
        ESP_LOGW(TAG, "no peer-disconnect events; peer slots are recycled instead");
    }
    /* Sends go SCTP -> DTLS -> mbedTLS on these stacks; 3 KB overflowed. */
    /* PSRAM stacks (no flash access on these paths); see rec_recorder.c. */
    xTaskCreateWithCaps(recording_heartbeat, "rec_hb", 8192, NULL, 2, &s_hb_task, MALLOC_CAP_SPIRAM);
    s_fetch_sem = xSemaphoreCreateBinary();
    if (!s_fetch_sem ||
        xTaskCreateWithCaps(fetch_task, "rec_fetch", 8192, NULL, 2, NULL, MALLOC_CAP_SPIRAM) != pdPASS) {
        ESP_LOGW(TAG, "fetch worker unavailable; export disabled");
    }
    ESP_LOGI(TAG, "recording command server ready");
    return ESP_OK;
}
