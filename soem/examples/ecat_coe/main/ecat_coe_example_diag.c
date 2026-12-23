/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>

#include "esp_log.h"
#include "sdkconfig.h"

#include "ecat_coe_example_diag.h"

static const char *TAG = "ecat_coe_diag";

void example_diag_print_slaves_bringup_info(ecx_contextt *ctx)
{
    ESP_LOGI(TAG, "Printing bring-up information for all slaves...");

    for (uint16_t slave_idx = 1; slave_idx <= ctx->slavecount; slave_idx++) {
        const ec_slavet *slave = &ctx->slavelist[slave_idx];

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

        bool has_sii_general = ecx_siifind(ctx, slave_idx, ECT_SII_GENERAL) > 0;
        ESP_LOGI(TAG, "SII General category 30: %s", has_sii_general ? "present" : "not present");
        if (has_sii_general) {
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
        bool has_sii_sm = ecx_siifind(ctx, slave_idx, ECT_SII_SM) > 0;
        ESP_LOGI(TAG, "SII SyncManager category 41: %s", has_sii_sm ? "present" : "not present");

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

/* Drain and log SOEM protocol errors queued by failed mailbox/CoE operations.
   Cyclic PDO WKC mismatches do not necessarily create entries in this queue. */
static void log_soem_errors(ecx_contextt *ctx)
{
    while (ctx->ecaterror) {
        const char *error = ecx_elist2string(ctx);
        if (error[0] == '\0') {
            break;
        }
        ESP_LOGE(TAG, "SOEM: %s", error);
    }
}

/* Read a fixed-size OD entry through normal SDO upload.
   Notes:
   - size specifies the expected entry size; returns ESP_ERR_INVALID_SIZE if mismatch.
   - out_data contains raw EtherCAT byte order; the caller must apply etohs(), etohl(), or etohll(). */
static esp_err_t read_od_entry(ecx_contextt *ctx, uint16_t slave_idx, uint16_t od_idx,
                               uint8_t od_subidx, int size, void *out_data)
{
    int size_ret = size;
    int wkc = ecx_SDOread(ctx, slave_idx, od_idx, od_subidx,
                          FALSE, &size_ret, out_data, EC_TIMEOUTRXM);
    if (wkc <= 0) {
        ESP_LOGE(TAG, "Slave %u: SDO 0x%04x:%02x read failed, WKC=%d", slave_idx, od_idx, od_subidx, wkc);
        log_soem_errors(ctx);
        return ESP_FAIL;
    }
    if (size_ret != size) {
        ESP_LOGE(TAG, "Slave %u: SDO 0x%04x:%02x returned size=%d, expected=%d", slave_idx, od_idx, od_subidx, size_ret, size);
        return ESP_ERR_INVALID_SIZE;
    }
    return ESP_OK;
}

/* Enumerate and log a slave's OD object indexes through SDO Info.
   Notes:
   - ec_ODlistt is allocated on the heap because it is too large for a normal task stack.
   - The number of logged indexes is limited by the example configuration. */
static esp_err_t enumerate_od_list(ecx_contextt *ctx, uint16_t slave_idx)
{
    /* ec_ODlistt is too large for a normal FreeRTOS task stack. */
    ec_ODlistt *od_list = calloc(1, sizeof(*od_list));
    if (od_list == NULL) {
        return ESP_ERR_NO_MEM;
    }

    int wkc = ecx_readODlist(ctx, slave_idx, od_list);
    if ((wkc <= 0) || (od_list->Entries == 0)) {
        ESP_LOGE(TAG, "Slave %u: OD enumeration failed, WKC=%d, objects=%u", slave_idx, wkc, od_list->Entries);
        log_soem_errors(ctx);
        free(od_list);
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "Slave %u: SDO Info found %u OD objects", slave_idx, od_list->Entries);

    uint16_t logged_obj_cnt = od_list->Entries;
    if (logged_obj_cnt > CONFIG_EXAMPLE_MAX_LOGGED_OD_OBJECTS) {
        logged_obj_cnt = CONFIG_EXAMPLE_MAX_LOGGED_OD_OBJECTS;
        ESP_LOGI(TAG,
                 "Slave %u: printing only the first %u OD objects; "
                 "%u additional objects are omitted from the log to avoid excessive output",
                 slave_idx, (unsigned)logged_obj_cnt, (unsigned)(od_list->Entries - logged_obj_cnt));
    }

    for (uint16_t obj_idx = 0; obj_idx < logged_obj_cnt; obj_idx++) {
        ESP_LOGI(TAG, "Slave %u: OD[%u]=0x%04x", slave_idx, obj_idx, od_list->Index[obj_idx]);
    }

    free(od_list);
    return ESP_OK;
}

esp_err_t example_diag_validate_coe_sdo(ecx_contextt *ctx)
{
    ESP_LOGI(TAG, "Validating CoE SDO access...");
    bool has_sdo_slave = false;
    for (uint16_t slave_idx = 1; slave_idx <= ctx->slavecount; slave_idx++) {
        const ec_slavet *slave = &ctx->slavelist[slave_idx];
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
            err = enumerate_od_list(ctx, slave_idx);
            if (err != ESP_OK) {
                return err;
            }
        } else {
            ESP_LOGI(TAG, "Slave %u does not advertise SDO Info; skipping OD enumeration", slave_idx);
        }

        ESP_LOGI(TAG, "Slave %u: reading mandatory OD entries through normal SDO upload...", slave_idx);
        uint32_t device_type = 0;
        err = read_od_entry(ctx, slave_idx, 0x1000, 0x00, sizeof(device_type), &device_type);
        if (err != ESP_OK) {
            return err;
        }
        device_type = etohl(device_type);
        ESP_LOGI(TAG, "Slave %u: SDO 0x1000:00 Device Type=0x%08" PRIx32, slave_idx, device_type);

        uint32_t product_code = 0;
        err = read_od_entry(ctx, slave_idx, 0x1018, 0x02, sizeof(product_code), &product_code);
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

void example_diag_print_iomap_info(ecx_contextt *ctx, uint8_t group_idx, int iomap_size)
{
    ESP_LOGI(TAG, "Printing the constructed IOmap information...");

    const ec_groupt *group = &ctx->grouplist[group_idx];
    int expected_wkc = (group->outputsWKC * 2) + group->inputsWKC;
    ESP_LOGI(TAG,
             "Group %u IOmap: total=%d, outputs=%" PRIu32 ", inputs=%" PRIu32 ", mailbox status=%" PRId32 ", expected WKC=%d",
             group_idx, iomap_size, group->Obytes, group->Ibytes, (int32_t)group->mbxstatuslength, expected_wkc);

    ESP_LOGI(TAG, "Printing configured SM & FMMU for process data communication for all slaves...");
    for (uint16_t slave_idx = 1; slave_idx <= ctx->slavecount; slave_idx++) {
        const ec_slavet *slave = &ctx->slavelist[slave_idx];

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

    ESP_LOGI(TAG, "IOmap construction completed in PRE-OP!");
}
