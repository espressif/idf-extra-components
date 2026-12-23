/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Unlicense OR CC0-1.0
 */

/*
 * Where the components of a release go. The map names one target per component:
 *
 *   app   the spare OTA slot; otadata switches to it and the bootloader can roll it back
 *   f1    written in place in f1_live: the download replaces the live data directly
 *   cfg   verified in cfg_stage first, then copied into cfg by esp_suit_ota_activate()
 *
 * Data partitions written this way have no previous copy to return to. The app still rolls back,
 * because the bootloader owns that decision.
 */

#include <string.h>
#include "sdkconfig.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "example_targets.h"

static const char *TAG = "targets";

/* the first part of a component identifier is the chip name, so it follows the build target */
static const esp_suit_ota_span_t s_cid_app[2] = {
    ESP_SUIT_OTA_SPAN(CONFIG_IDF_TARGET), ESP_SUIT_OTA_SPAN("app")
};
static const esp_suit_ota_span_t s_cid_f1[2] = {
    ESP_SUIT_OTA_SPAN(CONFIG_IDF_TARGET), ESP_SUIT_OTA_SPAN("f1")
};
static const esp_suit_ota_span_t s_cid_cfg[2] = {
    ESP_SUIT_OTA_SPAN(CONFIG_IDF_TARGET), ESP_SUIT_OTA_SPAN("cfg")
};
static esp_suit_ota_map_entry_t s_map[3];

static const esp_partition_t *data_part(const char *label)
{
    return esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, label);
}

esp_err_t example_targets_init(esp_suit_ota_config_t *cfg)
{
    /* the app goes to the spare OTA slot, because app_update owns that pair whatever we do here */
    s_map[0].id.parts = s_cid_app;
    s_map[0].id.num_parts = 2;
    s_map[0].verify = ESP_SUIT_VERIFY_APP_IMAGE;
    s_map[0].target_partition = esp_ota_get_next_update_partition(NULL);

    /* f1 has no second partition here, so it is written in place and cannot go back */
    s_map[1].id.parts = s_cid_f1;
    s_map[1].id.num_parts = 2;
    s_map[1].verify = ESP_SUIT_VERIFY_DIGEST;
    s_map[1].target_partition = data_part("f1_live");

    /* cfg keeps its staging partition: the download is verified there first, and activate()
     * copies it into the live partition and hashes the copy back. No backend is needed for this. */
    s_map[2].id.parts = s_cid_cfg;
    s_map[2].id.num_parts = 2;
    s_map[2].verify = ESP_SUIT_VERIFY_DIGEST;
    s_map[2].target_partition = data_part("cfg_stage");
    s_map[2].live_partition = data_part("cfg");
    s_map[2].copy_to_live = true;

    for (size_t i = 0; i < 3; i++) {
        if (s_map[i].target_partition == NULL) {
            ESP_LOGE(TAG, "map entry %u has no partition", (unsigned)i);
            return ESP_ERR_NOT_FOUND;
        }
    }
    if (s_map[2].live_partition == NULL) {
        ESP_LOGE(TAG, "no partition labelled 'cfg'");
        return ESP_ERR_NOT_FOUND;
    }
    cfg->map = s_map;
    cfg->map_len = 3;
    ESP_LOGI(TAG, "f1 is written in place, cfg is staged and copied");
    return ESP_OK;
}

const esp_partition_t *example_live_partition(const char *name)
{
    /* the live partition of each target, under the name the manifest uses */
    if (strcmp(name, "f1") == 0) {
        return data_part("f1_live");
    }
    return data_part(name);
}

void example_confirm_boot(void)
{
    esp_ota_img_states_t st;
    if (esp_ota_get_state_partition(esp_ota_get_running_partition(), &st) == ESP_OK &&
            st == ESP_OTA_IMG_PENDING_VERIFY) {
        ESP_ERROR_CHECK(esp_ota_mark_app_valid_cancel_rollback());
    }
}

void example_settle_data(bool data_ok)
{
    if (data_ok) {
        ESP_LOGI(TAG, "RESULT: data release is live");
    } else {
        ESP_LOGE(TAG, "RESULT: the new data is bad and there is no previous copy to return to");
    }
}
