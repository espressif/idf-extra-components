/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <stdarg.h>
#include "yoga/Yoga.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief YGLogger callback that forwards Yoga diagnostics to `esp_log_writev()`.
 *
 * Pass this function to `YGConfigSetLogger()`.
 *
 * Yoga levels map to `ESP_LOG_ERROR` (Error/Fatal), `ESP_LOG_WARN`,
 * `ESP_LOG_INFO`, `ESP_LOG_DEBUG` and `ESP_LOG_VERBOSE` under the log tag "yoga".
 *
 * @param config Config associated with the message (unused).
 * @param node   Node associated with the message (unused).
 * @param level  Yoga log severity level.
 * @param format Printf-style format string.
 * @param args   Format arguments.
 * @return Always 0 (Yoga ignores the logger return value).
 */
int esp_yogalayout_logger(YGConfigConstRef config, YGNodeConstRef node, YGLogLevel level,
                          const char *format, va_list args);

#ifdef __cplusplus
}
#endif
