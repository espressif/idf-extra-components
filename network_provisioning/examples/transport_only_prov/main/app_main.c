/* Transport-only Provisioning Manager Example (NETWORK_PROV_NETWORK_TYPE_NONE)

   Demonstrates CONFIG_NETWORK_PROV_NETWORK_TYPE_NONE: a device that reuses the
   BLE transport and the secure protocomm session of network_provisioning, but
   has no Wi-Fi or Thread network to provision. The manager brings up
   prov-session and proto-ver, the application serves "custom-data" on the same
   secure session, and none of the Wi-Fi/Thread code is compiled in.

   Amazon Sidewalk over BLE is the motivating case. See README.md for details.

   This example code is in the Public Domain (or CC0 licensed, at your option.)

   Unless required by applicable law or agreed to in writing, this software is
   distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY
   KIND, either express or implied.
*/

#include <assert.h>
#include <stdio.h>
#include <string.h>

#include <esp_err.h>
#include <esp_event.h>
#include <esp_log.h>
#include <esp_mac.h>
#include <nvs_flash.h>

#include <network_provisioning/manager.h>
#include <network_provisioning/scheme_ble.h>

static const char *TAG = "transport_only_prov";

#define CUSTOM_DATA_ENDPOINT  "custom-data"

#if CONFIG_EXAMPLE_PROV_SECURITY_VERSION_2
/* Salt and verifier for username "wifiprov" / password "abcd1234", shared with
 * the other examples in this component. The name is historical: SRP6a binds the
 * verifier to the username, so it cannot be renamed without regenerating both.
 * IMPORTANT: for production these must be unique per device and come from the
 * manufacturing partition. */
#define EXAMPLE_PROV_SEC2_USERNAME          "wifiprov"
#define EXAMPLE_PROV_SEC2_PWD               "abcd1234"

static const char sec2_salt[] = {
    0x03, 0x6e, 0xe0, 0xc7, 0xbc, 0xb9, 0xed, 0xa8, 0x4c, 0x9e, 0xac, 0x97, 0xd9, 0x3d, 0xec, 0xf4
};

static const char sec2_verifier[] = {
    0x7c, 0x7c, 0x85, 0x47, 0x65, 0x08, 0x94, 0x6d, 0xd6, 0x36, 0xaf, 0x37, 0xd7, 0xe8, 0x91, 0x43,
    0x78, 0xcf, 0xfd, 0x61, 0x6c, 0x59, 0xd2, 0xf8, 0x39, 0x08, 0x12, 0x72, 0x38, 0xde, 0x9e, 0x24,
    0xa4, 0x70, 0x26, 0x1c, 0xdf, 0xa9, 0x03, 0xc2, 0xb2, 0x70, 0xe7, 0xb1, 0x32, 0x24, 0xda, 0x11,
    0x1d, 0x97, 0x18, 0xdc, 0x60, 0x72, 0x08, 0xcc, 0x9a, 0xc9, 0x0c, 0x48, 0x27, 0xe2, 0xae, 0x89,
    0xaa, 0x16, 0x25, 0xb8, 0x04, 0xd2, 0x1a, 0x9b, 0x3a, 0x8f, 0x37, 0xf6, 0xe4, 0x3a, 0x71, 0x2e,
    0xe1, 0x27, 0x86, 0x6e, 0xad, 0xce, 0x28, 0xff, 0x54, 0x46, 0x60, 0x1f, 0xb9, 0x96, 0x87, 0xdc,
    0x57, 0x40, 0xa7, 0xd4, 0x6c, 0xc9, 0x77, 0x54, 0xdc, 0x16, 0x82, 0xf0, 0xed, 0x35, 0x6a, 0xc4,
    0x70, 0xad, 0x3d, 0x90, 0xb5, 0x81, 0x94, 0x70, 0xd7, 0xbc, 0x65, 0xb2, 0xd5, 0x18, 0xe0, 0x2e,
    0xc3, 0xa5, 0xf9, 0x68, 0xdd, 0x64, 0x7b, 0xb8, 0xb7, 0x3c, 0x9c, 0xfc, 0x00, 0xd8, 0x71, 0x7e,
    0xb7, 0x9a, 0x7c, 0xb1, 0xb7, 0xc2, 0xc3, 0x18, 0x34, 0x29, 0x32, 0x43, 0x3e, 0x00, 0x99, 0xe9,
    0x82, 0x94, 0xe3, 0xd8, 0x2a, 0xb0, 0x96, 0x29, 0xb7, 0xdf, 0x0e, 0x5f, 0x08, 0x33, 0x40, 0x76,
    0x52, 0x91, 0x32, 0x00, 0x9f, 0x97, 0x2c, 0x89, 0x6c, 0x39, 0x1e, 0xc8, 0x28, 0x05, 0x44, 0x17,
    0x3f, 0x68, 0x02, 0x8a, 0x9f, 0x44, 0x61, 0xd1, 0xf5, 0xa1, 0x7e, 0x5a, 0x70, 0xd2, 0xc7, 0x23,
    0x81, 0xcb, 0x38, 0x68, 0xe4, 0x2c, 0x20, 0xbc, 0x40, 0x57, 0x76, 0x17, 0xbd, 0x08, 0xb8, 0x96,
    0xbc, 0x26, 0xeb, 0x32, 0x46, 0x69, 0x35, 0x05, 0x8c, 0x15, 0x70, 0xd9, 0x1b, 0xe9, 0xbe, 0xcc,
    0xa9, 0x38, 0xa6, 0x67, 0xf0, 0xad, 0x50, 0x13, 0x19, 0x72, 0x64, 0xbf, 0x52, 0xc2, 0x34, 0xe2,
    0x1b, 0x11, 0x79, 0x74, 0x72, 0xbd, 0x34, 0x5b, 0xb1, 0xe2, 0xfd, 0x66, 0x73, 0xfe, 0x71, 0x64,
    0x74, 0xd0, 0x4e, 0xbc, 0x51, 0x24, 0x19, 0x40, 0x87, 0x0e, 0x92, 0x40, 0xe6, 0x21, 0xe7, 0x2d,
    0x4e, 0x37, 0x76, 0x2f, 0x2e, 0xe2, 0x68, 0xc7, 0x89, 0xe8, 0x32, 0x13, 0x42, 0x06, 0x84, 0x84,
    0x53, 0x4a, 0xb3, 0x0c, 0x1b, 0x4c, 0x8d, 0x1c, 0x51, 0x97, 0x19, 0xab, 0xae, 0x77, 0xff, 0xdb,
    0xec, 0xf0, 0x10, 0x95, 0x34, 0x33, 0x6b, 0xcb, 0x3e, 0x84, 0x0f, 0xb9, 0xd8, 0x5f, 0xb8, 0xa0,
    0xb8, 0x55, 0x53, 0x3e, 0x70, 0xf7, 0x18, 0xf5, 0xce, 0x7b, 0x4e, 0xbf, 0x27, 0xce, 0xce, 0xa8,
    0xb3, 0xbe, 0x40, 0xc5, 0xc5, 0x32, 0x29, 0x3e, 0x71, 0x64, 0x9e, 0xde, 0x8c, 0xf6, 0x75, 0xa1,
    0xe6, 0xf6, 0x53, 0xc8, 0x31, 0xa8, 0x78, 0xde, 0x50, 0x40, 0xf7, 0x62, 0xde, 0x36, 0xb2, 0xba
};
#endif /* CONFIG_EXAMPLE_PROV_SECURITY_VERSION_2 */

/* Handler for the application endpoint, the only one this device serves besides
 * prov-session and proto-ver. Same shape as in the other examples. */
static esp_err_t custom_data_handler(uint32_t session_id, const uint8_t *inbuf,
                                     ssize_t inlen, uint8_t **outbuf,
                                     ssize_t *outlen, void *priv_data)
{
    if (inbuf) {
        ESP_LOGI(TAG, "Received data: %.*s", (int)inlen, (char *)inbuf);
    }
    char response[] = "SUCCESS";
    *outbuf = (uint8_t *)strdup(response);
    if (*outbuf == NULL) {
        ESP_LOGE(TAG, "System out of memory");
        return ESP_ERR_NO_MEM;
    }
    *outlen = strlen(response) + 1;
    return ESP_OK;
}

static void prov_event_handler(void *arg, esp_event_base_t event_base,
                               int32_t event_id, void *event_data)
{
    if (event_base != NETWORK_PROV_EVENT) {
        return;
    }

    switch (event_id) {
    case NETWORK_PROV_INIT:
        ESP_LOGI(TAG, "Provisioning manager initialized");
        break;

    case NETWORK_PROV_START:
        /* The transport is up and protocomm is active, so the application
         * endpoint can be bound to its handler now. The GATT characteristic
         * itself was reserved before start, by endpoint_create(). */
        ESP_LOGI(TAG, "Transport started, registering \"%s\"", CUSTOM_DATA_ENDPOINT);
        ESP_ERROR_CHECK(network_prov_mgr_endpoint_register(CUSTOM_DATA_ENDPOINT,
                                                           custom_data_handler, NULL));
        break;

    /* NETWORK_PROV_END is never delivered here: with no network type there is
     * no provisioning state machine to finish. The session simply stays up. */
    default:
        break;
    }
}

void app_main(void)
{
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    ESP_ERROR_CHECK(esp_event_loop_create_default());
    ESP_ERROR_CHECK(esp_event_handler_register(NETWORK_PROV_EVENT, ESP_EVENT_ANY_ID,
                                               &prov_event_handler, NULL));

    /* No esp_netif and no Wi-Fi/Thread stack is started anywhere in this
     * example: the device has no network. The service name comes from the
     * Bluetooth MAC rather than the Wi-Fi station MAC. */
    uint8_t bt_mac[6];
    ESP_ERROR_CHECK(esp_read_mac(bt_mac, ESP_MAC_BT));
    char service_name[32];
    snprintf(service_name, sizeof(service_name), "PROV_%02X%02X%02X",
             bt_mac[3], bt_mac[4], bt_mac[5]);

    /* .mode is deliberately left at its default (NETWORK_PROV_MODE_FULL).
     * Under NETWORK_TYPE_NONE the manager forces SESSION_ONLY regardless, so a
     * transport-only application never has to set it; the assert below checks
     * that this still holds. */
    network_prov_mgr_config_t config = {
        .scheme               = network_prov_scheme_ble,
        .scheme_event_handler = NETWORK_PROV_SCHEME_BLE_EVENT_HANDLER_FREE_BLE,
        .app_event_handler    = NETWORK_PROV_EVENT_HANDLER_NONE,
    };
    ESP_ERROR_CHECK(network_prov_mgr_init(config));

    assert(network_prov_mgr_get_mode() == NETWORK_PROV_MODE_SESSION_ONLY);

    /* There is no network to provision, so the provisioning endpoints cannot be
     * turned on. Shown here because it is the one API whose contract changes
     * under this network type. */
    ret = network_prov_mgr_enable_provisioning();
    ESP_LOGI(TAG, "network_prov_mgr_enable_provisioning() -> %s (expected)",
             esp_err_to_name(ret));
    assert(ret == ESP_ERR_NOT_SUPPORTED);

    /* Reserve the application endpoint before the transport starts: the BLE
     * scheme takes its characteristic table at start, so a later entry could
     * never be served. */
    ESP_ERROR_CHECK(network_prov_mgr_endpoint_create(CUSTOM_DATA_ENDPOINT));

#ifdef CONFIG_EXAMPLE_PROV_SECURITY_VERSION_1
    /* Security 1: X25519 key exchange + proof of possession, AES-CTR. */
    network_prov_security_t security = NETWORK_PROV_SECURITY_1;
    const char *username = NULL;
    const char *pop = "abcd1234";
    network_prov_security1_params_t *sec_params = pop;
#elif CONFIG_EXAMPLE_PROV_SECURITY_VERSION_2
    /* Security 2: SRP6a authentication + AES-GCM. The security handler keeps
     * serving new sessions for as long as the manager lives, so these
     * parameters must outlive app_main(). */
    network_prov_security_t security = NETWORK_PROV_SECURITY_2;
    const char *username = EXAMPLE_PROV_SEC2_USERNAME;
    const char *pop = EXAMPLE_PROV_SEC2_PWD;
    static network_prov_security2_params_t sec2_params = {};
    sec2_params.salt = sec2_salt;
    sec2_params.salt_len = sizeof(sec2_salt);
    sec2_params.verifier = sec2_verifier;
    sec2_params.verifier_len = sizeof(sec2_verifier);
    network_prov_security2_params_t *sec_params = &sec2_params;
#endif

    /* Brings up BLE with prov-session, proto-ver and custom-data only. No
     * prov-config / prov-scan / prov-ctrl characteristic exists in the service
     * table, and proto-ver advertises no wifi_prov or thread_prov capability. */
    ESP_ERROR_CHECK(network_prov_mgr_start_provisioning(security, sec_params,
                                                        service_name, NULL));

    ESP_LOGI(TAG, "Session is up as \"%s\" (username: %s, pop: %s)",
             service_name, username ? username : "<none>", pop ? pop : "<none>");
    ESP_LOGI(TAG, "\"%s\" stays reachable until network_prov_mgr_deinit()",
             CUSTOM_DATA_ENDPOINT);

    /* network_prov_mgr_deinit() is NOT called: it is the only thing that tears
     * the BLE transport down, and the point of this build is to keep serving
     * the application endpoint over the secure session. */
}
