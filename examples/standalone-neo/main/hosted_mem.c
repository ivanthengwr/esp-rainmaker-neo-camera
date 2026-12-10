/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* Where the ESP-Hosted host (esp_hosted 3.1.0, SDIO) takes its packet buffers from.
 *
 * 3.x allocates through eh_host_port_dma_alloc(), which is
 * heap_caps_malloc(n, MALLOC_CAP_DMA): internal RAM only, and unlike its _aligned
 * sibling it ignores CONFIG_EH_HOST_PORT_DMA_PREFER_SPIRAM. It is called
 *   - once per transmitted packet (transport_tx: a copy of the lwIP payload that
 *     waits in the 96-deep TX queue),
 *   - once per SDIO frame in each direction when the mempool is off, or once for
 *     the whole mempool when it is on (CONFIG_ESP_HOSTED_HOST_SDIO_USE_MEMPOOL).
 * Internal RAM is full on this firmware once a session starts (see
 * reserve_internal_dma_pool() in app_main.c), so those calls failed, packets were
 * dropped in both directions and no session connected.
 * esp_hosted 2.x kept the same buffers in a PSRAM mempool
 * (ESP_HOSTED_USE_MEMPOOL + ESP_HOSTED_MEMPOOL_PREFER_SPIRAM) and its per-packet
 * copy was a plain malloc(); this file restores that placement.
 *
 * Linked in with -Wl,--wrap=eh_host_port_dma_alloc (main/CMakeLists.txt). Both
 * results are released by eh_host_port_dma_free(), which is heap_caps_free(). */

#include <stddef.h>
#include <stdlib.h>
#include "sdkconfig.h"

/* esp_hosted: PSRAM first when CONFIG_EH_HOST_PORT_DMA_PREFER_SPIRAM, cache-line
 * aligned so the SDMMC host can DMA from it; internal DMA RAM as the fallback. */
void *eh_host_port_dma_alloc_aligned(size_t n, size_t alignment);

#if defined(CONFIG_CACHE_L2_CACHE_LINE_SIZE) && (CONFIG_CACHE_L2_CACHE_LINE_SIZE > 64)
#define HOSTED_BUF_ALIGN    CONFIG_CACHE_L2_CACHE_LINE_SIZE
#else
#define HOSTED_BUF_ALIGN    64
#endif

/* One SDIO frame is 1536 bytes; anything larger is the mempool itself. */
#define HOSTED_PACKET_MAX   2048

void *__wrap_eh_host_port_dma_alloc(size_t n)
{
    if (n > HOSTED_PACKET_MAX) {
        return eh_host_port_dma_alloc_aligned(n, HOSTED_BUF_ALIGN);
    }
    /* A queued TX packet. On SDIO it is only ever the source of a memcpy into a
     * mempool block (payload_zcopy is 0), never handed to the SDMMC host, so it
     * needs no DMA capability: malloc() gives internal RAM while there is some and
     * PSRAM otherwise, and never touches the reserved INTERNAL/DMA pool. */
    return malloc(n);
}
