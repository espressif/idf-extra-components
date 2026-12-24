/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file blemesh_internal.h
 * @brief Internal types, queue messages, and module-private helpers shared by
 *        the blemesh_manager source files.
 *
 * Anything in this header is private to the component; consumers must not
 * include it.
 */

#ifndef __BLEMESH_INTERNAL_H__
#define __BLEMESH_INTERNAL_H__

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "freertos/timers.h"

#include "esp_err.h"

#include "blemesh_manager.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Tunables — defaults overridable via Kconfig ***********************************/

#include "sdkconfig.h"

#define CONFIG_BLEMESH_MGR_PENDING_TABLE_SIZE (CONFIG_BLE_MESH_MAX_PROV_NODES * 2)

/** Period of the stale check on the list of unprovisioned devices. */
#define BLEMESH_UNPROV_TICK_MS 5000

#ifndef CONFIG_BLEMESH_MGR_CFG_STEP_RETRIES
#define CONFIG_BLEMESH_MGR_CFG_STEP_RETRIES 3
#endif

#ifndef CONFIG_BLEMESH_MGR_CFG_STEP_WATCHDOG_MARGIN_S
#define CONFIG_BLEMESH_MGR_CFG_STEP_WATCHDOG_MARGIN_S 5
#endif

/** TX pool entries that background Gets can use, and the full pool size. */
#define BLEMESH_TX_LOW_CAP   (2 * CONFIG_BLEMESH_MGR_MAX_NODES)
#define BLEMESH_TX_POOL_SIZE (BLEMESH_TX_LOW_CAP + CONFIG_BLEMESH_MGR_TX_HIGH_RESERVE)

/* Queue message taxonomy ********************************************************/

typedef enum {
    BLEMESH_MSG_NONE = 0,

    /* Public-API origin */
    BLEMESH_MSG_COMMISSION_ENABLE,    /**< enable_commissioning */
    BLEMESH_MSG_COMMISSION_TIMEOUT,   /**< auto-close fired */
    BLEMESH_MSG_REMOVE_NODE,
    BLEMESH_MSG_SET_STATE,
    BLEMESH_MSG_GET_STATE,
    BLEMESH_MSG_VENDOR_SEND,
    BLEMESH_MSG_REQUEST_SYNC,         /**< blemesh_manager_request_sync */
    BLEMESH_MSG_APPROVAL_MODE,        /**< blemesh_manager_set_manual_approval */
    BLEMESH_MSG_UNPROV_GONE,          /**< blemesh_manager_reject */
    BLEMESH_MSG_START_SYNC,           /**< replay restored nodes + seed initial sync */
    BLEMESH_MSG_STOP,
    BLEMESH_MSG_RESET_ALL,            /**< blemesh_manager_reset: remove every node with a Node Reset */

    /* Stack-callback origin */
    BLEMESH_MSG_PROV_EVT,             /**< provisioning state machine event */
    BLEMESH_MSG_CFG_EVT,              /**< Config Client reply */
    BLEMESH_MSG_RX_STATUS,            /**< Client-model Status arrival */
    BLEMESH_MSG_RX_HEARTBEAT,         /**< Heartbeat arrival */
    BLEMESH_MSG_GET_DONE,             /**< acknowledged Get completed, timed out or failed */
    BLEMESH_MSG_UNPROV_FOUND,         /**< beacon from a device new to the unprovisioned list */

    /* Timer origin */
    BLEMESH_MSG_PROV_WAIT_TIMEOUT,    /**< queued device opened no link in time */
    BLEMESH_MSG_UNPROV_TICK,          /**< stale check of the unprovisioned list */
    BLEMESH_MSG_DEADLINE_TICK,        /**< shared deadline timer fired */
} blemesh_msg_kind_t;

/** Generic queue message — payload union sized to the largest variant. */
typedef struct {
    blemesh_msg_kind_t kind;
    union {
        struct {
            bool     enable;
            uint32_t window_seconds;
        } commission;
        struct {
            blemesh_addr_t addr;
        } remove_node;
        struct {
            blemesh_addr_t        addr;
            blemesh_state_value_t val;
            uint32_t              transition_ms;
        } set_state;
        struct {
            blemesh_addr_t     addr;
            blemesh_state_id_t state;
        } get_state;
        struct {
            blemesh_addr_t            addr;
            blemesh_device_profile_t  profile;
        } request_sync;
        struct {
            blemesh_addr_t addr;
            uint16_t       company_id;
            uint32_t       opcode;
            size_t         len;
            uint8_t       *data;       /**< malloc'd; freed by task */
        } vendor;
        struct {
            blemesh_addr_t addr;
            int            event;      /**< stack-defined event id */
            uint8_t        uuid[16];
        } prov;
        struct {
            blemesh_addr_t addr;
            uint32_t       opcode;
            int            status;
            uint16_t       elem_addr;  /**< MODEL_APP/PUB_STATUS echo; disambiguates stale replies */
            uint16_t       model_id;   /**< MODEL_APP/PUB_STATUS echo; disambiguates stale replies */
            size_t         len;        /**< for COMPOSITION_DATA_STATUS payload */
            uint8_t       *data;       /**< malloc'd; freed by task */
        } cfg;
        struct {
            blemesh_addr_t addr;
            uint32_t       opcode;
            size_t         len;
            uint8_t       *data;       /**< malloc'd; freed by task */
        } rx_status;
        struct {
            blemesh_addr_t addr;
            uint8_t        rssi;
        } heartbeat;
        struct {
            uint32_t gen;              /**< prov_wait_gen when the timer was armed */
        } prov_wait;
        struct {
            blemesh_addr_t dst;
            uint32_t       opcode;     /**< opcode of the Get */
            int            error;      /**< stack error_code; 0 on a Status or a timeout */
        } get_done;
        struct {
            uint8_t uuid[16];
        } unprov;
    } u;
} blemesh_msg_t;

/* Node directory entry **********************************************************/

typedef struct {
    bool                used;
    blemesh_node_info_t info;            /**< info.reachability is the live state */
    uint64_t            last_seen_ms;    /**< last message, or the start of the tracking */
    uint8_t             heartbeats_since_read;
    uint32_t            provisioned_ts_ms;
} blemesh_node_entry_t;

/* Pending-confirmation entry ****************************************************/

typedef enum {
    BLEMESH_PENDING_KIND_SET = 0,
    BLEMESH_PENDING_KIND_GET,
} blemesh_pending_kind_t;

typedef struct {
    bool                   used;
    blemesh_addr_t         addr;
    blemesh_state_id_t     state_id;
    uint64_t               deadline_ms;  /**< UINT64_MAX until the TX layer sends the message */
    uint64_t               timeout_ms;
    uint8_t                retries_left;
    blemesh_pending_kind_t kind;
    blemesh_state_value_t  last_value;   /**< last requested value (for retry / rollback context) */
} blemesh_pending_entry_t;

/* Module-shared context *********************************************************/

typedef struct {
    bool                                  initialized;
    bool                                  started;
    bool                                  commissioning_open;  /**< true between enable_commissioning(true) and (false) */
    volatile bool                         provisioning_busy;   /**< true from add_unprov_dev until configurator finishes */
    /* Written only by the BTC task; the manager task reads them while provisioning_busy is true. */
    volatile uint32_t                     prov_wait_gen;       /**< non-zero while waiting for PROV_LINK_OPEN_EVT */
    uint8_t                               prov_wait_uuid[16];  /**< UUID of the device queued in the stack */
    volatile bool                         manual_approval;     /**< a beacon provisions only an approved device */
    blemesh_manager_config_t              cfg;
    blemesh_manager_callbacks_t           cb;
    blemesh_manager_models_t              models;

    TaskHandle_t                          task;
    QueueHandle_t                         queue;

    /* FreeRTOS software timers */
    TimerHandle_t                         commission_timer;   /**< one-shot */
    TimerHandle_t                         prov_wait_timer;    /**< one-shot; limits the wait for a link to open */
    TimerHandle_t                         unprov_timer;       /**< auto-reload while the window is open or an approved device waits; stale check */
    TimerHandle_t                         deadline_timer;     /**< one-shot, armed to the earliest entry of the deadline list */
    SemaphoreHandle_t                     reset_idle;         /**< given when no Node Reset is in progress, after a request */

    /* Node directory (volatile) */
    blemesh_node_entry_t                  nodes[CONFIG_BLEMESH_MGR_MAX_NODES];

    /* Pending confirmations */
    blemesh_pending_entry_t               pending[CONFIG_BLEMESH_MGR_PENDING_TABLE_SIZE];
} blemesh_ctx_t;

extern blemesh_ctx_t g_blemesh_ctx;

/* Helpers ***********************************************************************/

/** Post a message to the manager task. Non-blocking; returns ESP_FAIL on full queue. */
esp_err_t blemesh_post(const blemesh_msg_t *msg);

/**
 * Free the heap payload a message carries, if any. Single source of truth for
 * the msg-kind -> owning union member mapping. Call on a message that never
 * reached the task (blemesh_post failed), and on the task side once a message
 * is consumed. Safe on messages with no payload.
 */
void blemesh_free_msg(const blemesh_msg_t *msg);

/**
 * @brief SIG server model id whose presence makes an element a standalone
 *        logical element for the given profile, or 0 when the profile maps to
 *        a single logical element at the primary element regardless of layout
 *        (vendor/unknown, or level-only dimmables).
 *
 * Composite-light secondary elements carry *different* model ids (CTL
 * Temperature, HSL Hue/Saturation), so matching on the primary model id alone
 * naturally excludes channel elements. See blemesh_node_info_t.logical_elem_offset.
 */
uint16_t blemesh_primary_model_for_profile(blemesh_device_profile_t profile);

/**
 * @brief Derive the logical-element offset list from raw Composition Data
 *        Page 0 by collecting elements that bear the profile's primary model.
 *
 * Falls back to a single logical element at offset 0 when the primary model is
 * not found (or the profile has none). @p offsets must hold at least
 * BLEMESH_MAX_LOGICAL_ELEMS_PER_NODE entries; @p count is set to >= 1.
 */
void blemesh_comp_logical_elem_offsets(const uint8_t *comp_data, size_t comp_len,
                                       blemesh_device_profile_t profile,
                                       uint8_t *offsets, uint8_t *count);

/**
 * @brief Element offset of the Light CTL Temperature Server in raw Composition
 *        Data Page 0, or 0 if the node has none. See
 *        blemesh_node_info_t.ctl_temp_offset.
 */
uint8_t blemesh_comp_ctl_temp_offset(const uint8_t *comp_data, size_t comp_len);

/**
 * @brief Element offsets of the Light HSL Hue / Saturation Servers in raw
 *        Composition Data Page 0, each 0 if absent. See
 *        blemesh_node_info_t.hsl_hue_offset / hsl_sat_offset.
 */
void blemesh_comp_hsl_offsets(const uint8_t *comp_data, size_t comp_len,
                              uint8_t *hue_off, uint8_t *sat_off);

/**
 * @brief CID, PID and VID from the header of raw Composition Data Page 0.
 * @note Gives 0xFFFF, 0 and 0 when the data is shorter than the header.
 */
void blemesh_comp_ids(const uint8_t *comp_data, size_t comp_len,
                      uint16_t *cid, uint16_t *pid, uint16_t *vid);

/** Current monotonic time in milliseconds. */
uint64_t blemesh_now_ms(void);
/** @brief Replace each 0 that selects a default, then check the ranges. */
esp_err_t blemesh_config_resolve(blemesh_manager_config_t *cfg);

/* Subsystem entry points (called only from the task) ****************************/

void blemesh_task_main(void *arg);
void blemesh_handle_message(const blemesh_msg_t *msg);

/* Node directory */
void blemesh_dir_clear(void);
blemesh_node_entry_t *blemesh_dir_find(blemesh_addr_t addr);
/** Resolve any element address to its owning node (primary <= addr < primary+element_count). */
blemesh_node_entry_t *blemesh_dir_find_by_element(blemesh_addr_t addr);
blemesh_node_entry_t *blemesh_dir_insert(const blemesh_node_info_t *info);
esp_err_t blemesh_dir_remove(blemesh_addr_t addr);
size_t blemesh_dir_count(void);
void blemesh_dir_snapshot(blemesh_node_info_t *out, size_t *count);

/* Deadline list — one shared timer; call set, cancel and on_tick from the manager task */
typedef enum {
    BLEMESH_DL_PENDING,
    BLEMESH_DL_CFG_RETRY,
    BLEMESH_DL_RESET,
    BLEMESH_DL_TX,
    BLEMESH_DL_HEARTBEAT,
} blemesh_dl_owner_t;

esp_err_t blemesh_deadline_init(void);
void blemesh_deadline_deinit(void);
/** @brief Add or move the deadline of (@p owner, @p key) to @p at_ms, in blemesh_now_ms() time. */
void blemesh_deadline_set(blemesh_dl_owner_t owner, uint32_t key, uint64_t at_ms);
void blemesh_deadline_cancel(blemesh_dl_owner_t owner, uint32_t key);
/** @brief Remove each expired entry, then call its owner. */
void blemesh_deadline_on_tick(void);

/* Pending confirmation */
void blemesh_pending_init(void);
void blemesh_pending_upsert(blemesh_addr_t addr,
                            blemesh_state_id_t state_id,
                            const blemesh_state_value_t *val,
                            uint64_t timeout_ms,
                            uint8_t retries);
void blemesh_pending_clear(blemesh_addr_t addr, blemesh_state_id_t state_id);
/**
 * @brief Clear the entry that @p val confirms.
 * @param target final value of a transition in the same Status, or NULL.
 */
void blemesh_pending_on_status(blemesh_addr_t addr, const blemesh_state_value_t *val,
                               const blemesh_state_value_t *target);
/** @brief Clear a sent entry when its Status reports a transition but no target. */
void blemesh_pending_on_transition(blemesh_addr_t addr, blemesh_state_id_t state_id);
void blemesh_pending_clear_all_for(blemesh_addr_t addr);
void blemesh_pending_on_tick(void);
void blemesh_pending_rearm(void);
/** @brief Start the confirm deadline of (@p addr, @p state_id) now that its message is sent. */
void blemesh_pending_on_sent(blemesh_addr_t addr, blemesh_state_id_t state_id);
/** @brief Drop the entry and fire on_set_failed, because the Set could not be sent. */
void blemesh_pending_on_send_failed(blemesh_addr_t addr, blemesh_state_id_t state_id);

/* Heartbeat tracker */
void blemesh_heartbeat_start(void);
void blemesh_heartbeat_stop(void);
void blemesh_heartbeat_on_packet(blemesh_addr_t addr);
/** @brief Start the silence time of a node; reports nothing. */
void blemesh_heartbeat_track(blemesh_node_entry_t *e);
/** @brief As on_packet(), and reads the states of the node at each Nth heartbeat. */
void blemesh_heartbeat_on_heartbeat(blemesh_addr_t addr);
void blemesh_heartbeat_on_deadline(void);
/** @brief Silence after which a node is unreachable. */
uint64_t blemesh_heartbeat_timeout_ms(void);
/** @brief Set the node to BLEMESH_REACH_UNKNOWN and restart its silence time; reports nothing. */
void blemesh_heartbeat_forget(blemesh_node_entry_t *e);

/* Initial-state sync — background Gets after a node is provisioned or restored */
void blemesh_initial_sync_enqueue(blemesh_addr_t addr,
                                  blemesh_device_profile_t profile);

/* TX layer — every outbound message; call it only from the manager task, except clear_all */
typedef enum {
    BLEMESH_TX_HIGH = 0,  /**< user messages, Set retries, configurator, Node Reset */
    BLEMESH_TX_LOW,       /**< initial sync and heartbeat re-sync */
} blemesh_tx_prio_t;

esp_err_t blemesh_tx_init(void);
/** @brief Drop every message, the ones in flight included. */
void blemesh_tx_clear_all(void);
/** @brief Drop the queued messages to the elements [@p addr, @p addr + @p count). */
void blemesh_tx_clear_for(blemesh_addr_t addr, uint8_t count);
/** @brief Queue a Set; it overwrites a queued Set for the same address and state. */
esp_err_t blemesh_tx_set(blemesh_addr_t addr, const blemesh_state_value_t *val, uint32_t transition_ms);
/** @brief Queue a Get; a duplicate only raises the priority of the queued one. */
esp_err_t blemesh_tx_get(blemesh_addr_t addr, blemesh_state_id_t state_id, blemesh_tx_prio_t prio);
/** @brief Queue a vendor message; the layer keeps a copy of @p data. */
esp_err_t blemesh_tx_vendor(blemesh_addr_t addr, uint16_t company_id, uint32_t opcode,
                            const uint8_t *data, size_t len);
/** @brief Queue the staged configurator step; a queued step is replaced. */
esp_err_t blemesh_tx_cfg(blemesh_addr_t dst, uint32_t opcode, uint32_t timeout_ms);
/** @brief Queue a Node Reset to @p addr. */
esp_err_t blemesh_tx_reset(blemesh_addr_t addr, uint32_t timeout_ms);
/** @brief Drop the queued configurator step. */
void blemesh_tx_drop_cfg(void);
/** @brief Complete the message in flight to @p dst; false when the event must not reach its sender. */
bool blemesh_tx_on_complete(blemesh_addr_t dst, uint32_t opcode, int status);
/** @brief Handle a TX deadline: the pacer when @p key is 0, else the back-stop of DST @p key. */
void blemesh_tx_on_deadline(uint32_t key);

/* Profile store — NVS copy of profiles refined after Composition Data */
esp_err_t blemesh_profile_store_set(blemesh_addr_t addr, blemesh_device_profile_t profile);
/** @brief ESP_ERR_NVS_NOT_FOUND when no profile is stored for @p addr. */
esp_err_t blemesh_profile_store_get(blemesh_addr_t addr, blemesh_device_profile_t *profile);
void blemesh_profile_store_erase(blemesh_addr_t addr);
esp_err_t blemesh_profile_store_erase_all(void);

/** @brief True for the profiles that a Sensor Descriptor Get gives. */
bool blemesh_profile_is_sensor(blemesh_device_profile_t profile);
/** @brief Profile from a Sensor Descriptor Status payload; BLEMESH_DEV_SENSOR when no property is known. */
blemesh_device_profile_t blemesh_profile_from_sensor_descriptors(const uint8_t *data, size_t len);

/* Provisioning state machine */
esp_err_t blemesh_provisioner_init(void);
/** Post-`esp_ble_mesh_init` hook: enables heartbeat reception. Must be
 *  called only after `esp_ble_mesh_init` has brought up the BTC task. */
esp_err_t blemesh_provisioner_enable_heartbeat_rx(void);
esp_err_t blemesh_provisioner_set_enabled(bool enable);
void blemesh_provisioner_on_event(const blemesh_msg_t *msg);
void blemesh_provisioner_on_wait_timeout(const blemesh_msg_t *msg);

/* Unprovisioned devices that wait for approval (manual approval mode) */
esp_err_t blemesh_unprov_init(void);
/** BTC task: record a beacon. True when it claims provisioning_busy for an approved device. */
bool blemesh_unprov_on_beacon(const uint8_t uuid[16], const uint8_t addr[6], uint8_t addr_type,
                              uint16_t oob_info, int8_t rssi);
esp_err_t blemesh_unprov_approve(const uint8_t uuid[16]);
esp_err_t blemesh_unprov_reject(const uint8_t uuid[16]);
void blemesh_unprov_snapshot(blemesh_unprov_device_t *out, size_t *count);
void blemesh_unprov_on_found(const blemesh_msg_t *msg);
void blemesh_unprov_on_gone(const blemesh_msg_t *msg);
void blemesh_unprov_on_tick(void);
/** Drop @p uuid from the list, such as after provisioning completes. */
void blemesh_unprov_remove(const uint8_t uuid[16]);
/** Window close: drop the entries that are not approved, and the rejected UUIDs. */
void blemesh_unprov_close(void);
/** Drop every entry, rejected ones included, and fire on_unprov_gone for the listed ones. */
void blemesh_unprov_clear(void);

/* Node Reset — keeps the device key until the node confirms the reset */
esp_err_t blemesh_node_reset_init(void);
/** @brief Send Node Reset and delete the node from the stack when it answers or the retries run out. */
void blemesh_node_reset_start(blemesh_addr_t addr);
/** @brief Handle a Config Client event; false when it is not a Node Reset event. */
bool blemesh_node_reset_on_cfg(const blemesh_msg_t *msg);
void blemesh_node_reset_on_tick(void);
/** @brief TX layer: send the Node Reset to @p addr; ESP_ERR_NOT_FOUND when its reset has ended. */
esp_err_t blemesh_node_reset_tx_send(blemesh_addr_t addr);
/** @brief Start a factory reset of @p count nodes: short tries and one total deadline. */
void blemesh_node_reset_begin_all(size_t count);
/** @brief Any task: true while @p uuid belongs to a node with a Node Reset in progress. */
bool blemesh_node_reset_blocks_uuid(const uint8_t uuid[16]);
/** @brief Drop the Node Reset and the NVS mark of @p addr without a delete, because the stack gave the address to a new node. */
void blemesh_node_reset_cancel(blemesh_addr_t addr);
/** @brief True when NVS marks @p addr as removed, with its Node Reset not yet finished. */
bool blemesh_node_reset_is_marked(blemesh_addr_t addr);
/** @brief Start a Node Reset for each stack node that NVS marks; call it after the models are registered. */
void blemesh_node_reset_resume(void);
/** @brief Forget every Node Reset in progress; the next start resumes the ones still marked in NVS. */
void blemesh_node_reset_clear_all(bool erase_marks);
/** @brief Give reset_idle once no Node Reset is in progress, now or when the last one ends. */
void blemesh_node_reset_signal_when_idle(void);
/** @brief Caller task: clear an old reset_idle give and the old end time; call before RESET_ALL is posted. */
void blemesh_node_reset_prepare_wait(void);
/** @brief Caller task: wait for reset_idle until the last Node Reset of RESET_ALL ends; false on timeout. */
bool blemesh_node_reset_wait_idle(void);

/* Configurator */
esp_err_t blemesh_configurator_init(void);
void blemesh_configurator_start(blemesh_addr_t addr, const uint8_t uuid[16]);
void blemesh_configurator_on_reply(const blemesh_msg_t *msg);
/** @brief TX layer: send the staged step; ESP_ERR_NOT_FOUND when no step to @p dst with @p opcode is staged. */
esp_err_t blemesh_configurator_tx_send(blemesh_addr_t dst, uint32_t opcode);
/** @brief True for a BIND or PUB Status of another model than the current one; it must not end the step. */
bool blemesh_configurator_is_stale_status(const blemesh_msg_t *msg);
/** @brief Drop the queued nodes; the node in configuration stays. */
void blemesh_configurator_clear_queue(void);
/** @brief Queue the staged step again after the TX pool was full. */
void blemesh_configurator_on_retry(void);
bool blemesh_configurator_busy(void);
/** @brief Drop @p addr from the queue, and abort its configuration if it runs now. */
void blemesh_configurator_cancel(blemesh_addr_t addr);

/* Publication RX */
esp_err_t blemesh_publication_rx_init(void);
void blemesh_publication_rx_dispatch(const blemesh_msg_t *msg);

/* Outbound dispatcher */
esp_err_t blemesh_dispatcher_init(void);
esp_err_t blemesh_dispatcher_send_set(blemesh_addr_t addr,
                                      const blemesh_state_value_t *val,
                                      uint32_t transition_ms);
/** @brief Destination element and opcode of a Get; returns 0 when the node has no such element. */
blemesh_addr_t blemesh_dispatcher_get_target(blemesh_addr_t addr, blemesh_state_id_t state_id,
                                             uint32_t *opcode);
esp_err_t blemesh_dispatcher_send_get(blemesh_addr_t addr,
                                      blemesh_state_id_t state_id);
esp_err_t blemesh_dispatcher_send_vendor(blemesh_addr_t addr,
                                         uint16_t company_id,
                                         uint32_t opcode,
                                         const uint8_t *data,
                                         size_t len);

#ifdef __cplusplus
}
#endif

#endif /* __BLEMESH_INTERNAL_H__ */
