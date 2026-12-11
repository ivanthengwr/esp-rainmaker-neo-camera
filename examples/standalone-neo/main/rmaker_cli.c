/*
 * SPDX-FileCopyrightText: 2025-2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "esp_console.h"
#include "esp_err.h"
#include "esp_heap_caps.h"
#if CONFIG_HEAP_TASK_TRACKING
#include "esp_heap_task_info.h"
#endif
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "driver/gptimer.h"
#include "json_parser.h"
#include "main.h"
#include "camera_stream.h"
#include "cam_sensor.h"
#include "video_capture.h"
#include "agent_client.h"
#include "agent_cloud.h"
#include "agent_token.h"
#include "analyzer_flow.h"
#include "app_input.h"
#include "app_ui.h"
#include "audio_out.h"
#include "media_stream.h"
#include "rec_recorder.h"
#include "rec_storage.h"
#include "rec_format.h"
#include "rec_commands.h"
#include "photo_store.h"
#include "cloud_upload.h"
#include "gesture_detect.h"
#include "gesture_flow.h"
#include "mbedtls/base64.h"
#include <dirent.h>
#include <inttypes.h>
#include <sys/stat.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "errno.h"
#include "lwip/sockets.h"
#include "lwip/inet.h"
#include "lwip/inet_chksum.h"
#include "lwip/icmp.h"
#include "lwip/ip.h"

#define TAG "CLI"

/* Shared between the console CLI and the JSON dispatcher; safe in practice
 * because simultaneous access from both paths is unlikely. */
static char resp_data[512];
#define JSON_STATUS          "status"
#define JSON_STATUS_SUCCESS  "success"
#define JSON_STATUS_FAIL     "failure"

#define JSON_SUCCESS(desc)   "{\"status\":\"" JSON_STATUS_SUCCESS "\",\"description\":\"" desc "\"}"
#define JSON_FAIL(desc)      "{\"status\":\"" JSON_STATUS_FAIL    "\",\"description\":\"" desc "\"}"
#define JSON_SUCCESS_NO_DESC JSON_SUCCESS("")
#define JSON_FAIL_NO_DESC    JSON_FAIL("")

static int jpeg_capture_handler(int argc, char *argv[])
{
    uint8_t *jpeg_buf = NULL;
    size_t jpeg_len = 0;
    uint8_t quality = 80;

    if (argc > 1) {
        quality = atoi(argv[1]);
    }

    ESP_LOGI(TAG, "JPEG capture requested (quality=%d)", quality);

    esp_err_t ret = video_capture_get_snapshot(&jpeg_buf, &jpeg_len, quality, 5000);
    if (ret != ESP_OK || !jpeg_buf) {
        snprintf(resp_data, sizeof(resp_data), JSON_FAIL("JPEG capture failed: %s"), esp_err_to_name(ret));
        return 1;
    }

    ESP_LOGI(TAG, "JPEG captured: %d bytes", (int)jpeg_len);

    snprintf(resp_data, sizeof(resp_data),
             "{\"status\":\"success\",\"size\":%d}", (int)jpeg_len);

    /* TODO: Upload to S3 via RainMaker file storage API */

    video_capture_snapshot_free(jpeg_buf);
    return 0;
}

/* Same path as the physical shutter, for bench testing without the button. */
static int analyze_handler(int argc, char *argv[])
{
    esp_err_t ret = analyzer_flow_trigger(0);
    if (ret != ESP_OK) {
        snprintf(resp_data, sizeof(resp_data), JSON_FAIL("analyze: %s"), esp_err_to_name(ret));
        return 1;
    }
    snprintf(resp_data, sizeof(resp_data), JSON_SUCCESS("shot started"));
    return 0;
}

static void print_base64_block(const char *tag, const uint8_t *data, size_t len);

/* jpeg-dump: print the last analyzer snapshot as base64 between markers so a
 * host script can pull it off the console for inspection. */
static int jpeg_dump_handler(int argc, char *argv[])
{
    size_t len = 0;
    const uint8_t *jpeg = analyzer_flow_last_jpeg(&len);
    if (!jpeg || len == 0) {
        snprintf(resp_data, sizeof(resp_data), JSON_FAIL("no snapshot yet"));
        return 1;
    }
    print_base64_block("JPEG", jpeg, len);
    snprintf(resp_data, sizeof(resp_data), "{\"status\":\"success\",\"size\":%u}", (unsigned)len);
    return 0;
}

static void print_base64_block(const char *tag, const uint8_t *data, size_t len)
{
    printf("\n-----BEGIN %s %u-----\n", tag, (unsigned)len);
    unsigned char line[77];
    for (size_t off = 0; off < len; off += 57) {
        size_t chunk = len - off < 57 ? len - off : 57;
        size_t olen = 0;
        if (mbedtls_base64_encode(line, sizeof(line), &olen, data + off, chunk) != 0) {
            break;
        }
        line[olen] = '\0';
        printf("%s\n", line);
    }
    printf("-----END %s-----\n", tag);
}

/* ui-prov [payload]: preview the provisioning QR screen (no network change).
 * ui-prov home returns to the Home screen. */
static int ui_prov_handler(int argc, char *argv[])
{
    if (argc > 1 && strcmp(argv[1], "home") == 0) {
        app_ui_show_home();
    } else {
        app_ui_show_provisioning(argc > 1 ? argv[1] : "NP:PROV_ab12cd|f3a9c1d2|B");
    }
    snprintf(resp_data, sizeof(resp_data), JSON_SUCCESS_NO_DESC);
    return 0;
}

/* The console line editor takes 256 characters and a refresh token is over
 * 1 kB, so a one-line "agent-token set" can only ever succeed with the token
 * built into the image. "begin" / "add <chunk>" / "end" assemble it from
 * pieces that fit a line; the USB-serial receive buffer is also 256 bytes, so
 * chunks of about 200 characters survive a paste. */
#define AGENT_TOKEN_ASSEMBLY_MAX 4096
static char *s_token_assembly = NULL;
static size_t s_token_assembly_len = 0;

static void agent_token_assembly_reset(void)
{
    free(s_token_assembly);
    s_token_assembly = NULL;
    s_token_assembly_len = 0;
}

/* agent-token id <agent id>|id clear|host <host>|host clear|set <refresh>|begin|add <chunk>|end|clear|status|expire|corrupt */
static int agent_token_handler(int argc, char *argv[])
{
    if (argc >= 2 && strcmp(argv[1], "host") == 0) {
        if (argc < 3) {
            printf("agent host: %s\n", agent_token_host());
            snprintf(resp_data, sizeof(resp_data), JSON_SUCCESS_NO_DESC);
            return 0;
        }
        esp_err_t err = agent_token_set_host(strcmp(argv[2], "clear") == 0 ? NULL : argv[2]);
        if (err != ESP_OK) {
            printf("Agent host not stored: %s (a host name only, no https:// and no path)\n", esp_err_to_name(err));
            snprintf(resp_data, sizeof(resp_data), JSON_FAIL("agent host: %s"), esp_err_to_name(err));
            return 1;
        }
        printf("Agent host is now %s\n", agent_token_host());
        snprintf(resp_data, sizeof(resp_data), JSON_SUCCESS("agent host updated"));
        return 0;
    }
    if (argc >= 2 && strcmp(argv[1], "id") == 0) {
        if (argc < 3) {
            printf("agent id: %s\n", agent_token_agent_id()[0] ? agent_token_agent_id() : "(not set)");
            snprintf(resp_data, sizeof(resp_data), JSON_SUCCESS_NO_DESC);
            return 0;
        }
        esp_err_t err = agent_token_set_agent_id(strcmp(argv[2], "clear") == 0 ? NULL : argv[2]);
        if (err != ESP_OK) {
            printf("Agent id not stored: %s (letters, digits, '-' and '_', 8 to 63 characters)\n", esp_err_to_name(err));
            snprintf(resp_data, sizeof(resp_data), JSON_FAIL("agent id: %s"), esp_err_to_name(err));
            return 1;
        }
        printf("Agent id %s\n", agent_token_agent_id()[0] ? "stored" : "cleared");
        agent_cloud_report_agent_id();   /* the app's camera settings show it */
        snprintf(resp_data, sizeof(resp_data), JSON_SUCCESS("agent id updated"));
        return 0;
    }
    if (argc >= 2 && strcmp(argv[1], "begin") == 0) {
        agent_token_assembly_reset();
        s_token_assembly = heap_caps_calloc(1, AGENT_TOKEN_ASSEMBLY_MAX, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_token_assembly) {
            snprintf(resp_data, sizeof(resp_data), JSON_FAIL("no memory"));
            return 1;
        }
        printf("Token assembly started. Send 'agent-token add <chunk>' (under 200 chars each), then 'agent-token end'.\n");
        snprintf(resp_data, sizeof(resp_data), JSON_SUCCESS("begun"));
        return 0;
    }
    if (argc >= 3 && strcmp(argv[1], "add") == 0) {
        if (!s_token_assembly) {
            printf("No assembly in progress: send 'agent-token begin' first.\n");
            snprintf(resp_data, sizeof(resp_data), JSON_FAIL("not begun"));
            return 1;
        }
        size_t add = strlen(argv[2]);
        if (s_token_assembly_len + add >= AGENT_TOKEN_ASSEMBLY_MAX) {
            agent_token_assembly_reset();
            printf("Token assembly overflow, discarded. Start again with 'agent-token begin'.\n");
            snprintf(resp_data, sizeof(resp_data), JSON_FAIL("overflow"));
            return 1;
        }
        memcpy(s_token_assembly + s_token_assembly_len, argv[2], add);
        s_token_assembly_len += add;
        s_token_assembly[s_token_assembly_len] = '\0';
        printf("Token assembly: %u chars so far.\n", (unsigned)s_token_assembly_len);
        snprintf(resp_data, sizeof(resp_data), JSON_SUCCESS("added"));
        return 0;
    }
    if (argc >= 2 && strcmp(argv[1], "end") == 0) {
        if (!s_token_assembly) {
            printf("No assembly in progress: send 'agent-token begin' first.\n");
            snprintf(resp_data, sizeof(resp_data), JSON_FAIL("not begun"));
            return 1;
        }
        esp_err_t err = agent_token_set_refresh(s_token_assembly);
        size_t len = s_token_assembly_len;
        agent_token_assembly_reset();
        snprintf(resp_data, sizeof(resp_data),
                 err == ESP_OK ? JSON_SUCCESS("stored") : JSON_FAIL("store failed"));
        if (err == ESP_OK) {
            printf("Refresh token stored (%u chars). Open Image Analyzer to connect.\n", (unsigned)len);
        }
        return err == ESP_OK ? 0 : 1;
    }
    if (argc >= 2 && strcmp(argv[1], "expire") == 0) {
        agent_token_invalidate();
        printf("cached access token dropped; next shot renews it\n");
        snprintf(resp_data, sizeof(resp_data), JSON_SUCCESS("expired"));
        return 0;
    }
    if (argc >= 2 && strcmp(argv[1], "corrupt") == 0) {
        agent_token_corrupt();
        printf("cached access token corrupted; next shot should get 401 and refresh\n");
        snprintf(resp_data, sizeof(resp_data), JSON_SUCCESS("corrupted"));
        return 0;
    }
    if (argc >= 3 && strcmp(argv[1], "set") == 0) {
        esp_err_t err = agent_token_set_refresh(argv[2]);
        snprintf(resp_data, sizeof(resp_data),
                 err == ESP_OK ? JSON_SUCCESS("stored") : JSON_FAIL("store failed"));
        if (err == ESP_OK) {
            printf("Refresh token stored (%d chars). Open Image Analyzer to connect.\n",
                   (int)strlen(argv[2]));
        }
        return err == ESP_OK ? 0 : 1;
    }
    if (argc >= 2 && strcmp(argv[1], "clear") == 0) {
        agent_token_clear();
        snprintf(resp_data, sizeof(resp_data), JSON_SUCCESS("cleared"));
        return 0;
    }
    agent_token_print_status();
    printf("  session       : %s\n", agent_client_state_name());
    snprintf(resp_data, sizeof(resp_data), JSON_SUCCESS_NO_DESC);
    return 0;
}

static void cli_agent_delta(const char *text, void *ctx)
{
    (void)ctx;
    (void)text;
}

static void cli_agent_final(const char *text, void *ctx)
{
    (void)ctx;
    printf("\nagent: %s\n", text ? text : "");
}

/* agent-ask <question>: text-only turn, no camera. */
static int agent_ask_handler(int argc, char *argv[])
{
    if (argc < 2) {
        printf("usage: agent-ask <question>\n");
        return 1;
    }
    char q[256] = {0};
    for (int i = 1; i < argc; i++) {
        strlcat(q, argv[i], sizeof(q));
        if (i + 1 < argc) {
            strlcat(q, " ", sizeof(q));
        }
    }
    const agent_callbacks_t cb = { .on_delta = cli_agent_delta, .on_final = cli_agent_final };
    esp_err_t err = agent_client_ask(q, &cb);
    if (err != ESP_OK) {
        snprintf(resp_data, sizeof(resp_data), JSON_FAIL("agent-ask: %s"), esp_err_to_name(err));
        return 1;
    }
    snprintf(resp_data, sizeof(resp_data), JSON_SUCCESS_NO_DESC);
    return 0;
}

/* agent-connect [off]: open or drop the session without using the UI. */
static int agent_connect_handler(int argc, char *argv[])
{
    if (argc > 1 && strcmp(argv[1], "off") == 0) {
        agent_client_request_disconnect();
    } else {
        agent_client_request_connect();
    }
    printf("session: %s\n", agent_client_state_name());
    snprintf(resp_data, sizeof(resp_data), JSON_SUCCESS_NO_DESC);
    return 0;
}

static int ui_status_handler(int argc, char *argv[])
{
    app_ui_print_status();
    snprintf(resp_data, sizeof(resp_data), JSON_SUCCESS_NO_DESC);
    return 0;
}

/* heap: internal vs PSRAM headroom. Internal RAM is what task stacks for TLS
 * (KVS credentials, agent) and DMA buffers need; watch the largest block. */
static int heap_handler(int argc, char *argv[])
{
    printf("heap: internal free=%u largest=%u min=%u | psram free=%u largest=%u\n",
           (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
           (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
           (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
           (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
           (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM));
    /* Per-region view of internal RAM: which heap (default internal vs the DMA/internal
     * reserve pool) holds the free bytes, and how fragmented each is. */
    heap_caps_print_heap_info(MALLOC_CAP_INTERNAL);
#if CONFIG_HEAP_TASK_TRACKING
    /* Which tasks hold the internal RAM, per heap region (needs CONFIG_HEAP_TASK_TRACKING). */
    heap_caps_print_all_task_stat(stdout);
#endif
    snprintf(resp_data, sizeof(resp_data), JSON_SUCCESS_NO_DESC);
    return 0;
}

/* wifi-status: link quality of the station connection (RSSI, channel, PHY). */
/* link-test: measure the P4 <-> C6 <-> Wi-Fi path from the camera itself, with no viewer.
 *   link-test ping <ip> [count=20] [bytes=64] [gap_ms=100]   ICMP echo round trip
 *   link-test udp  <ip> [kbps=2000] [secs=5] [bytes=1200]    paced UDP towards <ip>:9
 * `udp` reports what a sender sees: achieved rate, how long sendto() blocked and how
 * often it failed (ENOMEM = the hosted TX queue was full). The router answers port 9
 * with ICMP unreachable at most; nothing has to listen. */
static int link_test_ping(const char *ip, int count, int bytes, int gap_ms)
{
    static uint8_t pkt[1500], rx[1600];
    if (bytes < 8) { bytes = 8; }
    if (bytes > 1400) { bytes = 1400; }
    int s = socket(AF_INET, SOCK_RAW, IP_PROTO_ICMP);
    if (s < 0) {
        printf("link-test: raw socket failed, errno %d\n", errno);
        return 1;
    }
    struct timeval tv = { .tv_sec = 1, .tv_usec = 0 };
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    struct sockaddr_in to = { .sin_family = AF_INET };
    to.sin_addr.s_addr = inet_addr(ip);
    int got = 0;
    int64_t sum = 0, mn = INT64_MAX, mx = 0;
    for (int i = 0; i < count; i++) {
        struct icmp_echo_hdr *h = (struct icmp_echo_hdr *)pkt;
        memset(pkt, 0xA5, sizeof(struct icmp_echo_hdr) + bytes);
        ICMPH_TYPE_SET(h, ICMP_ECHO);
        ICMPH_CODE_SET(h, 0);
        h->chksum = 0;
        h->id = htons(0x4c54);
        h->seqno = htons((uint16_t)i);
        h->chksum = inet_chksum(h, sizeof(struct icmp_echo_hdr) + bytes);
        int64_t t0 = esp_timer_get_time();
        if (sendto(s, pkt, sizeof(struct icmp_echo_hdr) + bytes, 0, (struct sockaddr *)&to, sizeof(to)) < 0) {
            printf("link-test: send failed, errno %d\n", errno);
        } else {
            for (;;) {
                int n = recv(s, rx, sizeof(rx), 0);
                if (n < 0) {
                    break;                          /* timeout */
                }
                struct ip_hdr *iph = (struct ip_hdr *)rx;
                struct icmp_echo_hdr *r = (struct icmp_echo_hdr *)(rx + IPH_HL(iph) * 4);
                if (ICMPH_TYPE(r) == ICMP_ER && r->id == htons(0x4c54) && r->seqno == htons((uint16_t)i)) {
                    int64_t dt = esp_timer_get_time() - t0;
                    got++;
                    sum += dt;
                    if (dt < mn) { mn = dt; }
                    if (dt > mx) { mx = dt; }
                    break;
                }
            }
        }
        vTaskDelay(pdMS_TO_TICKS(gap_ms));
    }
    close(s);
    printf("link-test ping %s: %d/%d replies, %d bytes, rtt min/avg/max = %.1f/%.1f/%.1f ms\n", ip, got, count, bytes,
           got ? mn / 1000.0 : 0.0, got ? sum / 1000.0 / got : 0.0, mx / 1000.0);
    return 0;
}

static int link_test_udp(const char *ip, int kbps, int secs, int bytes)
{
    static uint8_t pkt[1472];
    if (bytes < 64) { bytes = 64; }
    if (bytes > (int)sizeof(pkt)) { bytes = sizeof(pkt); }
    int s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s < 0) {
        printf("link-test: udp socket failed, errno %d\n", errno);
        return 1;
    }
    struct sockaddr_in to = { .sin_family = AF_INET, .sin_port = htons(9) };
    to.sin_addr.s_addr = inet_addr(ip);
    memset(pkt, 0x5A, bytes);
    const int64_t gap_us = (int64_t)bytes * 8 * 1000 / kbps;      /* per packet */
    int64_t start = esp_timer_get_time(), next = start, sec_end = start + 1000000;
    uint32_t ok = 0, fail = 0, nomem = 0;
    int64_t blk_sum = 0, blk_max = 0;
    for (int sec = 0; sec < secs; ) {
        int64_t now = esp_timer_get_time();
        if (now >= sec_end) {
            printf("link-test udp [%d s]: %u kbps sent, %u pkts, %u failed (%u ENOMEM), sendto avg %.2f ms max %.1f ms\n",
                   sec + 1, (unsigned)(ok * (uint32_t)bytes * 8 / 1000), (unsigned)ok, (unsigned)fail, (unsigned)nomem,
                   ok ? blk_sum / 1000.0 / ok : 0.0, blk_max / 1000.0);
            ok = fail = nomem = 0;
            blk_sum = blk_max = 0;
            sec_end += 1000000;
            sec++;
            continue;
        }
        if (now < next) {
            if (next - now > 2000) {
                vTaskDelay(1);
            }
            continue;
        }
        int64_t t0 = esp_timer_get_time();
        int n = sendto(s, pkt, bytes, 0, (struct sockaddr *)&to, sizeof(to));
        int64_t dt = esp_timer_get_time() - t0;
        if (n < 0) {
            fail++;
            if (errno == ENOMEM) {
                nomem++;
                vTaskDelay(1);
            }
        } else {
            ok++;
            blk_sum += dt;
            if (dt > blk_max) { blk_max = dt; }
        }
        next += gap_us;
        if (next < now - 100000) {
            next = now;                 /* fell behind: do not burst to catch up */
        }
    }
    close(s);
    return 0;
}

static int link_test_handler(int argc, char *argv[])
{
    resp_data[0] = '\0';
    if (argc >= 3 && strcmp(argv[1], "ping") == 0) {
        return link_test_ping(argv[2], argc > 3 ? atoi(argv[3]) : 20, argc > 4 ? atoi(argv[4]) : 64,
                              argc > 5 ? atoi(argv[5]) : 100);
    }
    if (argc >= 3 && strcmp(argv[1], "udp") == 0) {
        return link_test_udp(argv[2], argc > 3 ? atoi(argv[3]) : 2000, argc > 4 ? atoi(argv[4]) : 5,
                             argc > 5 ? atoi(argv[5]) : 1200);
    }
    printf("usage: link-test ping <ip> [count] [bytes] [gap_ms] | link-test udp <ip> [kbps] [secs] [bytes]\n");
    return 1;
}

static int wifi_status_handler(int argc, char *argv[])
{
    /* wifi-status proto bgn|ax: restrict (or restore) the station's PHY and reconnect.
     * For telling an 802.11ax-specific uplink problem from a channel problem. */
    if (argc >= 3 && strcmp(argv[1], "proto") == 0) {
        uint8_t proto = WIFI_PROTOCOL_11B | WIFI_PROTOCOL_11G | WIFI_PROTOCOL_11N;
        if (strcmp(argv[2], "ax") == 0) {
            proto |= WIFI_PROTOCOL_11AX;
        }
        esp_err_t e = esp_wifi_set_protocol(WIFI_IF_STA, proto);
        printf("wifi: set protocol 0x%02x: %s; reconnecting\n", proto, esp_err_to_name(e));
        esp_wifi_disconnect();
        vTaskDelay(pdMS_TO_TICKS(300));
        esp_wifi_connect();
        snprintf(resp_data, sizeof(resp_data), "{\"status\":\"%s\"}", e == ESP_OK ? "success" : "fail");
        return e == ESP_OK ? 0 : 1;
    }
    wifi_ap_record_t ap = { 0 };
    esp_err_t err = esp_wifi_sta_get_ap_info(&ap);
    if (err != ESP_OK) {
        snprintf(resp_data, sizeof(resp_data), JSON_FAIL("wifi-status: %s"), esp_err_to_name(err));
        return 1;
    }
    wifi_phy_mode_t mode = WIFI_PHY_MODE_LR;
    uint8_t proto = 0;
    esp_wifi_sta_get_negotiated_phymode(&mode);
    esp_wifi_get_protocol(WIFI_IF_STA, &proto);
    /* phy = what the AP offers; link = what this connection negotiated (wifi_phy_mode_t:
     * 1 11b, 2 11g, 4 HT20, 5 HT40, 6 HE20). */
    printf("wifi: ssid=%s rssi=%d dBm channel=%d phy=%s%s%s%s link=%d proto=0x%02x\n", (const char *)ap.ssid, ap.rssi,
           ap.primary, ap.phy_11b ? "b" : "", ap.phy_11g ? "g" : "", ap.phy_11n ? "n" : "",
           ap.phy_11ax ? "ax" : "", (int)mode, proto);
    snprintf(resp_data, sizeof(resp_data),
             "{\"status\":\"success\",\"rssi\":%d,\"channel\":%d}", ap.rssi, ap.primary);
    return 0;
}

/* ui-dump: JPEG screenshot of the LCD contents as base64. */
static int ui_dump_handler(int argc, char *argv[])
{
    uint8_t *jpeg = NULL;
    size_t len = 0;
    esp_err_t ret = app_ui_screenshot_jpeg(&jpeg, &len);
    if (ret != ESP_OK || !jpeg) {
        snprintf(resp_data, sizeof(resp_data), JSON_FAIL("ui-dump: %s"), esp_err_to_name(ret));
        return 1;
    }
    print_base64_block("UI", jpeg, len);
    video_capture_snapshot_free(jpeg);
    snprintf(resp_data, sizeof(resp_data), "{\"status\":\"success\",\"size\":%u}", (unsigned)len);
    return 0;
}

/* key <shutter|long|back|talk|talk_down|talk_up|aux|cw|ccw>: inject a control event.
 * "talk" is a tap (down + up at once): the camera mic switch. */
static int key_handler(int argc, char *argv[])
{
    if (argc < 2) {
        printf("usage: key <shutter|long|back|talk|talk_down|talk_up|aux|cw|ccw> [count]\n");
        return 1;
    }
    if (strcmp(argv[1], "talk") == 0) {
        int n = argc > 2 ? atoi(argv[2]) : 1;
        for (int i = 0; i < n; i++) {
            app_input_inject(APP_INPUT_TALK_DOWN);
            app_input_inject(APP_INPUT_TALK_UP);
        }
        snprintf(resp_data, sizeof(resp_data), JSON_SUCCESS("injected"));
        return 0;
    }
    app_input_event_t ev = app_input_event_from_name(argv[1]);
    if (ev == APP_INPUT_EVENT_MAX) {
        snprintf(resp_data, sizeof(resp_data), JSON_FAIL("unknown key"));
        return 1;
    }
    int count = argc > 2 ? atoi(argv[2]) : 1;
    for (int i = 0; i < count; i++) {
        app_input_inject(ev);
    }
    snprintf(resp_data, sizeof(resp_data), JSON_SUCCESS("injected"));
    return 0;
}

/* tone [freq_hz] [duration_ms]: speaker self-test. */
static int tone_handler(int argc, char *argv[])
{
    uint32_t freq = argc > 1 ? (uint32_t)atoi(argv[1]) : 880;
    uint32_t ms = argc > 2 ? (uint32_t)atoi(argv[2]) : 200;
    esp_err_t ret = audio_out_play_tone(freq, ms, 12000, true);
    if (ret != ESP_OK) {
        snprintf(resp_data, sizeof(resp_data), JSON_FAIL("tone: %s"), esp_err_to_name(ret));
        return 1;
    }
    snprintf(resp_data, sizeof(resp_data), JSON_SUCCESS("played"));
    return 0;
}

/* volume [0-100] */
static int volume_handler(int argc, char *argv[])
{
    if (argc > 1) {
        esp_err_t ret = audio_out_set_volume(atoi(argv[1]));
        if (ret != ESP_OK) {
            snprintf(resp_data, sizeof(resp_data), JSON_FAIL("volume: %s"), esp_err_to_name(ret));
            return 1;
        }
    }
    printf("volume: %d\n", audio_out_get_volume());
    snprintf(resp_data, sizeof(resp_data), "{\"status\":\"success\",\"volume\":%d}", audio_out_get_volume());
    return 0;
}

/* echo-gate [on|off]: the microphone's echo gate (turns the mic down while the viewer's
 * voice is on the speaker). Off is for A/B listening; the setting is not stored. */
static int echo_gate_handler(int argc, char *argv[])
{
    if (argc > 1) {
        opus_frame_grabber_set_echo_gate(strcmp(argv[1], "off") != 0);
    }
    bool on = opus_frame_grabber_get_echo_gate();
    printf("echo-gate: %s\n", on ? "on" : "off");
    snprintf(resp_data, sizeof(resp_data), "{\"status\":\"success\",\"echo_gate\":%s}", on ? "true" : "false");
    return 0;
}

/* mic-gain [dB]: digital gain on the microphone before the encoder (0..24, 3 dB steps).
 * For A/B listening; the setting is not stored. */
static int mic_gain_handler(int argc, char *argv[])
{
    if (argc > 1) {
        opus_frame_grabber_set_mic_gain_db(atoi(argv[1]));
    }
    int db = opus_frame_grabber_get_mic_gain_db();
    printf("mic-gain: %d dB\n", db);
    snprintf(resp_data, sizeof(resp_data), "{\"status\":\"success\",\"mic_gain_db\":%d}", db);
    return 0;
}

/* rec start|stop|status|ls: drive the SD recorder from the console so the
 * record path can be exercised without the phone app. */
static int rec_handler(int argc, char *argv[])
{
    const char *op = argc > 1 ? argv[1] : "status";
    esp_err_t ret = ESP_OK;
    if (strcmp(op, "start") == 0) {
        char id[40] = "";
        ret = rec_recorder_start(id, sizeof(id));
        printf("rec start: %s %s\n", esp_err_to_name(ret), id);
    } else if (strcmp(op, "stop") == 0) {
        uint32_t dur = 0;
        ret = rec_recorder_stop(&dur);
        printf("rec stop: %s %" PRIu32 " ms\n", esp_err_to_name(ret), dur);
    } else if (strcmp(op, "dctest") == 0) {
        uint32_t bytes = argc > 2 ? (uint32_t)atoi(argv[2]) : 4000;
        int count = argc > 3 ? atoi(argv[3]) : 1;
        ret = rec_commands_dc_test(bytes, count);
        printf("rec dctest %" PRIu32 " x%d: %s\n", bytes, count, esp_err_to_name(ret));
    } else if (strcmp(op, "ls") == 0) {
        DIR *d = opendir(REC_ROOT);
        if (!d) {
            printf("rec ls: cannot open %s\n", REC_ROOT);
            ret = ESP_FAIL;
        } else {
            struct dirent *e;
            while ((e = readdir(d)) != NULL) {
                char path[300];
                struct stat st;
                snprintf(path, sizeof(path), "%s/%s/manifest.json", REC_ROOT, e->d_name);
                bool has_manifest = stat(path, &st) == 0;
                snprintf(path, sizeof(path), "%s/%s/v_000.h264", REC_ROOT, e->d_name);
                long vbytes = stat(path, &st) == 0 ? (long)st.st_size : -1;
                snprintf(path, sizeof(path), "%s/%s/s_000.idx", REC_ROOT, e->d_name);
                long story = stat(path, &st) == 0 ? (long)(st.st_size / sizeof(rec_index_entry_t)) : 0;
                snprintf(path, sizeof(path), "%s/%s/poster.jpg", REC_ROOT, e->d_name);
                bool poster = stat(path, &st) == 0;
                printf("  %s  manifest=%s  v_000=%ld bytes  poster=%s  story=%ld\n", e->d_name,
                       has_manifest ? "yes" : "no", vbytes, poster ? "yes" : "no", story);
            }
            closedir(d);
        }
    } else {
        rec_recorder_state_t st;
        rec_storage_status_t sd;
        rec_recorder_get_state(&st);
        rec_storage_get_status(&sd);
        printf("rec: recording=%d id=%s elapsed=%" PRIu32 " ms written=%" PRIu32 " dropped=%" PRIu32
               " sd: present=%d mounted=%d free=%" PRIu32 "/%" PRIu32 " MB\n",
               st.recording, st.rec_id, st.elapsed_ms, st.frames_written, st.frames_dropped,
               sd.present, sd.mounted, sd.free_mb, sd.total_mb);
    }
    snprintf(resp_data, sizeof(resp_data),
             ret == ESP_OK ? JSON_SUCCESS("rec") : JSON_FAIL("rec"));
    return ret == ESP_OK ? 0 : 1;
}

/* photo take|ls|rm <id>: exercise the photo store without the phone app. */
static int photo_handler(int argc, char *argv[])
{
    const char *op = argc > 1 ? argv[1] : "ls";
    esp_err_t ret = ESP_OK;
    if (strcmp(op, "take") == 0) {
        photo_item_t it = {0};
        ret = photo_take(&it);
        printf("photo take: %s %s %ux%u %lu bytes\n", esp_err_to_name(ret), it.id, it.w, it.h,
               (unsigned long)it.bytes);
    } else if (strcmp(op, "rm") == 0 && argc > 2) {
        ret = photo_rm(argv[2]);
        printf("photo rm %s: %s\n", argv[2], esp_err_to_name(ret));
    } else if (strcmp(op, "ls") == 0) {
        /* Heap: the console task has a 4 KB stack. */
        photo_item_t *items = calloc(64, sizeof(photo_item_t));
        int n = items ? photo_list(items, 64) : 0;
        for (int i = 0; i < n; i++) {
            printf("  %s  %ux%u  %lu bytes  ts=%lld%s\n", items[i].id, items[i].w, items[i].h,
                   (unsigned long)items[i].bytes, (long long)items[i].ts_ms,
                   items[i].cloud ? "  [cloud]" : "");
        }
        free(items);
        printf("photo ls: %d photo(s)\n", n);
    } else {
        printf("usage: photo take|ls|rm <id>\n");
        ret = ESP_ERR_INVALID_ARG;
    }
    snprintf(resp_data, sizeof(resp_data),
             ret == ESP_OK ? JSON_SUCCESS("photo") : JSON_FAIL("photo"));
    return ret == ESP_OK ? 0 : 1;
}

/* cloud up photo|rec <id> | status: drive the S3 uploader from the console. */
static int cloud_handler(int argc, char *argv[])
{
    const char *op = argc > 1 ? argv[1] : "status";
    esp_err_t ret = ESP_OK;
    if (strcmp(op, "up") == 0 && argc > 3) {
        cloud_kind_t kind = strcmp(argv[2], "rec") == 0 ? CLOUD_KIND_REC : CLOUD_KIND_PHOTO;
        ret = cloud_upload_start(kind, argv[3]);
        printf("cloud up %s %s: %s\n", argv[2], argv[3], esp_err_to_name(ret));
    } else if (strcmp(op, "presign") == 0 && argc > 2) {
        char *url = NULL;
        char key[160];
        ret = cloud_upload_presign_put(argv[2], argc > 3 ? (uint32_t)atoi(argv[3]) : 0, &url, key, sizeof(key));
        if (ret == ESP_OK) {
            printf("cloud presign %s:\n%s\n", key, url);
            free(url);
        } else {
            printf("cloud presign %s: %s\n", argv[2], esp_err_to_name(ret));
        }
    } else if (strcmp(op, "prefix") == 0) {
        cloud_upload_set_prefix(argc > 2 ? argv[2] : "");
        printf("cloud prefix: '%s'\n", cloud_upload_get_prefix());
    } else if (strcmp(op, "status") == 0) {
        cloud_status_t st;
        cloud_upload_get_status(&st);
        printf("cloud: enabled=%d busy=%d kind=%s id=%s done=%" PRIu32 "/%" PRIu32 " creds=%d prefix='%s'\n",
               cloud_upload_enabled(), st.busy, st.kind == CLOUD_KIND_REC ? "rec" : "photo",
               st.id[0] ? st.id : "-", st.done_bytes, st.total_bytes, st.creds, cloud_upload_get_prefix());
    } else {
        printf("usage: cloud up photo|rec <id> | cloud status\n");
        ret = ESP_ERR_INVALID_ARG;
    }
    snprintf(resp_data, sizeof(resp_data),
             ret == ESP_OK ? JSON_SUCCESS("cloud") : JSON_FAIL("cloud"));
    return ret == ESP_OK ? 0 : 1;
}

/* gesture on|off|status|sim [class]|thr <hand%> <cls%>|cooldown <s>: drive
 * the gesture detector and the alert flow without a phone. `sim` runs the
 * whole alert flow on a fresh snapshot, no hand needed. */
static int gesture_handler(int argc, char *argv[])
{
    const char *op = argc > 1 ? argv[1] : "status";
    esp_err_t ret = ESP_OK;
    if (strcmp(op, "on") == 0 || strcmp(op, "off") == 0) {
        ret = gesture_flow_set_enabled(op[1] == 'n');
        printf("gesture %s: %s\n", op, esp_err_to_name(ret));
    } else if (strcmp(op, "sim") == 0) {
        ret = gesture_flow_simulate(argc > 2 ? argv[2] : NULL);
        printf("gesture sim: %s\n", esp_err_to_name(ret));
    } else if (strcmp(op, "thr") == 0 && argc > 3) {
        gesture_detect_set_thresholds((uint8_t)atoi(argv[2]), (uint8_t)atoi(argv[3]));
    } else if (strcmp(op, "cooldown") == 0 && argc > 2) {
        gesture_detect_set_cooldown((uint32_t)atoi(argv[2]) * 1000u);
    } else if (strcmp(op, "dump") == 0) {
        /* What the models see: the next detector frame as base64 JPEG. */
        uint8_t *jpeg = NULL;
        size_t len = 0;
        gesture_detect_request_dump();
        for (int i = 0; i < 30 && gesture_detect_take_dump(&jpeg, &len) != ESP_OK; i++) {
            vTaskDelay(pdMS_TO_TICKS(100));
        }
        if (!jpeg) {
            printf("gesture dump: no frame (detection not running?)\n");
            ret = ESP_ERR_NOT_FOUND;
        } else {
            print_base64_block("DET", jpeg, len);
            free(jpeg);
        }
    } else if (strcmp(op, "bench") == 0 && argc > 2) {
        /* Run the models on the preview frames with no viewer (Analyzer screen up). */
        gesture_detect_set_bench(strcmp(argv[2], "on") == 0);
    } else if (strcmp(op, "reload") == 0) {
        /* Diagnostic: drop and reload the models (not while a viewer streams). */
        ret = gesture_detect_reload_models();
        printf("gesture reload: %s\n", esp_err_to_name(ret));
    } else if (strcmp(op, "status") != 0) {
        printf("usage: gesture on|off|status|sim [class]|thr <hand%%> <cls%%>|cooldown <s>|bench on|off|dump|reload\n");
        ret = ESP_ERR_INVALID_ARG;
    }
    if (ret == ESP_OK) {
        gesture_detect_status_t st;
        gesture_detect_get_status(&st);
        printf("gesture: kind=%s available=%d enabled=%d streaming=%d loaded=%d%s running=%d paused=%d busy=%d armed=%d\n"
               "  targets='%s' hand>=%u%% cls>=%u%% cooldown=%" PRIu32 "s (left %" PRIu32 " ms)\n"
               "  frames=%" PRIu32 " hands_seen=%" PRIu32 " classified=%" PRIu32 " triggers=%" PRIu32
               " infer last=%" PRIu32 " avg=%" PRIu32 " ms load=%" PRIu32 " ms\n"
               "  last hand score=%.2f, last class=%s %.2f\n",
               st.face_mode ? "face" : "gesture", st.available, st.enabled, st.streaming, st.loaded,
               st.loading ? " (loading)" : "", st.running, st.paused, gesture_flow_is_busy(), st.armed, st.targets, st.hand_thr_pct, st.gesture_thr_pct,
               st.cooldown_ms / 1000, st.cooldown_left_ms, st.frames, st.hands_seen, st.hands, st.triggers,
               st.last_infer_ms, st.avg_infer_ms, st.load_ms, st.last_hand_score,
               st.last_gesture[0] ? st.last_gesture : "-", st.last_score);
        gesture_alert_t *alerts = calloc(GESTURE_ALERT_HISTORY, sizeof(gesture_alert_t));
        int n = alerts ? gesture_flow_alerts(alerts, GESTURE_ALERT_HISTORY) : 0;
        for (int i = 0; i < n; i++) {
            printf("  [%s] %s %u%% photo=%s %s%s: %.100s\n", alerts[i].id, alerts[i].gesture, alerts[i].score_pct,
                   alerts[i].photo_id[0] ? alerts[i].photo_id : "-", alerts[i].done ? "done" : "pending",
                   alerts[i].failed ? " FAILED" : "", alerts[i].text);
        }
        free(alerts);
    }
    snprintf(resp_data, sizeof(resp_data),
             ret == ESP_OK ? JSON_SUCCESS("gesture") : JSON_FAIL("gesture"));
    return ret == ESP_OK ? 0 : 1;
}

/* `tasks`: idle share of each core since the previous call, then every task with
 * its priority, core, state and stack high-water mark. Per-task run time is not
 * available here (FreeRTOS run-time stats drag esp_timer.h into every TU, which
 * collides with esp_schedule's static esp_timer_* helpers), so the cores are
 * timed from the idle hook instead: consecutive idle-hook calls closer than
 * TASKS_IDLE_GAP_US count as idle time, a longer gap means something else ran.
 * The hooks return false so the idle task never parks in WFI between calls
 * (that gap would look like work); nothing here needs the power saving. (The
 * black picture once blamed on this was a lens cap.) */
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_freertos_hooks.h"
#define TASKS_MAX         192             /* uxTaskGetSystemState returns 0 when this is short */

/* Per-core, per-task CPU share by sampling.
 *
 * A 1 kHz hardware timer interrupt records which task is current on each core. Over a
 * window that is an unbiased estimate of where each core's time went, idle included,
 * without FreeRTOS run-time stats (they pull esp_timer.h into every translation unit
 * and collide with esp_schedule's static esp_timer_* helpers).
 *
 * This replaces an idle-hook estimate that only credited idle gaps shorter than 200 us:
 * the hook lets an idle core wait for the next 1 ms tick, so a quiet core read as 100%
 * busy ("core0 94% / core1 100%" with no viewer and detection off). */
#define PROF_HZ    1000
#define PROF_SLOTS 128
typedef struct {
    TaskHandle_t h;
    uint32_t     n[2];
} prof_slot_t;
static prof_slot_t       s_prof[PROF_SLOTS];
static uint32_t          s_prof_total[2], s_prof_lost;
static int64_t           s_prof_since;
static portMUX_TYPE      s_prof_mux = portMUX_INITIALIZER_UNLOCKED;
static gptimer_handle_t  s_prof_timer;

static bool prof_on_alarm(gptimer_handle_t timer, const gptimer_alarm_event_data_t *edata, void *user)
{
    (void)timer; (void)edata; (void)user;
    portENTER_CRITICAL_ISR(&s_prof_mux);
    for (int core = 0; core < 2; core++) {
        TaskHandle_t h = xTaskGetCurrentTaskHandleForCore(core);
        uint32_t idx = (uint32_t)(((uintptr_t)h >> 3) % PROF_SLOTS);
        bool counted = false;
        for (int i = 0; i < PROF_SLOTS; i++) {
            prof_slot_t *sl = &s_prof[(idx + i) % PROF_SLOTS];
            if (sl->h == h || sl->h == NULL) {
                sl->h = h;
                sl->n[core]++;
                counted = true;
                break;
            }
        }
        if (!counted) {
            s_prof_lost++;
        }
        s_prof_total[core]++;
    }
    portEXIT_CRITICAL_ISR(&s_prof_mux);
    return false;
}

static void tasks_hooks_init(void)
{
    s_prof_since = esp_timer_get_time();
    gptimer_config_t cfg = {
        .clk_src       = GPTIMER_CLK_SRC_DEFAULT,
        .direction     = GPTIMER_COUNT_UP,
        .resolution_hz = 1000000,
    };
    if (gptimer_new_timer(&cfg, &s_prof_timer) != ESP_OK) {
        ESP_LOGW("tasks", "no free GPTimer, CPU profiler off");
        return;
    }
    gptimer_alarm_config_t alarm = {
        .alarm_count                = 1000000 / PROF_HZ,
        .reload_count               = 0,
        .flags.auto_reload_on_alarm = true,
    };
    gptimer_event_callbacks_t cbs = { .on_alarm = prof_on_alarm };
    if (gptimer_set_alarm_action(s_prof_timer, &alarm) != ESP_OK ||
        gptimer_register_event_callbacks(s_prof_timer, &cbs, NULL) != ESP_OK ||
        gptimer_enable(s_prof_timer) != ESP_OK || gptimer_start(s_prof_timer) != ESP_OK) {
        ESP_LOGW("tasks", "CPU profiler failed to start");
    }
}

typedef struct {
    const char *name;
    uint32_t    n;
} prof_row_t;

static int prof_row_cmp(const void *a, const void *b)
{
    uint32_t x = ((const prof_row_t *)a)->n, y = ((const prof_row_t *)b)->n;
    return (x < y) - (x > y);
}

/* tasks [list]: CPU share per core and task since the previous call (or boot), then
 * resets the window. `tasks list` also prints every task with prio/core/state/stack. */
static int tasks_handler(int argc, char **argv)
{
    bool list = (argc > 1 && strcmp(argv[1], "list") == 0);
    prof_slot_t *snap = heap_caps_malloc(sizeof(s_prof), MALLOC_CAP_SPIRAM);
    TaskStatus_t *st  = heap_caps_calloc(TASKS_MAX, sizeof(TaskStatus_t), MALLOC_CAP_SPIRAM);
    prof_row_t *rows  = heap_caps_calloc(PROF_SLOTS, sizeof(prof_row_t), MALLOC_CAP_SPIRAM);
    if (!snap || !st || !rows) {
        free(snap); free(st); free(rows);
        return 1;
    }
    uint32_t total[2], lost;
    int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&s_prof_mux);
    memcpy(snap, s_prof, sizeof(s_prof));
    memset(s_prof, 0, sizeof(s_prof));
    total[0] = s_prof_total[0]; total[1] = s_prof_total[1]; lost = s_prof_lost;
    s_prof_total[0] = s_prof_total[1] = s_prof_lost = 0;
    portEXIT_CRITICAL(&s_prof_mux);
    double window = (double)(now - s_prof_since) / 1e6;
    s_prof_since = now;

    UBaseType_t n = uxTaskGetSystemState(st, TASKS_MAX, NULL);
    for (int core = 0; core < 2; core++) {
        uint32_t idle = 0, nrows = 0;
        for (int i = 0; i < PROF_SLOTS; i++) {
            if (snap[i].h == NULL || snap[i].n[core] == 0) {
                continue;
            }
            const char *name = "<exited>";
            for (UBaseType_t k = 0; k < n; k++) {
                if (st[k].xHandle == snap[i].h) {
                    name = st[k].pcTaskName;
                    break;
                }
            }
            if (strncmp(name, "IDLE", 4) == 0) {
                idle += snap[i].n[core];
            }
            rows[nrows].name = name;
            rows[nrows].n    = snap[i].n[core];
            nrows++;
        }
        qsort(rows, nrows, sizeof(prof_row_t), prof_row_cmp);
        double tot = total[core] ? (double)total[core] : 1.0;
        printf("core%d over %.1f s: busy %.0f%% (idle %.0f%%), %" PRIu32 " samples%s\n", core, window,
               100.0 * (tot - idle) / tot, 100.0 * idle / tot, total[core], lost ? " (table full, some lost)" : "");
        for (uint32_t i = 0; i < nrows && i < 14; i++) {
            if (strncmp(rows[i].name, "IDLE", 4) == 0) {
                continue;
            }
            printf("  %-18s %5.1f%%\n", rows[i].name, 100.0 * rows[i].n / tot);
        }
    }

    if (list) {
        printf("%-18s prio core st   hwm\n", "task");
        for (UBaseType_t i = 0; i < n; i++) {
            BaseType_t core = xTaskGetCoreID(st[i].xHandle);
            char corec = (core == 0) ? '0' : (core == 1) ? '1' : '*';
            const char *state = st[i].eCurrentState == eRunning ? "R" : st[i].eCurrentState == eReady ? "r" :
                                st[i].eCurrentState == eBlocked ? "b" : st[i].eCurrentState == eSuspended ? "s" : "d";
            printf("%-18s %4u  %c   %s  %6u\n", st[i].pcTaskName, (unsigned)st[i].uxCurrentPriority,
                   corec, state, (unsigned)st[i].usStackHighWaterMark);
        }
    }
    printf("%u tasks\n", (unsigned)n);
    free(snap); free(st); free(rows);
    return 0;
}

static esp_console_cmd_t rmaker_cmds[] = {
    {
        .command = "gesture",
        .help = "Gesture alerts: gesture on|off|status|sim [class]|thr <hand%> <cls%>|cooldown <s>|bench on|off",
        .func = gesture_handler,
    },
    {
        .command = "rec",
        .help = "SD recorder: rec start|stop|status|ls|dctest <bytes> [count]",
        .func = rec_handler,
    },
    {
        .command = "photo",
        .help = "SD photos: photo take|ls|rm <id>",
        .func = photo_handler,
    },
    {
        .command = "cloud",
        .help = "S3 uploads: cloud up photo|rec <id> | presign <rel path> [s] | status | prefix [<p>]",
        .func = cloud_handler,
    },
    {
        .command = "jpeg-capture",
        .help = "Capture JPEG snapshot (optional: quality 1-100)",
        .func = jpeg_capture_handler,
    },
    {
        .command = "analyze",
        .help = "Trigger the shutter -> snapshot -> agent flow",
        .func = analyze_handler,
    },
    {
        .command = "jpeg-dump",
        .help = "Print the last analyzer snapshot as base64",
        .func = jpeg_dump_handler,
    },
    {
        .command = "agent-token",
        .help = "Agent: agent-token id <agent id>|id clear (which agent) | host <host>|host clear (which gateway) | begin|add <chunk>|end (store a refresh token in pieces) | set <refresh>|clear|status|expire|corrupt",
        .func = agent_token_handler,
    },
    {
        .command = "agent-connect",
        .help = "Open or drop the agent session: agent-connect [off]",
        .func = agent_connect_handler,
    },
    {
        .command = "agent-ask",
        .help = "Text-only agent turn: agent-ask <question>",
        .func = agent_ask_handler,
    },
    {
        .command = "ui-prov",
        .help = "Preview the provisioning QR screen: ui-prov [payload|home]",
        .func = ui_prov_handler,
    },
    {
        .command = "ui-status",
        .help = "Print UI state and LVGL lock availability",
        .func = ui_status_handler,
    },
    {
        .command = "heap",
        .help = "Print internal and PSRAM heap free/largest block",
        .func = heap_handler,
    },
    {
        .command = "tasks",
        .help = "tasks [list]: CPU share per core and task since the last call (1 kHz sampling); list adds every task",
        .func = tasks_handler,
    },
    {
        .command = "link-test",
        .help = "Measure the Wi-Fi link from the camera: ping <ip> [n] [bytes] [gap_ms] | udp <ip> [kbps] [secs] [bytes]",
        .func = link_test_handler,
    },
    {
        .command = "wifi-status",
        .help = "Print station link quality (RSSI, channel, PHY)",
        .func = wifi_status_handler,
    },
    {
        .command = "ui-dump",
        .help = "Print a JPEG screenshot of the LCD as base64",
        .func = ui_dump_handler,
    },
    {
        .command = "key",
        .help = "Inject a control event: key <shutter|back|cw|ccw|aux|long|talk_down|talk_up> [count]",
        .func = key_handler,
    },
    {
        .command = "tone",
        .help = "Speaker test: tone [freq_hz] [duration_ms]",
        .func = tone_handler,
    },
    {
        .command = "volume",
        .help = "Speaker volume: volume [0-100]",
        .func = volume_handler,
    },
    {
        .command = "echo-gate",
        .help = "Microphone echo gate (mic down while the viewer's voice plays): echo-gate [on|off]",
        .func = echo_gate_handler,
    },
    {
        .command = "mic-gain",
        .help = "Microphone gain before the encoder: mic-gain [0-24 dB]",
        .func = mic_gain_handler,
    },
};

/* JSON command dispatcher: {"cmd":"<console command>","args":["..."]} -> runs the
 * matching console handler and returns its JSON status. Classic RainMaker fed
 * this from the cloud cmd-resp channel; RainMaker Neo has no equivalent yet, so
 * it is kept transport-agnostic so another transport can call it. */
esp_err_t rmaker_cli_dispatch_json(const void *in_data, size_t in_len, void **out_data, size_t *out_len)
{
    ESP_LOGI(TAG, "Received JSON command: %.*s", (int)in_len, (const char *)in_data);
    jparse_ctx_t jctx;
    esp_console_cmd_func_t cmd_handler = NULL;
    resp_data[0] = '\0';

    int argc = 0;
    const int argv_str_size = 64;
    static char *argv[5] = { NULL };
    esp_err_t res = ESP_OK;

	int ret = json_parse_start(&jctx, in_data, in_len);
	if (ret != OS_SUCCESS) {
		printf("Parser failed\n");
        snprintf(resp_data, sizeof(resp_data), JSON_FAIL("Parser failed"));
        goto clean;
	}

    argv[0] = malloc(argv_str_size);
    if (json_obj_get_string(&jctx, "cmd", argv[0], argv_str_size) != OS_SUCCESS) {
        ESP_LOGE(TAG, "No cmd given");
        snprintf(resp_data, sizeof(resp_data), JSON_FAIL("No cmd given"));
        goto clean;
    }

    if (json_obj_get_array(&jctx, "args", &argc) == OS_SUCCESS) {
        if (argc >= sizeof(argv) / sizeof(argv[0])) {
            int max_args = (sizeof(argv) / sizeof(argv[0])) - 1;
            ESP_LOGE(TAG, "More than %d args not allowed.", max_args);
            snprintf(resp_data, sizeof(resp_data), JSON_FAIL("More than %d args not allowed."), max_args);
            goto clean;
        }

        for (int i = 0; i<argc; i++) {
            argv[i+1] = malloc(argv_str_size);
            if (json_arr_get_string(&jctx, i, argv[i+1], argv_str_size) != OS_SUCCESS) {
                ESP_LOGE(TAG, "Couldn't get %d arg from array", i);
                snprintf(resp_data, sizeof(resp_data), JSON_FAIL("Could not get arg from array"));
                goto clean;
            }
        }
    }

    for (int i = 0; i < sizeof(rmaker_cmds) / sizeof(rmaker_cmds[0]); i++) {
        if (strcmp(argv[0], rmaker_cmds[i].command) == 0) {
            cmd_handler = rmaker_cmds[i].func;
            break;
        }
    }

    if (cmd_handler == NULL) {
        ESP_LOGE(TAG, "Cmd %s is not defined.", argv[0]);
        snprintf(resp_data, sizeof(resp_data), JSON_FAIL("Cmd %s is not defined"), argv[0]);
        goto clean;
    }

    // first arg is cmd
    argc++;
    res = cmd_handler(argc, (char**) argv);

    if (strcmp(resp_data, "") == 0) {
        snprintf(resp_data, sizeof(resp_data), res == 0 ? JSON_SUCCESS_NO_DESC : JSON_FAIL("err: %d"), res);
    }

clean:
    *out_data = resp_data;
    *out_len = strlen(resp_data);

    ESP_LOGI(TAG, "Sending json %s", *out_data);

    for (int i = 0; i < sizeof(argv) / sizeof(argv[0]); i++) {
        if (argv[i] != NULL) free(argv[i]);
        argv[i] = NULL;
    }
    json_parse_end(&jctx);

    return ESP_OK;
}

/* Console wrapper: run the handler and echo the JSON status it left in
 * resp_data, so failures are visible on the REPL and not only to the JSON
 * dispatcher. */
static esp_console_cmd_func_t s_wrapped[sizeof(rmaker_cmds) / sizeof(rmaker_cmds[0])];

#define WRAP(idx) \
    static int wrapped_##idx(int argc, char **argv) \
    { \
        resp_data[0] = '\0'; \
        int r = s_wrapped[idx](argc, argv); \
        if (resp_data[0]) { \
            printf("%s\n", resp_data); \
        } \
        return r; \
    }
WRAP(0) WRAP(1) WRAP(2) WRAP(3) WRAP(4) WRAP(5) WRAP(6) WRAP(7) WRAP(8) WRAP(9) WRAP(10) WRAP(11) WRAP(12) WRAP(13) WRAP(14) WRAP(15)
WRAP(16) WRAP(17) WRAP(18) WRAP(19) WRAP(20) WRAP(21)
static esp_console_cmd_func_t s_wrappers[] = {
    wrapped_0, wrapped_1, wrapped_2, wrapped_3, wrapped_4, wrapped_5,
    wrapped_6, wrapped_7, wrapped_8, wrapped_9, wrapped_10, wrapped_11, wrapped_12, wrapped_13, wrapped_14, wrapped_15,
    wrapped_16, wrapped_17, wrapped_18, wrapped_19, wrapped_20, wrapped_21,
};

int rmaker_register_cli()
{
    tasks_hooks_init();
    int cmds_num = sizeof(rmaker_cmds) / sizeof(esp_console_cmd_t);
    int i;
    _Static_assert(sizeof(s_wrappers) / sizeof(s_wrappers[0]) >= sizeof(rmaker_cmds) / sizeof(rmaker_cmds[0]),
                   "add WRAP() entries for new console commands");
    for (i = 0; i < cmds_num; i++) {
        ESP_LOGI(TAG, "Registering command: %s", rmaker_cmds[i].command);
        s_wrapped[i] = rmaker_cmds[i].func;
        esp_console_cmd_t reg = rmaker_cmds[i];
        reg.func = s_wrappers[i];
        esp_console_cmd_register(&reg);
    }
    cam_sensor_cli_register();

    return 0;
}
