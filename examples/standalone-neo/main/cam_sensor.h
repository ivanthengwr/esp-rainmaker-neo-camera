/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Add the `cam-reg` (raw image sensor registers) and `cam-wb` (white balance state)
 *        console commands.
 *
 * Does nothing on targets without the MIPI-CSI capture device.
 */
void cam_sensor_cli_register(void);

/**
 * @brief Start the white balance guard.
 *
 * The OV2710 balances colour inside the sensor, where nothing else can see it. The guard
 * reads the sensor's own colour averages every two seconds; when they stay unbalanced with
 * the gains not moving (the picture has a strong yellow cast in that state) it logs the
 * sensor's white balance registers, puts the automatic mode back, and if that does not
 * help sets the gains itself from the same averages until the next boot.
 *
 * Safe to call before the camera is up: it waits for capture to run. Exits by itself on a
 * sensor that leaves white balance to the ISP. Does nothing on targets without the
 * MIPI-CSI capture device.
 */
void cam_sensor_wb_guard_start(void);

#ifdef __cplusplus
}
#endif
