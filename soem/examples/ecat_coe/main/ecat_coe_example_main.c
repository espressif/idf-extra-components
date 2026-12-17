/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_eth.h"
#include "esp_event.h"
#include "esp_soem.h"
#include "sdkconfig.h"

#include "ecat_coe_example_app.h"
#include "ecat_coe_example_diag.h"
#include "ecat_coe_example_console.h"

enum {
    ETH_LINK_UP_BIT = BIT0,
    ECAT_PDO_READY_BIT = BIT1,  /* PDO task has completed at least one valid exchange in SAFE-OP. */
    ECAT_APP_ACTIVE_BIT = BIT2, /* PDO task can execute field I/O application logic. */
};

static const char *TAG = "ecat_coe";
static EventGroupHandle_t s_events;
static ecx_contextt *s_ecat_ctx; /* Allocated from heap during soem initialization. */
static uint8_t s_iomap[CONFIG_EXAMPLE_IOMAP_SIZE];
static int s_expected_wkc; /* Expected WKC for LRW process data frame. */
static OSAL_THREAD_HANDLE s_pdo_thread;

static void eth_event_handler(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data)
{
    (void)arg;
    (void)event_base;
    esp_eth_handle_t eth_handle = *(esp_eth_handle_t *)event_data;

    switch (event_id) {
    case ETHERNET_EVENT_CONNECTED: {
        uint8_t mac_addr[6] = {0};
        (void)esp_eth_ioctl(eth_handle, ETH_CMD_G_MAC_ADDR, mac_addr);
        ESP_LOGI(TAG, "Ethernet Link Up!");
        ESP_LOGI(TAG, "MAC %02x:%02x:%02x:%02x:%02x:%02x",
                 mac_addr[0], mac_addr[1], mac_addr[2], mac_addr[3], mac_addr[4], mac_addr[5]);
        xEventGroupSetBits(s_events, ETH_LINK_UP_BIT);
        break;
    }
    case ETHERNET_EVENT_DISCONNECTED:
        ESP_LOGW(TAG, "Ethernet Link Down!");
        xEventGroupClearBits(s_events, ETH_LINK_UP_BIT);
        break;
    default:
        break;
    }
}

static esp_err_t example_eth_init(esp_eth_handle_t *out_eth_hdl)
{
    eth_mac_config_t mac_config = ETH_MAC_DEFAULT_CONFIG();
    eth_esp32_emac_config_t emac_config = ETH_ESP32_EMAC_DEFAULT_CONFIG();
    esp_eth_mac_t *mac = esp_eth_mac_new_esp32(&emac_config, &mac_config);
    ESP_ERROR_CHECK(mac ? ESP_OK : ESP_ERR_NO_MEM);

    /* Set board-specific PHY address and reset GPIO (default for ESP32-P4 EV board).
       IP101 is supported by generic IEEE 802.3 PHY driver. */
    eth_phy_config_t phy_config = ETH_PHY_DEFAULT_CONFIG();
    phy_config.phy_addr = 1;
    phy_config.reset_gpio_num = 51;
    esp_eth_phy_t *phy = esp_eth_phy_new_generic(&phy_config);
    ESP_ERROR_CHECK(phy ? ESP_OK : ESP_ERR_NO_MEM);

    esp_eth_config_t eth_config = ETH_DEFAULT_CONFIG(mac, phy);
    esp_eth_handle_t eth_handle = NULL;
    ESP_ERROR_CHECK(esp_eth_driver_install(&eth_config, &eth_handle));

    *out_eth_hdl = eth_handle;
    return ESP_OK;
}

/* Request PRE-OP or SAFE-OP or OP and poll until every target reaches the requested state
   without AL error or the timeout expires.
   Notes:
   - For an OP request, cyclic PDO exchange must already be running.
   - Use ecx_statecheck() to avoid querying unrelated slaves for a single-slave request.
     Use ecx_readstate() to refresh all individual slave states for a broadcast request (slave index 0).
   - Check each slave descriptor's .state field directly, as it includes the latest AL error flag,
     which both functions exclude from their return values. */
static esp_err_t example_request_state(uint16_t slave_idx, uint16_t requested_state)
{
    if (slave_idx > s_ecat_ctx->slavecount) {
        return ESP_ERR_INVALID_ARG;
    }

    s_ecat_ctx->slavelist[slave_idx].state = requested_state; /* Set target state. */
    if (ecx_writestate(s_ecat_ctx, slave_idx) <= 0) {
        return ESP_FAIL;
    }

    osal_timert deadline;
    osal_timer_start(&deadline, EC_TIMEOUTSTATE);
    while (!osal_timer_is_expired(&deadline)) {
        bool done;
        if (slave_idx == 0U) {
            (void)ecx_readstate(s_ecat_ctx);
            done = true;
            for (uint16_t i = 1; i <= s_ecat_ctx->slavecount; i++) {
                if (s_ecat_ctx->slavelist[i].state != requested_state) {
                    done = false;
                    break;
                }
            }
        } else {
            (void)ecx_statecheck(s_ecat_ctx, slave_idx, requested_state, EC_TIMEOUTRET);
            done = s_ecat_ctx->slavelist[slave_idx].state == requested_state;
        }
        if (done) {
            return ESP_OK;
        }
        (void)osal_usleep(10000U);
    }
    ESP_LOGE(TAG, "State transition to 0x%02x timed out!", (unsigned)requested_state);
    return ESP_ERR_TIMEOUT;
}

/* SOEM real-time PDO thread. */
static OSAL_THREAD_FUNC_RT example_pdo_thread(void *arg)
{
    (void)arg;
    bool pdo_ready = false;
    bool app_active = false;
    uint32_t fail_cnt = 0;
    uint32_t cycle = 0;
    ec_timet cycle_next;
    ec_timet cycle_gap;
    osal_timespec_from_usec(CONFIG_EXAMPLE_PDO_CYCLE_PERIOD_US, &cycle_gap);

    ESP_LOGI(TAG, "Cyclic PDO started in SAFE-OP: period=%d us, expected WKC=%d...", CONFIG_EXAMPLE_PDO_CYCLE_PERIOD_US, s_expected_wkc);

    ec_groupt *group = &s_ecat_ctx->grouplist[0];
    if ((group->outputs != NULL) && (group->Obytes > 0)) {
        memset(group->outputs, 0, group->Obytes);
    }
    osal_get_monotonic_time(&cycle_next);
    (void)ecx_send_processdata(s_ecat_ctx); /* Prime the receive/send pipeline. */
    while (true) {
        osal_timespecadd(&cycle_next, &cycle_gap, &cycle_next);
        (void)osal_monotonic_sleep(&cycle_next);

        int wkc = ecx_receive_processdata(s_ecat_ctx, EC_TIMEOUTRET);
        cycle++;
        if (!app_active) {
            EventBits_t bits = xEventGroupGetBits(s_events);
            app_active = (bits & ECAT_APP_ACTIVE_BIT) != 0U;
        }

        if (wkc != s_expected_wkc) {
            fail_cnt++;
            if (fail_cnt == 1) {
                ESP_LOGW(TAG, "Cycle %" PRIu32 ": WKC=%d, expected=%d, consecutive failures=%" PRIu32,
                         cycle, wkc, s_expected_wkc, fail_cnt);
            }
        } else {
            if (fail_cnt > 0) {
                ESP_LOGI(TAG, "PDO WKC recovered after %" PRIu32 " failures", fail_cnt);
                fail_cnt = 0;
            }
            if (!pdo_ready) {
                pdo_ready = true;
                xEventGroupSetBits(s_events, ECAT_PDO_READY_BIT); /* Set on first valid exchange. */
            }

            if (app_active) {
                example_app_handle_inputs(cycle);
            }
        }

        (void)ecx_mbxhandler(s_ecat_ctx, 0, 4); /* Handle at most four mailbox operations per PDO cycle. */

        if (app_active) {
            example_app_handle_outputs(cycle);
        }

        (void)ecx_send_processdata(s_ecat_ctx);
    }
}

void app_main(void)
{
    /* Stage1: Initialize Ethernet and wait for Link-Up. */
    s_events = xEventGroupCreate();
    ESP_ERROR_CHECK(s_events != NULL ? ESP_OK : ESP_ERR_NO_MEM);
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    ESP_ERROR_CHECK(esp_event_handler_register(
                        ETH_EVENT, ESP_EVENT_ANY_ID, eth_event_handler, NULL));

    esp_eth_handle_t eth_handle = NULL;
    ESP_ERROR_CHECK(example_eth_init(&eth_handle));
    ESP_ERROR_CHECK(esp_eth_start(eth_handle));

    EventBits_t bits = xEventGroupWaitBits(s_events, ETH_LINK_UP_BIT, pdFALSE,
                                           pdTRUE, pdMS_TO_TICKS(10000));
    ESP_ERROR_CHECK((bits & ETH_LINK_UP_BIT) != 0 ? ESP_OK : ESP_ERR_TIMEOUT);

    /* Stage2: Initialize SOEM over the Ethernet driver. */
    s_ecat_ctx = esp_soem_init(eth_handle);
    ESP_ERROR_CHECK(s_ecat_ctx != NULL ? ESP_OK : ESP_FAIL);
    s_ecat_ctx->manualstatechange = 1; /* Disable SOEM's auto state transition since it lacks actual state verification. */
    ESP_LOGI(TAG, "SOEM component initialized!");

    /* Stage3: Discover and initialize all slaves.
       Assign fixed address, read SII data, config SM for mailbox comm. */
    int slave_cnt = ecx_config_init(s_ecat_ctx); /* Skip auto PRE-OP request. */
    ESP_ERROR_CHECK(slave_cnt > 0 ? ESP_OK : ESP_FAIL);
    ESP_LOGI(TAG, "%d EtherCAT slave(s) found", slave_cnt);

    /* Print slave's bring-up info. */
    example_diag_print_slaves_bringup_info(s_ecat_ctx);

    /* Request for PRE-OP by hand and confirm it. */
    ESP_LOGI(TAG, "Requesting PRE-OP...");
    ESP_ERROR_CHECK(example_request_state(0, EC_STATE_PRE_OP));
    ESP_LOGI(TAG, "All slaves reached PRE-OP!");

    /* Stage4: Validate blocking CoE SDO access in PRE-OP. */
    ESP_ERROR_CHECK(example_diag_validate_coe_sdo(s_ecat_ctx));

    /* Stage5: Discover PDO assignments and mappings, configure SMs and FMMUs, and build process-data IOmap.  */
    int iomap_size = ecx_config_map_group(s_ecat_ctx, s_iomap, 0); /* Skip auto SAFE-OP request. */
    ESP_ERROR_CHECK(iomap_size > 0 ? ESP_OK : ESP_FAIL);
    ESP_ERROR_CHECK(iomap_size <= (int)sizeof(s_iomap) ? ESP_OK : ESP_ERR_INVALID_SIZE);
    const ec_groupt *group = &s_ecat_ctx->grouplist[0];
    ESP_ERROR_CHECK((group->Obytes + group->Ibytes) > 0 ? ESP_OK : ESP_ERR_NOT_FOUND);
    s_expected_wkc = (group->outputsWKC * 2) + group->inputsWKC; /* LRW WKC: each output write contributes 2, each input read contributes 1. */

    /* Print constructed IOmap info. */
    example_diag_print_iomap_info(s_ecat_ctx, 0, iomap_size);

    /* Add all CoE slaves to cyclic mailbox handler */
    ESP_LOGI(TAG, "Enabling cyclic mailbox handling for CoE SDO slaves...");
    for (uint16_t slave_idx = 1; slave_idx <= s_ecat_ctx->slavecount; slave_idx++) {
        const ec_slavet *slave = &s_ecat_ctx->slavelist[slave_idx];

        if (!(slave->mbx_proto & ECT_MBXPROT_COE) || !(slave->CoEdetails & ECT_COEDET_SDO)) {
            continue;
        }

        ESP_ERROR_CHECK(ecx_slavembxcyclic(s_ecat_ctx, slave_idx) == 1 ? ESP_OK : ESP_ERR_INVALID_STATE);
        ESP_LOGI(TAG, "Slave %u added to cyclic mailbox handling!", slave_idx);
    }

    /* Initialize the application control logic. */
    ESP_ERROR_CHECK(example_app_init(s_ecat_ctx));

    /* Request for SAFE-OP by hand and confirm it. */
    ESP_LOGI(TAG, "Requesting SAFE-OP...");
    ESP_ERROR_CHECK(example_request_state(0, EC_STATE_SAFE_OP));
    ESP_LOGI(TAG, "All slaves reached SAFE-OP!");

    /* Stage6: Start the PDO RT thread in SAFE-OP and wait for the first valid exchange. */
    int thread_created = osal_thread_create_rt(
                             &s_pdo_thread, CONFIG_EXAMPLE_PDO_TASK_STACK_SIZE, &example_pdo_thread, NULL);
    ESP_ERROR_CHECK(thread_created == 1 ? ESP_OK : ESP_FAIL);

    bits = xEventGroupWaitBits(s_events, ECAT_PDO_READY_BIT, pdFALSE,
                               pdTRUE, pdMS_TO_TICKS(1000));
    ESP_ERROR_CHECK((bits & ECAT_PDO_READY_BIT) != 0U ? ESP_OK : ESP_ERR_TIMEOUT);

    /* Stage7: Request OP while cyclic PDO continues, then activate application services. */
    ESP_LOGI(TAG, "Requesting OP...");
    ESP_ERROR_CHECK(example_request_state(0U, EC_STATE_OPERATIONAL));
    ESP_LOGI(TAG, "All slaves reached OP!");

    xEventGroupSetBits(s_events, ECAT_APP_ACTIVE_BIT);
    ESP_ERROR_CHECK(example_console_start(s_ecat_ctx));

    /* app_main returns; the PDO and console REPL threads continue running. */
}
