/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include "esp_suit_ota.h"
#include "esp_http_client.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef esp_err_t (*esp_suit_ota_http_init_cb_t)(esp_http_client_handle_t client);

/**
 * @brief Configuration of the built-in HTTPS getter. Points at it from esp_suit_ota_getter_t.cfg.
 */
typedef struct {
    const esp_http_client_config_t *http_config;   /*!< Certificates, timeouts, auth, redirects, buffers */
    esp_suit_ota_http_init_cb_t init_cb;           /*!< Called after every esp_http_client_init(), may add headers */
    size_t max_request_size;                       /*!< 0: whole resource per request; else Range chunks of this size */
} esp_suit_ota_https_cfg_t;

/**
 * @brief Built-in HTTPS getter: reopens on epoch change, Range for resume and chunking,
 *        ETag and If-None-Match for the manifest, relative URIs against the final URL.
 *
 * Redirects are followed up to 5 times. Without CONFIG_ESP_SUIT_OTA_HTTPS_ALLOW_HTTP, a plain
 * HTTP URL, or a redirect to one, is refused, and the server certificate must be verified. The
 * event_handler and user_data of http_config reach the application's handler unchanged. An ETag
 * that does not fit ESP_SUIT_OTA_ETAG_MAX is not kept.
 *
 * @param t        The transport; t->https.cfg points at an esp_suit_ota_https_cfg_t
 * @param state    The getter's state, NULL on the first call; release it with esp_suit_ota_https_close()
 * @param buf      Where the bytes go
 * @param cap      Size of buf
 * @param out_len  Bytes placed in buf; 0 with ESP_OK means the resource ended
 * @return ESP_OK; ESP_ERR_SUIT_OTA_NOT_MODIFIED for a 304 on the manifest; ESP_ERR_SUIT_OTA_INCOMPLETE
 *         when the resource ends early or a Range cannot be served; ESP_ERR_INVALID_ARG for a refused
 *         URL or configuration; ESP_ERR_NO_MEM; another esp_http_client error, or ESP_FAIL
 */
esp_err_t esp_suit_ota_https_get(esp_suit_ota_transport_t *t, void **state, uint8_t *buf, size_t cap,
                                 size_t *out_len);

/**
 * @brief Close the connection and free the state of esp_suit_ota_https_get(). NULL is accepted.
 *
 * @param state  The state the getter left in *state
 */
void esp_suit_ota_https_close(void *state);

#ifdef __cplusplus
}
#endif
