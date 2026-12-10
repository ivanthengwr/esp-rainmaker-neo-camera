/*
 * SPDX-FileCopyrightText: 2025-2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <stddef.h>
#include "esp_err.h"

/** Registers the camera console commands (jpeg-capture) on the running REPL. */
int rmaker_register_cli(void);

/**
 * Runs a JSON command {"cmd":"<name>","args":[...]} through the console command
 * table and returns a JSON status document in *out_data (static buffer).
 */
esp_err_t rmaker_cli_dispatch_json(const void *in_data, size_t in_len, void **out_data, size_t *out_len);
