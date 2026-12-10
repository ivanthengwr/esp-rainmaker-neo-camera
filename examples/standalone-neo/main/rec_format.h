/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * On-card layout (see docs/protocol.md):
 *   /sdcard/rec/<id>/manifest.json   metadata (json_parser-readable)
 *                    v_000.h264      Annex-B video, 60 s segments
 *                    v_000.idx       one rec_index_entry_t per video frame
 *                    a_000.opus      raw Opus frames, matching segment
 *                    a_000.idx       one rec_index_entry_t per audio frame
 *                    poster.jpg      240x240 JPEG taken at record start
 *
 * <id> is a zero-padded boot-relative millisecond counter so ids sort by time
 * even when the wall clock is not yet synced; the manifest carries the real
 * start time when available.
 */

#define REC_SEGMENT_MS       60000     /* rotate video/audio segments every 60 s */
#define REC_MIN_FREE_MB      1024      /* refuse to start below this */
#define REC_IDX_MAGIC        0x52494458 /* "RIDX" */

/*
 * Storyboard for on-device playback: the P4 has no H.264 decoder, so while
 * recording the LCD-size frames the raw-frame bus already scales for the live
 * preview (REC_STORY_IMG_W x REC_STORY_IMG_H RGB565, centre crop) are JPEG
 * encoded at up to REC_STORY_FPS and appended to s_000.bin, indexed by
 * s_000.idx (one rec_index_entry_t per image: offset into s_000.bin, size,
 * seg 0). Playback on the device shows them at their pts with the full audio
 * track; the decoder output is the screen size, so no scaling is needed.
 * Recordings made by older firmware have one s_NNNNN.jpg per image instead
 * (offset 0, seg = image number); the player still reads those.
 *
 * REC_STORY_W x REC_STORY_H is the poster (and photo thumbnail) size: the only
 * downscale of the 1280x720 sensor frame the capture PPA snapshot path accepts
 * (1/16-step factors, JPEG-aligned size).
 */
#define REC_STORY_FPS        10
#define REC_STORY_IMG_W      240       /* = LCD; matches the live preview crop */
#define REC_STORY_IMG_H      240
#define REC_STORY_IMG_QUALITY 70       /* ~8 KB per image */
#define REC_STORY_SYNC_EVERY (REC_STORY_FPS * 5)   /* images between fflush+fsync */

/* Buffer a remote viewer is asked to keep while playing a recording (see
 * kvs_media_set_playback_buffer_ms): absorbs jitter on relayed paths at the
 * cost of that much delay before the first frame and after every seek or
 * pause. Direct and LAN viewers get 300 ms. 2 s made pause lag; 1 s is the
 * step down, 1.5 s the fallback if relayed playback stutters. */
#define REC_PLAYBACK_BUFFER_MS 1000
#define REC_STORY_W          640
#define REC_STORY_H          360
#define REC_STORY_QUALITY    60

/** Index record, little-endian, 24 bytes; one per stored frame. */
typedef struct __attribute__((packed)) {
    uint32_t offset;   /* byte offset of the frame within its segment file */
    uint32_t size;     /* frame length in bytes */
    uint32_t flags;    /* bit0 keyframe (video), bit1 SPS+PPS present */
    uint32_t seg;      /* segment number this frame lives in */
    uint64_t pts_us;   /* capture time, microseconds from recording start */
} rec_index_entry_t;

#define REC_FLAG_KEYFRAME   (1u << 0)
#define REC_FLAG_PARAMSETS  (1u << 1)

#ifdef __cplusplus
}
#endif
