/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* In a file of its own: esp_video's linux/ioctl.h and lwIP's sockets.h both define _IO(),
 * so this cannot share a translation unit with the network commands in rmaker_cli.c. */

#include "cam_sensor.h"

#include "sdkconfig.h"

#if CONFIG_IDF_TARGET_ESP32P4

#include <fcntl.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_console.h"
#include "esp_err.h"
#include "esp_log.h"
#include "linux/videodev2.h"
#include "esp_video_device.h"
#include "esp_video_ioctl.h"
#include "esp_cam_sensor_types.h"
#include "video_capture.h"

static const char *TAG = "cam_sensor";

/* Raw image sensor registers over the driver's own pass-through. A second open of the
 * capture device only takes a reference; the stream belongs to whoever started it. The
 * FIRST open would initialise the sensor, so nothing here opens the device before capture
 * is known to run (the guard) or before the user asks (the console). */
static esp_err_t cam_reg_xfer(int fd, bool write, uint32_t addr, uint32_t *value)
{
    esp_cam_sensor_reg_val_t reg = { .regaddr = addr, .value = write ? *value : 0 };
    struct v4l2_ext_control ctrl = {
        .id = write ? ESP_CAM_SENSOR_IOC_S_REG : ESP_CAM_SENSOR_IOC_G_REG,
        .size = sizeof(reg),
        .p_u8 = (uint8_t *)&reg,
    };
    struct v4l2_ext_controls ctrls = {
        .ctrl_class = V4L2_CTRL_CLASS_ESP_CAM_IOCTL,
        .count = 1,
        .controls = &ctrl,
    };
    if (ioctl(fd, write ? VIDIOC_S_EXT_CTRLS : VIDIOC_G_EXT_CTRLS, &ctrls) != 0) {
        return ESP_FAIL;
    }
    if (!write) {
        *value = reg.value;
    }
    return ESP_OK;
}

static esp_err_t cam_reg_read(int fd, uint32_t addr, uint8_t *buf, int count)
{
    for (int i = 0; i < count; i++) {
        uint32_t value = 0;
        if (cam_reg_xfer(fd, false, addr + i, &value) != ESP_OK) {
            return ESP_FAIL;
        }
        buf[i] = (uint8_t)value;
    }
    return ESP_OK;
}

static esp_err_t cam_reg_write(int fd, uint32_t addr, uint8_t value)
{
    uint32_t v = value;
    return cam_reg_xfer(fd, true, addr, &v);
}

/* ---- OV2710 white balance ------------------------------------------------------------ */

#define OV2710_PID              0x2710
#define OV2710_REG_PID          0x300a  /* two bytes */
#define OV2710_REG_SYS_CTRL     0x3008  /* bit 6: sleep (not streaming) */
#define OV2710_REG_WB_GAIN      0x3400  /* R, G, B gain, two bytes each, 0x400 = 1.0 */
#define OV2710_REG_WB_MANUAL    0x3406  /* bit 0: the gains come from 0x3400.., not from AWB */
#define OV2710_REG_ISP_CTRL01   0x5001  /* bit 0: white balance block on */
#define OV2710_REG_AWB_CTRL00   0x5180  /* bit 5: freeze the gains, bit 4: freeze the sums */
#define OV2710_REG_AVG_BEFORE   0x5196  /* R, G, B average before the gains, 8 bits each */
#define OV2710_REG_AVG_AFTER    0x519a  /* R, G, B average after the gains, 10 bits each. One
                                         * byte later than the datasheet's table: read back
                                         * from the sensor, the table's 0x5199 is always 0 */
#define OV2710_GAIN_UNITY       0x400
#define OV2710_GAIN_MAX         0xfff

#define WB_POLL_MS              2000
#define WB_OFF_PCT              130     /* largest/smallest after-gain average. A balanced
                                         * picture reads 100-105 here; the stuck one 170 */
#define WB_BALANCED_PCT         104     /* firmware balance leaves the gains alone below this */
#define WB_DARK_LEVEL           64      /* of 1023: below it the averages are mostly noise */
#define WB_STUCK_POLLS          3       /* unbalanced and unmoving for this long = stuck */

typedef struct {
    uint16_t gain[3];       /* R, G, B */
    uint16_t after[3];
    uint8_t before[3];
    uint8_t manual;
    uint8_t isp_ctrl;
    uint8_t awb_ctrl;
    uint8_t sys_ctrl;
} ov2710_wb_t;

typedef enum {
    WB_GUARD_OFF,           /* not started, or waiting for capture */
    WB_GUARD_NOT_NEEDED,    /* the sensor leaves white balance to the ISP */
    WB_GUARD_WATCHING,
    WB_GUARD_FIRMWARE,      /* the guard sets the gains */
} wb_guard_state_t;

typedef enum {
    WB_REQUEST_NONE,
    WB_REQUEST_FIRMWARE,
    WB_REQUEST_SENSOR,
} wb_request_t;

static volatile wb_guard_state_t s_wb_state = WB_GUARD_OFF;
static volatile wb_request_t s_wb_request = WB_REQUEST_NONE;

static bool ov2710_present(int fd)
{
    uint8_t pid[2];
    return cam_reg_read(fd, OV2710_REG_PID, pid, 2) == ESP_OK && ((pid[0] << 8) | pid[1]) == OV2710_PID;
}

static esp_err_t ov2710_wb_read(int fd, ov2710_wb_t *wb)
{
    uint8_t gain[6], after[6];
    if (cam_reg_read(fd, OV2710_REG_WB_GAIN, gain, 6) != ESP_OK ||
            cam_reg_read(fd, OV2710_REG_AVG_AFTER, after, 6) != ESP_OK ||
            cam_reg_read(fd, OV2710_REG_AVG_BEFORE, wb->before, 3) != ESP_OK ||
            cam_reg_read(fd, OV2710_REG_WB_MANUAL, &wb->manual, 1) != ESP_OK ||
            cam_reg_read(fd, OV2710_REG_ISP_CTRL01, &wb->isp_ctrl, 1) != ESP_OK ||
            cam_reg_read(fd, OV2710_REG_AWB_CTRL00, &wb->awb_ctrl, 1) != ESP_OK ||
            cam_reg_read(fd, OV2710_REG_SYS_CTRL, &wb->sys_ctrl, 1) != ESP_OK) {
        return ESP_FAIL;
    }
    for (int c = 0; c < 3; c++) {
        wb->gain[c] = ((gain[2 * c] & 0x0f) << 8) | gain[2 * c + 1];
        wb->after[c] = ((after[2 * c] & 0x03) << 8) | after[2 * c + 1];
    }
    return ESP_OK;
}

/* Largest over smallest after-gain average, in percent; 0 when the picture is too dark to judge. */
static uint32_t ov2710_wb_spread_pct(const ov2710_wb_t *wb)
{
    uint32_t hi = wb->after[0], lo = wb->after[0];
    for (int c = 1; c < 3; c++) {
        hi = wb->after[c] > hi ? wb->after[c] : hi;
        lo = wb->after[c] < lo ? wb->after[c] : lo;
    }
    if (hi < WB_DARK_LEVEL || lo == 0) {
        return 0;
    }
    return hi * 100 / lo;
}

static void ov2710_wb_format(const ov2710_wb_t *wb, char *buf, size_t len)
{
    snprintf(buf, len, "gains R/G/B %03x/%03x/%03x %s, averages before %u/%u/%u after %u/%u/%u, "
             "regs 3406=%02x 5001=%02x 5180=%02x 3008=%02x",
             wb->gain[0], wb->gain[1], wb->gain[2], (wb->manual & 1) ? "manual" : "auto",
             wb->before[0], wb->before[1], wb->before[2], wb->after[0], wb->after[1], wb->after[2],
             wb->manual, wb->isp_ctrl, wb->awb_ctrl, wb->sys_ctrl);
}

/* Put the sensor's own white balance back to how the driver leaves it. When every register
 * already reads right, a round trip through manual mode makes the sensor converge afresh. */
static void ov2710_wb_restore_auto(int fd, const ov2710_wb_t *wb)
{
    if (!(wb->isp_ctrl & 0x01)) {
        cam_reg_write(fd, OV2710_REG_ISP_CTRL01, wb->isp_ctrl | 0x01);
    }
    if (wb->awb_ctrl & 0x30) {
        cam_reg_write(fd, OV2710_REG_AWB_CTRL00, wb->awb_ctrl & ~0x30);
    }
    if (!(wb->manual & 0x01)) {
        cam_reg_write(fd, OV2710_REG_WB_MANUAL, wb->manual | 0x01);
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    cam_reg_write(fd, OV2710_REG_WB_MANUAL, wb->manual & ~0x01);
}

/* One step of the firmware balance: the after-gain average of a channel is its gain times
 * what the sensor saw, so scaling red and blue by green/average equalises them in one go. */
static void ov2710_wb_firmware_step(int fd, const ov2710_wb_t *wb)
{
    uint32_t spread = ov2710_wb_spread_pct(wb);
    if (spread == 0 || spread <= WB_BALANCED_PCT) {
        return;
    }
    uint32_t want[3], lowest = UINT32_MAX;
    for (int c = 0; c < 3; c++) {
        want[c] = (uint32_t)wb->gain[c] * wb->after[1] / wb->after[c];
        lowest = want[c] < lowest ? want[c] : lowest;
    }
    if (lowest == 0) {
        return;
    }
    for (int c = 0; c < 3; c++) {
        want[c] = want[c] * OV2710_GAIN_UNITY / lowest;
        want[c] = want[c] > OV2710_GAIN_MAX ? OV2710_GAIN_MAX : want[c];
        if (want[c] != wb->gain[c]) {
            cam_reg_write(fd, OV2710_REG_WB_GAIN + 2 * c, want[c] >> 8);
            cam_reg_write(fd, OV2710_REG_WB_GAIN + 2 * c + 1, want[c] & 0xff);
        }
    }
}

static void wb_guard_task(void *arg)
{
    uint16_t last_gain[3] = { 0 };
    int stuck = 0;
    bool restored = false;
    char line[200];

    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(WB_POLL_MS));

        /* Frames arriving means the capture pump holds the device open, so the open below
         * cannot be the one that initialises the sensor. */
        video_capture_live_stats_t live;
        if (video_capture_get_live_stats(&live) != ESP_OK || live.cap_fps == 0) {
            continue;
        }
        int fd = open(ESP_VIDEO_MIPI_CSI_DEVICE_NAME, O_RDONLY);
        if (fd < 0) {
            continue;
        }
        if (s_wb_state == WB_GUARD_OFF) {
            if (!ov2710_present(fd)) {
                close(fd);
                s_wb_state = WB_GUARD_NOT_NEEDED;
                vTaskDelete(NULL);
            }
            s_wb_state = WB_GUARD_WATCHING;
        }

        ov2710_wb_t wb;
        if (ov2710_wb_read(fd, &wb) != ESP_OK || (wb.sys_ctrl & 0x40)) {
            close(fd);
            stuck = 0;
            continue;
        }

        wb_request_t request = s_wb_request;
        s_wb_request = WB_REQUEST_NONE;
        if (request == WB_REQUEST_SENSOR || (s_wb_state == WB_GUARD_FIRMWARE && !(wb.manual & 0x01))) {
            /* Asked for, or the sensor was re-initialised under us and is automatic again. */
            if (s_wb_state == WB_GUARD_FIRMWARE) {
                ESP_LOGI(TAG, "White balance is back with the sensor");
            }
            cam_reg_write(fd, OV2710_REG_WB_MANUAL, wb.manual & ~0x01);
            s_wb_state = WB_GUARD_WATCHING;
            stuck = 0;
            restored = false;
        } else if (request == WB_REQUEST_FIRMWARE && s_wb_state != WB_GUARD_FIRMWARE) {
            ESP_LOGI(TAG, "White balance set by the firmware on request");
            cam_reg_write(fd, OV2710_REG_WB_MANUAL, wb.manual | 0x01);
            s_wb_state = WB_GUARD_FIRMWARE;
        } else if (s_wb_state == WB_GUARD_FIRMWARE) {
            ov2710_wb_firmware_step(fd, &wb);
        } else {
            /* A gain at its ceiling means the sensor is doing what it can with a scene of
             * one colour; moving gains mean it is still converging. Neither is stuck. */
            bool moving = memcmp(last_gain, wb.gain, sizeof(last_gain)) != 0;
            bool at_limit = wb.gain[0] >= 0xf00 || wb.gain[1] >= 0xf00 || wb.gain[2] >= 0xf00;
            if (ov2710_wb_spread_pct(&wb) < WB_OFF_PCT) {
                stuck = 0;
                restored = false;
            } else if (moving || at_limit) {
                stuck = 0;
            } else if (++stuck >= WB_STUCK_POLLS) {
                ov2710_wb_format(&wb, line, sizeof(line));
                stuck = 0;
                if (!restored) {
                    ESP_LOGW(TAG, "Sensor white balance is not correcting the picture (%s); restoring its automatic mode", line);
                    ov2710_wb_restore_auto(fd, &wb);
                    restored = true;
                } else {
                    ESP_LOGW(TAG, "Sensor white balance still not correcting (%s); the firmware sets the gains until the next boot", line);
                    cam_reg_write(fd, OV2710_REG_WB_MANUAL, wb.manual | 0x01);
                    s_wb_state = WB_GUARD_FIRMWARE;
                }
            }
            memcpy(last_gain, wb.gain, sizeof(last_gain));
        }
        close(fd);
    }
}

void cam_sensor_wb_guard_start(void)
{
    static bool started;
    if (started) {
        return;
    }
    started = true;
    if (xTaskCreate(wb_guard_task, "wb_guard", 4096, NULL, 2, NULL) != pdPASS) {
        ESP_LOGW(TAG, "White balance guard not started (no memory)");
    }
}

/* ---- Console --------------------------------------------------------------------------- */

static int cam_wb_handler(int argc, char *argv[])
{
    if (argc == 2 && (strcmp(argv[1], "firmware") == 0 || strcmp(argv[1], "sensor") == 0)) {
        if (s_wb_state != WB_GUARD_WATCHING && s_wb_state != WB_GUARD_FIRMWARE) {
            printf("cam-wb: the white balance guard is not running\n");
            return 1;
        }
        s_wb_request = argv[1][0] == 'f' ? WB_REQUEST_FIRMWARE : WB_REQUEST_SENSOR;
        printf("cam-wb: %s white balance within %d s\n", argv[1], WB_POLL_MS / 1000);
        return 0;
    }
    if (argc != 1) {
        printf("usage: cam-wb [firmware|sensor]\n");
        return 1;
    }
    static const char *const state[] = { "not running", "not needed for this sensor", "watching", "firmware sets the gains" };
    int fd = open(ESP_VIDEO_MIPI_CSI_DEVICE_NAME, O_RDONLY);
    if (fd < 0) {
        printf("cam-wb: cannot open the camera device\n");
        return 1;
    }
    ov2710_wb_t wb;
    char line[200];
    if (!ov2710_present(fd)) {
        printf("cam-wb: this sensor leaves white balance to the ISP\n");
    } else if (ov2710_wb_read(fd, &wb) != ESP_OK) {
        printf("cam-wb: sensor read failed\n");
    } else {
        ov2710_wb_format(&wb, line, sizeof(line));
        printf("cam-wb: %s; guard: %s\n", line, state[s_wb_state]);
    }
    close(fd);
    return 0;
}

static int cam_reg_handler(int argc, char *argv[])
{
    bool write = argc == 4 && strcmp(argv[1], "w") == 0;
    bool read = (argc == 3 || argc == 4) && strcmp(argv[1], "r") == 0;
    if (!write && !read) {
        printf("usage: cam-reg r <hex addr> [count] | w <hex addr> <hex value>\n");
        return 1;
    }
    uint32_t addr = strtoul(argv[2], NULL, 16);
    int fd = open(ESP_VIDEO_MIPI_CSI_DEVICE_NAME, O_RDONLY);
    if (fd < 0) {
        printf("cam-reg: cannot open the camera device\n");
        return 1;
    }
    int rc = 0;
    if (write) {
        uint32_t value = strtoul(argv[3], NULL, 16);
        if (cam_reg_xfer(fd, true, addr, &value) != ESP_OK) {
            rc = 1;
        }
        printf("cam-reg w %04" PRIx32 " = %02" PRIx32 "%s\n", addr, value, rc ? " FAILED" : "");
    } else {
        int count = argc == 4 ? atoi(argv[3]) : 1;
        if (count < 1) {
            count = 1;
        } else if (count > 64) {
            count = 64;
        }
        printf("cam-reg r %04" PRIx32 ":", addr);
        for (int i = 0; i < count; i++) {
            uint32_t value = 0;
            if (cam_reg_xfer(fd, false, addr + i, &value) != ESP_OK) {
                printf(" ??");
                rc = 1;
            } else {
                printf(" %02" PRIx32, value & 0xff);
            }
        }
        printf("\n");
    }
    close(fd);
    return rc;
}

void cam_sensor_cli_register(void)
{
    const esp_console_cmd_t reg_cmd = {
        .command = "cam-reg",
        .help = "Image sensor registers: cam-reg r <hex addr> [count] | w <hex addr> <hex value>",
        .func = cam_reg_handler,
    };
    esp_console_cmd_register(&reg_cmd);
    const esp_console_cmd_t wb_cmd = {
        .command = "cam-wb",
        .help = "Sensor white balance state; cam-wb firmware|sensor chooses who sets the gains",
        .func = cam_wb_handler,
    };
    esp_console_cmd_register(&wb_cmd);
}

#else /* !CONFIG_IDF_TARGET_ESP32P4 */

void cam_sensor_cli_register(void)
{
}

void cam_sensor_wb_guard_start(void)
{
}

#endif
