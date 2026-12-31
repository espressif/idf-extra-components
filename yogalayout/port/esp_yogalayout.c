/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stdarg.h>
#include "esp_log.h"
#include "esp_yogalayout.h"

static const char *TAG = "yoga";

/*
 * Upstream Yoga logs through a YGLogger callback that receives a printf format
 * string plus a va_list. esp_log_writev() has exactly that shape and is the
 * documented way to use esp_log as a sink for another library's logs. It
 * applies ESP-IDF level and tag filtering while forwarding the message
 * unchanged; not formatting an extra prefix buffer keeps the adapter small.
 */
static esp_log_level_t to_esp_log_level(YGLogLevel level)
{
    switch (level) {
    case YGLogLevelError:
    case YGLogLevelFatal:
        return ESP_LOG_ERROR;
    case YGLogLevelWarn:
        return ESP_LOG_WARN;
    case YGLogLevelInfo:
        return ESP_LOG_INFO;
    case YGLogLevelDebug:
        return ESP_LOG_DEBUG;
    case YGLogLevelVerbose:
    default:
        return ESP_LOG_VERBOSE;
    }
}

int esp_yogalayout_logger(YGConfigConstRef config, YGNodeConstRef node, YGLogLevel level,
                          const char *format, va_list args)
{
    /* The format string is already complete. esp_log_writev() filters it by
     * level and tag without adding a prefix, so no reformatting is needed. */
    (void)config;
    (void)node;

    esp_log_writev(to_esp_log_level(level), TAG, format, args);
    return 0;
}
