/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdio.h>
#include <string.h>
#include <time.h>
#include "freertos/FreeRTOS.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "esp_memory_utils.h"
#include "esp_app_desc.h"
#include "esp_wifi.h"
#include "bsp/esp-bsp.h"
#include "lvgl.h"
#include "lvgl_private.h"   /* lv_display_t::flushing (lcd_flush_wait_cb), lv_timer_t::period */
#include "qrcode.h"

#include "agent_client.h"
#include "app_ui.h"
#include "audio_out.h"
#include "display_preview.h"
#include "video_capture.h"
#include "video_rate_ctrl.h"
#include "video_render_host.h"
#include "audio_player.h"
#include "driver/jpeg_decode.h"
#include "esp_imgfx_scale.h"
#include "rec_commands.h"
#include "rec_playback.h"
#include "photo_store.h"
#include "gesture_detect.h"

static const char *TAG = "app_ui";

/* ---- palette ------------------------------------------------------------- */
#define C_BG            lv_color_hex(0x0B0F14)
#define C_SURFACE       lv_color_hex(0x161D26)
#define C_SURFACE_HI    lv_color_hex(0x22303F)
#define C_TEXT          lv_color_hex(0xF3F5F7)
#define C_TEXT_DIM      lv_color_hex(0x8B97A6)
#define C_ACCENT        lv_color_hex(0xE7352C)   /* Espressif red */
#define C_OK            lv_color_hex(0x34D399)
#define C_WARN          lv_color_hex(0xFBBF24)
#define C_ERR_BG        lv_color_hex(0x7F1D1D)

/* Menu lists: one rounded "group" per screen holding flush rows with inset
 * separators (iOS grouped list). The focused row gets a lighter fill and its
 * icon tile inverts (tint fill, white glyph) so the knob position reads at a
 * glance without a hard accent bar. */
#define C_GROUP         lv_color_hex(0x151B23)   /* list background */
#define C_FOCUS         lv_color_hex(0x2A3542)   /* focused row fill */
#define C_SEPARATOR     lv_color_hex(0x2E3946)
#define C_CHEVRON       lv_color_hex(0x5B6775)
/* Icon tile tints live in the menu tables (one per feature, Apple Settings style). */
#define TINT_RECORDINGS 0xF5A524                  /* amber, shared with the Recordings list */

#define LIST_X          12                        /* group inset from the screen edge */
#define LIST_W          (SCREEN_W - 2 * LIST_X)
#define LIST_Y          34                        /* below the screen title */
#define LIST_RADIUS     14
#define TILE_PX         26
#define TILE_X          8                         /* tile inset inside a row */
#define TEXT_X          (TILE_X + TILE_PX + 10)   /* text column after a tile */
#define TITLE_X         14                        /* text column without a tile */

#define F_TITLE         (&lv_font_montserrat_24)
#define F_ITEM          (&lv_font_montserrat_16)
#define F_ICON          (&lv_font_montserrat_20)
#define F_BODY          (&lv_font_montserrat_14)
#define F_SMALL         (&lv_font_montserrat_12)

#define SCREEN_W        BSP_LCD_H_RES
#define SCREEN_H        BSP_LCD_V_RES
#define QR_CANVAS_PX    150
#define UI_DRAW_BUF_LINES 40    /* LVGL draw strip height; see app_ui_init */

typedef enum {
    SCREEN_BOOT = 0,    /* connecting splash / provisioning QR */
    SCREEN_HOME,
    SCREEN_ANALYZER,
    SCREEN_STREAM,
    SCREEN_SETTINGS,
    SCREEN_REMOTE,      /* phone camera feed (inbound WebRTC video) */
    SCREEN_RECORDINGS,  /* SD card recordings list */
    SCREEN_PLAYBACK,    /* on-device playback: storyboard images + audio */
    SCREEN_PHOTOS,      /* SD card photos: take, browse, delete */
} screen_id_t;

typedef enum {
    AN_LIVE = 0,    /* preview running, waiting for the shutter */
    AN_BUSY,        /* frozen frame, shot in progress */
    AN_REPLY,       /* frozen frame, reply panel shown */
} analyzer_mode_t;

/* ---- state --------------------------------------------------------------- */
static bool s_ready = false;
static screen_id_t s_screen = SCREEN_BOOT;

/* boot / provisioning */
static lv_obj_t *scr_boot;
static lv_obj_t *boot_title;
static lv_obj_t *boot_spinner;
static lv_obj_t *boot_qr;           /* canvas */
static uint16_t *boot_qr_buf;     /* QR_CANVAS_PX^2 RGB565 in PSRAM */
static lv_obj_t *boot_name;
static lv_obj_t *boot_status;
static char s_qr_payload[160];
static bool s_wifi_ok = false;
static char s_wifi_ssid[33];           /* network we are joined to, cached on link-up */
static bool s_agent_ok = false;
static bool s_streaming = false;

/* home */
static lv_obj_t *scr_home;
static lv_obj_t *home_wifi_icon;
static lv_obj_t *home_agent_dot;
static lv_obj_t *home_gesture_icon;     /* shown while gesture detection is on */
static bool s_gesture_active = false;
static bool s_mic_on = true;            /* camera microphone switch (app_main) */
static lv_obj_t *home_mic_icon;         /* shown while the camera mic is off */

/* gesture alert toast: on the top layer, so it shows over any screen */
#define GESTURE_TOAST_W         (SCREEN_W - 20)
#define GESTURE_TOAST_H         52
#define GESTURE_TOAST_SHOW_MS   3500    /* "Thumbs up - analysing" */
#define GESTURE_TOAST_TEXT_MS   7000    /* the description */
static lv_obj_t *gesture_toast;
static lv_obj_t *gesture_toast_icon;
static lv_obj_t *gesture_toast_title;
static lv_obj_t *gesture_toast_text;
static lv_timer_t *gesture_toast_timer;
#define HOME_ITEMS 5
static lv_obj_t *home_items[HOME_ITEMS];
static int s_home_sel = 0;

/* recordings list + on-device playback */
#define REC_UI_MAX      40
#define REC_UI_ROWS     4
#define REC_ROW_H       42              /* 4 rows: 34..202, footer below */
#define REC_UI_CONFIRM_MS 3000      /* second AUX press within this = delete */
#define PB_SEEK_STEP_MS 5000
#define PB_JPEG_MAX     (160 * 1024)    /* 640x360 storyboard; older 1280x720 posters fit too */
#define PB_DECODE_MAX_W 1280
#define PB_DECODE_MAX_H 720
typedef struct {
    lv_obj_t *scr;
    lv_obj_t *group;
    lv_obj_t *rows[REC_UI_ROWS];
    lv_obj_t *tiles[REC_UI_ROWS];
    lv_obj_t *icons[REC_UI_ROWS];
    lv_obj_t *seps[REC_UI_ROWS];
    lv_obj_t *line1[REC_UI_ROWS];
    lv_obj_t *line2[REC_UI_ROWS];
    lv_obj_t *empty;
    lv_obj_t *toast;
    lv_obj_t *toast_label;
    lv_obj_t *count_label;
    rec_list_item_t items[REC_UI_MAX];
    int count, sel, top;
    uint32_t confirm_ms;            /* AUX armed at this time (0 = not armed) */
} rec_list_ui_t;
static rec_list_ui_t s_recs;

typedef struct {
    lv_obj_t *scr;
    lv_obj_t *canvas;
    uint16_t *canvas_buf;           /* SCREEN_W*SCREEN_H RGB565, PSRAM */
    lv_obj_t *badge;
    lv_obj_t *badge_label;
    lv_obj_t *bar_bg, *bar_fg;
    lv_obj_t *time_label;
    lv_obj_t *toast;
    lv_obj_t *toast_label;
    lv_obj_t *no_image;
    char rec_id[40];
    uint32_t pos_ms, dur_ms;
    rec_pb_state_t state;
    uint32_t confirm_ms;
    bool delete_pending;            /* AUX confirmed: delete once the player has exited */
    /* decode path (player task) */
    jpeg_decoder_handle_t jpeg;
    uint8_t *jpeg_in;               /* decoder-aligned input copy */
    size_t   jpeg_in_size;
    uint8_t *rgb_out;               /* decoder-aligned RGB565 output (native size) */
    size_t   rgb_out_size;
    uint8_t *fit_buf;               /* scaled RGB565, up to SCREEN_W*SCREEN_H */
    audio_player_handle_t audio;
} playback_ui_t;
static playback_ui_t s_pb_ui;

/* photos: viewer-first screen (newest photo on entry, knob browses) */
#define PHOTO_UI_MAX    40
typedef struct {
    lv_obj_t *scr;
    lv_obj_t *canvas;
    uint16_t *canvas_buf;           /* SCREEN_W*SCREEN_H RGB565, PSRAM */
    lv_obj_t *badge;
    lv_obj_t *badge_label;
    lv_obj_t *cloud_tag;
    lv_obj_t *title_label;
    lv_obj_t *empty;
    lv_obj_t *flash;
    lv_obj_t *toast;
    lv_obj_t *toast_label;
    photo_item_t items[PHOTO_UI_MAX];
    int count, sel;
    uint32_t confirm_ms;
    volatile bool taking;           /* a take task is running */
} photo_ui_t;
static photo_ui_t s_photos;

/* analyzer */
static lv_obj_t *scr_analyzer;
static lv_obj_t *an_topbar_wifi;
static lv_obj_t *an_live_badge;
static lv_obj_t *an_hint;
static lv_obj_t *an_hint_label;
static lv_timer_t *an_link_timer;
static lv_obj_t *an_flash;
static lv_obj_t *an_status_panel;
static lv_obj_t *an_status_label;
static lv_obj_t *an_status_elapsed;
static lv_obj_t *an_reply_panel;
static lv_obj_t *an_reply_time;
static lv_obj_t *an_reply_scroll;
static lv_obj_t *an_reply_text;
static lv_obj_t *an_toast;
static lv_obj_t *an_toast_label;
static lv_timer_t *an_elapsed_timer;
static lv_timer_t *an_toast_timer;
static analyzer_mode_t s_an_mode = AN_LIVE;
static int64_t s_an_started_us = 0;

/* info screens (stream + settings) */
#define INFO_ROWS 4
typedef struct {
    lv_obj_t *scr;
    lv_obj_t *rows[INFO_ROWS];
    lv_obj_t *values[INFO_ROWS];
    lv_obj_t *seps[INFO_ROWS];
    lv_obj_t *chevron;              /* on the editable row, or NULL */
    lv_obj_t *footer;               /* editing hint */
    int count;
    int sel;
    int editable;                   /* row index that opens an editor, -1 = none */
    bool editing;
} info_screen_t;
static info_screen_t s_stream;
static info_screen_t s_settings;

/* remote (phone camera) screen. The media_stream render backend creates its
 * canvas inside remote_holder when a viewer connects; frames arriving is the
 * only signal that the phone turned its camera on, so a timer watches the
 * frame clock and switches screens. */
/* No decoded frame for this long = phone camera off. Must exceed the sender's
 * keyframe interval (1 s) plus recovery: a decode error costs up to a GOP and
 * at 1.5 s the screen flapped to Home and back on every recovery. */
#define REMOTE_ACTIVE_MS    3000
/* Outbound video ceiling while the phone camera feed is on screen (two-way video). */
#define REMOTE_FEED_OUTBOUND_CAP_BPS  (1000 * 1000)
#define REMOTE_HINT_MS      3000
static lv_obj_t *scr_remote;
static lv_obj_t *remote_holder;
static lv_obj_t *remote_badge;
static lv_obj_t *remote_fps;
static lv_obj_t *remote_wait;
static lv_obj_t *remote_hint;
static lv_timer_t *remote_timer;
static volatile uint32_t s_remote_last_ms;      /* 0 = no frames / stopped */
static volatile uint32_t s_remote_frames;
static volatile uint16_t s_remote_w, s_remote_h;
static uint32_t s_remote_fps_frames, s_remote_fps_ms, s_remote_shown_ms;
static screen_id_t s_remote_return = SCREEN_HOME;
static bool s_remote_dismissed;                 /* BACK pressed: stay away until the feed stops */
static uint32_t s_lcd_refreshes;                /* real panel refreshes, from LVGL's monitor_cb */
static uint32_t s_lcd_refresh_ms;               /* summed refresh time (render + flush), same source */
static uint32_t s_lcd_refresh_px;               /* summed redrawn pixels, same source */
static uint32_t s_ui_ticks;                     /* remote_timer_cb runs; low = LVGL task starved */

/* ---- helpers ------------------------------------------------------------- */

static lv_obj_t *make_label(lv_obj_t *parent, const char *text, const lv_font_t *font, lv_color_t color)
{
    lv_obj_t *l = lv_label_create(parent);
    lv_label_set_text(l, text);
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, color, 0);
    return l;
}

static lv_obj_t *make_panel(lv_obj_t *parent, lv_coord_t w, lv_coord_t h, lv_color_t bg, lv_opa_t opa, lv_coord_t radius)
{
    lv_obj_t *p = lv_obj_create(parent);
    lv_obj_remove_style_all(p);
    lv_obj_set_size(p, w, h);
    lv_obj_set_style_bg_color(p, bg, 0);
    lv_obj_set_style_bg_opa(p, opa, 0);
    lv_obj_set_style_radius(p, radius, 0);
    lv_obj_clear_flag(p, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    return p;
}

static lv_obj_t *make_screen(void)
{
    lv_obj_t *scr = lv_obj_create(NULL);
    lv_obj_remove_style_all(scr);
    lv_obj_set_style_bg_color(scr, C_BG, 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    lv_obj_clear_flag(scr, LV_OBJ_FLAG_SCROLLABLE);
    return scr;
}

static void set_hidden(lv_obj_t *o, bool hidden)
{
    if (!o) {
        return;
    }
    if (hidden) {
        lv_obj_add_flag(o, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_clear_flag(o, LV_OBJ_FLAG_HIDDEN);
    }
}

/* ---- grouped-list helpers ------------------------------------------------ */

/* Screen title, top-left, shared by every list screen. */
static lv_obj_t *make_title(lv_obj_t *scr, const char *text)
{
    lv_obj_t *t = make_label(scr, text, F_ICON, C_TEXT);
    lv_obj_align(t, LV_ALIGN_TOP_LEFT, 14, 7);
    return t;
}

/* Rounded list container; rows are laid flush inside and the corners clip. */
static lv_obj_t *make_group(lv_obj_t *scr, lv_coord_t y, int rows, lv_coord_t row_h)
{
    lv_obj_t *g = make_panel(scr, LIST_W, rows * row_h, C_GROUP, LV_OPA_COVER, LIST_RADIUS);
    lv_obj_set_pos(g, LIST_X, y);
    lv_obj_set_style_clip_corner(g, true, 0);
    return g;
}

/* One flush row inside a group: transparent until focused. */
static lv_obj_t *make_row(lv_obj_t *group, int idx, lv_coord_t row_h)
{
    lv_obj_t *row = make_panel(group, LIST_W, row_h, C_FOCUS, LV_OPA_TRANSP, 0);
    lv_obj_set_pos(row, 0, idx * row_h);
    return row;
}

/* Hairline between rows, inset to the text column like iOS. */
static lv_obj_t *make_separator(lv_obj_t *row, lv_coord_t inset)
{
    lv_obj_t *sep = make_panel(row, LIST_W - inset, 1, C_SEPARATOR, LV_OPA_COVER, 0);
    lv_obj_align(sep, LV_ALIGN_BOTTOM_RIGHT, 0, 0);
    return sep;
}

/* Tinted rounded icon tile on the left of a row. */
static lv_obj_t *make_tile(lv_obj_t *row, const char *symbol, lv_color_t tint, lv_obj_t **icon_out)
{
    lv_obj_t *tile = make_panel(row, TILE_PX, TILE_PX, tint, LV_OPA_30, 8);
    lv_obj_align(tile, LV_ALIGN_LEFT_MID, TILE_X, 0);
    lv_obj_t *icon = make_label(tile, symbol, F_BODY, tint);
    lv_obj_center(icon);
    if (icon_out) {
        *icon_out = icon;
    }
    return tile;
}

/* Disclosure chevron on the right of a row. */
static lv_obj_t *make_chevron(lv_obj_t *row)
{
    lv_obj_t *c = make_label(row, LV_SYMBOL_RIGHT, F_SMALL, C_CHEVRON);
    lv_obj_align(c, LV_ALIGN_RIGHT_MID, -12, 0);
    return c;
}

/* Focus look: filled row, inverted tile, bright chevron. */
static void row_set_focus(lv_obj_t *row, lv_obj_t *tile, lv_obj_t *icon, lv_color_t tint, lv_obj_t *chevron, bool sel)
{
    lv_obj_set_style_bg_opa(row, sel ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
    if (tile) {
        lv_obj_set_style_bg_opa(tile, sel ? LV_OPA_COVER : LV_OPA_30, 0);
        lv_obj_set_style_text_color(icon, sel ? C_TEXT : tint, 0);
    }
    if (chevron) {
        lv_obj_set_style_text_color(chevron, sel ? C_TEXT : C_CHEVRON, 0);
    }
}

/* iOS hides the hairlines touching a highlighted row. `last` is the index of
 * the last populated row: its separator is dropped too. */
static void sep_set_visible(lv_obj_t *sep, int idx, int sel, int last)
{
    set_hidden(sep, idx >= last || idx == sel || idx + 1 == sel);
}

/* Footer caption (control hints), centred under a group. */
static lv_obj_t *make_footer(lv_obj_t *scr, const char *text)
{
    lv_obj_t *f = make_label(scr, text, F_SMALL, C_TEXT_DIM);
    lv_obj_align(f, LV_ALIGN_BOTTOM_MID, 0, -8);
    return f;
}

static void refresh_link_icons(void)
{
    lv_color_t wifi_c = s_wifi_ok ? C_TEXT : C_ACCENT;
    if (home_wifi_icon) {
        lv_obj_set_style_text_color(home_wifi_icon, wifi_c, 0);
    }
    if (an_topbar_wifi) {
        lv_obj_set_style_text_color(an_topbar_wifi, wifi_c, 0);
    }
    if (home_agent_dot) {
        lv_obj_set_style_bg_color(home_agent_dot, s_agent_ok ? C_OK : C_TEXT_DIM, 0);
    }
    if (home_gesture_icon) {
        set_hidden(home_gesture_icon, !s_gesture_active);
        lv_obj_set_style_text_color(home_gesture_icon, s_streaming ? C_OK : C_TEXT_DIM, 0);
    }
    if (home_mic_icon) {
        set_hidden(home_mic_icon, s_mic_on);
    }
    set_hidden(an_live_badge, !s_streaming);
}

/* ---- gesture alert toast ------------------------------------------------- */

static void gesture_toast_hide_cb(lv_timer_t *t)
{
    (void)t;
    set_hidden(gesture_toast, true);
    lv_timer_pause(gesture_toast_timer);
}

static void build_gesture_toast(void)
{
    gesture_toast = make_panel(lv_layer_top(), GESTURE_TOAST_W, GESTURE_TOAST_H, C_SURFACE_HI, LV_OPA_COVER, 14);
    lv_obj_set_style_border_width(gesture_toast, 1, 0);
    lv_obj_set_style_border_color(gesture_toast, C_OK, 0);
    lv_obj_set_style_border_opa(gesture_toast, LV_OPA_60, 0);
    lv_obj_align(gesture_toast, LV_ALIGN_TOP_MID, 0, 8);
    gesture_toast_icon = make_label(gesture_toast, LV_SYMBOL_OK, F_ICON, C_OK);
    lv_obj_align(gesture_toast_icon, LV_ALIGN_LEFT_MID, 12, 0);
    gesture_toast_title = make_label(gesture_toast, "", F_BODY, C_TEXT);
    lv_obj_set_width(gesture_toast_title, GESTURE_TOAST_W - 52);
    lv_label_set_long_mode(gesture_toast_title, LV_LABEL_LONG_DOT);
    lv_obj_align(gesture_toast_title, LV_ALIGN_LEFT_MID, 42, -9);
    gesture_toast_text = make_label(gesture_toast, "", F_SMALL, C_TEXT_DIM);
    lv_obj_set_width(gesture_toast_text, GESTURE_TOAST_W - 52);
    lv_label_set_long_mode(gesture_toast_text, LV_LABEL_LONG_DOT);
    lv_obj_align(gesture_toast_text, LV_ALIGN_LEFT_MID, 42, 9);
    set_hidden(gesture_toast, true);
    gesture_toast_timer = lv_timer_create(gesture_toast_hide_cb, GESTURE_TOAST_SHOW_MS, NULL);
    lv_timer_pause(gesture_toast_timer);
}

/* Caller holds the LVGL lock. Shared by gesture alerts and the mic switch. */
static void toast_show_icon(const char *icon, lv_color_t color, const char *title, const char *text,
                            uint32_t ms);
static void gesture_toast_show(const char *title, const char *text, uint32_t ms)
{
    toast_show_icon(LV_SYMBOL_OK, C_OK, title, text, ms);
}

static void toast_show_icon(const char *icon, lv_color_t color, const char *title, const char *text,
                            uint32_t ms)
{
    if (!gesture_toast) {
        return;
    }
    lv_label_set_text(gesture_toast_icon, icon);
    lv_obj_set_style_text_color(gesture_toast_icon, color, 0);
    lv_obj_set_style_border_color(gesture_toast, color, 0);
    lv_label_set_text(gesture_toast_title, title ? title : "");
    lv_label_set_text(gesture_toast_text, text ? text : "");
    set_hidden(gesture_toast, false);
    lv_timer_set_period(gesture_toast_timer, ms);
    lv_timer_reset(gesture_toast_timer);
    lv_timer_resume(gesture_toast_timer);
}

/* ---- boot screen: connecting splash / provisioning QR --------------------- */

static void build_boot(void)
{
    scr_boot = make_screen();

    boot_title = make_label(scr_boot, "Connecting", F_ITEM, C_TEXT);
    lv_obj_align(boot_title, LV_ALIGN_TOP_MID, 0, 10);

    boot_spinner = lv_spinner_create(scr_boot);
    lv_spinner_set_anim_params(boot_spinner, 900, 70);
    lv_obj_set_size(boot_spinner, 56, 56);
    lv_obj_set_style_arc_width(boot_spinner, 6, LV_PART_MAIN);
    lv_obj_set_style_arc_width(boot_spinner, 6, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(boot_spinner, C_SURFACE_HI, LV_PART_MAIN);
    lv_obj_set_style_arc_color(boot_spinner, C_ACCENT, LV_PART_INDICATOR);
    lv_obj_align(boot_spinner, LV_ALIGN_CENTER, 0, -8);

    /* QR canvas: white background, black modules drawn by boot_qr_render().
     * Hidden until provisioning asks for it. */
    boot_qr_buf = heap_caps_malloc(QR_CANVAS_PX * QR_CANVAS_PX * sizeof(uint16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    boot_qr = lv_canvas_create(scr_boot);
    lv_obj_remove_style_all(boot_qr);
    if (boot_qr_buf) {
        lv_canvas_set_buffer(boot_qr, boot_qr_buf, QR_CANVAS_PX, QR_CANVAS_PX, LV_COLOR_FORMAT_RGB565);
        lv_canvas_fill_bg(boot_qr, lv_color_white(), LV_OPA_COVER);
    }
    lv_obj_align(boot_qr, LV_ALIGN_TOP_MID, 0, 34);
    set_hidden(boot_qr, true);

    boot_name = make_label(scr_boot, "", F_SMALL, C_TEXT_DIM);
    lv_obj_align(boot_name, LV_ALIGN_BOTTOM_MID, 0, -28);

    boot_status = make_label(scr_boot, "Joining Wi-Fi", F_SMALL, C_TEXT_DIM);
    lv_obj_set_width(boot_status, SCREEN_W - 16);
    lv_obj_set_style_text_align(boot_status, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(boot_status, LV_LABEL_LONG_DOT);
    lv_obj_align(boot_status, LV_ALIGN_BOTTOM_MID, 0, -8);
}

/* espressif/qrcode display callback: paint the modules onto the canvas with a
 * 3-module quiet zone, scaling to the largest whole pixel size that fits. */
static void boot_qr_render(esp_qrcode_handle_t qr)
{
    if (!boot_qr_buf) {
        return;
    }
    int size = esp_qrcode_get_size(qr);
    int quiet = 3;
    int px = QR_CANVAS_PX / (size + 2 * quiet);
    if (px < 1) {
        px = 1;
    }
    int origin = (QR_CANVAS_PX - px * size) / 2;
    /* Write the modules into the RGB565 canvas buffer directly: LVGL 9 has no
     * lv_canvas_draw_rect(), and one draw task per module would not fit the pool. */
    lv_draw_buf_t *db = lv_canvas_get_draw_buf(boot_qr);
    const uint32_t stride = db->header.stride / sizeof(uint16_t);
    for (uint32_t i = 0; i < stride * QR_CANVAS_PX; i++) {
        boot_qr_buf[i] = 0xFFFF;
    }
    for (int y = 0; y < size; y++) {
        for (int x = 0; x < size; x++) {
            if (!esp_qrcode_get_module(qr, x, y)) {
                continue;
            }
            for (int dy = 0; dy < px; dy++) {
                uint16_t *row = boot_qr_buf + (uint32_t)(origin + y * px + dy) * stride + origin + x * px;
                for (int dx = 0; dx < px; dx++) {
                    row[dx] = 0x0000;
                }
            }
        }
    }
    lv_obj_invalidate(boot_qr);
}

/* Extract the service name from the QR payload: "NP:<name>|<pop>|<t>" (compact)
 * or {"ver":..,"name":"<name>",...} (JSON). */
static void boot_name_from_payload(const char *payload, char *out, size_t out_len)
{
    out[0] = '\0';
    if (!payload) {
        return;
    }
    const char *start = NULL;
    const char *end = NULL;
    if (strncmp(payload, "NP:", 3) == 0) {
        start = payload + 3;
        end = strchr(start, '|');
    } else {
        const char *k = strstr(payload, "\"name\":\"");
        if (k) {
            start = k + 8;
            end = strchr(start, '"');
        }
    }
    if (start && end && end > start) {
        size_t n = (size_t)(end - start);
        if (n >= out_len) {
            n = out_len - 1;
        }
        memcpy(out, start, n);
        out[n] = '\0';
    }
}

/* ---- home screen --------------------------------------------------------- */

static const struct {
    const char *icon;
    const char *title;
    const char *subtitle;
    uint32_t tint;
} k_home_entries[HOME_ITEMS] = {
    { LV_SYMBOL_EYE_OPEN, "Image Analyzer", "Snap, ask, listen",    0x6E8BFF },
    { LV_SYMBOL_VIDEO,    "Live Stream",    "Phone app viewer",     0xE7352C },
    { LV_SYMBOL_PLAY,     "Recordings",     "SD card playback",     0xF5A524 },
    { LV_SYMBOL_IMAGE,    "Photos",         "Take, browse, upload", 0x2DD4BF },
    { LV_SYMBOL_SETTINGS, "Settings",       "Volume, links, info",  0x8E9AAB },
};

/* Five flush rows in one group: 38 px each, 34..224 on the 240 px screen. */
#define HOME_ROW_H      38

static lv_obj_t *home_tiles[HOME_ITEMS];
static lv_obj_t *home_icons[HOME_ITEMS];
static lv_obj_t *home_chevrons[HOME_ITEMS];
static lv_obj_t *home_seps[HOME_ITEMS];

static void home_apply_selection(void)
{
    for (int i = 0; i < HOME_ITEMS; i++) {
        row_set_focus(home_items[i], home_tiles[i], home_icons[i], lv_color_hex(k_home_entries[i].tint),
                      home_chevrons[i], i == s_home_sel);
        sep_set_visible(home_seps[i], i, s_home_sel, HOME_ITEMS - 1);
    }
}

static void build_home(void)
{
    scr_home = make_screen();

    make_title(scr_home, "P4X-EYE");

    /* Status cluster, top-right: agent link dot, Wi-Fi glyph. */
    home_wifi_icon = make_label(scr_home, LV_SYMBOL_WIFI, F_BODY, C_TEXT_DIM);
    lv_obj_align(home_wifi_icon, LV_ALIGN_TOP_RIGHT, -14, 11);
    home_agent_dot = make_panel(scr_home, 7, 7, C_TEXT_DIM, LV_OPA_COVER, 4);
    lv_obj_align(home_agent_dot, LV_ALIGN_TOP_RIGHT, -40, 15);
    /* Gesture detection indicator (eye): dim while armed, green while watching. */
    home_gesture_icon = make_label(scr_home, LV_SYMBOL_EYE_OPEN, F_BODY, C_TEXT_DIM);
    lv_obj_align(home_gesture_icon, LV_ALIGN_TOP_RIGHT, -60, 11);
    set_hidden(home_gesture_icon, true);
    /* Camera mic off (Microphone switch / talk-button tap). */
    home_mic_icon = make_label(scr_home, LV_SYMBOL_MUTE, F_BODY, C_ACCENT);
    lv_obj_align(home_mic_icon, LV_ALIGN_TOP_RIGHT, -84, 11);
    set_hidden(home_mic_icon, s_mic_on);

    lv_obj_t *group = make_group(scr_home, LIST_Y, HOME_ITEMS, HOME_ROW_H);
    for (int i = 0; i < HOME_ITEMS; i++) {
        lv_obj_t *row = make_row(group, i, HOME_ROW_H);
        home_tiles[i] = make_tile(row, k_home_entries[i].icon, lv_color_hex(k_home_entries[i].tint), &home_icons[i]);

        lv_obj_t *title = make_label(row, k_home_entries[i].title, F_ITEM, C_TEXT);
        lv_obj_align(title, LV_ALIGN_LEFT_MID, TEXT_X, -8);
        lv_obj_t *sub = make_label(row, k_home_entries[i].subtitle, F_SMALL, C_TEXT_DIM);
        lv_obj_align(sub, LV_ALIGN_LEFT_MID, TEXT_X, 8);

        home_chevrons[i] = make_chevron(row);
        home_seps[i] = make_separator(row, TEXT_X);
        home_items[i] = row;
    }
    home_apply_selection();
}

/* ---- analyzer screen ----------------------------------------------------- */

static void an_flash_anim_cb(void *obj, int32_t v)
{
    lv_obj_set_style_opa((lv_obj_t *)obj, (lv_opa_t)v, 0);
}

static void an_flash_ready_cb(lv_anim_t *a)
{
    set_hidden((lv_obj_t *)a->var, true);
}

static void an_play_flash(void)
{
    set_hidden(an_flash, false);
    lv_obj_set_style_opa(an_flash, LV_OPA_90, 0);
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, an_flash);
    lv_anim_set_values(&a, LV_OPA_90, LV_OPA_TRANSP);
    lv_anim_set_time(&a, 220);
    lv_anim_set_exec_cb(&a, an_flash_anim_cb);
    lv_anim_set_ready_cb(&a, an_flash_ready_cb);
    lv_anim_start(&a);
}

static void an_elapsed_timer_cb(lv_timer_t *t)
{
    (void)t;
    if (!s_an_started_us) {
        return;
    }
    int64_t ms = (esp_timer_get_time() - s_an_started_us) / 1000;
    lv_label_set_text_fmt(an_status_elapsed, "%lld.%lld s", ms / 1000, (ms % 1000) / 100);
}

/* Runs in the LVGL task: tell the user when a press would have to wait. */
static void an_link_timer_cb(lv_timer_t *t)
{
    (void)t;
    if (s_screen != SCREEN_ANALYZER || !an_hint_label) {
        return;
    }
    bool ready = agent_client_ready();
    lv_label_set_text(an_hint_label, ready ? "SHUTTER  to analyze" : "Connecting to agent");
    if (s_agent_ok != ready) {
        s_agent_ok = ready;
        refresh_link_icons();
    }
}

static void an_toast_timer_cb(lv_timer_t *t)
{
    (void)t;
    set_hidden(an_toast, true);
    lv_timer_pause(an_toast_timer);
}

static void an_show_toast(const char *msg)
{
    lv_label_set_text(an_toast_label, msg ? msg : "Error");
    set_hidden(an_toast, false);
    lv_timer_reset(an_toast_timer);
    lv_timer_resume(an_toast_timer);
}

static void an_set_mode(analyzer_mode_t mode)
{
    s_an_mode = mode;
    switch (mode) {
    case AN_LIVE:
        display_preview_set_paused(false);
        set_hidden(an_status_panel, true);
        set_hidden(an_reply_panel, true);
        set_hidden(an_hint, false);
        lv_timer_pause(an_elapsed_timer);
        s_an_started_us = 0;
        break;
    case AN_BUSY:
        display_preview_set_paused(true);
        set_hidden(an_hint, true);
        set_hidden(an_reply_panel, true);
        set_hidden(an_status_panel, false);
        lv_label_set_text(an_status_elapsed, "0.0 s");
        lv_timer_resume(an_elapsed_timer);
        break;
    case AN_REPLY:
        display_preview_set_paused(true);
        set_hidden(an_hint, true);
        set_hidden(an_status_panel, true);
        set_hidden(an_reply_panel, false);
        lv_timer_pause(an_elapsed_timer);
        break;
    }
}

static void build_analyzer(void)
{
    scr_analyzer = make_screen();
    lv_obj_set_style_bg_color(scr_analyzer, lv_color_black(), 0);

    /* Live preview canvas, full screen, bottom of the z-order. */
    display_preview_attach(scr_analyzer);

    /* Top bar. */
    lv_obj_t *top = make_panel(scr_analyzer, SCREEN_W, 24, lv_color_black(), LV_OPA_50, 0);
    lv_obj_set_pos(top, 0, 0);
    lv_obj_t *title = make_label(top, "IMAGE ANALYZER", F_SMALL, C_TEXT);
    lv_obj_set_style_text_letter_space(title, 1, 0);
    lv_obj_align(title, LV_ALIGN_LEFT_MID, 8, 0);
    an_topbar_wifi = make_label(top, LV_SYMBOL_WIFI, F_SMALL, C_TEXT_DIM);
    lv_obj_align(an_topbar_wifi, LV_ALIGN_RIGHT_MID, -8, 0);
    an_live_badge = make_panel(top, 38, 16, C_ACCENT, LV_OPA_COVER, 8);
    lv_obj_align(an_live_badge, LV_ALIGN_RIGHT_MID, -30, 0);
    lv_obj_t *live = make_label(an_live_badge, "LIVE", F_SMALL, C_TEXT);
    lv_obj_center(live);
    set_hidden(an_live_badge, true);

    /* Bottom hint pill. */
    an_hint = make_panel(scr_analyzer, 172, 26, lv_color_black(), LV_OPA_60, 13);
    lv_obj_align(an_hint, LV_ALIGN_BOTTOM_MID, 0, -10);
    lv_obj_t *dot = make_panel(an_hint, 8, 8, C_ACCENT, LV_OPA_COVER, 4);
    lv_obj_align(dot, LV_ALIGN_LEFT_MID, 12, 0);
    an_hint_label = make_label(an_hint, "SHUTTER  to analyze", F_SMALL, C_TEXT);
    lv_obj_align(an_hint_label, LV_ALIGN_LEFT_MID, 28, 0);
    an_link_timer = lv_timer_create(an_link_timer_cb, 500, NULL);

    /* Flash overlay. */
    an_flash = make_panel(scr_analyzer, SCREEN_W, SCREEN_H, lv_color_white(), LV_OPA_COVER, 0);
    lv_obj_set_pos(an_flash, 0, 0);
    set_hidden(an_flash, true);

    /* Status panel (busy). */
    an_status_panel = make_panel(scr_analyzer, SCREEN_W - 24, 62, lv_color_black(), LV_OPA_70, 12);
    lv_obj_align(an_status_panel, LV_ALIGN_BOTTOM_MID, 0, -12);
    lv_obj_t *spinner = lv_spinner_create(an_status_panel);
    lv_spinner_set_anim_params(spinner, 900, 70);
    lv_obj_set_size(spinner, 30, 30);
    lv_obj_set_style_arc_width(spinner, 4, LV_PART_MAIN);
    lv_obj_set_style_arc_width(spinner, 4, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(spinner, C_SURFACE_HI, LV_PART_MAIN);
    lv_obj_set_style_arc_color(spinner, C_ACCENT, LV_PART_INDICATOR);
    lv_obj_align(spinner, LV_ALIGN_LEFT_MID, 14, 0);
    an_status_label = make_label(an_status_panel, "Analyzing", F_ITEM, C_TEXT);
    lv_obj_align(an_status_label, LV_ALIGN_LEFT_MID, 58, -9);
    an_status_elapsed = make_label(an_status_panel, "0.0 s", F_SMALL, C_TEXT_DIM);
    lv_obj_align(an_status_elapsed, LV_ALIGN_LEFT_MID, 58, 11);
    set_hidden(an_status_panel, true);
    an_elapsed_timer = lv_timer_create(an_elapsed_timer_cb, 100, NULL);
    lv_timer_pause(an_elapsed_timer);

    /* Reply panel. */
    an_reply_panel = make_panel(scr_analyzer, SCREEN_W, SCREEN_H - 24, C_BG, LV_OPA_90, 0);
    lv_obj_set_pos(an_reply_panel, 0, 24);
    lv_obj_t *rtitle = make_label(an_reply_panel, "REPLY", F_SMALL, C_ACCENT);
    lv_obj_set_style_text_letter_space(rtitle, 1, 0);
    lv_obj_align(rtitle, LV_ALIGN_TOP_LEFT, 12, 8);
    an_reply_time = make_label(an_reply_panel, "", F_SMALL, C_TEXT_DIM);
    lv_obj_align(an_reply_time, LV_ALIGN_TOP_RIGHT, -12, 8);
    an_reply_scroll = lv_obj_create(an_reply_panel);
    lv_obj_remove_style_all(an_reply_scroll);
    lv_obj_set_pos(an_reply_scroll, 12, 28);
    lv_obj_set_size(an_reply_scroll, SCREEN_W - 24, SCREEN_H - 24 - 28 - 26);
    lv_obj_add_flag(an_reply_scroll, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scrollbar_mode(an_reply_scroll, LV_SCROLLBAR_MODE_AUTO);
    lv_obj_set_scroll_dir(an_reply_scroll, LV_DIR_VER);
    an_reply_text = make_label(an_reply_scroll, "", F_BODY, C_TEXT);
    lv_obj_set_width(an_reply_text, SCREEN_W - 24 - 6);
    lv_label_set_long_mode(an_reply_text, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_line_space(an_reply_text, 3, 0);
    lv_obj_t *rhint = make_label(an_reply_panel, "Turn to scroll   |   SHUTTER for live", F_SMALL, C_TEXT_DIM);
    lv_obj_align(rhint, LV_ALIGN_BOTTOM_MID, 0, -6);
    set_hidden(an_reply_panel, true);

    /* Error toast. */
    an_toast = make_panel(scr_analyzer, SCREEN_W - 24, 44, C_ERR_BG, LV_OPA_90, 10);
    lv_obj_align(an_toast, LV_ALIGN_BOTTOM_MID, 0, -46);
    an_toast_label = make_label(an_toast, "", F_BODY, C_TEXT);
    lv_obj_set_width(an_toast_label, SCREEN_W - 48);
    lv_label_set_long_mode(an_toast_label, LV_LABEL_LONG_DOT);
    lv_obj_center(an_toast_label);
    set_hidden(an_toast, true);
    an_toast_timer = lv_timer_create(an_toast_timer_cb, 3000, NULL);
    lv_timer_pause(an_toast_timer);
}

/* ---- info screens (stream, settings) ------------------------------------- */

#define INFO_ROW_H  40

static void info_apply_selection(info_screen_t *is)
{
    for (int i = 0; i < is->count; i++) {
        bool sel = (i == is->sel);
        row_set_focus(is->rows[i], NULL, NULL, C_TEXT, NULL, sel);
        /* Values read dim at rest, bright on the focused row, green while editing. */
        lv_obj_set_style_text_color(is->values[i], (sel && is->editing) ? C_OK : sel ? C_TEXT : C_TEXT_DIM, 0);
        sep_set_visible(is->seps[i], i, is->sel, is->count - 1);
    }
    if (is->chevron) {
        bool on = (is->sel == is->editable);
        lv_label_set_text(is->chevron, is->editing ? LV_SYMBOL_OK : LV_SYMBOL_RIGHT);
        lv_obj_set_style_text_color(is->chevron, is->editing ? C_OK : on ? C_TEXT : C_CHEVRON, 0);
    }
    set_hidden(is->footer, !is->editing);
}

/* Label/value rows. `editable` is the row the shutter opens for adjustment
 * (a chevron marks it), -1 for a read-only screen. */
static void build_info_screen(info_screen_t *is, const char *title, const char *const *names, int count, int editable)
{
    memset(is, 0, sizeof(*is));
    is->scr = make_screen();
    is->count = count > INFO_ROWS ? INFO_ROWS : count;
    is->editable = editable;

    make_title(is->scr, title);

    lv_obj_t *group = make_group(is->scr, LIST_Y, is->count, INFO_ROW_H);
    for (int i = 0; i < is->count; i++) {
        lv_obj_t *row = make_row(group, i, INFO_ROW_H);
        lv_obj_t *name = make_label(row, names[i], F_BODY, C_TEXT);
        lv_obj_align(name, LV_ALIGN_LEFT_MID, TITLE_X, 0);
        is->values[i] = make_label(row, "", F_BODY, C_TEXT_DIM);
        lv_obj_align(is->values[i], LV_ALIGN_RIGHT_MID, (i == editable) ? -28 : -14, 0);
        if (i == editable) {
            is->chevron = make_chevron(row);
        }
        is->seps[i] = make_separator(row, TITLE_X);
        is->rows[i] = row;
    }

    is->footer = make_footer(is->scr, "Turn to adjust  \xE2\x80\xA2  Press when done");
    info_apply_selection(is);
}

static void stream_refresh(void)
{
    lv_label_set_text(s_stream.values[0], s_streaming ? "Streaming" : "Idle");
    lv_obj_set_style_text_color(s_stream.values[0], s_streaming ? C_OK : C_TEXT, 0);
    lv_label_set_text(s_stream.values[1], s_wifi_ok ? "Connected" : "Offline");
#if CONFIG_VIDEO_ENC_WIDTH > 0 && CONFIG_VIDEO_ENC_HEIGHT > 0
    lv_label_set_text_fmt(s_stream.values[2], "%dx%d @25", CONFIG_VIDEO_ENC_WIDTH, CONFIG_VIDEO_ENC_HEIGHT);
#else
    lv_label_set_text(s_stream.values[2], "1280x720 @25");
#endif
}

static void settings_refresh(void)
{
    int vol = audio_out_get_volume();
    if (vol < 0) {
        lv_label_set_text(s_settings.values[0], "No speaker");
    } else {
        lv_label_set_text_fmt(s_settings.values[0], "%d%%", vol);
    }
    set_hidden(s_settings.chevron, vol < 0);
    lv_label_set_text(s_settings.values[1], agent_client_state_name());
    lv_label_set_text(s_settings.values[2], !s_wifi_ok ? "Offline" : s_wifi_ssid[0] ? s_wifi_ssid : "Connected");
    const esp_app_desc_t *desc = esp_app_get_description();
    lv_label_set_text(s_settings.values[3], desc ? desc->version : "?");
}

/* ---- remote (phone camera) screen ---------------------------------------- */

static void show_screen(screen_id_t id);
static bool ui_lock(const char *who);
static const char *cloud_start_text(cloud_kind_t kind, const char *id);

static inline uint32_t now_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

/* LVGL 9 has no monitor_cb: count a refresh per rendered frame (RENDER_START to
 * RENDER_READY, which LVGL only sends when something was redrawn) and sum the
 * flushed areas for the pixel count. */
static uint32_t s_lcd_render_start;

static void lcd_monitor_cb(lv_event_t *e)
{
    switch (lv_event_get_code(e)) {
    case LV_EVENT_RENDER_START:
        s_lcd_render_start = lv_tick_get();
        break;
    case LV_EVENT_RENDER_READY:
        s_lcd_refreshes++;
        s_lcd_refresh_ms += lv_tick_elaps(s_lcd_render_start);
        break;
    case LV_EVENT_FLUSH_START: {
        const lv_area_t *area = lv_event_get_param(e);
        if (area) {
            s_lcd_refresh_px += lv_area_get_size(area);
        }
        break;
    }
    default:
        break;
    }
}

/* LVGL renders into a single strip buffer, and before reusing it waits for the
 * previous strip's SPI transfer: without a flush-wait callback, which esp_lvgl_port
 * does not set, LVGL 9 spins on `while (disp->flushing);`. With the phone feed on screen that
 * spin was most of taskLVGL's 23% of core 0: a 240x240 frame is six
 * strips of DMA a frame, 15 times a second, and LVGL (5) sat above the mic encoder
 * (4), which then dropped 10-20% of its frames. Sleep a tick at a time instead; the
 * transfer completes from the SPI ISR (lv_display_flush_ready()), and a strip is a few
 * ms of DMA. LVGL 9 calls this once and then treats the flush as finished, so it must
 * not return before `flushing` clears (LVGL 8 called its wait_cb in a loop). */
static void lcd_flush_wait_cb(lv_display_t *disp)
{
    while (disp->flushing) {
        vTaskDelay(1);
    }
}

static void *remote_get_parent(void *ctx)
{
    (void)ctx;
    return remote_holder;
}

/* Decode task context: touch only atomically-written scalars. */
static void remote_on_frame(uint16_t w, uint16_t h, void *ctx)
{
    (void)ctx;
    s_remote_w = w;
    s_remote_h = h;
    s_remote_frames++;
    s_remote_last_ms = now_ms() | 1;    /* never 0 */
}

static void remote_on_stop(void *ctx)
{
    (void)ctx;
    s_remote_last_ms = 0;
}

static bool remote_feed_active(void)
{
    uint32_t last = s_remote_last_ms;
    if (last == 0) {
        return false;
    }
    /* Signed: the "| 1" in remote_on_frame() can stamp a frame one millisecond ahead
     * of the clock, and an unsigned age of -1 read as "no frame for 49 days", which
     * dropped a live feed back to Home for one timer tick . */
    return (int32_t)(now_ms() - last) < REMOTE_ACTIVE_MS;
}

/* LVGL timer: runs on the LVGL task, so no display lock is needed here. */
static void remote_timer_cb(lv_timer_t *t)
{
    (void)t;
    bool active = remote_feed_active();
    uint32_t now = now_ms();

    /* The feed's decoder shares core 1 with inference; one or the other. */
    gesture_detect_set_hold(active);

    /* Two-way video: the decoder also shares core 1 with the outbound sender and the
     * packet receiver, and the outbound stream shares the 2.4 GHz airtime with the
     * inbound one. Measured: with the outbound stream at its LAN rate the
     * decoder got ~20% of the core, took 70-270 ms per 192x256 frame (17-20 ms when it
     * could run) and showed 0-5 of 20 fps. Cap the outbound stream while the phone
     * feed is on screen, as a video call would; the ladder climbs back after. */
    static bool s_duplex_cap;
    if (active != s_duplex_cap) {
        s_duplex_cap = active;
        video_rate_ctrl_set_global_cap_bps(active ? REMOTE_FEED_OUTBOUND_CAP_BPS : 0);
        /* Decode + LCD + audio leave both cores 75-97% busy, so a frame write takes
         * 25-60 ms on a clean link; without this the ladder took that for congestion
         * and held the outbound stream at 12 fps. */
        video_rate_ctrl_set_cpu_bound(active);
    }

    if (active) {
        if (s_screen != SCREEN_REMOTE && s_screen != SCREEN_BOOT && !s_remote_dismissed) {
            ESP_LOGI(TAG, "phone camera feed active (%ux%u), showing it",
                     (unsigned)s_remote_w, (unsigned)s_remote_h);
            s_remote_return = s_screen;
            show_screen(SCREEN_REMOTE);
        }
    } else {
        s_remote_dismissed = false;
        if (s_screen == SCREEN_REMOTE) {
            ESP_LOGI(TAG, "phone camera feed stopped, returning");
            show_screen(s_remote_return);
        }
    }

    s_ui_ticks++;
    if (s_screen != SCREEN_REMOTE) {
        return;
    }
    set_hidden(remote_wait, active);
    set_hidden(remote_hint, (uint32_t)(now - s_remote_shown_ms) > REMOTE_HINT_MS);
    if ((uint32_t)(now - s_remote_fps_ms) >= 1000) {
        static uint32_t prev_lcd, prev_ticks, prev_lcd_ms, prev_lcd_px;
        uint32_t frames = s_remote_frames;
        uint32_t span = now - s_remote_fps_ms;
        uint32_t fps = (frames - s_remote_fps_frames) * 1000 / span;
        uint32_t lcd = (s_lcd_refreshes - prev_lcd) * 1000 / span;
        uint32_t ticks = (s_ui_ticks - prev_ticks) * 1000 / span;
        uint32_t n_ref = s_lcd_refreshes - prev_lcd;
        uint32_t ref_ms = n_ref ? (s_lcd_refresh_ms - prev_lcd_ms) / n_ref : 0;
        uint32_t ref_px = n_ref ? (s_lcd_refresh_px - prev_lcd_px) / n_ref : 0;
        prev_lcd_ms = s_lcd_refresh_ms;
        prev_lcd_px = s_lcd_refresh_px;
        prev_lcd = s_lcd_refreshes;
        prev_ticks = s_ui_ticks;
        s_remote_fps_frames = frames;
        s_remote_fps_ms = now;
        if (active) {
            lv_label_set_text_fmt(remote_fps, "%ux%u  %lu fps",
                                  (unsigned)s_remote_w, (unsigned)s_remote_h, (unsigned long)fps);
            /* ticks should be ~4/s (250 ms timer); lcd should track fps. */
            ESP_LOGI(TAG, "remote: decoded %lu fps, lcd %lu refresh/s (%lu ms, %lu px each), ui timer %lu ticks/s",
                     (unsigned long)fps, (unsigned long)lcd, (unsigned long)ref_ms,
                     (unsigned long)ref_px, (unsigned long)ticks);
        } else {
            lv_label_set_text(remote_fps, "");
        }
    }
}

static void build_remote(void)
{
    scr_remote = make_screen();
    lv_obj_set_style_bg_color(scr_remote, lv_color_black(), 0);

    /* Video lives in here; the render backend adds a centred canvas. */
    remote_holder = lv_obj_create(scr_remote);
    lv_obj_remove_style_all(remote_holder);
    lv_obj_set_size(remote_holder, SCREEN_W, SCREEN_H);
    lv_obj_set_pos(remote_holder, 0, 0);
    lv_obj_clear_flag(remote_holder, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);

    /* Wide enough for "PHONE CAM" in F_SMALL after the dot; a tight panel
     * clipped the last letters. */
    remote_badge = make_panel(scr_remote, 116, 24, lv_color_black(), LV_OPA_60, 11);
    lv_obj_align(remote_badge, LV_ALIGN_TOP_LEFT, 8, 8);
    lv_obj_t *dot = make_panel(remote_badge, 8, 8, C_ACCENT, LV_OPA_COVER, 4);
    lv_obj_align(dot, LV_ALIGN_LEFT_MID, 10, 0);
    lv_obj_t *txt = make_label(remote_badge, "PHONE CAM", F_SMALL, C_TEXT);
    lv_label_set_long_mode(txt, LV_LABEL_LONG_CLIP);
    lv_obj_align(txt, LV_ALIGN_LEFT_MID, 24, 0);

    remote_fps = make_label(scr_remote, "", F_SMALL, C_TEXT_DIM);
    lv_obj_align(remote_fps, LV_ALIGN_TOP_RIGHT, -10, 12);

    remote_wait = make_label(scr_remote, "Waiting for video", F_BODY, C_TEXT_DIM);
    lv_obj_align(remote_wait, LV_ALIGN_CENTER, 0, 0);

    remote_hint = make_panel(scr_remote, 120, 22, lv_color_black(), LV_OPA_60, 11);
    lv_obj_align(remote_hint, LV_ALIGN_BOTTOM_MID, 0, -8);
    lv_obj_t *h = make_label(remote_hint, "BACK to return", F_SMALL, C_TEXT_DIM);
    lv_obj_center(h);

    remote_timer = lv_timer_create(remote_timer_cb, 250, NULL);

    static const video_render_host_t host = {
        .get_parent = remote_get_parent,
        .on_frame = remote_on_frame,
        .on_stop = remote_on_stop,
    };
    video_render_display_set_host(&host);
}

static void remote_input(const app_input_msg_t *msg)
{
    switch (msg->event) {
    case APP_INPUT_BACK:
    case APP_INPUT_SHUTTER:
        s_remote_dismissed = true;
        show_screen(s_remote_return);
        break;
    default:
        break;
    }
}

/* ---- recordings list ------------------------------------------------------- */

static void fmt_clock(char *out, size_t n, uint32_t ms)
{
    uint32_t s = ms / 1000;
    if (s >= 3600) {
        snprintf(out, n, "%lu:%02lu:%02lu", (unsigned long)(s / 3600),
                 (unsigned long)((s % 3600) / 60), (unsigned long)(s % 60));
    } else {
        snprintf(out, n, "%lu:%02lu", (unsigned long)(s / 60), (unsigned long)(s % 60));
    }
}

/* "25 Sep 14:03" from the manifest start time; ids when the clock was unsynced. */
static void fmt_rec_title(char *out, size_t n, const rec_list_item_t *it)
{
    if (it->start_ms > 0) {
        time_t t = (time_t)(it->start_ms / 1000);
        struct tm tm;
        localtime_r(&t, &tm);
        strftime(out, n, "%d %b %H:%M", &tm);
    } else {
        snprintf(out, n, "Rec %s", it->rec_id + (strlen(it->rec_id) > 6 ? strlen(it->rec_id) - 6 : 0));
    }
}

/* One-shot (repeat count 1): LVGL deletes the timer after this runs. */
static void recs_toast_hide_cb(lv_timer_t *t)
{
    (void)t;
    set_hidden(s_recs.toast, true);
    set_hidden(s_pb_ui.toast, true);
    s_recs.confirm_ms = 0;
    s_pb_ui.confirm_ms = 0;
}

static void recs_toast(const char *text)
{
    lv_label_set_text(s_recs.toast_label, text);
    set_hidden(s_recs.toast, false);
    lv_timer_t *t = lv_timer_create(recs_toast_hide_cb, REC_UI_CONFIRM_MS, NULL);
    lv_timer_set_repeat_count(t, 1);
}

/* Shared "press AUX again" arming: the second press within the window deletes. */
static bool arm_delete(uint32_t *confirm_ms, lv_obj_t *toast, lv_obj_t *label)
{
    uint32_t now = now_ms();
    if (*confirm_ms && (uint32_t)(now - *confirm_ms) < REC_UI_CONFIRM_MS) {
        *confirm_ms = 0;
        set_hidden(toast, true);
        return true;
    }
    *confirm_ms = now | 1;
    lv_label_set_text(label, "AUX again to delete");
    set_hidden(toast, false);
    lv_timer_t *t = lv_timer_create(recs_toast_hide_cb, REC_UI_CONFIRM_MS, NULL);
    lv_timer_set_repeat_count(t, 1);
    return false;
}

static void recs_apply(void)
{
    if (s_recs.sel < s_recs.top) {
        s_recs.top = s_recs.sel;
    } else if (s_recs.sel >= s_recs.top + REC_UI_ROWS) {
        s_recs.top = s_recs.sel - REC_UI_ROWS + 1;
    }
    for (int r = 0; r < REC_UI_ROWS; r++) {
        int i = s_recs.top + r;
        bool used = i < s_recs.count;
        set_hidden(s_recs.rows[r], !used);
        if (!used) {
            continue;
        }
        const rec_list_item_t *it = &s_recs.items[i];
        char title[32], clock[16];
        fmt_rec_title(title, sizeof(title), it);
        fmt_clock(clock, sizeof(clock), it->dur_ms);
        lv_label_set_text(s_recs.line1[r], title);
        lv_label_set_text_fmt(s_recs.line2[r], "%s   %lu.%lu MB%s", clock,
                              (unsigned long)(it->bytes / (1024 * 1024)),
                              (unsigned long)((it->bytes % (1024 * 1024)) * 10 / (1024 * 1024)),
                              it->cloud ? "   " LV_SYMBOL_UPLOAD : "");
        row_set_focus(s_recs.rows[r], s_recs.tiles[r], s_recs.icons[r], lv_color_hex(TINT_RECORDINGS), NULL,
                      i == s_recs.sel);
    }
    int shown = s_recs.count - s_recs.top;
    if (shown > REC_UI_ROWS) {
        shown = REC_UI_ROWS;
    }
    for (int r = 0; r < REC_UI_ROWS; r++) {
        sep_set_visible(s_recs.seps[r], r, s_recs.sel - s_recs.top, shown - 1);
    }
    /* The group shrinks to the populated rows so the rounded bottom follows the last entry. */
    lv_obj_set_height(s_recs.group, (shown > 0 ? shown : 1) * REC_ROW_H);
    set_hidden(s_recs.group, s_recs.count == 0);
    set_hidden(s_recs.empty, s_recs.count > 0);
    if (s_recs.count > 0) {
        lv_label_set_text_fmt(s_recs.count_label, "%d/%d", s_recs.sel + 1, s_recs.count);
    } else {
        lv_label_set_text(s_recs.count_label, "");
    }
}

/* Re-read the card (a few manifests; called on entry and after a delete). */
static void recs_reload(void)
{
    s_recs.count = rec_commands_list(s_recs.items, REC_UI_MAX);
    if (s_recs.sel >= s_recs.count) {
        s_recs.sel = s_recs.count > 0 ? s_recs.count - 1 : 0;
    }
    if (s_recs.top > s_recs.sel) {
        s_recs.top = s_recs.sel;
    }
    recs_apply();
}

static void build_recordings(void)
{
    rec_list_ui_t *ui = &s_recs;
    ui->scr = make_screen();
    make_title(ui->scr, "Recordings");
    ui->count_label = make_label(ui->scr, "", F_SMALL, C_TEXT_DIM);
    lv_obj_align(ui->count_label, LV_ALIGN_TOP_RIGHT, -14, 12);

    ui->group = make_group(ui->scr, LIST_Y, REC_UI_ROWS, REC_ROW_H);
    for (int r = 0; r < REC_UI_ROWS; r++) {
        lv_obj_t *row = make_row(ui->group, r, REC_ROW_H);
        ui->tiles[r] = make_tile(row, LV_SYMBOL_VIDEO, lv_color_hex(TINT_RECORDINGS), &ui->icons[r]);
        ui->line1[r] = make_label(row, "", F_BODY, C_TEXT);
        lv_obj_align(ui->line1[r], LV_ALIGN_LEFT_MID, TEXT_X, -8);
        ui->line2[r] = make_label(row, "", F_SMALL, C_TEXT_DIM);
        lv_obj_align(ui->line2[r], LV_ALIGN_LEFT_MID, TEXT_X, 8);
        ui->seps[r] = make_separator(row, TEXT_X);
        ui->rows[r] = row;
    }
    ui->empty = make_label(ui->scr, "No recordings on the card", F_BODY, C_TEXT_DIM);
    lv_obj_align(ui->empty, LV_ALIGN_CENTER, 0, 0);

    make_footer(ui->scr, "Press play  \xE2\x80\xA2  Hold upload  \xE2\x80\xA2  AUX delete");

    ui->toast = make_panel(ui->scr, 170, 26, C_ACCENT, LV_OPA_COVER, 13);
    lv_obj_align(ui->toast, LV_ALIGN_BOTTOM_MID, 0, -30);
    ui->toast_label = make_label(ui->toast, "", F_SMALL, C_TEXT);
    lv_obj_center(ui->toast_label);
    set_hidden(ui->toast, true);
}

/* ---- on-device playback ----------------------------------------------------- */

static void pb_apply_progress(void)
{
    char pos[16], dur[16];
    fmt_clock(pos, sizeof(pos), s_pb_ui.pos_ms);
    fmt_clock(dur, sizeof(dur), s_pb_ui.dur_ms);
    lv_label_set_text_fmt(s_pb_ui.time_label, "%s / %s", pos, dur);
    const lv_coord_t full = SCREEN_W - 24;      /* bar_bg width as built */
    lv_coord_t w = s_pb_ui.dur_ms ? (lv_coord_t)((uint64_t)full * s_pb_ui.pos_ms / s_pb_ui.dur_ms) : 0;
    lv_obj_set_width(s_pb_ui.bar_fg, w < 2 ? 2 : w);
    lv_label_set_text(s_pb_ui.badge_label, s_pb_ui.state == REC_PB_PAUSED ? "PAUSED" : "PLAYBACK");
}

/* Player task: decode one storyboard JPEG with the P4 JPEG engine to RGB565 at
 * its native size, fit it to the LCD (current storyboards are already the
 * screen size; older 640x360 ones take a bilinear CPU scale, ~20 ms), then
 * copy it centred into the canvas under the LVGL lock. At REC_STORY_FPS this
 * is ~3 ms per image. */
/* Decode + fit into s_pb_ui.fit_buf; no LVGL lock needed. `jpeg` may already
 * be s_pb_ui.jpeg_in (a file read straight into the decoder buffer). */
static bool decode_fit(const uint8_t *jpeg, size_t len, uint32_t *fit_w, uint32_t *fit_h)
{
    if (!s_pb_ui.jpeg || len > s_pb_ui.jpeg_in_size) {
        return false;
    }
    jpeg_decode_picture_info_t info = {0};
    if (jpeg_decoder_get_info(jpeg, (uint32_t)len, &info) != ESP_OK ||
        info.width == 0 || info.height == 0 ||
        info.width > PB_DECODE_MAX_W || info.height > PB_DECODE_MAX_H) {
        return false;
    }
    if (jpeg != s_pb_ui.jpeg_in) {
        memcpy(s_pb_ui.jpeg_in, jpeg, len);
    }
    jpeg_decode_cfg_t cfg = {
        .output_format = JPEG_DECODE_OUT_FORMAT_RGB565,
        .rgb_order = JPEG_DEC_RGB_ELEMENT_ORDER_BGR,   /* native little-endian RGB565 */
        .conv_std = JPEG_YUV_RGB_CONV_STD_BT601,
    };
    uint32_t out_len = 0;
    esp_err_t err = jpeg_decoder_process(s_pb_ui.jpeg, &cfg, s_pb_ui.jpeg_in, (uint32_t)len,
                                         s_pb_ui.rgb_out, (uint32_t)s_pb_ui.rgb_out_size, &out_len);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "JPEG decode failed: %s", esp_err_to_name(err));
        return false;
    }
    /* Fit inside the screen, keeping the aspect ratio (even dimensions). */
    uint32_t out_w = SCREEN_W;
    uint32_t out_h = info.height * SCREEN_W / info.width;
    if (out_h > SCREEN_H) {
        out_h = SCREEN_H;
        out_w = info.width * SCREEN_H / info.height;
    }
    out_w &= ~1u;
    out_h &= ~1u;
    if (out_w == info.width && out_h == info.height) {
        memcpy(s_pb_ui.fit_buf, s_pb_ui.rgb_out, (size_t)out_w * out_h * 2);
        *fit_w = out_w;
        *fit_h = out_h;
        return true;
    }
    esp_imgfx_scale_cfg_t scfg = {
        .in_res = { .width = info.width, .height = info.height },
        .in_pixel_fmt = ESP_IMGFX_PIXEL_FMT_RGB565_LE,
        .scale_res = { .width = out_w, .height = out_h },
        .filter_type = ESP_IMGFX_SCALE_FILTER_TYPE_BILINEAR,
    };
    esp_imgfx_scale_handle_t sh = NULL;
    if (esp_imgfx_scale_open(&scfg, &sh) != ESP_IMGFX_ERR_OK) {
        ESP_LOGW(TAG, "scaler open failed");
        return false;
    }
    esp_imgfx_data_t sin = { .data = s_pb_ui.rgb_out, .data_len = out_len };
    esp_imgfx_data_t sout = { .data = s_pb_ui.fit_buf, .data_len = out_w * out_h * 2 };
    esp_imgfx_err_t sret = esp_imgfx_scale_process(sh, &sin, &sout);
    esp_imgfx_scale_close(sh);
    if (sret != ESP_IMGFX_ERR_OK) {
        ESP_LOGW(TAG, "scale failed (%d)", (int)sret);
        return false;
    }
    *fit_w = out_w;
    *fit_h = out_h;
    return true;
}

/* Copy the fitted image centred into a canvas buffer. Caller holds the LVGL lock. */
static void blit_fit(uint16_t *canvas_buf, uint32_t out_w, uint32_t out_h)
{
    memset(canvas_buf, 0, (size_t)SCREEN_W * SCREEN_H * sizeof(uint16_t));
    const uint32_t ox = (SCREEN_W - out_w) / 2, oy = (SCREEN_H - out_h) / 2;
    const uint16_t *src = (const uint16_t *)s_pb_ui.fit_buf;
    /* Native little-endian RGB565, as LVGL 9 keeps it; esp_lvgl_port swaps the
     * bytes for the big-endian P4-EYE panel at flush (BSP swap_bytes). */
    for (uint32_t y = 0; y < out_h; y++) {
        memcpy(canvas_buf + (oy + y) * SCREEN_W + ox, src, out_w * sizeof(uint16_t));
        src += out_w;
    }
}

static void pb_on_image(const uint8_t *jpeg, size_t len, uint32_t pts_ms, void *ctx)
{
    (void)ctx; (void)pts_ms;
    uint32_t w, h;
    if (!decode_fit(jpeg, len, &w, &h)) {
        return;
    }
    if (!ui_lock("playback_image")) {
        return;
    }
    blit_fit(s_pb_ui.canvas_buf, w, h);
    lv_obj_invalidate(s_pb_ui.canvas);
    set_hidden(s_pb_ui.no_image, true);
    bsp_display_unlock();
}

static void pb_on_audio(const uint8_t *opus, size_t len, void *ctx)
{
    (void)ctx;
    if (s_pb_ui.audio) {
        audio_player_play_frame(s_pb_ui.audio, opus, (uint32_t)len);
    }
}

static void pb_on_progress(rec_pb_state_t state, uint32_t pos_ms, uint32_t dur_ms, bool ended, void *ctx)
{
    (void)ctx;
    if (!ui_lock("playback_progress")) {
        return;
    }
    s_pb_ui.state = state;
    s_pb_ui.pos_ms = pos_ms;
    s_pb_ui.dur_ms = dur_ms;
    if (ended) {
        if (s_pb_ui.audio) {
            audio_player_stop(s_pb_ui.audio);
            audio_player_clear_buffer(s_pb_ui.audio);
        }
        /* The player has exited, so its files are closed: safe to delete. */
        if (s_pb_ui.delete_pending) {
            s_pb_ui.delete_pending = false;
            rec_commands_rm(s_pb_ui.rec_id);
        }
        if (s_screen == SCREEN_PLAYBACK) {
            show_screen(SCREEN_RECORDINGS);
        } else if (s_screen == SCREEN_RECORDINGS) {
            recs_reload();
        }
    } else if (s_screen == SCREEN_PLAYBACK) {
        pb_apply_progress();
    }
    bsp_display_unlock();
}

/* Decoder engine + aligned buffers. Created once at boot (app_ui_init): the
 * engine needs internal DMA RAM for its descriptors, which is gone once a
 * stream is up, and the driver's failure path then faults on a
 * NULL handle. Returns false when boot-time creation failed. */
static bool pb_ensure_decoder(void)
{
    if (s_pb_ui.jpeg && s_pb_ui.jpeg_in && s_pb_ui.rgb_out && s_pb_ui.fit_buf) {
        return true;
    }
    if (s_pb_ui.jpeg) {
        return false;                   /* engine up, buffers failed at boot */
    }
    jpeg_decode_engine_cfg_t eng = { .intr_priority = 0, .timeout_ms = 200 };
    if (jpeg_new_decoder_engine(&eng, &s_pb_ui.jpeg) != ESP_OK) {
        ESP_LOGE(TAG, "JPEG decoder unavailable");
        s_pb_ui.jpeg = NULL;
        return false;
    }
    jpeg_decode_memory_alloc_cfg_t in_cfg = { .buffer_direction = JPEG_DEC_ALLOC_INPUT_BUFFER };
    jpeg_decode_memory_alloc_cfg_t out_cfg = { .buffer_direction = JPEG_DEC_ALLOC_OUTPUT_BUFFER };
    s_pb_ui.jpeg_in = jpeg_alloc_decoder_mem(PB_JPEG_MAX, &in_cfg, &s_pb_ui.jpeg_in_size);
    s_pb_ui.rgb_out = jpeg_alloc_decoder_mem((size_t)PB_DECODE_MAX_W * PB_DECODE_MAX_H * 2,
                                             &out_cfg, &s_pb_ui.rgb_out_size);
    s_pb_ui.fit_buf = heap_caps_malloc((size_t)SCREEN_W * SCREEN_H * 2, MALLOC_CAP_SPIRAM);
    if (!s_pb_ui.jpeg_in || !s_pb_ui.rgb_out || !s_pb_ui.fit_buf) {
        ESP_LOGE(TAG, "JPEG decoder buffers unavailable");
        return false;
    }
    return true;
}

static bool pb_ensure_codecs(void)
{
    if (!pb_ensure_decoder()) {
        return false;
    }
    if (!s_pb_ui.audio) {
        audio_player_config_t cfg = {
            .codec = AUDIO_PLAYER_CODEC_OPUS,
            .format = { .sample_rate = 16000, .channels = 1, .bits_per_sample = 16 },
            .buffer_ms = 200,
        };
        if (audio_player_init(&cfg, &s_pb_ui.audio) != ESP_OK) {
            ESP_LOGW(TAG, "audio player unavailable; playback is silent");
            s_pb_ui.audio = NULL;
        }
    }
    return true;
}

/* Called with the LVGL lock held (input task). */
static void pb_start(const rec_list_item_t *it)
{
    if (!pb_ensure_codecs()) {
        recs_toast("Decoder unavailable");
        return;
    }
    strlcpy(s_pb_ui.rec_id, it->rec_id, sizeof(s_pb_ui.rec_id));
    s_pb_ui.pos_ms = 0;
    s_pb_ui.dur_ms = it->dur_ms;
    s_pb_ui.state = REC_PB_PLAYING;
    s_pb_ui.confirm_ms = 0;
    s_pb_ui.delete_pending = false;
    /* Black frame until the first storyboard image lands. */
    memset(s_pb_ui.canvas_buf, 0, (size_t)SCREEN_W * SCREEN_H * sizeof(uint16_t));
    lv_obj_invalidate(s_pb_ui.canvas);
    set_hidden(s_pb_ui.no_image, false);
    set_hidden(s_pb_ui.toast, true);
    if (s_pb_ui.audio) {
        audio_player_clear_buffer(s_pb_ui.audio);
        audio_player_start(s_pb_ui.audio);
    }
    static const rec_local_sink_t sink = {
        .on_image = pb_on_image,
        .on_audio = pb_on_audio,
        .on_progress = pb_on_progress,
    };
    esp_err_t err = rec_playback_start_local(it->rec_id, 0, &sink);
    if (err == ESP_ERR_INVALID_STATE) {
        recs_toast("Phone is playing back");
        return;
    }
    if (err != ESP_OK) {
        recs_toast("Cannot play");
        return;
    }
    show_screen(SCREEN_PLAYBACK);
}

static void build_playback(void)
{
    playback_ui_t *ui = &s_pb_ui;
    ui->scr = make_screen();
    lv_obj_set_style_bg_color(ui->scr, lv_color_black(), 0);

    ui->canvas_buf = heap_caps_calloc((size_t)SCREEN_W * SCREEN_H, sizeof(uint16_t), MALLOC_CAP_SPIRAM);
    ui->canvas = lv_canvas_create(ui->scr);
    if (ui->canvas_buf) {
        lv_canvas_set_buffer(ui->canvas, ui->canvas_buf, SCREEN_W, SCREEN_H, LV_COLOR_FORMAT_RGB565);
    }
    lv_obj_set_pos(ui->canvas, 0, 0);

    ui->no_image = make_label(ui->scr, "No images in this recording", F_SMALL, C_TEXT_DIM);
    lv_obj_align(ui->no_image, LV_ALIGN_CENTER, 0, 0);

    ui->badge = make_panel(ui->scr, 96, 24, lv_color_black(), LV_OPA_60, 11);
    lv_obj_align(ui->badge, LV_ALIGN_TOP_LEFT, 8, 8);
    lv_obj_t *dot = make_panel(ui->badge, 8, 8, C_OK, LV_OPA_COVER, 4);
    lv_obj_align(dot, LV_ALIGN_LEFT_MID, 10, 0);
    ui->badge_label = make_label(ui->badge, "PLAYBACK", F_SMALL, C_TEXT);
    lv_label_set_long_mode(ui->badge_label, LV_LABEL_LONG_CLIP);
    lv_obj_align(ui->badge_label, LV_ALIGN_LEFT_MID, 24, 0);

    lv_obj_t *bottom = make_panel(ui->scr, SCREEN_W, 40, lv_color_black(), LV_OPA_60, 0);
    lv_obj_align(bottom, LV_ALIGN_BOTTOM_MID, 0, 0);
    ui->bar_bg = make_panel(bottom, SCREEN_W - 24, 4, C_TEXT_DIM, LV_OPA_50, 2);
    lv_obj_align(ui->bar_bg, LV_ALIGN_TOP_MID, 0, 8);
    ui->bar_fg = make_panel(ui->bar_bg, 2, 4, C_ACCENT, LV_OPA_COVER, 2);
    lv_obj_align(ui->bar_fg, LV_ALIGN_LEFT_MID, 0, 0);
    ui->time_label = make_label(bottom, "0:00 / 0:00", F_SMALL, C_TEXT);
    lv_obj_align(ui->time_label, LV_ALIGN_BOTTOM_LEFT, 12, -6);
    lv_obj_t *hint = make_label(bottom, "Turn: seek  AUX: delete", F_SMALL, C_TEXT_DIM);
    lv_obj_align(hint, LV_ALIGN_BOTTOM_RIGHT, -12, -6);

    ui->toast = make_panel(ui->scr, 170, 26, C_ACCENT, LV_OPA_COVER, 13);
    lv_obj_align(ui->toast, LV_ALIGN_CENTER, 0, 60);
    ui->toast_label = make_label(ui->toast, "", F_SMALL, C_TEXT);
    lv_obj_center(ui->toast_label);
    set_hidden(ui->toast, true);
}

/* Leave playback now; the player is asked to stop and does the rest (audio
 * off, optional delete, list refresh) from its ended callback. Waiting for
 * it here would deadlock: that callback needs the LVGL lock this task holds. */
static void pb_leave(bool delete_after)
{
    s_pb_ui.delete_pending = delete_after;
    if (s_pb_ui.audio) {
        audio_player_clear_buffer(s_pb_ui.audio);
    }
    rec_playback_request_stop();
    show_screen(SCREEN_RECORDINGS);
}

static void recordings_input(const app_input_msg_t *msg)
{
    switch (msg->event) {
    case APP_INPUT_KNOB_CW:
    case APP_INPUT_KNOB_CCW:
        if (s_recs.count > 0) {
            int dir = (msg->event == APP_INPUT_KNOB_CW) ? 1 : -1;
            s_recs.sel = (s_recs.sel + s_recs.count + dir) % s_recs.count;
            s_recs.confirm_ms = 0;
            set_hidden(s_recs.toast, true);
            recs_apply();
        }
        break;
    case APP_INPUT_SHUTTER:
        if (s_recs.count > 0) {
            pb_start(&s_recs.items[s_recs.sel]);
        }
        break;
    case APP_INPUT_SHUTTER_LONG:
        if (s_recs.count > 0) {
            recs_toast(cloud_start_text(CLOUD_KIND_REC, s_recs.items[s_recs.sel].rec_id));
        }
        break;
    case APP_INPUT_AUX:
        if (s_recs.count > 0 && arm_delete(&s_recs.confirm_ms, s_recs.toast, s_recs.toast_label)) {
            rec_commands_rm(s_recs.items[s_recs.sel].rec_id);
            recs_reload();
        }
        break;
    case APP_INPUT_BACK:
        show_screen(SCREEN_HOME);
        break;
    default:
        break;
    }
}

static void playback_input(const app_input_msg_t *msg)
{
    switch (msg->event) {
    case APP_INPUT_SHUTTER:
        if (s_pb_ui.state == REC_PB_PLAYING) {
            if (rec_playback_pause() == ESP_OK) {
                s_pb_ui.state = REC_PB_PAUSED;
            }
            if (s_pb_ui.audio) {
                audio_player_clear_buffer(s_pb_ui.audio);
            }
        } else if (rec_playback_resume() == ESP_OK) {
            s_pb_ui.state = REC_PB_PLAYING;
        }
        pb_apply_progress();
        break;
    case APP_INPUT_KNOB_CW:
    case APP_INPUT_KNOB_CCW: {
        int32_t pos = (int32_t)s_pb_ui.pos_ms + (msg->event == APP_INPUT_KNOB_CW ? PB_SEEK_STEP_MS : -PB_SEEK_STEP_MS);
        if (pos < 0) {
            pos = 0;
        }
        if (s_pb_ui.audio) {
            audio_player_clear_buffer(s_pb_ui.audio);
        }
        uint32_t landed = 0;
        rec_playback_seek((uint32_t)pos, &landed);
        s_pb_ui.pos_ms = landed;
        pb_apply_progress();
        break;
    }
    case APP_INPUT_AUX:
        if (arm_delete(&s_pb_ui.confirm_ms, s_pb_ui.toast, s_pb_ui.toast_label)) {
            pb_leave(true);
        }
        break;
    case APP_INPUT_BACK:
        pb_leave(false);
        break;
    default:
        break;
    }
}

/* ---- cloud upload (shared by the recordings and photos screens) -------------- */

/* Starts an upload from a long shutter press; the result lands in the
 * screen's toast through app_ui_on_cloud_event(). */
static const char *cloud_start_text(cloud_kind_t kind, const char *id)
{
    switch (cloud_upload_start(kind, id)) {
    case ESP_OK:                 return "Uploading...";
    case ESP_ERR_NOT_SUPPORTED:  return "Cloud upload is off";
    case ESP_ERR_INVALID_STATE:  return "An upload is running";
    case ESP_ERR_NOT_FOUND:      return "Nothing to upload";
    default:                     return "Cannot upload";
    }
}

/* ---- photos ------------------------------------------------------------------ */

static void photos_toast(const char *text)
{
    lv_label_set_text(s_photos.toast_label, text);
    set_hidden(s_photos.toast, false);
    lv_timer_t *t = lv_timer_create(recs_toast_hide_cb, REC_UI_CONFIRM_MS, NULL);
    lv_timer_set_repeat_count(t, 1);
}

static void photos_flash(void)
{
    set_hidden(s_photos.flash, false);
    lv_obj_set_style_opa(s_photos.flash, LV_OPA_90, 0);
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, s_photos.flash);
    lv_anim_set_values(&a, LV_OPA_90, LV_OPA_TRANSP);
    lv_anim_set_time(&a, 220);
    lv_anim_set_exec_cb(&a, an_flash_anim_cb);
    lv_anim_set_ready_cb(&a, an_flash_ready_cb);
    lv_anim_start(&a);
}

/* Read a photo file straight into the decoder input buffer. */
static size_t photos_read(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        return 0;
    }
    size_t n = fread(s_pb_ui.jpeg_in, 1, s_pb_ui.jpeg_in_size, f);
    bool whole = feof(f);
    fclose(f);
    return whole ? n : 0;           /* larger than the buffer: not shown */
}

/* Draw the selected photo (thumbnail: the LCD is smaller than it anyway) and
 * refresh the badge. Caller holds the LVGL lock. */
static void photos_show(void)
{
    if (s_photos.count == 0) {
        memset(s_photos.canvas_buf, 0, (size_t)SCREEN_W * SCREEN_H * sizeof(uint16_t));
        lv_obj_invalidate(s_photos.canvas);
        set_hidden(s_photos.empty, false);
        set_hidden(s_photos.cloud_tag, true);
        lv_label_set_text(s_photos.badge_label, "PHOTOS");
        lv_label_set_text(s_photos.title_label, "");
        return;
    }
    const photo_item_t *it = &s_photos.items[s_photos.sel];
    set_hidden(s_photos.empty, true);
    set_hidden(s_photos.cloud_tag, !it->cloud);
    lv_label_set_text_fmt(s_photos.badge_label, "%d/%d", s_photos.sel + 1, s_photos.count);
    char title[32];
    if (it->ts_ms > 0) {
        time_t t = (time_t)(it->ts_ms / 1000);
        struct tm tm;
        localtime_r(&t, &tm);
        strftime(title, sizeof(title), "%d %b %H:%M:%S", &tm);
    } else {
        snprintf(title, sizeof(title), "Photo %s", it->id + (strlen(it->id) > 6 ? strlen(it->id) - 6 : 0));
    }
    lv_label_set_text_fmt(s_photos.title_label, "%s   %ux%u", title, it->w, it->h);

    if (!pb_ensure_decoder()) {
        photos_toast("Decoder unavailable");
        return;
    }
    char path[96];
    photo_path(it->id, true, path, sizeof(path));
    size_t len = photos_read(path);
    if (len == 0) {                                 /* no thumb: try the full photo */
        photo_path(it->id, false, path, sizeof(path));
        len = photos_read(path);
    }
    uint32_t w, h;
    if (len && decode_fit(s_pb_ui.jpeg_in, len, &w, &h)) {
        blit_fit(s_photos.canvas_buf, w, h);
    } else {
        memset(s_photos.canvas_buf, 0, (size_t)SCREEN_W * SCREEN_H * sizeof(uint16_t));
    }
    lv_obj_invalidate(s_photos.canvas);
}

/* Re-read the card; keeps the selected photo when it still exists. */
static void photos_reload(bool select_newest)
{
    char keep[PHOTO_ID_MAX] = "";
    if (!select_newest && s_photos.count > 0) {
        strlcpy(keep, s_photos.items[s_photos.sel].id, sizeof(keep));
    }
    s_photos.count = photo_list(s_photos.items, PHOTO_UI_MAX);
    s_photos.sel = 0;
    for (int i = 0; keep[0] && i < s_photos.count; i++) {
        if (strcmp(s_photos.items[i].id, keep) == 0) {
            s_photos.sel = i;
            break;
        }
    }
    photos_show();
}

/* The take runs off the input task: it holds the LVGL lock, and a ~300 ms
 * capture under it would freeze the flash animation it just started. */
static void photos_take_task(void *arg)
{
    (void)arg;
    photo_item_t it;
    esp_err_t err = photo_take(&it);
    if (ui_lock("photo_take")) {
        if (s_screen == SCREEN_PHOTOS) {
            if (err == ESP_OK) {
                photos_reload(true);
            } else {
                photos_toast(err == ESP_ERR_NOT_FOUND ? "No SD card" :
                             err == ESP_ERR_NO_MEM ? "Card full" : "Capture failed");
            }
        }
        s_photos.taking = false;
        bsp_display_unlock();
    } else {
        s_photos.taking = false;
    }
    vTaskDelete(NULL);
}

static void photos_take(void)
{
    if (s_photos.taking) {
        return;
    }
    s_photos.taking = true;
    photos_flash();
    /* Internal-RAM stack: the take writes the card and the callback chain
     * reports a param (an NVS write, which needs a stack in internal RAM). */
    if (xTaskCreate(photos_take_task, "photo_take", 8192, NULL, 3, NULL) != pdPASS) {
        s_photos.taking = false;
        photos_toast("Busy");
    }
}

static void build_photos(void)
{
    photo_ui_t *ui = &s_photos;
    ui->scr = make_screen();
    lv_obj_set_style_bg_color(ui->scr, lv_color_black(), 0);

    ui->canvas_buf = heap_caps_calloc((size_t)SCREEN_W * SCREEN_H, sizeof(uint16_t), MALLOC_CAP_SPIRAM);
    ui->canvas = lv_canvas_create(ui->scr);
    if (ui->canvas_buf) {
        lv_canvas_set_buffer(ui->canvas, ui->canvas_buf, SCREEN_W, SCREEN_H, LV_COLOR_FORMAT_RGB565);
    }
    lv_obj_set_pos(ui->canvas, 0, 0);

    ui->empty = make_label(ui->scr, "No photos yet\nPress the shutter", F_BODY, C_TEXT_DIM);
    lv_obj_set_style_text_align(ui->empty, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(ui->empty, LV_ALIGN_CENTER, 0, 0);

    ui->badge = make_panel(ui->scr, 72, 24, lv_color_black(), LV_OPA_60, 11);
    lv_obj_align(ui->badge, LV_ALIGN_TOP_LEFT, 8, 8);
    ui->badge_label = make_label(ui->badge, "PHOTOS", F_SMALL, C_TEXT);
    lv_obj_center(ui->badge_label);

    ui->cloud_tag = make_panel(ui->scr, 60, 24, lv_color_black(), LV_OPA_60, 11);
    lv_obj_align(ui->cloud_tag, LV_ALIGN_TOP_RIGHT, -8, 8);
    lv_obj_t *cl = make_label(ui->cloud_tag, LV_SYMBOL_UPLOAD " cloud", F_SMALL, C_OK);
    lv_obj_center(cl);
    set_hidden(ui->cloud_tag, true);

    lv_obj_t *bottom = make_panel(ui->scr, SCREEN_W, 40, lv_color_black(), LV_OPA_60, 0);
    lv_obj_align(bottom, LV_ALIGN_BOTTOM_MID, 0, 0);
    ui->title_label = make_label(bottom, "", F_SMALL, C_TEXT);
    lv_obj_align(ui->title_label, LV_ALIGN_TOP_LEFT, 12, 4);
    lv_obj_t *hint = make_label(bottom, "Press take | Hold upload | AUX del", F_SMALL, C_TEXT_DIM);
    lv_obj_align(hint, LV_ALIGN_BOTTOM_LEFT, 12, -4);

    ui->flash = make_panel(ui->scr, SCREEN_W, SCREEN_H, lv_color_white(), LV_OPA_COVER, 0);
    lv_obj_set_pos(ui->flash, 0, 0);
    set_hidden(ui->flash, true);

    ui->toast = make_panel(ui->scr, 170, 26, C_ACCENT, LV_OPA_COVER, 13);
    lv_obj_align(ui->toast, LV_ALIGN_CENTER, 0, 60);
    ui->toast_label = make_label(ui->toast, "", F_SMALL, C_TEXT);
    lv_obj_center(ui->toast_label);
    set_hidden(ui->toast, true);
}

static void photos_input(const app_input_msg_t *msg)
{
    switch (msg->event) {
    case APP_INPUT_KNOB_CW:
    case APP_INPUT_KNOB_CCW:
        if (s_photos.count > 0) {
            int dir = (msg->event == APP_INPUT_KNOB_CW) ? 1 : -1;
            s_photos.sel = (s_photos.sel + s_photos.count + dir) % s_photos.count;
            s_photos.confirm_ms = 0;
            set_hidden(s_photos.toast, true);
            photos_show();
        }
        break;
    case APP_INPUT_SHUTTER:
        photos_take();
        break;
    case APP_INPUT_SHUTTER_LONG:
        if (s_photos.count > 0) {
            photos_toast(cloud_start_text(CLOUD_KIND_PHOTO, s_photos.items[s_photos.sel].id));
        }
        break;
    case APP_INPUT_AUX:
        if (s_photos.count > 0 && arm_delete(&s_photos.confirm_ms, s_photos.toast, s_photos.toast_label)) {
            photo_rm(s_photos.items[s_photos.sel].id);
            int sel = s_photos.sel;
            photos_reload(true);
            s_photos.sel = sel < s_photos.count ? sel : (s_photos.count ? s_photos.count - 1 : 0);
            photos_show();
        }
        break;
    case APP_INPUT_BACK:
        show_screen(SCREEN_HOME);
        break;
    default:
        break;
    }
}

/* ---- navigation ---------------------------------------------------------- */

static void show_screen(screen_id_t id)
{
    static const char *names[] = { "boot", "home", "analyzer", "stream", "settings", "remote",
                                   "recordings", "playback", "photos" };
    ESP_LOGI(TAG, "screen -> %s", names[id]);
    s_screen = id;
    display_preview_set_visible(id == SCREEN_ANALYZER);
    /* The session is opened at boot and kept; entering the Analyzer just makes
     * sure it is up. Dropping it on leave meant the first shot after re-entry
     * waited seconds for a handshake, or failed outright. */
    if (id == SCREEN_ANALYZER) {
        agent_client_request_connect();
    }
    switch (id) {
    case SCREEN_BOOT:
        lv_scr_load(scr_boot);
        break;
    case SCREEN_HOME:
        lv_scr_load_anim(scr_home, LV_SCR_LOAD_ANIM_FADE_ON, 120, 0, false);
        break;
    case SCREEN_ANALYZER:
        lv_scr_load_anim(scr_analyzer, LV_SCR_LOAD_ANIM_FADE_ON, 120, 0, false);
        break;
    case SCREEN_STREAM:
        stream_refresh();
        lv_scr_load_anim(s_stream.scr, LV_SCR_LOAD_ANIM_FADE_ON, 120, 0, false);
        break;
    case SCREEN_SETTINGS:
        settings_refresh();
        lv_scr_load_anim(s_settings.scr, LV_SCR_LOAD_ANIM_FADE_ON, 120, 0, false);
        break;
    case SCREEN_REMOTE:
        s_remote_shown_ms = now_ms();
        s_remote_fps_ms = s_remote_shown_ms;
        s_remote_fps_frames = s_remote_frames;
        lv_label_set_text(remote_fps, "");
        set_hidden(remote_hint, false);
        set_hidden(remote_wait, remote_feed_active());
        lv_scr_load_anim(scr_remote, LV_SCR_LOAD_ANIM_FADE_ON, 120, 0, false);
        break;
    case SCREEN_RECORDINGS:
        recs_reload();
        set_hidden(s_recs.toast, true);
        s_recs.confirm_ms = 0;
        lv_scr_load_anim(s_recs.scr, LV_SCR_LOAD_ANIM_FADE_ON, 120, 0, false);
        break;
    case SCREEN_PLAYBACK:
        pb_apply_progress();
        lv_scr_load_anim(s_pb_ui.scr, LV_SCR_LOAD_ANIM_FADE_ON, 120, 0, false);
        break;
    case SCREEN_PHOTOS:
        set_hidden(s_photos.toast, true);
        s_photos.confirm_ms = 0;
        photos_reload(true);
        lv_scr_load_anim(s_photos.scr, LV_SCR_LOAD_ANIM_FADE_ON, 120, 0, false);
        break;
    }
}

static void home_input(const app_input_msg_t *msg)
{
    switch (msg->event) {
    case APP_INPUT_KNOB_CW:
        s_home_sel = (s_home_sel + 1) % HOME_ITEMS;
        home_apply_selection();
        break;
    case APP_INPUT_KNOB_CCW:
        s_home_sel = (s_home_sel + HOME_ITEMS - 1) % HOME_ITEMS;
        home_apply_selection();
        break;
    case APP_INPUT_SHUTTER:
        if (s_home_sel == 0) {
            an_set_mode(AN_LIVE);
            show_screen(SCREEN_ANALYZER);
        } else if (s_home_sel == 1) {
            show_screen(SCREEN_STREAM);
        } else if (s_home_sel == 2) {
            show_screen(SCREEN_RECORDINGS);
        } else if (s_home_sel == 3) {
            show_screen(SCREEN_PHOTOS);
        } else {
            show_screen(SCREEN_SETTINGS);
        }
        break;
    default:
        break;
    }
}

static void analyzer_input(const app_input_msg_t *msg)
{
    switch (msg->event) {
    case APP_INPUT_SHUTTER:
        if (s_an_mode == AN_LIVE) {
            /* Freeze + flash first so the screen reacts within one LVGL tick,
             * then hand the press to the flow (which plays the click). */
            an_set_mode(AN_BUSY);
            lv_label_set_text(an_status_label, "Capturing");
            an_play_flash();
            s_an_started_us = msg->timestamp_us;
            if (analyzer_flow_trigger(msg->timestamp_us) != ESP_OK) {
                an_set_mode(AN_LIVE);
                an_show_toast("Busy, try again");
            }
        } else if (s_an_mode == AN_REPLY) {
            an_set_mode(AN_LIVE);
        }
        break;
    case APP_INPUT_KNOB_CW:
        if (s_an_mode == AN_REPLY) {
            lv_obj_scroll_by(an_reply_scroll, 0, -36, LV_ANIM_ON);
        }
        break;
    case APP_INPUT_KNOB_CCW:
        if (s_an_mode == AN_REPLY) {
            lv_obj_scroll_by(an_reply_scroll, 0, 36, LV_ANIM_ON);
        }
        break;
    case APP_INPUT_BACK:
        an_set_mode(AN_LIVE);
        show_screen(SCREEN_HOME);
        break;
    default:
        break;
    }
}

static void stream_input(const app_input_msg_t *msg)
{
    switch (msg->event) {
    case APP_INPUT_KNOB_CW:
        s_stream.sel = (s_stream.sel + 1) % s_stream.count;
        info_apply_selection(&s_stream);
        break;
    case APP_INPUT_KNOB_CCW:
        s_stream.sel = (s_stream.sel + s_stream.count - 1) % s_stream.count;
        info_apply_selection(&s_stream);
        break;
    case APP_INPUT_BACK:
    case APP_INPUT_SHUTTER:
        show_screen(SCREEN_HOME);
        break;
    default:
        break;
    }
}

static void settings_input(const app_input_msg_t *msg)
{
    info_screen_t *is = &s_settings;
    switch (msg->event) {
    case APP_INPUT_KNOB_CW:
    case APP_INPUT_KNOB_CCW: {
        int dir = (msg->event == APP_INPUT_KNOB_CW) ? 1 : -1;
        if (is->editing && is->sel == 0) {
            int vol = audio_out_get_volume();
            if (vol >= 0) {
                vol += 5 * dir;
                audio_out_set_volume(vol);
                audio_out_play_tone(1200, 40, 6000, false);
                settings_refresh();
            }
        } else {
            is->sel = (is->sel + is->count + dir) % is->count;
            info_apply_selection(is);
        }
        break;
    }
    case APP_INPUT_SHUTTER:
        if (is->sel == 0 && audio_out_available()) {
            is->editing = !is->editing;
            info_apply_selection(is);
        }
        break;
    case APP_INPUT_BACK:
        if (is->editing) {
            is->editing = false;
            info_apply_selection(is);
        } else {
            show_screen(SCREEN_HOME);
        }
        break;
    default:
        break;
    }
}

/* ---- public API ---------------------------------------------------------- */

/* Bounded lock: a UI that cannot get the LVGL mutex in 2 s is wedged; log it
 * and drop the update instead of hanging the caller's task forever. */
#define UI_LOCK_TIMEOUT_MS 2000
static bool ui_lock(const char *who)
{
    if (bsp_display_lock(UI_LOCK_TIMEOUT_MS)) {
        return true;
    }
    ESP_LOGE(TAG, "%s: LVGL lock timeout (LVGL task stuck?)", who);
    return false;
}

void app_ui_print_status(void)
{
    static const char *scr_names[] = { "boot", "home", "analyzer", "stream", "settings", "remote",
                                       "recordings", "playback", "photos" };
    static const char *mode_names[] = { "live", "busy", "reply" };
    lv_mem_monitor_t mon = { 0 };
    bool got = bsp_display_lock(200);
    if (got) {
        /* The pool also feeds every draw task of a refresh (LVGL 9), and LVGL does not
         * check that allocation: watch the largest free block, not only the total. */
        lv_mem_monitor(&mon);
        bsp_display_unlock();
    }
    printf("ui: ready=%d screen=%s an_mode=%s wifi=%d agent=%d streaming=%d lvgl_lock=%s\n",
           s_ready, scr_names[s_screen], mode_names[s_an_mode], s_wifi_ok, s_agent_ok, s_streaming,
           got ? "free" : "HELD");
    if (got) {
        printf("ui: lvgl pool %lu/%lu KB used (%d%%), largest free %lu KB, peak %lu KB\n",
               (unsigned long)((mon.total_size - mon.free_size) / 1024), (unsigned long)(mon.total_size / 1024),
               mon.used_pct, (unsigned long)(mon.free_biggest_size / 1024), (unsigned long)(mon.max_used / 1024));
    }
}

esp_err_t app_ui_init(void)
{
    if (s_ready) {
        return ESP_OK;
    }

    bsp_display_cfg_t disp_cfg = {
        .lvgl_port_cfg = {
            /* 5, above the speaker decoder (4) on this core: with
             * the phone's camera on, core 0 runs at 70-100% and LVGL at 3 got
             * 0-2 timer ticks a second - the decoder produced 11-21 fps into
             * the canvas and the panel refreshed once or twice a second. Below
             * the mic encoder and audio sender (6) and the I2S tasks (9): a
             * phone-feed refresh measured 35-40 ms, and with the
             * encoder below LVGL it dropped ~13% of the mic audio. */
            .task_priority = 5,
            .task_stack = 8192,
            .task_stack_caps = MALLOC_CAP_SPIRAM,
            .task_affinity = 0,
            .timer_period_ms = 5,
            /* Inbound video invalidates the canvas up to 30x a second from
             * another task; the LVGL task must wake at least that often. */
            .task_max_sleep_ms = 20,
        },
        /* 40-line strip in internal DMA memory (19 KB), allocated once at
         * boot. The BSP default is a full frame in PSRAM, for which the SPI
         * driver allocates an internal bounce buffer on every flush; while
         * streaming had fragmented internal RAM that allocation failed, the
         * flush never completed and the LVGL task hung holding the lock (UI
         * dead until reboot). Six strips per full-frame redraw is well within
         * the SPI budget at 15 fps. */
        .buffer_size = BSP_LCD_H_RES * UI_DRAW_BUF_LINES,
        .double_buffer = false,
        .flags = {
            .buff_dma = true,
            .buff_spiram = false,
        }
    };
    lv_display_t *disp = bsp_display_start_with_config(&disp_cfg);
    if (!disp) {
        ESP_LOGW(TAG, "Display init failed; UI disabled");
        return ESP_FAIL;
    }
    bsp_display_lock(0);
    lv_display_add_event_cb(disp, lcd_monitor_cb, LV_EVENT_RENDER_START, NULL);
    lv_display_add_event_cb(disp, lcd_monitor_cb, LV_EVENT_RENDER_READY, NULL);
    lv_display_add_event_cb(disp, lcd_monitor_cb, LV_EVENT_FLUSH_START, NULL);
    lv_display_set_flush_wait_cb(disp, lcd_flush_wait_cb);
    lv_timer_t *refr = lv_display_get_refr_timer(disp);
    bsp_display_unlock();
    ESP_LOGI(TAG, "LVGL refresh period %lu ms", (unsigned long)(refr ? refr->period : 0));

    bsp_display_lock(0);
    build_boot();
    build_home();
    build_analyzer();
    static const char *const stream_rows[] = { "Status", "Network", "Encoder" };
    build_info_screen(&s_stream, "Live Stream", stream_rows, 3, -1);
    static const char *const settings_rows[] = { "Volume", "Agent", "Wi-Fi", "Firmware" };
    build_info_screen(&s_settings, "Settings", settings_rows, 4, 0);
    /* The Wi-Fi row shows the SSID, which can be long: cap it and elide. */
    lv_obj_set_width(s_settings.values[2], SCREEN_W - TITLE_X - 14 - 60);
    lv_obj_set_style_text_align(s_settings.values[2], LV_TEXT_ALIGN_RIGHT, 0);
    lv_label_set_long_mode(s_settings.values[2], LV_LABEL_LONG_DOT);
    build_remote();
    build_recordings();
    build_playback();
    build_photos();
    build_gesture_toast();
    /* HW JPEG decoder for playback storyboards and photos: now, while internal
     * DMA RAM is still plentiful (see pb_ensure_decoder). */
    if (!pb_ensure_decoder()) {
        ESP_LOGW(TAG, "on-device playback and photo viewing disabled");
    }
    refresh_link_icons();
    lv_scr_load(scr_boot);
    /* All screens are built up front from LVGL's fixed pool (LV_MEM_SIZE);
     * an exhausted pool fails inside lv_obj_create, so keep the margin visible. */
    lv_mem_monitor_t mon;
    lv_mem_monitor(&mon);
    ESP_LOGI(TAG, "LVGL pool: %lu/%lu KB used (%d%%), largest free %lu KB, in %s",
             (unsigned long)((mon.total_size - mon.free_size) / 1024), (unsigned long)(mon.total_size / 1024),
             mon.used_pct, (unsigned long)(mon.free_biggest_size / 1024),
             esp_ptr_external_ram(scr_home) ? "PSRAM" : "internal RAM");
    bsp_display_unlock();

    bsp_display_brightness_set(85);
    s_ready = true;
    ESP_LOGI(TAG, "UI ready (LVGL %d.%d, %dx%d)", LVGL_VERSION_MAJOR, LVGL_VERSION_MINOR, SCREEN_W, SCREEN_H);
    return ESP_OK;
}

void app_ui_handle_input(const app_input_msg_t *msg)
{
    if (!s_ready || !msg) {
        return;
    }
    if (!ui_lock("input")) {
        return;
    }
    switch (s_screen) {
    case SCREEN_BOOT:     /* nothing to drive yet */ break;
    case SCREEN_HOME:     home_input(msg);     break;
    case SCREEN_ANALYZER: analyzer_input(msg); break;
    case SCREEN_STREAM:   stream_input(msg);   break;
    case SCREEN_SETTINGS: settings_input(msg); break;
    case SCREEN_REMOTE:   remote_input(msg);   break;
    case SCREEN_RECORDINGS: recordings_input(msg); break;
    case SCREEN_PLAYBACK: playback_input(msg); break;
    case SCREEN_PHOTOS:   photos_input(msg);   break;
    }
    bsp_display_unlock();
}

void app_ui_on_analyzer_event(analyzer_state_t state, const analyzer_shot_t *shot,
                              const char *text, void *ctx)
{
    (void)ctx;
    if (!s_ready) {
        return;
    }
    if (!ui_lock("analyzer_event")) {
        return;
    }
    if (s_screen != SCREEN_ANALYZER) {
        /* Shot triggered from the console while another screen is up: keep
         * the analyzer consistent for when the user returns. */
        if (state == ANALYZER_DONE || state == ANALYZER_ERROR) {
            an_set_mode(AN_LIVE);
        }
        bsp_display_unlock();
        return;
    }
    switch (state) {
    case ANALYZER_CAPTURING:
        if (s_an_mode != AN_BUSY) {
            an_set_mode(AN_BUSY);
            s_an_started_us = shot->t_press_us;
        }
        lv_label_set_text(an_status_label, "Capturing");
        break;
    case ANALYZER_CONNECTING:
        lv_label_set_text(an_status_label, "Connecting to agent");
        break;
    case ANALYZER_UPLOADING:
        lv_label_set_text(an_status_label, "Uploading");
        break;
    case ANALYZER_WAITING:
        lv_label_set_text(an_status_label, "Thinking");
        break;
    case ANALYZER_REPLYING:
        if (s_an_mode != AN_REPLY) {
            an_set_mode(AN_REPLY);
            lv_obj_scroll_to_y(an_reply_scroll, 0, LV_ANIM_OFF);
        }
        lv_label_set_text(an_reply_text, text ? text : "");
        lv_label_set_text_fmt(an_reply_time, "%lld ms",
                              (esp_timer_get_time() - shot->t_press_us) / 1000);
        break;
    case ANALYZER_DONE: {
        int64_t total_ms = (shot->t_done_us - shot->t_press_us) / 1000;
        if (s_an_mode != AN_REPLY) {
            /* No agent reply (capture-only build): show the shot facts. */
            an_set_mode(AN_REPLY);
            lv_obj_scroll_to_y(an_reply_scroll, 0, LV_ANIM_OFF);
            lv_label_set_text_fmt(an_reply_text,
                                  "Captured %ux%u, %u KB in %lld ms.\n\n"
                                  "Agent link not configured yet. The picture is ready to send.",
                                  shot->jpeg_w, shot->jpeg_h, (unsigned)(shot->jpeg_bytes / 1024), total_ms);
        }
        lv_label_set_text_fmt(an_reply_time, "%lld ms", total_ms);
        break;
    }
    case ANALYZER_ERROR:
        an_set_mode(AN_LIVE);
        an_show_toast(text ? text : "Failed");
        break;
    default:
        break;
    }
    bsp_display_unlock();
}

void app_ui_set_mic_enabled(bool enabled, bool announce)
{
    s_mic_on = enabled;
    if (!s_ready) {
        return;
    }
    if (!ui_lock("mic_enabled")) {
        return;
    }
    refresh_link_icons();
    if (announce) {
        toast_show_icon(enabled ? LV_SYMBOL_AUDIO : LV_SYMBOL_MUTE, enabled ? C_OK : C_ACCENT,
                        enabled ? "Mic on" : "Mic off",
                        enabled ? "Camera sound is sent" : "Tap the talk button to turn on",
                        1500);
    }
    bsp_display_unlock();
}

void app_ui_set_gesture_active(bool active)
{
    s_gesture_active = active;
    if (!s_ready) {
        return;
    }
    if (!ui_lock("gesture_active")) {
        return;
    }
    refresh_link_icons();
    bsp_display_unlock();
}

void app_ui_on_gesture_event(gesture_flow_stage_t stage, const gesture_alert_t *alert)
{
    if (!s_ready || !alert) {
        return;
    }
    if (!ui_lock("gesture_event")) {
        return;
    }
    const char *name = gesture_detect_friendly_name(alert->gesture);
    switch (stage) {
    case GESTURE_FLOW_TRIGGERED:
        gesture_toast_show(name, alert->photo_id[0] ? "Picture saved - analysing..." : "Analysing...",
                           GESTURE_TOAST_SHOW_MS);
        break;
    case GESTURE_FLOW_ANALYZING:
        gesture_toast_show(name, alert->text, GESTURE_TOAST_TEXT_MS);
        break;
    case GESTURE_FLOW_DONE:
        gesture_toast_show(name, alert->text, GESTURE_TOAST_TEXT_MS);
        break;
    }
    bsp_display_unlock();
}

void app_ui_set_link_state(bool wifi_connected, bool agent_linked)
{
    s_wifi_ok = wifi_connected;
    s_agent_ok = agent_linked;
    /* Read the SSID here, on the caller's task, so the Settings screen never
     * waits on the Wi-Fi RPC while it holds the display lock. */
    if (wifi_connected) {
        wifi_ap_record_t ap = { 0 };
        if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK && ap.ssid[0]) {
            strlcpy(s_wifi_ssid, (const char *)ap.ssid, sizeof(s_wifi_ssid));
        }
    } else {
        s_wifi_ssid[0] = '\0';
    }
    if (!s_ready) {
        return;
    }
    if (!ui_lock("link_state")) {
        return;
    }
    refresh_link_icons();
    if (s_screen == SCREEN_SETTINGS) {
        settings_refresh();
    } else if (s_screen == SCREEN_STREAM) {
        stream_refresh();
    }
    bsp_display_unlock();
}

void app_ui_on_recordings_changed(void)
{
    if (!s_ready) {
        return;
    }
    if (!ui_lock("recordings_changed")) {
        return;
    }
    if (s_screen == SCREEN_RECORDINGS) {
        recs_reload();
    }
    bsp_display_unlock();
}

void app_ui_on_cloud_event(const cloud_status_t *st, bool done, esp_err_t err)
{
    if (!s_ready) {
        return;
    }
    if (!ui_lock("cloud_event")) {
        return;
    }
    char text[40];
    if (!done) {
        unsigned pct = st->total_bytes ? (unsigned)((uint64_t)st->done_bytes * 100 / st->total_bytes) : 0;
        snprintf(text, sizeof(text), "Uploading %u%%", pct);
    } else {
        snprintf(text, sizeof(text), err == ESP_OK ? "Uploaded to cloud" : "Upload failed");
    }
    if (s_screen == SCREEN_PHOTOS) {
        photos_toast(text);
    } else if (s_screen == SCREEN_RECORDINGS) {
        recs_toast(text);
    }
    bsp_display_unlock();
}

void app_ui_on_photos_changed(void)
{
    if (!s_ready) {
        return;
    }
    if (!ui_lock("photos_changed")) {
        return;
    }
    if (s_screen == SCREEN_PHOTOS) {
        photos_reload(false);
    }
    bsp_display_unlock();
}

void app_ui_set_streaming(bool active)
{
    s_streaming = active;
    if (!s_ready) {
        return;
    }
    if (!ui_lock("streaming")) {
        return;
    }
    refresh_link_icons();
    if (s_screen == SCREEN_STREAM) {
        stream_refresh();
    }
    bsp_display_unlock();
}

esp_err_t app_ui_screenshot_jpeg(uint8_t **jpeg, size_t *len)
{
    if (!s_ready || !jpeg || !len) {
        return ESP_ERR_INVALID_STATE;
    }
    size_t px = (size_t)SCREEN_W * SCREEN_H;
    uint16_t *buf = heap_caps_malloc(px * sizeof(uint16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf) {
        return ESP_ERR_NO_MEM;
    }
    if (!ui_lock("screenshot")) {
        free(buf);
        return ESP_ERR_TIMEOUT;
    }
    /* Fails when the buffer is smaller than the screen needs. The result is
     * native little-endian RGB565, which the JPEG encoder takes as is. */
    lv_draw_buf_t snap;
    lv_result_t r = lv_draw_buf_init(&snap, SCREEN_W, SCREEN_H, LV_COLOR_FORMAT_RGB565, 0, buf,
                                     px * sizeof(uint16_t));
    if (r == LV_RESULT_OK) {
        r = lv_snapshot_take_to_draw_buf(lv_screen_active(), LV_COLOR_FORMAT_RGB565, &snap);
    }
    bsp_display_unlock();
    if (r != LV_RESULT_OK) {
        ESP_LOGE(TAG, "snapshot failed (buffer %u bytes)", (unsigned)(px * sizeof(uint16_t)));
        free(buf);
        return ESP_FAIL;
    }
    esp_err_t ret = video_capture_jpeg_encode_rgb565((const uint8_t *)buf, SCREEN_W, SCREEN_H, 85, jpeg, len);
    free(buf);
    return ret;
}

void app_ui_show_provisioning(const char *qr_payload)
{
    if (!s_ready || !qr_payload) {
        return;
    }
    strlcpy(s_qr_payload, qr_payload, sizeof(s_qr_payload));
    char name[40];
    boot_name_from_payload(s_qr_payload, name, sizeof(name));
    if (!ui_lock("provisioning")) {
        return;
    }
    lv_label_set_text(boot_title, "Set up with the app");
    set_hidden(boot_spinner, true);
    esp_qrcode_config_t qcfg = ESP_QRCODE_CONFIG_DEFAULT();
    qcfg.display_func = boot_qr_render;
    qcfg.max_qrcode_version = 6;
    if (esp_qrcode_generate(&qcfg, s_qr_payload) != ESP_OK) {
        ESP_LOGE(TAG, "QR generation failed");
    }
    set_hidden(boot_qr, false);
    lv_label_set_text(boot_name, name);
    lv_label_set_text(boot_status, "Scan the QR code in ESP RainMaker");
    lv_obj_set_style_text_color(boot_status, C_TEXT, 0);
    if (s_screen != SCREEN_BOOT) {
        s_screen = SCREEN_BOOT;
        display_preview_set_visible(false);
        lv_scr_load(scr_boot);
    }
    bsp_display_unlock();
    ESP_LOGI(TAG, "Provisioning QR shown for %s", name);
}

void app_ui_set_boot_status(const char *text, bool is_error)
{
    if (!s_ready || !text) {
        return;
    }
    if (!ui_lock("boot_status")) {
        return;
    }
    lv_label_set_text(boot_status, text);
    lv_obj_set_style_text_color(boot_status, is_error ? C_ACCENT : C_TEXT, 0);
    bsp_display_unlock();
}

void app_ui_show_home(void)
{
    if (!s_ready) {
        return;
    }
    if (!ui_lock("show_home")) {
        return;
    }
    if (s_screen == SCREEN_BOOT) {
        show_screen(SCREEN_HOME);
    }
    bsp_display_unlock();
}
