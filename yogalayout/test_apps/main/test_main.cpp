/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdio.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "sdkconfig.h"
#include "unity.h"
#include "unity_test_runner.h"
#include "unity_test_utils_memory.h"

#if CONFIG_COMPILER_CXX_EXCEPTIONS
static void warmup_exceptions(void)
{
    /* Throw once before Unity tracks leaks so libstdc++ finishes its one-time
     * lazy exception allocations (__cxa_eh_globals and pthread TLS slot). */
    try {
        throw 0;
    } catch (int) {
    }
}
#endif

extern "C" void setUp(void)
{
    unity_utils_record_free_mem();
}

extern "C" void tearDown(void)
{
    unity_utils_evaluate_leaks_direct(0);
}

extern "C" void app_main(void)
{
    /* Pre-allocate the "yoga" linked-list entry so the logger test does not
     * report the one-time 16-byte tag-level allocation as a leak. */
    esp_log_level_set("yoga", ESP_LOG_INFO);
    /* Initialize stderr's lazy lock before Unity tracks leaks; Yoga's default
     * logger writes Error/Fatal messages to stderr. */
    fflush(stderr);
    /* Pre-allocate newlib's %f formatting cache (used by Yoga's invalid-measure warning) */
    volatile float sample = -1.0f;
    char fmt_buf[32];
    (void)snprintf(fmt_buf, sizeof(fmt_buf), "%f", sample);
#if CONFIG_COMPILER_CXX_EXCEPTIONS
    warmup_exceptions();
#endif
    printf("Running yogalayout component tests\n");
    unity_run_menu();
}
