/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_eth.h"
#include "esp_event.h"

#include "esp_soem.h"

#define ETH_LINK_UP_BIT             BIT0

#define LIMIT_PRT_NUM_OD_OBJ        32
#define STATE_REQ_CHECK_POLL_MS     10
#define ECAT_GROUP_IDX              0 /* SOEM group 0, mapped as all slaves. */
#define ECAT_IOMAP_SIZE             4096
#define PDO_CYCLE_PERIOD_US         1000U /* 1 ms scheduling requires CONFIG_FREERTOS_HZ=1000. */
#define PDO_THREAD_STACK_SIZE       4096
#define WKC_LOG_INTERVAL_CYCLES     1000U /* 1s */

#define EXAMPLE_IO_SLAVE_IDX        1U /* Slave used for the device-specific DIN/DOUT demo logic.
                                          Please select a slave with this fixed PDO layout:
                                          outputs[0..1] map DOUT1..16, and inputs[0..1] map DIN1..16. */
#define SLAVE_DOUT_CHANNEL_COUNT    16U
#define SLAVE_DOUT_ENABLED_MASK     UINT16_C(0xffff)
#define DOUT_STEP_INTERVAL_CYCLES   100U /* 100ms */
#define SLAVE_DIN_CHANNEL_COUNT     16U

#define MBX_HANDLER_WORK_LIMIT      4 /* Maximum mailbox operations per PDO cycle. */

#define APP_THREAD_STACK_SIZE       4096
#define APP_SDO_DELAY_US            1000000U /* Delay after scanning all CoE/SDO slaves. */

static const char *TAG = "ecat_coe";
static EventGroupHandle_t s_eth_events;
static ecx_contextt *s_ecat_ctx; /* SOEM allocates the context from the heap during initialization. */
static uint8_t s_iomap[ECAT_IOMAP_SIZE];
static int s_expected_wkc;
static OSAL_THREAD_HANDLE s_pdo_thread;
static OSAL_THREAD_HANDLE s_app_thread; /* Non-real-time. */

static void eth_event_handler(void *arg, esp_event_base_t event_base,
                              int32_t event_id, void *event_data)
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
                 mac_addr[0], mac_addr[1], mac_addr[2],
                 mac_addr[3], mac_addr[4], mac_addr[5]);
        xEventGroupSetBits(s_eth_events, ETH_LINK_UP_BIT);
        break;
    }

    case ETHERNET_EVENT_DISCONNECTED:
        ESP_LOGW(TAG, "Ethernet Link Down!");
        xEventGroupClearBits(s_eth_events, ETH_LINK_UP_BIT);
        break;

    default:
        break;
    }
}

/* Initialize the internal EMAC with an external IP101 PHY. */
static esp_err_t example_eth_init(esp_eth_handle_t *eth_handle_out)
{
    if (eth_handle_out == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    eth_mac_config_t mac_config = ETH_MAC_DEFAULT_CONFIG();
    eth_esp32_emac_config_t emac_config = ETH_ESP32_EMAC_DEFAULT_CONFIG();
    esp_eth_mac_t *mac = esp_eth_mac_new_esp32(&emac_config, &mac_config);
    ESP_ERROR_CHECK(mac ? ESP_OK : ESP_ERR_NO_MEM);

    /* Use ESP32-P4 default RMII pins and PHY settings required by example hardware.
       IP101 is supported by the generic IEEE 802.3 PHY driver. */
    eth_phy_config_t phy_config = ETH_PHY_DEFAULT_CONFIG();
    phy_config.phy_addr = 1;
    phy_config.reset_gpio_num = 51;
    esp_eth_phy_t *phy = esp_eth_phy_new_generic(&phy_config);
    ESP_ERROR_CHECK(phy ? ESP_OK : ESP_ERR_NO_MEM);

    esp_eth_config_t eth_config = ETH_DEFAULT_CONFIG(mac, phy);
    esp_eth_handle_t eth_handle = NULL;
    ESP_ERROR_CHECK(esp_eth_driver_install(&eth_config, &eth_handle));

    *eth_handle_out = eth_handle;
    return ESP_OK;
}

/* Request a PRE-OP or SAFE-OP state transition. Repeatedly check until timeout whether state reached or not.
   Return when slave reach the exact requested state without AL ERROR. */
static esp_err_t example_request_state(uint16_t slave_idx, uint16_t state_req)
{
    if (slave_idx > s_ecat_ctx->slavecount) {
        return ESP_ERR_INVALID_ARG;
    }

    ec_slavet *slave = &s_ecat_ctx->slavelist[slave_idx];

    slave->state = state_req; /* Set target state. */
    int wkc = ecx_writestate(s_ecat_ctx, slave_idx);
    if (wkc <= 0) {
        return ESP_FAIL;
    }

    osal_timert deadline;
    osal_timer_start(&deadline, EC_TIMEOUTSTATE); /* Set deadline timepoint in us. */
    do {
        if (slave_idx == 0) { /* If state request is for all slaves. */
            (void)ecx_readstate(s_ecat_ctx); /* Refresh every individual slave descriptor. */

            bool all_done = true;
            for (uint16_t slv_idx = 1; slv_idx <= s_ecat_ctx->slavecount; slv_idx++) {
                if (s_ecat_ctx->slavelist[slv_idx].state != state_req) {
                    all_done = false;
                    break;
                }
            }
            if (all_done) {
                return ESP_OK;
            }
        } else { /* If state request is only for a specific slave. */
            /* ecx_statecheck() returns only the base state without the error flag,
               but stores the complete AL Status and AL Status Code in slave descriptor. */
            (void)ecx_statecheck(s_ecat_ctx, slave_idx, state_req, EC_TIMEOUTRET);
            if (slave->state == state_req) {
                return ESP_OK;
            }
        }

        (void)osal_usleep(STATE_REQ_CHECK_POLL_MS * 1000U); /* No real-time requirement. */
    } while (!osal_timer_is_expired(&deadline));
    return ESP_ERR_TIMEOUT;
}

static void example_print_slaves_bringup_info(void)
{
    ESP_LOGI(TAG, "Printing bring-up information for all slaves...");

    for (uint16_t slave_idx = 1; slave_idx <= s_ecat_ctx->slavecount; slave_idx++) {
        const ec_slavet *slave = &s_ecat_ctx->slavelist[slave_idx];

        /* Print which slave is being inspected. */
        ESP_LOGI(TAG,
                 "Slave %u: name=\"%s\", configured address=0x%04x",
                 slave_idx,
                 slave->name,
                 slave->configadr);

        /* Print slave's digital identity. */
        ESP_LOGI(TAG,
                 "SII identity: vendor=0x%08" PRIx32
                 ", product=0x%08" PRIx32
                 ", revision=0x%08" PRIx32
                 ", serial=0x%08" PRIx32,
                 slave->eep_man,
                 slave->eep_id,
                 slave->eep_rev,
                 slave->eep_ser);

        /* Print slave's supported mailbox protocols and details. */
        ESP_LOGI(TAG,
                 "SII mailbox protocols: 0x%04x%s%s%s%s%s%s",
                 slave->mbx_proto,
                 (slave->mbx_proto & ECT_MBXPROT_AOE) ? " AoE" : "",
                 (slave->mbx_proto & ECT_MBXPROT_EOE) ? " EoE" : "",
                 (slave->mbx_proto & ECT_MBXPROT_COE) ? " CoE" : "",
                 (slave->mbx_proto & ECT_MBXPROT_FOE) ? " FoE" : "",
                 (slave->mbx_proto & ECT_MBXPROT_SOE) ? " SoE" : "",
                 (slave->mbx_proto & ECT_MBXPROT_VOE) ? " VoE" : "");

        bool has_siicat30 = ecx_siifind(s_ecat_ctx, slave_idx, ECT_SII_GENERAL) > 0;
        ESP_LOGI(TAG, "SII General category 30: %s", has_siicat30 ? "present" : "not present");
        if (has_siicat30) {
            if (slave->mbx_proto & ECT_MBXPROT_COE) {
                ESP_LOGI(TAG, "CoE details: 0x%02x%s%s%s", slave->CoEdetails,
                         (slave->CoEdetails & ECT_COEDET_SDO) ? " <SDO>" : "",
                         (slave->CoEdetails & ECT_COEDET_SDOINFO) ? " <SDO Info>" : "",
                         (slave->CoEdetails & ECT_COEDET_SDOCA) ? " <Complete Access>" : "");
            }
            if (slave->mbx_proto & ECT_MBXPROT_FOE) {
                ESP_LOGI(TAG, "FoE details: 0x%02x", slave->FoEdetails);
            }
            if (slave->mbx_proto & ECT_MBXPROT_EOE) {
                ESP_LOGI(TAG, "EoE details: 0x%02x", slave->EoEdetails);
            }
            if (slave->mbx_proto & ECT_MBXPROT_SOE) {
                ESP_LOGI(TAG, "SoE details: 0x%02x", slave->SoEdetails);
            }
        }

        /* Print slave's SM configs for mailbox communication.
           The ETG standard specifies SM0 as the Receive Mailbox, and SM1 as the Transmit Mailbox. */
        bool has_siicat41 = ecx_siifind(s_ecat_ctx, slave_idx, ECT_SII_SM) > 0;
        ESP_LOGI(TAG, "SII SyncManager category 41: %s", has_siicat41 ? "present" : "not present");

        bool can_mbx_comm = (slave->mbx_l > 0) && (slave->mbx_rl > 0);
        if (can_mbx_comm) {
            for (uint8_t sm_idx = 0; sm_idx < 2; sm_idx++) {
                const ec_smt *sm = &slave->SM[sm_idx];
                const char *mbx_dir = (sm_idx == 0) ? "Rx Mailbox (M2S)" : "Tx Mailbox (S2M)";

                ESP_LOGI(TAG,
                         "SM%u for %s: address=0x%04x, length=%u, flags=0x%08" PRIx32,
                         sm_idx,
                         mbx_dir,
                         etohs(sm->StartAddr),
                         etohs(sm->SMlength),
                         etohl(sm->SMflags));
            }
        } else {
            ESP_LOGI(TAG, "No bidirectional standard mailbox available");
        }
    }

    ESP_LOGI(TAG, "SII inspection and mailbox SM configuration completed in INIT!");
}

/* Helper func. Print SOEM error-list. */
static void example_log_soem_errors(void)
{
    while (s_ecat_ctx->ecaterror) {
        ESP_LOGE(TAG, "SOEM: %s", ecx_elist2string(s_ecat_ctx));
    }
}

/* Read a fixed-size OD entry through normal SDO Upload.
   size is the expected entry data size. ecx_SDOread() stores the actual
   received size in size_ret, and this helper reports a size mismatch.
   out_data contains raw EtherCAT byte order; the caller must apply etohs(),
   etohl(), or etohll() when interpreting multi-byte scalar values. */
static esp_err_t example_read_od(uint16_t slave_idx, uint16_t od_idx, uint8_t od_subidx,
                                 int size, void *out_data)
{
    if ((out_data == NULL) || (size <= 0)) {
        return ESP_ERR_INVALID_ARG;
    }

    int size_ret = size;
    int wkc = ecx_SDOread(s_ecat_ctx, slave_idx, od_idx, od_subidx,
                          FALSE, &size_ret, out_data, EC_TIMEOUTRXM);
    if (wkc <= 0) {
        ESP_LOGE(TAG, "Slave %u: SDO 0x%04x:%02x read failed, WKC=%d", slave_idx, od_idx, od_subidx, wkc);
        example_log_soem_errors();
        return ESP_FAIL;
    }
    if (size_ret != size) {
        ESP_LOGE(TAG, "Slave %u: SDO 0x%04x:%02x returned size=%d, expected=%d", slave_idx, od_idx, od_subidx, size_ret, size);
        return ESP_ERR_INVALID_SIZE;
    }
    return ESP_OK;
}

static esp_err_t example_enumerate_od(uint16_t slave_idx)
{
    /* ec_ODlistt is too large for a normal FreeRTOS task stack. */
    ec_ODlistt *od_list = calloc(1, sizeof(*od_list));
    if (od_list == NULL) {
        return ESP_ERR_NO_MEM;
    }

    int wkc = ecx_readODlist(s_ecat_ctx, slave_idx, od_list);
    if ((wkc <= 0) || (od_list->Entries == 0)) {
        ESP_LOGE(TAG, "Slave %u: OD enumeration failed, WKC=%d, objects=%u", slave_idx, wkc, od_list->Entries);
        example_log_soem_errors();
        free(od_list);
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "Slave %u: SDO Info found %u OD objects", slave_idx, od_list->Entries);

    uint16_t print_obj_cnt = od_list->Entries;
    /* Slaves can have hundreds of OD objects; verbose UART logging across multiple slaves slows down startup. */
    if (print_obj_cnt > LIMIT_PRT_NUM_OD_OBJ) {
        print_obj_cnt = LIMIT_PRT_NUM_OD_OBJ;
        ESP_LOGI(TAG,
                 "Slave %u: printing only the first %u OD objects; "
                 "%u additional objects are omitted from the log to avoid excessive console output",
                 slave_idx, (unsigned)print_obj_cnt, (unsigned)(od_list->Entries - LIMIT_PRT_NUM_OD_OBJ));
    }

    for (uint16_t obj = 0; obj < print_obj_cnt; obj++) {
        ESP_LOGI(TAG, "Slave %u: OD[%u]=0x%04x", slave_idx, obj, od_list->Index[obj]);
    }

    free(od_list);
    return ESP_OK;
}

/* Smoke test. */
static esp_err_t example_validate_coe_sdo(void)
{
    ESP_LOGI(TAG, "Validating CoE SDO access if any slave supports...");
    bool has_sdo_slave = false;
    for (uint16_t slave_idx = 1; slave_idx <= s_ecat_ctx->slavecount; slave_idx++) {
        const ec_slavet *slave = &s_ecat_ctx->slavelist[slave_idx];
        if (!(slave->mbx_proto & ECT_MBXPROT_COE)) {
            ESP_LOGI(TAG, "Slave %u does not support CoE", slave_idx);
            continue;
        }
        if (!(slave->CoEdetails & ECT_COEDET_SDO)) {
            ESP_LOGI(TAG, "Slave %u supports CoE but does not advertise SDO", slave_idx);
            continue;
        }
        has_sdo_slave = true;
        esp_err_t err = ESP_OK;

        if (slave->CoEdetails & ECT_COEDET_SDOINFO) {
            ESP_LOGI(TAG, "Slave %u: enumerating OD object indexes via SDO Info...", slave_idx);
            err = example_enumerate_od(slave_idx);
            if (err != ESP_OK) {
                return err;
            }
        } else {
            ESP_LOGI(TAG, "Slave %u does not advertise SDO Info; skipping OD enumeration", slave_idx);
        }

        ESP_LOGI(TAG, "Slave %u: reading mandatory OD item-in-object via normal SDO Upload...", slave_idx);
        uint32_t device_type = 0;
        err = example_read_od(slave_idx, 0x1000, 0x00, sizeof(device_type), &device_type);
        if (err != ESP_OK) {
            return err;
        }
        device_type = etohl(device_type);
        ESP_LOGI(TAG, "Slave %u: SDO 0x1000:00 Device Type=0x%08" PRIx32, slave_idx, device_type);

        uint32_t product_code = 0;
        err = example_read_od(slave_idx, 0x1018, 0x02, sizeof(product_code), &product_code);
        if (err != ESP_OK) {
            return err;
        }
        product_code = etohl(product_code);
        ESP_LOGI(TAG, "Slave %u: SDO 0x1018:02 Product Code=0x%08" PRIx32, slave_idx, product_code);
    }
    if (!has_sdo_slave) {
        ESP_LOGE(TAG, "No CoE SDO-capable slave found");
        return ESP_ERR_NOT_FOUND;
    }

    ESP_LOGI(TAG, "CoE SDO validation in PRE-OP completed!");
    return ESP_OK;
}

static void example_print_iomap_info(int iomap_size)
{
    ESP_LOGI(TAG, "Printing the constructed iomap information...");

    const ec_groupt *group = &s_ecat_ctx->grouplist[ECAT_GROUP_IDX];
    ESP_LOGI(TAG,
             "Group %u IOmap: total=%d, outputs=%" PRIu32
             ", inputs=%" PRIu32 ", mailbox status=%" PRId32
             ", expected WKC=%d",
             ECAT_GROUP_IDX,
             iomap_size,
             group->Obytes,
             group->Ibytes,
             (int32_t)group->mbxstatuslength,
             s_expected_wkc);

    ESP_LOGI(TAG, "Printing configured SM & FMMU for process data comm for all slaves...");
    for (uint16_t slave_idx = 1; slave_idx <= s_ecat_ctx->slavecount; slave_idx++) {
        const ec_slavet *slave = &s_ecat_ctx->slavelist[slave_idx];

        ESP_LOGI(TAG, "Slave %u process data: outputs=%u bits, inputs=%u bits", slave_idx, slave->Obits, slave->Ibits);

        for (uint8_t sm_idx = 0; sm_idx < EC_MAXSM; sm_idx++) {
            uint8_t sm_type = slave->SMtype[sm_idx];
            if ((sm_type != 3) && (sm_type != 4)) {
                continue;
            }
            const ec_smt *sm = &slave->SM[sm_idx];
            const char *dir = (sm_type == 3) ? "RxPDO (M2S outputs)" : "TxPDO (S2M inputs)";
            ESP_LOGI(TAG, "Slave %u SM%u for %s: address=0x%04x, length=%u, flags=0x%08" PRIx32,
                     slave_idx, sm_idx, dir,
                     etohs(sm->StartAddr), etohs(sm->SMlength), etohl(sm->SMflags));
        }

        for (uint8_t fmmu_idx = 0; fmmu_idx < EC_MAXFMMU; fmmu_idx++) {
            const ec_fmmut *fmmu = &slave->FMMU[fmmu_idx];
            if (!fmmu->FMMUactive) {
                continue;
            }
            ESP_LOGI(TAG, "Slave %u FMMU%u: logical=0x%08" PRIx32 ", length=%u, logical bits=%u..%u, physical=0x%04x.%u, type=%u",
                     slave_idx, fmmu_idx, etohl(fmmu->LogStart),
                     etohs(fmmu->LogLength), fmmu->LogStartbit, fmmu->LogEndbit,
                     etohs(fmmu->PhysStart), fmmu->PhysStartBit, fmmu->FMMUtype);
        }
    }

    ESP_LOGI(TAG, "IOMAP construction completed in PRE-OP!");
}

static esp_err_t example_request_state_op(void)
{
    if (s_ecat_ctx->slavelist[0].state != EC_STATE_SAFE_OP) {
        ESP_LOGE(TAG, "Cannot request OP from state 0x%02x!", s_ecat_ctx->slavelist[0].state);
        return ESP_ERR_INVALID_STATE;
    }

    ESP_LOGI(TAG, "Completing one valid PDO exchange before requesting OP...");
    (void)ecx_send_processdata(s_ecat_ctx);
    int wkc = ecx_receive_processdata(s_ecat_ctx, EC_TIMEOUTRET);

    if (wkc != s_expected_wkc) {
        ESP_LOGE(TAG, "Initial PDO exchange failed: WKC=%d, expected=%d", wkc, s_expected_wkc);
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "Initial PDO exchange in SAFE-OP succeeded!");

    ESP_LOGI(TAG, "Requesting OP while maintaining PDO exchange...");
    s_ecat_ctx->slavelist[0].state = EC_STATE_OPERATIONAL;
    int state_wkc = ecx_writestate(s_ecat_ctx, 0);
    if (state_wkc <= 0) {
        return ESP_FAIL;
    }

    osal_timert deadline;
    osal_timer_start(&deadline, EC_TIMEOUTSTATE);
    while (!osal_timer_is_expired(&deadline)) {
        /* Strict cycle timing is not required here; just keep feeding valid PDOs
           and verify successful communication before each state check. */
        (void)ecx_send_processdata(s_ecat_ctx);
        wkc = ecx_receive_processdata(s_ecat_ctx, EC_TIMEOUTRET);

        if (wkc != s_expected_wkc) {
            ESP_LOGE(TAG, "PDO exchange during OP transition failed: WKC=%d, expected=%d", wkc, s_expected_wkc);
            return ESP_FAIL;
        }

        (void)ecx_readstate(s_ecat_ctx); /* Refresh every individual slave state. */

        bool all_op = true;
        for (uint16_t slave_idx = 1; slave_idx <= s_ecat_ctx->slavecount; slave_idx++) {
            if (s_ecat_ctx->slavelist[slave_idx].state != EC_STATE_OPERATIONAL) {
                all_op = false;
                break;
            }
        }
        if (all_op) {
            ESP_LOGI(TAG, "All slaves reached OP!");
            return ESP_OK;
        }

        (void)osal_usleep(PDO_CYCLE_PERIOD_US);
    }
    ESP_LOGE(TAG, "OP transition failed due to timeout!");
    return ESP_ERR_TIMEOUT;
}

static void example_run_cyclic_pdo(void)
{
    ec_timet cycle_gap;
    osal_timespec_from_usec(PDO_CYCLE_PERIOD_US, &cycle_gap);
    ec_timet cycle_next;
    uint32_t cycle = 0;
    uint32_t fail_cnt = 0;
    uint16_t dout_pattern = UINT16_C(0x0001);
    bool din_inited = false;
    uint16_t din_prev = 0;
    ESP_ERROR_CHECK(
        (EXAMPLE_IO_SLAVE_IDX > 0U) && (EXAMPLE_IO_SLAVE_IDX <= (uint16_t)s_ecat_ctx->slavecount)
        ? ESP_OK : ESP_ERR_NOT_FOUND);
    ec_slavet *io_slave = &s_ecat_ctx->slavelist[EXAMPLE_IO_SLAVE_IDX];
    ESP_ERROR_CHECK(
        (io_slave->outputs != NULL) && (io_slave->Obits >= SLAVE_DOUT_CHANNEL_COUNT) && (io_slave->Ostartbit == 0) &&
        (io_slave->inputs != NULL) && (io_slave->Ibits >= SLAVE_DIN_CHANNEL_COUNT) && (io_slave->Istartbit == 0)
        ? ESP_OK : ESP_ERR_INVALID_STATE);

    ESP_LOGI(TAG, "Cyclic PDO started: period=%u us, expected WKC=%d...", PDO_CYCLE_PERIOD_US, s_expected_wkc);
    ESP_LOGI(TAG, "Slave %u DOUT running light started: DO1 -> DO16...", EXAMPLE_IO_SLAVE_IDX);

    osal_get_monotonic_time(&cycle_next);
    (void)ecx_send_processdata(s_ecat_ctx); /* Prime the receive/send pipeline. */
    while (true) {
        osal_timespecadd(&cycle_next, &cycle_gap, &cycle_next);
        (void)osal_monotonic_sleep(&cycle_next);

        int wkc = ecx_receive_processdata(s_ecat_ctx, EC_TIMEOUTRET);
        cycle++;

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

            /* User-customizable application logic.
               Example behavior: DIN edge logging. */
            uint16_t din_now = (uint16_t)io_slave->inputs[0] | ((uint16_t)io_slave->inputs[1] << 8); /* Byte 0: DIN1..DIN8; Byte 1: DIN9..DIN16. */
            if (!din_inited) {
                ESP_LOGI(TAG, "Slave %u DIN initial value=0x%04x", EXAMPLE_IO_SLAVE_IDX, (unsigned int)din_now);
                din_prev = din_now;
                din_inited = true;
            } else {
                if ((uint16_t)(din_now ^ din_prev) != 0U) {
                    ESP_LOGI(TAG, "Slave %u DIN changed: value=0x%04x", EXAMPLE_IO_SLAVE_IDX, (unsigned int)din_now);
                    din_prev = din_now;
                }
            }

            /* Log WKC status every second. */
            if ((cycle % WKC_LOG_INTERVAL_CYCLES) == 0) {
                ESP_LOGI(TAG, "Cycle %" PRIu32 ": WKC=%d/%d", cycle, wkc, s_expected_wkc);
            }
        }

        /* Cyclically handle mailbox messages through PDO thread. */
        (void)ecx_mbxhandler(s_ecat_ctx, ECAT_GROUP_IDX, MBX_HANDLER_WORK_LIMIT);

        /* User-customizable application logic.
           Example behavior: DOUT running light, move one active DOUT from channel 1 through channel 16. */
        if ((cycle % DOUT_STEP_INTERVAL_CYCLES) == 0U) {
            io_slave->outputs[0] = (uint8_t)(dout_pattern & UINT16_C(0x00ff));
            io_slave->outputs[1] = (uint8_t)(dout_pattern >> 8);

            dout_pattern = (uint16_t)((dout_pattern << 1) & SLAVE_DOUT_ENABLED_MASK);
            if (dout_pattern == 0U) {
                dout_pattern = UINT16_C(0x0001);
            }
        }

        (void)ecx_send_processdata(s_ecat_ctx);
    }
}

/* Non-real-time user application thread.
   Demonstrates blocking SDO access while the PDO thread advances mailbox communication. */
static OSAL_THREAD_FUNC example_app_thread(void *arg)
{
    (void)arg;
    uint32_t succ_cnt = 0;

    ESP_LOGI(TAG, "User application thread started; running CoE/SDO access alongside cyclic PDO...");
    while (true) {
        for (uint16_t slave_idx = 1; slave_idx <= s_ecat_ctx->slavecount; slave_idx++) {
            const ec_slavet *slave = &s_ecat_ctx->slavelist[slave_idx];
            if (!(slave->mbx_proto & ECT_MBXPROT_COE) || !(slave->CoEdetails & ECT_COEDET_SDO)) {
                continue;
            }

            uint8_t error_register = 0;
            esp_err_t err = example_read_od(slave_idx, 0x1001, 0x00, sizeof(error_register), &error_register);
            if (err != ESP_OK) {
                continue; /* The helper has already logged the failure. */
            }
            succ_cnt++;
            ESP_LOGI(TAG, "Concurrent SDO read succeeded: slave=%u, 0x1001:00 Error Register=0x%02x, total successes=%" PRIu32,
                     slave_idx, (unsigned)error_register, succ_cnt);
        }

        (void)osal_usleep(APP_SDO_DELAY_US);
    }
}

static OSAL_THREAD_FUNC_RT example_pdo_thread(void *arg)
{
    (void)arg;

    ec_groupt *group = &s_ecat_ctx->grouplist[ECAT_GROUP_IDX];
    if ((group->outputs != NULL) && (group->Obytes > 0)) {
        memset(group->outputs, 0, group->Obytes);
    }

    ESP_ERROR_CHECK(example_request_state_op());

    int err = osal_thread_create(&s_app_thread, APP_THREAD_STACK_SIZE,
                                 &example_app_thread, NULL);
    ESP_ERROR_CHECK(err == 1 ? ESP_OK : ESP_FAIL);

    example_run_cyclic_pdo();
}

void app_main(void)
{
    /* stage1: Initialize Ethernet and wait for Link-Up. */
    esp_eth_handle_t eth_handle = NULL;
    s_eth_events = xEventGroupCreate();
    ESP_ERROR_CHECK(s_eth_events != NULL ? ESP_OK : ESP_ERR_NO_MEM);

    ESP_ERROR_CHECK(esp_event_loop_create_default());
    ESP_ERROR_CHECK(esp_event_handler_register(
                        ETH_EVENT, ESP_EVENT_ANY_ID, eth_event_handler, NULL));

    ESP_ERROR_CHECK(example_eth_init(&eth_handle));
    ESP_ERROR_CHECK(esp_eth_start(eth_handle));

    /* Wait up to 10 seconds for the physical Ethernet link. */
    EventBits_t bits = xEventGroupWaitBits(s_eth_events, ETH_LINK_UP_BIT,
                                           pdFALSE, pdTRUE, pdMS_TO_TICKS(10000));
    ESP_ERROR_CHECK((bits & ETH_LINK_UP_BIT) != 0 ? ESP_OK : ESP_ERR_TIMEOUT);

    /* stage2: Initialize SOEM over the Ethernet driver. */
    s_ecat_ctx = esp_soem_init(eth_handle);
    ESP_ERROR_CHECK(s_ecat_ctx != NULL ? ESP_OK : ESP_FAIL);
    s_ecat_ctx->manualstatechange = 1; /* Disable SOEM's unchecked PRE-OP/SAFE-OP requests; transitions are requested and verified below. */
    ESP_LOGI(TAG, "IDF-SOEM initialized!");

    /* stage3: Discover and initialize all slaves.
       Assign fixed address, read SII data, config SM for mailbox comm. Request to PRE-OP (uncheck) closed. */
    int slave_cnt = ecx_config_init(s_ecat_ctx);
    ESP_ERROR_CHECK(slave_cnt > 0 ? ESP_OK : ESP_FAIL);
    ESP_LOGI(TAG, "%d EtherCAT slave(s) found", slave_cnt);

    /* Print slave's bring-up info. */
    example_print_slaves_bringup_info();

    /* Request for PRE-OP by hand and confirm it. Slave index zero is SOEM's broadcast entry. */
    ESP_LOGI(TAG, "Manually requesting PRE-OP state transition...");
    ESP_ERROR_CHECK(example_request_state(0, EC_STATE_PRE_OP));
    ESP_LOGI(TAG, "All slaves reached PRE-OP!");

    /* stage4: Validate blocking CoE SDO access in PRE-OP. */
    ESP_ERROR_CHECK(example_validate_coe_sdo());

    /* stage5: Discover PDO assignments and mappings, configure SMs and FMMUs,
       and build the process-data IOmap. Request to SAFE-OP (uncheck) closed. */
    int iomap_size = ecx_config_map_group(s_ecat_ctx, s_iomap, ECAT_GROUP_IDX);
    ESP_ERROR_CHECK(iomap_size > 0 ? ESP_OK : ESP_FAIL);
    ESP_ERROR_CHECK(iomap_size <= (int)sizeof(s_iomap) ? ESP_OK : ESP_ERR_INVALID_SIZE);

    const ec_groupt *group = &s_ecat_ctx->grouplist[ECAT_GROUP_IDX];
    ESP_ERROR_CHECK((group->Obytes + group->Ibytes) > 0 ? ESP_OK : ESP_ERR_NOT_FOUND);
    s_expected_wkc = (group->outputsWKC * 2) + group->inputsWKC; /* LRW WKC: each output write contributes 2, each input read contributes 1. */

    /* Print constructed iomap info. */
    example_print_iomap_info(iomap_size);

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

    /* Request for SAFE-OP by hand and confirm it.
       Entering SAFE-OP makes each slave validate its process-data SM and FMMU configuration. */
    ESP_LOGI(TAG, "Manually requesting SAFE-OP state transition...");
    ESP_ERROR_CHECK(example_request_state(0, EC_STATE_SAFE_OP));
    ESP_LOGI(TAG, "All slaves reached SAFE-OP!");

    /* stage6: Start the PDO RT thread. It owns the OP transition and cyclic network servicing.
       After reaching OP, it starts the non-real-time user application thread. */
    int thread_created = osal_thread_create_rt(&s_pdo_thread, PDO_THREAD_STACK_SIZE,
                                               &example_pdo_thread, NULL);
    ESP_ERROR_CHECK(thread_created == 1 ? ESP_OK : ESP_FAIL);

    /* app_main returns; the PDO and user application threads continue running. */
}
