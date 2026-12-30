/*
 * SPDX-FileCopyrightText: 2019-2025 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <sdkconfig.h>

#include <string.h>
#include <sys/param.h>

#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

#include <stdlib.h>
#include <json_generator.h>

#include <esp_log.h>
#include <esp_err.h>
#include <esp_wifi.h>
#include <esp_timer.h>

#include <protocomm.h>
#include <protocomm_security0.h>
#include <protocomm_security1.h>
#include <protocomm_security2.h>

#include "network_provisioning_priv.h"

#ifdef CONFIG_NETWORK_PROV_NETWORK_TYPE_THREAD
#include <esp_openthread_lock.h>
#include <esp_openthread.h>
#include <openthread/thread.h>
#endif // CONFIG_NETWORK_PROV_NETWORK_TYPE_THREAD

#define NETWORK_PROV_MGR_VERSION      "netprov-v1.2"
#define WIFI_PROV_STORAGE_BIT       BIT0
#define WIFI_PROV_SETTING_BIT       BIT1
#define MAX_SCAN_RESULTS           CONFIG_NETWORK_PROV_SCAN_MAX_ENTRIES

#define ACQUIRE_LOCK(mux)     assert(xSemaphoreTake(mux, portMAX_DELAY) == pdTRUE)
#define RELEASE_LOCK(mux)     assert(xSemaphoreGive(mux) == pdTRUE)

static const char *TAG = "network_prov_mgr";

ESP_EVENT_DEFINE_BASE(NETWORK_PROV_EVENT);
ESP_EVENT_DEFINE_BASE(NETWORK_PROV_MGR_PVT_EVENT);

typedef enum {
    NETWORK_PROV_STATE_IDLE,
    NETWORK_PROV_STATE_STARTING,
    NETWORK_PROV_STATE_STARTED,
#ifdef CONFIG_NETWORK_PROV_NETWORK_TYPE_WIFI
    NETWORK_PROV_STATE_CRED_RECV,
#endif // CONFIG_NETWORK_PROV_NETWORK_TYPE_WIFI
#ifdef CONFIG_NETWORK_PROV_NETWORK_TYPE_THREAD
    NETWORK_PROV_STATE_DATASET_RECV,
#endif // CONFIG_NETWORK_PROV_NETWORK_TYPE_THREAD
    NETWORK_PROV_STATE_FAIL,
    NETWORK_PROV_STATE_SUCCESS,
    NETWORK_PROV_STATE_STOPPING
} network_prov_mgr_state_t;

typedef enum {
    NETWORK_PROV_MGR_STOP,
} network_prov_mgr_pvt_event_t;

/**
 * @brief  Structure for storing capabilities supported by
 *         the provisioning service
 */
struct network_prov_capabilities {
    /* Security 0 is used */
    bool no_sec;

    /* Proof of Possession is not required for establishing session */
    bool no_pop;

    /* Provisioning doesn't stop on it's own after receiving Wi-Fi credentials or
     * Thread dataset instead application has to explicitly call
     * network_prov_mgr_stop_provisioning() */
    bool no_auto_stop;
};

/**
 * @brief  Structure for storing miscellaneous information about
 *         provisioning service that will be conveyed to clients
 */
struct network_prov_info {
    const char *version;
    struct network_prov_capabilities capabilities;
};

/**
 * @brief  Context data for provisioning manager
 */
/* Application information registered through network_prov_mgr_set_app_info(),
 * kept until the version string is generated when the service starts */
struct app_info_entry {
    char *label;
    char *version;
    char **capabilities;
    size_t total_capabilities;
    struct app_info_entry *next;
};

struct network_prov_mgr_ctx {
    /* Provisioning manager configuration */
    network_prov_mgr_config_t mgr_config;

    /* State of the provisioning service */
    network_prov_mgr_state_t prov_state;

    /* Provisioning scheme configuration */
    void *prov_scheme_config;

    /* Protocomm handle (active while the BLE transport is running) */
    protocomm_t *pc;

    /* In SESSION_ONLY mode, when provisioning stops (auto-stop, done(),
     * stop_provisioning()), the transport is kept alive for application reuse
     * of the protocomm session. The pc handle is moved here; only deinit()
     * stops it. */
    protocomm_t *session_pc;

    /* True when provisioning endpoints (prov-config, prov-scan, prov-ctrl)
     * and the state machine are active. Always true in FULL mode; set by
     * network_prov_mgr_enable_provisioning() in SESSION_ONLY mode. */
    bool prov_endpoints_enabled;

    /* Type of security to use with protocomm */
    int security;

    /* Pointer to security params */
    const void *protocomm_sec_params;

    /* Handle for Provisioning Auto Stop timer */
    esp_timer_handle_t autostop_timer;

    /* Handle for delayed cleanup timer */
    esp_timer_handle_t cleanup_delay_timer;

    /* Protocomm handlers for network configuration endpoint */
    network_prov_config_handlers_t *network_prov_handlers;

    /* Protocomm handlers for network scan endpoint */
    network_prov_scan_handlers_t *network_scan_handlers;

    /* Protocomm handlers for network ctrl endpoint */
    network_ctrl_handlers_t *network_ctrl_handlers;

    /* Count of used endpoint UUIDs */
    unsigned int endpoint_uuid_used;

    /* Provisioning service information */
    struct network_prov_info mgr_info;

    /* Application related information, one entry per label */
    struct app_info_entry *app_info;

    /* Delay after which resources will be cleaned up asynchronously
     * upon execution of network_prov_mgr_stop_provisioning() */
    uint32_t cleanup_delay;
    /* Task currently delivering async NETWORK_PROV_END notifications while
     * prov_state remains STOPPING, plus a stack flag cleared on normal return
     * and set if that same task invokes network_prov_mgr_deinit() reentrantly. */
    TaskHandle_t end_notify_task;
    bool *end_notify_deinit;
    /* Scan status */
    bool scanning;
#ifdef CONFIG_NETWORK_PROV_NETWORK_TYPE_WIFI
    /* Handle for delayed wifi connection timer */
    esp_timer_handle_t wifi_connect_timer;

    /* State of Wi-Fi Station */
    network_prov_wifi_sta_state_t wifi_state;

    /* Code for Wi-Fi station disconnection (if disconnected) */
    network_prov_wifi_sta_fail_reason_t wifi_disconnect_reason;

    /* Wi-Fi scan parameters and state variables */
    uint8_t channels_per_group;
    uint16_t curr_channel;
    uint16_t ap_list_len[14];   // 14 entries corresponding to each channel
    wifi_ap_record_t *ap_list[14];
    wifi_ap_record_t *ap_list_sorted[MAX_SCAN_RESULTS];
    wifi_scan_config_t scan_cfg;

    /* Total number of attempts done for connecting to Wi-Fi */
    uint32_t connection_attempts_completed;
#endif // CONFIG_NETWORK_PROV_NETWORK_TYPE_WIFI

#ifdef CONFIG_NETWORK_PROV_NETWORK_TYPE_THREAD
    /* Handle for Thread attaching timeout timer */
    esp_timer_handle_t thread_timeout_timer;

    /* State of Thread */
    network_prov_thread_state_t thread_state;

    /* Code for Thread detached (if detached) */
    network_prov_thread_fail_reason_t thread_detached_reason;

    /* Thread scan parameters and state variables */
    uint16_t scan_result_count;
    otActiveScanResult *scan_result[MAX_SCAN_RESULTS];
#endif // CONFIG_NETWORK_PROV_NETWORK_TYPE_THREAD
};

/* Mutex to lock/unlock access to provisioning singleton
 * context data. This is allocated only once on first init
 * and never deleted as network_prov_mgr is a singleton */
static SemaphoreHandle_t prov_ctx_lock = NULL;

/* Mode from the last network_prov_mgr_init() call.  Kept alive across deinit so
 * that event handlers (e.g. NETWORK_PROV_DEINIT) can still query the mode after
 * prov_ctx has been freed. */
static network_prov_mode_t s_mgr_mode = NETWORK_PROV_MODE_FULL;

/* Pointer to provisioning context data */
static struct network_prov_mgr_ctx *prov_ctx;

/* In SESSION_ONLY mode, any non-blocking stop (auto-stop on completion,
 * network_prov_mgr_done(), network_prov_mgr_stop_provisioning()) keeps the
 * transport and the protocomm session alive for the application. Only the
 * blocking stop issued by network_prov_mgr_deinit() tears it down. This is
 * the single predicate for that decision. prov_ctx_lock must be held. */
static bool keep_transport_on_stop(bool blocking)
{
    return (prov_ctx->mgr_config.mode == NETWORK_PROV_MODE_SESSION_ONLY) && !blocking;
}

/* Free the security parameters owned by the manager (the internal copy of
 * the PoP for security 1). Must only be called once the transport that uses
 * them has been stopped. prov_ctx_lock must be held. */
static void free_sec_params(void)
{
    if (!prov_ctx->protocomm_sec_params) {
        return;
    }
    if (prov_ctx->security == 1) {
        /* In case of security 1 we keep an internal copy of "pop" */
        uint8_t *pop = (uint8_t *)((protocomm_security1_params_t *) prov_ctx->protocomm_sec_params)->data;
        free(pop);
    }
    prov_ctx->protocomm_sec_params = NULL;
}

/* Protocomm instance on which application endpoints can currently be
 * registered or unregistered: the running provisioning service, or the
 * session kept alive after a stop in SESSION_ONLY mode. NULL otherwise.
 * prov_ctx_lock must be held. */
static protocomm_t *get_active_pc(void)
{
    if (!prov_ctx) {
        return NULL;
    }
    if (prov_ctx->prov_state > NETWORK_PROV_STATE_STARTING &&
            prov_ctx->prov_state < NETWORK_PROV_STATE_STOPPING) {
        return prov_ctx->pc;
    }
    if (prov_ctx->prov_state == NETWORK_PROV_STATE_IDLE) {
        return prov_ctx->session_pc;
    }
    return NULL;
}

/* This executes registered app_event_callback for a particular event
 *
 * NOTE : By the time this function returns, it is possible that
 * the manager got de-initialized due to a call to network_prov_mgr_deinit()
 * either inside the event callbacks or from another thread. Therefore
 * post execution of execute_event_cb(), the validity of prov_ctx must
 * always be checked. A cleaner way, to avoid this pitfall safely, would
 * be to limit the usage of this function to only public APIs, and that
 * too at the very end, just before returning.
 *
 * NOTE: This function should be called only after ensuring that the
 * context is valid and the control mutex is locked. */
static void execute_event_cb(network_prov_cb_event_t event_id, void *event_data, size_t event_data_size)
{
    ESP_LOGD(TAG, "execute_event_cb : %d", event_id);

    if (prov_ctx) {
        network_prov_cb_func_t app_cb = prov_ctx->mgr_config.app_event_handler.event_cb;
        void *app_data = prov_ctx->mgr_config.app_event_handler.user_data;

        network_prov_cb_func_t scheme_cb = prov_ctx->mgr_config.scheme_event_handler.event_cb;
        void *scheme_data = prov_ctx->mgr_config.scheme_event_handler.user_data;

        /* Release the mutex before executing the callbacks. This is done so that
         * network_prov_mgr_event_handler() doesn't stay blocked for the duration */
        RELEASE_LOCK(prov_ctx_lock);

        if (scheme_cb) {
            /* Call scheme specific event handler */
            scheme_cb(scheme_data, event_id, event_data);
        }

        if (app_cb) {
            /* Call application specific event handler */
            app_cb(app_data, event_id, event_data);
        }

        if (esp_event_post(NETWORK_PROV_EVENT, event_id,
                           event_data, event_data_size,
                           portMAX_DELAY) != ESP_OK) {
            ESP_LOGE(TAG, "Failed to post event %d to default event loop", event_id);
        }

        ACQUIRE_LOCK(prov_ctx_lock);
    }
}

static void app_info_entry_free(struct app_info_entry *entry)
{
    for (size_t i = 0; i < entry->total_capabilities; i++) {
        free(entry->capabilities[i]);
    }
    free(entry->capabilities);
    free(entry->version);
    free(entry->label);
    free(entry);
}

static void app_info_free_all(struct app_info_entry *entry)
{
    while (entry) {
        struct app_info_entry *next = entry->next;
        app_info_entry_free(entry);
        entry = next;
    }
}

/* Write one application's entry: "<label>":{"ver":"...","cap":[...]} */
static void app_info_write_entry(json_gen_str_t *jstr, const struct app_info_entry *entry)
{
    json_gen_push_object(jstr, entry->label);
    json_gen_obj_set_string(jstr, "ver", entry->version);
    json_gen_push_array(jstr, "cap");
    for (size_t i = 0; i < entry->total_capabilities; i++) {
        json_gen_arr_set_string(jstr, entry->capabilities[i]);
    }
    json_gen_pop_array(jstr);
    json_gen_pop_object(jstr);
}

/* Store a copy of the application information. The caller's strings need not
 * outlive the call. Registering a label again replaces the earlier entry. */
static esp_err_t app_info_add(const char *label, const char *version,
                              const char **capabilities, size_t total_capabilities)
{
    struct app_info_entry *entry = calloc(1, sizeof(*entry));
    if (!entry) {
        return ESP_ERR_NO_MEM;
    }
    entry->label = strdup(label);
    entry->version = strdup(version);
    if (total_capabilities) {
        entry->capabilities = calloc(total_capabilities, sizeof(char *));
    }
    if (!entry->label || !entry->version || (total_capabilities && !entry->capabilities)) {
        goto no_mem;
    }
    for (size_t i = 0; i < total_capabilities; i++) {
        if (!capabilities[i]) {
            continue;
        }
        entry->capabilities[entry->total_capabilities] = strdup(capabilities[i]);
        if (!entry->capabilities[entry->total_capabilities]) {
            goto no_mem;
        }
        entry->total_capabilities++;
    }

    /* Strings the version document cannot carry (invalid UTF-8) are the
     * caller's error; report them here rather than at service start */
    json_gen_str_t jstr;
    json_gen_str_start_measure(&jstr);
    json_gen_start_object(&jstr);
    app_info_write_entry(&jstr, entry);
    json_gen_end_object(&jstr);
    if (json_gen_str_end(&jstr) < 0) {
        app_info_entry_free(entry);
        return ESP_ERR_INVALID_ARG;
    }

    struct app_info_entry **link = &prov_ctx->app_info;
    while (*link && strcmp((*link)->label, label) != 0) {
        link = &(*link)->next;
    }
    if (*link) {
        entry->next = (*link)->next;
        app_info_entry_free(*link);
    }
    *link = entry;
    return ESP_OK;

no_mem:
    app_info_entry_free(entry);
    return ESP_ERR_NO_MEM;
}

esp_err_t network_prov_mgr_set_app_info(const char *label, const char *version,
                                        const char **capabilities, size_t total_capabilities)
{
    if (!label || !version || !capabilities) {
        return ESP_ERR_INVALID_ARG;
    }

    if (!prov_ctx_lock) {
        ESP_LOGE(TAG, "Provisioning manager not initialized");
        return ESP_ERR_INVALID_STATE;
    }

    esp_err_t ret = ESP_FAIL;
    ACQUIRE_LOCK(prov_ctx_lock);

    /* Application information is published when the service starts. Once the
     * transport is kept alive in SESSION_ONLY mode there is no further start,
     * so reject it rather than accept data that would never be published */
    if (prov_ctx && prov_ctx->prov_state == NETWORK_PROV_STATE_IDLE && !prov_ctx->session_pc) {
        ret = app_info_add(label, version, capabilities, total_capabilities);
    } else {
        ret = ESP_ERR_INVALID_STATE;
    }

    RELEASE_LOCK(prov_ctx_lock);
    return ret;
}

/* Write the version document: one object per registered application, then
 * the provisioning service's own information under "prov" */
static void network_prov_write_info_json(json_gen_str_t *jstr)
{
    json_gen_start_object(jstr);

    for (struct app_info_entry *entry = prov_ctx->app_info; entry; entry = entry->next) {
        app_info_write_entry(jstr, entry);
    }

    /* Use label "prov" to indicate provisioning related information */
    json_gen_push_object(jstr, "prov");

    /* Version field */
    json_gen_obj_set_string(jstr, "ver", prov_ctx->mgr_info.version);

    /* Security field */
    json_gen_obj_set_int(jstr, "sec_ver", (int)prov_ctx->security);
#ifdef CONFIG_ESP_PROTOCOMM_SUPPORT_SECURITY_PATCH_VERSION
    int sec_ver = 0;
    uint8_t sec_patch_ver = 0;
    protocomm_get_sec_version(prov_ctx->pc, &sec_ver, &sec_patch_ver);
    assert(sec_ver == prov_ctx->security);
    json_gen_obj_set_int(jstr, "sec_patch_ver", sec_patch_ver);
#endif

    /* Capabilities field */
    json_gen_push_array(jstr, "cap");

    /* If Security / Proof of Possession is not used, indicate in capabilities */
    if (prov_ctx->mgr_info.capabilities.no_sec) {
        json_gen_arr_set_string(jstr, "no_sec");
    } else if (prov_ctx->mgr_info.capabilities.no_pop) {
        json_gen_arr_set_string(jstr, "no_pop");
    }

    /* Provisioning capabilities — only when provisioning endpoints are active.
     * Absent in SESSION_ONLY and in NETWORK_TYPE_NONE (no Wi-Fi/Thread). */
    if (prov_ctx->prov_endpoints_enabled) {
#ifdef CONFIG_NETWORK_PROV_NETWORK_TYPE_WIFI
        /* Indicate capability for performing Wi-Fi provision */
        json_gen_arr_set_string(jstr, "wifi_prov");
        /* Indicate capability for performing Wi-Fi scan */
        json_gen_arr_set_string(jstr, "wifi_scan");
#endif
#ifdef CONFIG_NETWORK_PROV_NETWORK_TYPE_THREAD
        /* Indicate capability for performing Thread provision */
        json_gen_arr_set_string(jstr, "thread_prov");
        /* Indicate capability for performing Thread scan */
        json_gen_arr_set_string(jstr, "thread_scan");
#endif
    }
    json_gen_pop_array(jstr);
    json_gen_pop_object(jstr);
    json_gen_end_object(jstr);
}

/* Returns the version document in a buffer of exactly the right size, which
 * the caller frees, or NULL if out of memory (the strings were validated when
 * they were registered) */
static char *network_prov_get_info_json(void)
{
    json_gen_str_t jstr;

    json_gen_str_start_measure(&jstr);
    network_prov_write_info_json(&jstr);
    int len = json_gen_str_end(&jstr);
    if (len < 0) {
        ESP_LOGE(TAG, "Failed to generate version information (%d)", len);
        return NULL;
    }

    char *json = malloc(len);
    if (!json) {
        return NULL;
    }
    json_gen_str_start(&jstr, json, len, NULL, NULL);
    network_prov_write_info_json(&jstr);
    if (json_gen_str_end(&jstr) < 0) {
        free(json);
        return NULL;
    }
    return json;
}

/* Declare the internal event handler */
static void network_prov_mgr_event_handler_internal(void *arg, esp_event_base_t event_base,
                                                    int32_t event_id, void *event_data);

static esp_err_t network_prov_mgr_start_service(const char *service_name, const char *service_key)
{
    const network_prov_scheme_t *scheme = &prov_ctx->mgr_config.scheme;
    esp_err_t ret;

    prov_ctx->pc = protocomm_new();
    if (prov_ctx->pc == NULL) {
        ESP_LOGE(TAG, "Failed to create new protocomm instance");
        return ESP_FAIL;
    }

    ret = scheme->set_config_service(prov_ctx->prov_scheme_config, service_name, service_key);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to configure service");
        protocomm_delete(prov_ctx->pc);
        prov_ctx->pc = NULL;
        return ret;
    }

    ret = scheme->prov_start(prov_ctx->pc, prov_ctx->prov_scheme_config);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to start service");
        protocomm_delete(prov_ctx->pc);
        prov_ctx->pc = NULL;
        return ret;
    }

    /* Set protocomm security type for endpoint. Branches are identical when the
     * corresponding security versions are disabled in the Protocomm configuration. */
    // NOLINTNEXTLINE(bugprone-branch-clone)
    if (prov_ctx->security == 0) {
#ifdef CONFIG_ESP_PROTOCOMM_SUPPORT_SECURITY_VERSION_0
        ret = protocomm_set_security(prov_ctx->pc, "prov-session",
                                     &protocomm_security0, NULL);
#else
        // Enable SECURITY_VERSION_0 in Protocomm configuration menu
        ret = ESP_ERR_NOT_SUPPORTED;
#endif
    } else if (prov_ctx->security == 1) {
#ifdef CONFIG_ESP_PROTOCOMM_SUPPORT_SECURITY_VERSION_1
        ret = protocomm_set_security(prov_ctx->pc, "prov-session",
                                     &protocomm_security1, prov_ctx->protocomm_sec_params);
#else
        // Enable SECURITY_VERSION_1 in Protocomm configuration menu
        ret = ESP_ERR_NOT_SUPPORTED;
#endif
    } else if (prov_ctx->security == 2) {
#ifdef CONFIG_ESP_PROTOCOMM_SUPPORT_SECURITY_VERSION_2
        ret = protocomm_set_security(prov_ctx->pc, "prov-session",
                                     &protocomm_security2, prov_ctx->protocomm_sec_params);
#else
        // Enable SECURITY_VERSION_2 in Protocomm configuration menu
        ret = ESP_ERR_NOT_SUPPORTED;
#endif
    } else {
        ESP_LOGE(TAG, "Unsupported protocomm security version %d", prov_ctx->security);
        ret = ESP_ERR_INVALID_ARG;
    }
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to set security endpoint");
        scheme->prov_stop(prov_ctx->pc);
        protocomm_delete(prov_ctx->pc);
        prov_ctx->pc = NULL;
        return ret;
    }

    /* Set version information / capabilities of provisioning service and application */
    char *version_str = network_prov_get_info_json();
    if (!version_str) {
        ret = ESP_ERR_NO_MEM;
    } else {
        ret = protocomm_set_version(prov_ctx->pc, "proto-ver", version_str);
        free(version_str);
    }
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to set version endpoint");
        scheme->prov_stop(prov_ctx->pc);
        protocomm_delete(prov_ctx->pc);
        prov_ctx->pc = NULL;
        return ret;
    }

#ifndef CONFIG_NETWORK_PROV_NETWORK_TYPE_NONE
    if (prov_ctx->prov_endpoints_enabled) {
        /* Register the three provisioning endpoint handlers */
        prov_ctx->network_prov_handlers = malloc(sizeof(network_prov_config_handlers_t));
        ret = get_network_prov_handlers(prov_ctx->network_prov_handlers);
        if (ret != ESP_OK) {
            ESP_LOGD(TAG, "Failed to allocate memory for provisioning handlers");
            scheme->prov_stop(prov_ctx->pc);
            protocomm_delete(prov_ctx->pc);
            prov_ctx->pc = NULL;
            return ESP_ERR_NO_MEM;
        }

        ret = protocomm_add_endpoint(prov_ctx->pc, "prov-config",
                                     network_prov_config_data_handler,
                                     prov_ctx->network_prov_handlers);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Failed to set provisioning endpoint");
            free(prov_ctx->network_prov_handlers);
            scheme->prov_stop(prov_ctx->pc);
            protocomm_delete(prov_ctx->pc);
            prov_ctx->pc = NULL;
            return ret;
        }

        prov_ctx->network_scan_handlers = malloc(sizeof(network_prov_scan_handlers_t));
        ret = get_network_scan_handlers(prov_ctx->network_scan_handlers);
        if (ret != ESP_OK) {
            ESP_LOGD(TAG, "Failed to allocate memory for network scan handlers");
            free(prov_ctx->network_prov_handlers);
            scheme->prov_stop(prov_ctx->pc);
            protocomm_delete(prov_ctx->pc);
            prov_ctx->pc = NULL;
            return ESP_ERR_NO_MEM;
        }

        ret = protocomm_add_endpoint(prov_ctx->pc, "prov-scan",
                                     network_prov_scan_handler,
                                     prov_ctx->network_scan_handlers);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Failed to set network scan endpoint");
            free(prov_ctx->network_scan_handlers);
            free(prov_ctx->network_prov_handlers);
            scheme->prov_stop(prov_ctx->pc);
            protocomm_delete(prov_ctx->pc);
            prov_ctx->pc = NULL;
            return ret;
        }

        prov_ctx->network_ctrl_handlers = malloc(sizeof(network_ctrl_handlers_t));
        ret = get_network_ctrl_handlers(prov_ctx->network_ctrl_handlers);
        if (ret != ESP_OK) {
            ESP_LOGD(TAG, "Failed to allocate memory for network ctrl handlers");
            free(prov_ctx->network_prov_handlers);
            scheme->prov_stop(prov_ctx->pc);
            protocomm_delete(prov_ctx->pc);
            prov_ctx->pc = NULL;
            return ESP_ERR_NO_MEM;
        }

        ret = protocomm_add_endpoint(prov_ctx->pc, "prov-ctrl",
                                     network_ctrl_handler,
                                     prov_ctx->network_ctrl_handlers);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Failed to set network ctrl endpoint");
            free(prov_ctx->network_ctrl_handlers);
            free(prov_ctx->network_prov_handlers);
            scheme->prov_stop(prov_ctx->pc);
            protocomm_delete(prov_ctx->pc);
            prov_ctx->pc = NULL;
            return ret;
        }

#ifdef CONFIG_NETWORK_PROV_NETWORK_TYPE_WIFI
        ret = esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                         network_prov_mgr_event_handler_internal, NULL);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Failed to register WiFi event handler");
            free(prov_ctx->network_scan_handlers);
            free(prov_ctx->network_ctrl_handlers);
            free(prov_ctx->network_prov_handlers);
            scheme->prov_stop(prov_ctx->pc);
            protocomm_delete(prov_ctx->pc);
            prov_ctx->pc = NULL;
            return ret;
        }

        ret = esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                         network_prov_mgr_event_handler_internal, NULL);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Failed to register IP event handler");
            esp_event_handler_unregister(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                         network_prov_mgr_event_handler_internal);
            free(prov_ctx->network_scan_handlers);
            free(prov_ctx->network_ctrl_handlers);
            free(prov_ctx->network_prov_handlers);
            scheme->prov_stop(prov_ctx->pc);
            protocomm_delete(prov_ctx->pc);
            prov_ctx->pc = NULL;
            return ret;
        }
#endif // CONFIG_NETWORK_PROV_NETWORK_TYPE_WIFI

#ifdef CONFIG_NETWORK_PROV_NETWORK_TYPE_THREAD
        ret = esp_event_handler_register(OPENTHREAD_EVENT, ESP_EVENT_ANY_ID,
                                         network_prov_mgr_event_handler_internal, NULL);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Failed to register OpenThread event handler");
            free(prov_ctx->network_scan_handlers);
            free(prov_ctx->network_ctrl_handlers);
            free(prov_ctx->network_prov_handlers);
            scheme->prov_stop(prov_ctx->pc);
            protocomm_delete(prov_ctx->pc);
            prov_ctx->pc = NULL;
            return ret;
        }
#endif // CONFIG_NETWORK_PROV_NETWORK_TYPE_THREAD

        /* Used by the asynchronous stop path, which only runs when provisioning
         * is enabled: without it the service is never stopped, only deinit()ed */
        ret = esp_event_handler_register(NETWORK_PROV_MGR_PVT_EVENT, NETWORK_PROV_MGR_STOP,
                                         network_prov_mgr_event_handler_internal, NULL);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Failed to register provisioning event handler");
#ifdef CONFIG_NETWORK_PROV_NETWORK_TYPE_WIFI
            esp_event_handler_unregister(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                         network_prov_mgr_event_handler_internal);
            esp_event_handler_unregister(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                         network_prov_mgr_event_handler_internal);
#endif
#ifdef CONFIG_NETWORK_PROV_NETWORK_TYPE_THREAD
            esp_event_handler_unregister(OPENTHREAD_EVENT, ESP_EVENT_ANY_ID,
                                         network_prov_mgr_event_handler_internal);
#endif
            free(prov_ctx->network_scan_handlers);
            free(prov_ctx->network_ctrl_handlers);
            free(prov_ctx->network_prov_handlers);
            scheme->prov_stop(prov_ctx->pc);
            protocomm_delete(prov_ctx->pc);
            prov_ctx->pc = NULL;
            return ret;
        }
    } /* prov_endpoints_enabled */
#endif /* !CONFIG_NETWORK_PROV_NETWORK_TYPE_NONE */

    ESP_LOGI(TAG, "Provisioning started with service name : %s ",
             service_name ? service_name : "<NULL>");
    return ESP_OK;
}

esp_err_t network_prov_mgr_endpoint_create(const char *ep_name)
{
    if (!prov_ctx_lock) {
        ESP_LOGE(TAG, "Provisioning manager not initialized");
        return ESP_ERR_INVALID_STATE;
    }

    esp_err_t err = ESP_FAIL;

    ACQUIRE_LOCK(prov_ctx_lock);
    /* Not possible once the transport has started, including while it is kept
     * alive after a stop in SESSION_ONLY mode: the scheme takes its endpoint
     * table when it starts, so a later entry could never be served */
    if (prov_ctx &&
            prov_ctx->prov_state == NETWORK_PROV_STATE_IDLE &&
            !prov_ctx->session_pc) {
        err = prov_ctx->mgr_config.scheme.set_config_endpoint(
                  prov_ctx->prov_scheme_config, ep_name,
                  prov_ctx->endpoint_uuid_used + 1);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to create additional endpoint");
    } else {
        prov_ctx->endpoint_uuid_used++;
    }
    RELEASE_LOCK(prov_ctx_lock);
    return err;
}

esp_err_t network_prov_mgr_endpoint_register(const char *ep_name, protocomm_req_handler_t handler, void *user_ctx)
{
    if (!prov_ctx_lock) {
        ESP_LOGE(TAG, "Provisioning manager not initialized");
        return ESP_ERR_INVALID_STATE;
    }

    esp_err_t err = ESP_FAIL;

    ACQUIRE_LOCK(prov_ctx_lock);
    protocomm_t *pc = get_active_pc();
    if (pc) {
        err = protocomm_add_endpoint(pc, ep_name, handler, user_ctx);
    }
    RELEASE_LOCK(prov_ctx_lock);

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to register handler for endpoint");
    }
    return err;
}

void network_prov_mgr_endpoint_unregister(const char *ep_name)
{
    if (!prov_ctx_lock) {
        ESP_LOGE(TAG, "Provisioning manager not initialized");
        return;
    }

    ACQUIRE_LOCK(prov_ctx_lock);
    protocomm_t *pc = get_active_pc();
    if (pc) {
        protocomm_remove_endpoint(pc, ep_name);
    }
    RELEASE_LOCK(prov_ctx_lock);
}

/* Called without prov_ctx_lock held while prov_state == NETWORK_PROV_STATE_STOPPING. */
static void prov_stop_and_notify(bool is_async)
{
    esp_event_handler_unregister(NETWORK_PROV_MGR_PVT_EVENT, NETWORK_PROV_MGR_STOP,
                                 network_prov_mgr_event_handler_internal);

    ACQUIRE_LOCK(prov_ctx_lock);
    if (prov_ctx->cleanup_delay_timer) {
        esp_timer_stop(prov_ctx->cleanup_delay_timer);
        esp_timer_delete(prov_ctx->cleanup_delay_timer);
        prov_ctx->cleanup_delay_timer = NULL;
    }

    network_prov_cb_func_t app_cb = prov_ctx->mgr_config.app_event_handler.event_cb;
    void *app_data = prov_ctx->mgr_config.app_event_handler.user_data;

    network_prov_cb_func_t scheme_cb = prov_ctx->mgr_config.scheme_event_handler.event_cb;
    void *scheme_data = prov_ctx->mgr_config.scheme_event_handler.user_data;

    uint32_t cleanup_delay = prov_ctx->cleanup_delay > 100 ? prov_ctx->cleanup_delay : 100;
    bool prov_enabled = prov_ctx->prov_endpoints_enabled;
    bool keep_transport = keep_transport_on_stop(!is_async);
    protocomm_t *pc = prov_ctx->pc;
    esp_err_t (*prov_stop)(protocomm_t *) = prov_ctx->mgr_config.scheme.prov_stop;
    RELEASE_LOCK(prov_ctx_lock);

    /* This delay is so that the client side app is notified first
     * and then the provisioning is stopped. Generally 1000ms is enough. */
    if (!is_async) {
        vTaskDelay(cleanup_delay / portTICK_PERIOD_MS);
    }

    if (!keep_transport) {
        /* Stop the transport before tearing down protocomm state.
         * prov_ctx_lock is not held here because stopping the transport
         * waits for its task (such as the BLE host task), which may be
         * inside a protocomm handler waiting for this lock. */
        prov_stop(pc);
    }

    ACQUIRE_LOCK(prov_ctx_lock);
    if (prov_enabled) {
        protocomm_remove_endpoint(pc, "prov-ctrl");
        protocomm_remove_endpoint(pc, "prov-scan");
        protocomm_remove_endpoint(pc, "prov-config");
    }

    if (keep_transport) {
        /* SESSION_ONLY mode: keep the transport and the protocomm session
         * alive so the application can keep serving its own endpoints.
         * Stash the handle so deinit() can stop it. prov-session stays
         * registered on the transport. */
        prov_ctx->session_pc = pc;
        if (prov_enabled) {
            /* The provisioning endpoints are gone, so re-publish proto-ver
             * without the provisioning capabilities */
            prov_ctx->prov_endpoints_enabled = false;
            protocomm_unset_version(pc, "proto-ver");
            char *version_str = network_prov_get_info_json();
            if (!version_str ||
                    protocomm_set_version(pc, "proto-ver", version_str) != ESP_OK) {
                ESP_LOGE(TAG, "Failed to update version endpoint");
            }
            free(version_str);
        }
    } else {
        protocomm_unset_security(pc, "prov-session");
        protocomm_unset_version(pc, "proto-ver");

        /* Delete protocomm instance */
        protocomm_delete(pc);

        /* Free proof of possession now that the transport using it has
         * stopped. In SESSION_ONLY mode the transport stays alive and
         * deinit() frees it instead. */
        free_sec_params();
    }
    prov_ctx->pc = NULL;

    if (prov_enabled) {
        if (prov_ctx->network_prov_handlers) {
            free(prov_ctx->network_prov_handlers->ctx);
            free(prov_ctx->network_prov_handlers);
            prov_ctx->network_prov_handlers = NULL;
        }

        if (prov_ctx->network_scan_handlers) {
            free(prov_ctx->network_scan_handlers->ctx);
            free(prov_ctx->network_scan_handlers);
            prov_ctx->network_scan_handlers = NULL;
        }

        free(prov_ctx->network_ctrl_handlers);
        prov_ctx->network_ctrl_handlers = NULL;
    }
    RELEASE_LOCK(prov_ctx_lock);
#ifdef CONFIG_NETWORK_PROV_NETWORK_TYPE_WIFI
    if (prov_enabled) {
        /* Switch device to Wi-Fi STA mode irrespective of
         * whether provisioning was completed or not */
        esp_wifi_set_mode(WIFI_MODE_STA);
    }
#endif

    ESP_LOGI(TAG, "Provisioning stopped");

    if (is_async) {
        bool deinit_called = false;

        /* Keep prov_state in NETWORK_PROV_STATE_STOPPING until END callbacks
         * and event posting complete so concurrent network_prov_mgr_deinit()
         * and network_prov_mgr_wait() callers wait for END notification to
         * finish before tearing down callback user_data. Record the notifying
         * task so a reentrant network_prov_mgr_deinit() from an END callback
         * can complete without deadlocking on STOPPING. */
        ACQUIRE_LOCK(prov_ctx_lock);
        prov_ctx->end_notify_task = xTaskGetCurrentTaskHandle();
        prov_ctx->end_notify_deinit = &deinit_called;
        RELEASE_LOCK(prov_ctx_lock);

        ESP_LOGD(TAG, "execute_event_cb : %d", NETWORK_PROV_END);
        /* Queue NETWORK_PROV_END before invoking callbacks so a reentrant
         * network_prov_mgr_deinit() inside app_cb() queues NETWORK_PROV_DEINIT
         * strictly after NETWORK_PROV_END. */
        if (esp_event_post(NETWORK_PROV_EVENT, NETWORK_PROV_END, NULL, 0, portMAX_DELAY) != ESP_OK) {
            ESP_LOGE(TAG, "Failed to post event NETWORK_PROV_END");
        }
        if (scheme_cb) {
            scheme_cb(scheme_data, NETWORK_PROV_END, NULL);
        }
        if (app_cb && !deinit_called) {
            app_cb(app_data, NETWORK_PROV_END, NULL);
        }

        if (!deinit_called) {
            ACQUIRE_LOCK(prov_ctx_lock);
            prov_ctx->end_notify_task = NULL;
            prov_ctx->end_notify_deinit = NULL;
            prov_ctx->prov_state = NETWORK_PROV_STATE_IDLE;
            RELEASE_LOCK(prov_ctx_lock);
        }
    }
}

/* This will do one of these:
 * 1) if blocking is false, start a cleanup timer for stopping the provisioning service (returns true)
 * 2) if blocking is true, stop provisioning service immediately (returns true)
 * 3) if service was already in the process of termination, in blocking mode this will
 *    wait till the service is stopped (returns false)
 * 4) if service was not running, this will return immediately (returns false)
 *
 * NOTE: This function should be called only after ensuring that the context
 * is valid and the control mutex is locked
 *
 * NOTE: When blocking mode is selected, the event callbacks are not executed.
 * This help with de-initialization.
 */
static bool network_prov_mgr_stop_service(bool blocking)
{
    if (blocking) {
        /* Wait for any ongoing calls to network_prov_mgr_start_service() or
         * network_prov_mgr_stop_service() from another thread to finish.
         * Do not wait when this task is delivering async NETWORK_PROV_END
         * callbacks and entered network_prov_mgr_deinit() reentrantly. */
        TaskHandle_t self = xTaskGetCurrentTaskHandle();
        while (prov_ctx && (
                    prov_ctx->prov_state == NETWORK_PROV_STATE_STARTING ||
                    (prov_ctx->prov_state == NETWORK_PROV_STATE_STOPPING &&
                     prov_ctx->end_notify_task != self))) {
            RELEASE_LOCK(prov_ctx_lock);
            vTaskDelay(100 / portTICK_PERIOD_MS);
            ACQUIRE_LOCK(prov_ctx_lock);
        }
    } else {
        /* Wait for any ongoing call to network_prov_mgr_start_service()
         * from another thread to finish */
        while (prov_ctx &&
                prov_ctx->prov_state == NETWORK_PROV_STATE_STARTING) {
            RELEASE_LOCK(prov_ctx_lock);
            vTaskDelay(100 / portTICK_PERIOD_MS);
            ACQUIRE_LOCK(prov_ctx_lock);
        }

        if (prov_ctx && prov_ctx->prov_state == NETWORK_PROV_STATE_STOPPING) {
            ESP_LOGD(TAG, "Provisioning is already stopping");
            return false;
        }
    }

    if (!prov_ctx || prov_ctx->prov_state == NETWORK_PROV_STATE_IDLE ||
            (blocking && prov_ctx->prov_state == NETWORK_PROV_STATE_STOPPING &&
             prov_ctx->end_notify_task == xTaskGetCurrentTaskHandle())) {
        ESP_LOGD(TAG, "Provisioning not running");
        return false;
    }

    /* Timers not needed anymore */
    if (prov_ctx->autostop_timer) {
        esp_timer_stop(prov_ctx->autostop_timer);
        esp_timer_delete(prov_ctx->autostop_timer);
        prov_ctx->autostop_timer = NULL;
    }
#ifdef CONFIG_NETWORK_PROV_NETWORK_TYPE_WIFI
    if (prov_ctx->wifi_connect_timer) {
        esp_timer_stop(prov_ctx->wifi_connect_timer);
        esp_timer_delete(prov_ctx->wifi_connect_timer);
        prov_ctx->wifi_connect_timer = NULL;
    }
#endif // CONFIG_NETWORK_PROV_NETWORK_TYPE_WIFI
#ifdef CONFIG_NETWORK_PROV_NETWORK_TYPE_THREAD
    if (prov_ctx->thread_timeout_timer) {
        esp_timer_stop(prov_ctx->thread_timeout_timer);
        esp_timer_delete(prov_ctx->thread_timeout_timer);
        prov_ctx->thread_timeout_timer = NULL;
    }
#endif // CONFIG_NETWORK_PROV_NETWORK_TYPE_THREAD

    ESP_LOGD(TAG, "Stopping provisioning");
    prov_ctx->prov_state = NETWORK_PROV_STATE_STOPPING;

#ifndef CONFIG_NETWORK_PROV_NETWORK_TYPE_NONE
    bool prov_enabled = prov_ctx->prov_endpoints_enabled;
    if (prov_enabled) {
#ifdef CONFIG_NETWORK_PROV_NETWORK_TYPE_WIFI
        /* Delete all scan results */
        for (uint16_t channel = 0; channel < 14; channel++) {
            free(prov_ctx->ap_list[channel]);
            prov_ctx->ap_list[channel] = NULL;
        }
        prov_ctx->scanning = false;
        for (uint8_t i = 0; i < MAX_SCAN_RESULTS; i++) {
            prov_ctx->ap_list_sorted[i] = NULL;
        }
#endif // CONFIG_NETWORK_PROV_NETWORK_TYPE_WIFI

#ifdef CONFIG_NETWORK_PROV_NETWORK_TYPE_THREAD
        /* Delete all scan results */
        prov_ctx->scanning = false;
        for (uint8_t i = 0; i < MAX_SCAN_RESULTS; ++i) {
            if (prov_ctx->scan_result[i]) {
                free(prov_ctx->scan_result[i]);
            }
            prov_ctx->scan_result[i] = NULL;
        }
        prov_ctx->scan_result_count = 0;
#endif // CONFIG_NETWORK_PROV_NETWORK_TYPE_THREAD
    } /* prov_endpoints_enabled */
#endif /* !CONFIG_NETWORK_PROV_NETWORK_TYPE_NONE */

    /* Release prov_ctx_lock before unregistering default event loop handlers.
     * esp_event_handler_unregister() acquires the event loop mutex, while
     * network_prov_mgr_event_handler_internal() acquires prov_ctx_lock while
     * the event loop task holds that mutex. With prov_state set to STOPPING,
     * any in-flight event handler call returns immediately and deinit() waits
     * for STOPPING to finish before freeing prov_ctx. */
    RELEASE_LOCK(prov_ctx_lock);

#ifndef CONFIG_NETWORK_PROV_NETWORK_TYPE_NONE
    if (prov_enabled) {
#ifdef CONFIG_NETWORK_PROV_NETWORK_TYPE_WIFI
        /* Remove event handler */
        esp_event_handler_unregister(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                     network_prov_mgr_event_handler_internal);
        esp_event_handler_unregister(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                     network_prov_mgr_event_handler_internal);
#endif // CONFIG_NETWORK_PROV_NETWORK_TYPE_WIFI

#ifdef CONFIG_NETWORK_PROV_NETWORK_TYPE_THREAD
        /* Remove event handler */
        esp_event_handler_unregister(OPENTHREAD_EVENT, ESP_EVENT_ANY_ID,
                                     network_prov_mgr_event_handler_internal);
#endif // CONFIG_NETWORK_PROV_NETWORK_TYPE_THREAD
    }
#endif /* !CONFIG_NETWORK_PROV_NETWORK_TYPE_NONE */

    if (blocking) {
        /* Run the cleanup without launching a separate task. Also the
         * NETWORK_PROV_END event is not emitted in this case */
        prov_stop_and_notify(false);
        ACQUIRE_LOCK(prov_ctx_lock);
        prov_ctx->prov_state = NETWORK_PROV_STATE_IDLE;
    } else {
        /* Launch cleanup timer to perform the cleanup asynchronously.
         * It is important to do this asynchronously because, there are
         * situations in which the transport level resources have to be
         * released - some duration after - returning from a call to
         * network_prov_mgr_stop_provisioning(), like when it is called
         * inside a protocomm handler */
        ACQUIRE_LOCK(prov_ctx_lock);
        uint64_t cleanup_delay_ms = prov_ctx->cleanup_delay > 100 ? prov_ctx->cleanup_delay : 100;
        if (prov_ctx->cleanup_delay_timer) {
            esp_timer_start_once(prov_ctx->cleanup_delay_timer, cleanup_delay_ms * 1000U);
        }
        ESP_LOGD(TAG, "Provisioning scheduled for stopping");
    }
    return true;
}

/* Task spawned by timer callback */
static void stop_prov_timer_cb(void *arg)
{
    network_prov_mgr_stop_provisioning();
}

static void cleanup_delay_timer_cb(void *arg)
{
    esp_err_t ret = esp_event_post(NETWORK_PROV_MGR_PVT_EVENT, NETWORK_PROV_MGR_STOP, NULL, 0, pdMS_TO_TICKS(100));
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to post NETWORK_PROV_MGR_STOP event! %d %s", ret, esp_err_to_name(ret));
    }
}

esp_err_t network_prov_mgr_disable_auto_stop(uint32_t cleanup_delay)
{
    if (!prov_ctx_lock) {
        ESP_LOGE(TAG, "Provisioning manager not initialized");
        return ESP_ERR_INVALID_STATE;
    }

    esp_err_t ret = ESP_FAIL;
    ACQUIRE_LOCK(prov_ctx_lock);

    if (prov_ctx && prov_ctx->prov_state == NETWORK_PROV_STATE_IDLE) {
        prov_ctx->mgr_info.capabilities.no_auto_stop = true;
        prov_ctx->cleanup_delay = cleanup_delay;
        ret = ESP_OK;
    } else {
        ret = ESP_ERR_INVALID_STATE;
    }

    RELEASE_LOCK(prov_ctx_lock);
    return ret;
}

esp_err_t network_prov_mgr_enable_provisioning(void)
{
#ifdef CONFIG_NETWORK_PROV_NETWORK_TYPE_NONE
    /* There is no network to provision, so prov-ctrl/prov-scan/prov-config would only
     * advertise endpoints whose handlers reject every request. Never register them. */
    ESP_LOGE(TAG, "Provisioning endpoints are not available with network type NONE");
    return ESP_ERR_NOT_SUPPORTED;
#else
    if (!prov_ctx_lock) {
        ESP_LOGE(TAG, "Provisioning manager not initialized");
        return ESP_ERR_INVALID_STATE;
    }

    esp_err_t ret = ESP_FAIL;
    ACQUIRE_LOCK(prov_ctx_lock);

    if (!prov_ctx || prov_ctx->prov_state != NETWORK_PROV_STATE_IDLE || prov_ctx->session_pc) {
        ret = ESP_ERR_INVALID_STATE;
        goto exit;
    }

    /* Already enabled (FULL mode or called twice) */
    if (prov_ctx->prov_endpoints_enabled) {
        ret = ESP_OK;
        goto exit;
    }

    /* Register the provisioning endpoints (prov-ctrl/prov-scan/prov-config)
     * in the GATT table. In SESSION_ONLY mode these are skipped at init() and
     * added here so the transport doesn't advertise endpoints it cannot serve. */
    const network_prov_scheme_t *scheme = &prov_ctx->mgr_config.scheme;
    ret = scheme->set_config_endpoint(prov_ctx->prov_scheme_config, "prov-ctrl", 0xFF4F);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "failed to configure Network state control endpoint");
        goto exit;
    }

    ret = scheme->set_config_endpoint(prov_ctx->prov_scheme_config, "prov-scan", 0xFF50);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "failed to configure Network scanning endpoint");
        goto exit;
    }

    ret = scheme->set_config_endpoint(prov_ctx->prov_scheme_config, "prov-config", 0xFF52);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "failed to configure Network configuration endpoint");
        goto exit;
    }

    prov_ctx->prov_endpoints_enabled = true;
    ret = ESP_OK;

exit:
    RELEASE_LOCK(prov_ctx_lock);
    return ret;
#endif /* CONFIG_NETWORK_PROV_NETWORK_TYPE_NONE */
}

network_prov_mode_t network_prov_mgr_get_mode(void)
{
    return s_mgr_mode;
}

/* Call this if provisioning is completed before the timeout occurs */
esp_err_t network_prov_mgr_done(void)
{
    if (!prov_ctx_lock) {
        ESP_LOGE(TAG, "Provisioning manager not initialized");
        return ESP_ERR_INVALID_STATE;
    }

    bool auto_stop_enabled = false;
    ACQUIRE_LOCK(prov_ctx_lock);
    if (prov_ctx && !prov_ctx->mgr_info.capabilities.no_auto_stop) {
        auto_stop_enabled = true;
    }
    RELEASE_LOCK(prov_ctx_lock);

    /* Stop provisioning if auto stop is enabled */
    if (auto_stop_enabled) {
        network_prov_mgr_stop_provisioning();
    }
    return ESP_OK;
}

#ifdef CONFIG_NETWORK_PROV_NETWORK_TYPE_WIFI
static esp_err_t update_wifi_scan_results(void)
{
    if (!prov_ctx->scanning) {
        return ESP_ERR_INVALID_STATE;
    }
    ESP_LOGD(TAG, "Scan finished");

    esp_err_t ret = ESP_FAIL;
    uint16_t count = 0;
    uint16_t curr_channel = prov_ctx->curr_channel;

    if (prov_ctx->ap_list[curr_channel]) {
        free(prov_ctx->ap_list[curr_channel]);
        prov_ctx->ap_list[curr_channel] = NULL;
        prov_ctx->ap_list_len[curr_channel] = 0;
    }

    if (esp_wifi_scan_get_ap_num(&count) != ESP_OK) {
        ESP_LOGE(TAG, "Failed to get count of scanned APs");
        goto exit;
    }

    if (!count) {
        ESP_LOGD(TAG, "Scan result empty");
        ret = ESP_OK;
        goto exit;
    }

    uint16_t get_count = MIN(count, MAX_SCAN_RESULTS);
    prov_ctx->ap_list[curr_channel] = (wifi_ap_record_t *) calloc(get_count, sizeof(wifi_ap_record_t));
    if (!prov_ctx->ap_list[curr_channel]) {
        ESP_LOGE(TAG, "Failed to allocate memory for AP list");
        esp_wifi_clear_ap_list();
        goto exit;
    }
    if (esp_wifi_scan_get_ap_records(&get_count, prov_ctx->ap_list[curr_channel]) != ESP_OK) {
        ESP_LOGE(TAG, "Failed to get scanned AP records");
        goto exit;
    }
    prov_ctx->ap_list_len[curr_channel] = get_count;

    if (prov_ctx->channels_per_group) {
        ESP_LOGD(TAG, "Scan results for channel %d :", curr_channel);
    } else {
        ESP_LOGD(TAG, "Scan results :");
    }
    ESP_LOGD(TAG, "\tS.N. %-32s %-12s %s %s", "SSID", "BSSID", "RSSI", "AUTH");
    for (uint16_t i = 0; i < prov_ctx->ap_list_len[curr_channel]; i++) {
        ESP_LOGD(TAG, "\t[%2d] %-32s %02x%02x%02x%02x%02x%02x %4d %4d", i,
                 prov_ctx->ap_list[curr_channel][i].ssid,
                 prov_ctx->ap_list[curr_channel][i].bssid[0],
                 prov_ctx->ap_list[curr_channel][i].bssid[1],
                 prov_ctx->ap_list[curr_channel][i].bssid[2],
                 prov_ctx->ap_list[curr_channel][i].bssid[3],
                 prov_ctx->ap_list[curr_channel][i].bssid[4],
                 prov_ctx->ap_list[curr_channel][i].bssid[5],
                 prov_ctx->ap_list[curr_channel][i].rssi,
                 prov_ctx->ap_list[curr_channel][i].authmode);
    }

    /* Store results in sorted list */
    {
        int rc = get_count;
        int is = MAX_SCAN_RESULTS - rc - 1;
        while (rc > 0 && is >= 0) {
            if (prov_ctx->ap_list_sorted[is]) {
                if (prov_ctx->ap_list_sorted[is]->rssi > prov_ctx->ap_list[curr_channel][rc - 1].rssi) {
                    prov_ctx->ap_list_sorted[is + rc] = &prov_ctx->ap_list[curr_channel][rc - 1];
                    rc--;
                    continue;
                }
                prov_ctx->ap_list_sorted[is + rc] = prov_ctx->ap_list_sorted[is];
            }
            is--;
        }
        while (rc > 0) {
            prov_ctx->ap_list_sorted[rc - 1] = &prov_ctx->ap_list[curr_channel][rc - 1];
            rc--;
        }
    }

    ret = ESP_OK;
exit:

    if (!prov_ctx->channels_per_group) {
        /* All channel scan was performed
         * so nothing more to do */
        prov_ctx->scanning = false;
        goto final;
    }

    curr_channel = prov_ctx->curr_channel = (prov_ctx->curr_channel + 1) % 14;
    if (ret != ESP_OK || curr_channel == 0) {
        prov_ctx->scanning = false;
        goto final;
    }

    if ((curr_channel % prov_ctx->channels_per_group) == 0) {
        vTaskDelay(120 / portTICK_PERIOD_MS);
    }

    ESP_LOGD(TAG, "Scan starting on channel %u...", curr_channel);
    prov_ctx->scan_cfg.channel = curr_channel;
    ret = esp_wifi_scan_start(&prov_ctx->scan_cfg, false);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to start scan");
        prov_ctx->scanning = false;
        goto final;
    }
    ESP_LOGD(TAG, "Scan started");

final:

    return ret;
}

esp_err_t network_prov_mgr_wifi_scan_start(bool blocking, bool passive,
                                           uint8_t group_channels, uint32_t period_ms)
{
    if (!prov_ctx_lock) {
        ESP_LOGE(TAG, "Provisioning manager not initialized");
        return ESP_ERR_INVALID_STATE;
    }
    ACQUIRE_LOCK(prov_ctx_lock);

    if (!prov_ctx) {
        ESP_LOGE(TAG, "Provisioning manager not initialized");
        RELEASE_LOCK(prov_ctx_lock);
        return ESP_ERR_INVALID_STATE;
    }

    if (prov_ctx->prov_state != NETWORK_PROV_STATE_STARTED) {
        ESP_LOGW(TAG, "Wi-Fi scan rejected in provisioning state %d", prov_ctx->prov_state);
        RELEASE_LOCK(prov_ctx_lock);
        return ESP_ERR_INVALID_STATE;
    }

    if (prov_ctx->scanning) {
        ESP_LOGD(TAG, "Scan already running");
        RELEASE_LOCK(prov_ctx_lock);
        return ESP_OK;
    }

    /* Clear sorted list for new entries */
    for (uint8_t i = 0; i < MAX_SCAN_RESULTS; i++) {
        prov_ctx->ap_list_sorted[i] = NULL;
    }

    if (passive) {
        prov_ctx->scan_cfg.scan_type = WIFI_SCAN_TYPE_PASSIVE;
        /* We do not recommend scan configuration modification in Wi-Fi and BT coexistence mode */
#if !CONFIG_BT_ENABLED
        prov_ctx->scan_cfg.scan_time.passive = period_ms;
#endif
    } else {
        prov_ctx->scan_cfg.scan_type = WIFI_SCAN_TYPE_ACTIVE;
        /* We do not recommend scan configuration modification in Wi-Fi and BT coexistence mode */
#if !CONFIG_BT_ENABLED
        prov_ctx->scan_cfg.scan_time.active.min = period_ms;
        prov_ctx->scan_cfg.scan_time.active.max = period_ms;
#endif
    }
    prov_ctx->channels_per_group = group_channels;

    if (prov_ctx->channels_per_group) {
        ESP_LOGD(TAG, "Scan starting on channel 1...");
        prov_ctx->scan_cfg.channel = 1;
    } else {
        ESP_LOGD(TAG, "Scan starting...");
        prov_ctx->scan_cfg.channel = 0;
    }

    if (esp_wifi_scan_start(&prov_ctx->scan_cfg, false) != ESP_OK) {
        ESP_LOGE(TAG, "Failed to start scan");
        RELEASE_LOCK(prov_ctx_lock);
        return ESP_FAIL;
    }

    ESP_LOGD(TAG, "Scan started");
    prov_ctx->scanning = true;
    prov_ctx->curr_channel = prov_ctx->scan_cfg.channel;
    RELEASE_LOCK(prov_ctx_lock);

    /* If scan is to be non-blocking, return immediately */
    if (!blocking) {
        return ESP_OK;
    }

    /* Loop till scan is complete */
    bool scanning = true;
    while (scanning) {
        ACQUIRE_LOCK(prov_ctx_lock);
        scanning = (prov_ctx && prov_ctx->scanning);
        RELEASE_LOCK(prov_ctx_lock);

        /* 120ms delay is  sufficient for Wi-Fi beacons to be sent */
        vTaskDelay(120 / portTICK_PERIOD_MS);
    }
    return ESP_OK;
}

bool network_prov_mgr_wifi_scan_finished(void)
{
    bool scan_finished = true;
    if (!prov_ctx_lock) {
        ESP_LOGE(TAG, "Provisioning manager not initialized");
        return scan_finished;
    }

    ACQUIRE_LOCK(prov_ctx_lock);
    if (!prov_ctx) {
        ESP_LOGE(TAG, "Provisioning manager not initialized");
        RELEASE_LOCK(prov_ctx_lock);
        return scan_finished;
    }

    scan_finished = !prov_ctx->scanning;
    RELEASE_LOCK(prov_ctx_lock);
    return scan_finished;
}

uint16_t network_prov_mgr_wifi_scan_result_count(void)
{
    uint16_t rval = 0;
    if (!prov_ctx_lock) {
        ESP_LOGE(TAG, "Provisioning manager not initialized");
        return rval;
    }

    ACQUIRE_LOCK(prov_ctx_lock);
    if (!prov_ctx) {
        ESP_LOGE(TAG, "Provisioning manager not initialized");
        RELEASE_LOCK(prov_ctx_lock);
        return rval;
    }

    while (rval < MAX_SCAN_RESULTS) {
        if (!prov_ctx->ap_list_sorted[rval]) {
            break;
        }
        rval++;
    }
    RELEASE_LOCK(prov_ctx_lock);
    return rval;
}

const wifi_ap_record_t *network_prov_mgr_wifi_scan_result(uint16_t index)
{
    const wifi_ap_record_t *rval = NULL;
    if (!prov_ctx_lock) {
        ESP_LOGE(TAG, "Provisioning manager not initialized");
        return rval;
    }

    ACQUIRE_LOCK(prov_ctx_lock);
    if (!prov_ctx) {
        ESP_LOGE(TAG, "Provisioning manager not initialized");
        RELEASE_LOCK(prov_ctx_lock);
        return rval;
    }

    if (index < MAX_SCAN_RESULTS) {
        rval = prov_ctx->ap_list_sorted[index];
    }
    RELEASE_LOCK(prov_ctx_lock);
    return rval;
}

esp_err_t network_prov_mgr_get_wifi_state(network_prov_wifi_sta_state_t *state)
{
    if (!prov_ctx_lock) {
        ESP_LOGE(TAG, "Provisioning manager not initialized");
        return ESP_ERR_INVALID_STATE;
    }

    ACQUIRE_LOCK(prov_ctx_lock);
    if (prov_ctx == NULL || state == NULL) {
        RELEASE_LOCK(prov_ctx_lock);
        return ESP_FAIL;
    }

    *state = prov_ctx->wifi_state;
    RELEASE_LOCK(prov_ctx_lock);
    return ESP_OK;
}

esp_err_t network_prov_mgr_get_wifi_remaining_conn_attempts(uint32_t *attempts_remaining)
{
    if (!prov_ctx_lock) {
        ESP_LOGE(TAG, "Provisioning manager not initialized");
        return ESP_ERR_INVALID_STATE;
    }

    ACQUIRE_LOCK(prov_ctx_lock);
    if (prov_ctx == NULL || attempts_remaining == NULL) {
        RELEASE_LOCK(prov_ctx_lock);
        return ESP_FAIL;
    }

    *attempts_remaining =
        prov_ctx->mgr_config.network_prov_wifi_conn_cfg.wifi_conn_attempts - prov_ctx->connection_attempts_completed;
    RELEASE_LOCK(prov_ctx_lock);
    return ESP_OK;
}

esp_err_t network_prov_mgr_get_wifi_disconnect_reason(network_prov_wifi_sta_fail_reason_t *reason)
{
    if (!prov_ctx_lock) {
        ESP_LOGE(TAG, "Provisioning manager not initialized");
        return ESP_ERR_INVALID_STATE;
    }

    ACQUIRE_LOCK(prov_ctx_lock);
    if (prov_ctx == NULL || reason == NULL) {
        RELEASE_LOCK(prov_ctx_lock);
        return ESP_FAIL;
    }

    if (prov_ctx->wifi_state != NETWORK_PROV_WIFI_STA_DISCONNECTED) {
        RELEASE_LOCK(prov_ctx_lock);
        return ESP_FAIL;
    }

    *reason = prov_ctx->wifi_disconnect_reason;
    RELEASE_LOCK(prov_ctx_lock);
    return ESP_OK;
}

static void debug_print_wifi_credentials(wifi_sta_config_t sta, const char *pretext)
{
    size_t passlen = strnlen((const char *) sta.password, sizeof(sta.password));
    ESP_LOGD(TAG, "%s Wi-Fi SSID     : %.*s", pretext,
             (int) sizeof(sta.ssid), (const char *) sta.ssid);

    if (passlen) {
        /* Mask password partially if longer than 3, else mask it completely */
        memset(sta.password + (passlen > 3), '*', passlen - 2 * (passlen > 3));
        ESP_LOGD(TAG, "%s Wi-Fi Password : %.*s", pretext, (int) passlen, (const char *) sta.password);
    }
}

esp_err_t network_prov_mgr_is_wifi_provisioned(bool *provisioned)
{
    if (!provisioned) {
        return ESP_ERR_INVALID_ARG;
    }

    *provisioned = false;

    /* Get Wi-Fi Station configuration */
    wifi_config_t wifi_cfg;
    if (esp_wifi_get_config(WIFI_IF_STA, &wifi_cfg) != ESP_OK) {
        return ESP_FAIL;
    }

    if (wifi_cfg.sta.ssid[0] != '\0') {
        *provisioned = true;
        debug_print_wifi_credentials(wifi_cfg.sta, "Found");
    }
    return ESP_OK;
}

bool network_prov_mgr_is_sm_idle(void)
{
    return (prov_ctx->prov_state == NETWORK_PROV_STATE_IDLE);
}

static void wifi_connect_timer_cb(void *arg)
{
    if (esp_wifi_connect() != ESP_OK) {
        ESP_LOGE(TAG, "Failed to connect Wi-Fi");
    }
}

esp_err_t network_prov_mgr_configure_wifi_sta(wifi_config_t *wifi_cfg)
{
    if (!prov_ctx_lock) {
        ESP_LOGE(TAG, "Provisioning manager not initialized");
        return ESP_ERR_INVALID_STATE;
    }

    ACQUIRE_LOCK(prov_ctx_lock);
    if (!prov_ctx) {
        ESP_LOGE(TAG, "Invalid state of Provisioning app");
        RELEASE_LOCK(prov_ctx_lock);
        return ESP_FAIL;
    }

    execute_event_cb(NETWORK_PROV_SET_WIFI_STA_CONFIG, (void *)wifi_cfg, sizeof(wifi_config_t));

    if (prov_ctx->prov_state >= NETWORK_PROV_STATE_CRED_RECV) {
        ESP_LOGE(TAG, "Wi-Fi credentials already received by provisioning app");
        RELEASE_LOCK(prov_ctx_lock);
        return ESP_FAIL;
    }
    debug_print_wifi_credentials(wifi_cfg->sta, "Received");

    /* Configure Wi-Fi as both AP and/or Station */
    if (esp_wifi_set_mode(prov_ctx->mgr_config.scheme.wifi_mode) != ESP_OK) {
        ESP_LOGE(TAG, "Failed to set Wi-Fi mode");
        RELEASE_LOCK(prov_ctx_lock);
        return ESP_FAIL;
    }

    /* Don't release mutex yet as it is possible that right after
     * esp_wifi_connect()  is called below, the related Wi-Fi event
     * happens even before manager state is updated in the next
     * few lines causing the internal event handler to miss */

    /* Set Wi-Fi storage again to flash to keep the newly
     * provided credentials on NVS */
    if (esp_wifi_set_storage(WIFI_STORAGE_FLASH) != ESP_OK) {
        ESP_LOGE(TAG, "Failed to set storage Wi-Fi");
        RELEASE_LOCK(prov_ctx_lock);
        return ESP_FAIL;
    }
    /* Configure Wi-Fi station with host credentials
     * provided during provisioning */
    if (esp_wifi_set_config(WIFI_IF_STA, wifi_cfg) != ESP_OK) {
        ESP_LOGE(TAG, "Failed to set Wi-Fi configuration");
        RELEASE_LOCK(prov_ctx_lock);
        return ESP_FAIL;
    }
    /* Connect to AP after one second so that the response can
     * be sent to the client successfully, before a channel change happens*/
    if (esp_timer_start_once(prov_ctx->wifi_connect_timer, 1000 * 1000ULL) != ESP_OK) {
        ESP_LOGE(TAG, "Failed to start Wi-Fi connect timer");
        RELEASE_LOCK(prov_ctx_lock);
        return ESP_FAIL;
    }

    /* Reset Wi-Fi station state for provisioning app */
    prov_ctx->wifi_state = NETWORK_PROV_WIFI_STA_CONNECTING;
    /* Reset connection attempts counter for new credentials */
    prov_ctx->connection_attempts_completed = 0;
    prov_ctx->prov_state = NETWORK_PROV_STATE_CRED_RECV;
    /* Execute user registered callback handler */
    execute_event_cb(NETWORK_PROV_WIFI_CRED_RECV, (void *)&wifi_cfg->sta, sizeof(wifi_cfg->sta));
    RELEASE_LOCK(prov_ctx_lock);

    return ESP_OK;
}
#endif // CONFIG_NETWORK_PROV_NETWORK_TYPE_WIFI

#ifdef CONFIG_NETWORK_PROV_NETWORK_TYPE_THREAD
static char hex_byte_to_char(uint8_t byte)
{
    byte = byte & 0x0f;
    if (byte <= 9) {
        return '0' + byte;
    }
    return 'A' + byte - 10;
}

static bool hex_to_string(uint8_t *hex, size_t hex_len, char *str, size_t str_len)
{
    if (hex_len * 2 < str_len) {
        for (size_t i = 0; i < hex_len; ++i) {
            str[2 * i + 1] = hex_byte_to_char(hex[i]);
            str[2 * i] = hex_byte_to_char(hex[i] >> 4);
        }
        str[hex_len * 2] = 0;
        return true;
    }
    return false;
}

static void debug_print_thread_dataset(otOperationalDataset *dataset)
{
    if (dataset) {
        ESP_LOGD(TAG, "Thread Network Name: %s", dataset->mNetworkName.m8);
        char str[33];
        if (hex_to_string(dataset->mNetworkKey.m8, sizeof(dataset->mNetworkKey.m8), str, sizeof(str))) {
            ESP_LOGD(TAG, "Thread Network Key: %s", str);
        }
        if (hex_to_string(dataset->mExtendedPanId.m8, sizeof(dataset->mExtendedPanId.m8), str, sizeof(str))) {
            ESP_LOGD(TAG, "Thread Extended PAN ID: %s", str);
        }
        ESP_LOGD(TAG, "Thread Channel: %d", dataset->mChannel);
        ESP_LOGD(TAG, "Thread PAN ID: %d", dataset->mPanId);
    }
}

static void thread_timeout_timer_cb(void *arg)
{
    if (!prov_ctx_lock) {
        ESP_LOGE(TAG, "Provisioning manager not initialized");
        return;
    }

    ACQUIRE_LOCK(prov_ctx_lock);
    if (!prov_ctx) {
        ESP_LOGE(TAG, "Invalid state of Provisioning app");
        RELEASE_LOCK(prov_ctx_lock);
        return;
    }

    /* Ignore stale timeout if provisioning is no longer waiting to attach
     * (e.g. already attached, failed, stopping, or idle after timer deletion). */
    if (prov_ctx->prov_state != NETWORK_PROV_STATE_DATASET_RECV) {
        RELEASE_LOCK(prov_ctx_lock);
        return;
    }

    prov_ctx->thread_state = NETWORK_PROV_THREAD_DETACHED;
    prov_ctx->prov_state = NETWORK_PROV_STATE_FAIL;
    prov_ctx->thread_detached_reason = NETWORK_PROV_THREAD_NETWORK_NOT_FOUND;
    execute_event_cb(NETWORK_PROV_THREAD_DATASET_FAIL, (void *)&prov_ctx->thread_detached_reason,
                     sizeof(prov_ctx->thread_detached_reason));
    RELEASE_LOCK(prov_ctx_lock);
    return;
}

static esp_err_t set_thread_enable(bool val)
{
    esp_openthread_lock_acquire(portMAX_DELAY);
    otInstance *instance = esp_openthread_get_instance();
    bool is_enabled = (otThreadGetDeviceRole(instance) != OT_DEVICE_ROLE_DISABLED);
    bool is_ip6_enabled =  otIp6IsEnabled(instance);
    if (val && !is_ip6_enabled) {
        if (otIp6SetEnabled(instance, val) != OT_ERROR_NONE) {
            esp_openthread_lock_release();
            return ESP_FAIL;
        }
    }
    if (val != is_enabled) {
        if (otThreadSetEnabled(instance, val) != OT_ERROR_NONE) {
            esp_openthread_lock_release();
            return ESP_FAIL;
        }
    }
    if (!val && is_ip6_enabled) {
        if (otIp6SetEnabled(instance, val) != OT_ERROR_NONE) {
            esp_openthread_lock_release();
            return ESP_FAIL;
        }
    }
    esp_openthread_lock_release();
    return ESP_OK;
}

static esp_err_t set_thread_dataset(otOperationalDatasetTlvs *dataset_tlvs)
{
    otError err = OT_ERROR_NONE;
    esp_openthread_lock_acquire(portMAX_DELAY);
    otInstance *instance = esp_openthread_get_instance();
    err = otDatasetSetActiveTlvs(instance, dataset_tlvs);
    esp_openthread_lock_release();
    return err == OT_ERROR_NONE ? ESP_OK : ESP_FAIL;
}

static void update_thread_scan_result(otActiveScanResult *result, void *context)
{
    if (!prov_ctx_lock) {
        ESP_LOGE(TAG, "Provisioning manager not initialized");
        return;
    }
    ACQUIRE_LOCK(prov_ctx_lock);

    if (!prov_ctx) {
        ESP_LOGE(TAG, "Provisioning manager not initialized");
        RELEASE_LOCK(prov_ctx_lock);
        return;
    }

    if (!prov_ctx->scanning) {
        ESP_LOGD(TAG, "Scan not running");
        RELEASE_LOCK(prov_ctx_lock);
        return;
    }

    if (!result) {
        prov_ctx->scanning = false;
        ESP_LOGD(TAG, "Scan finished");
        RELEASE_LOCK(prov_ctx_lock);
        return;
    }

    otActiveScanResult *new_result = (otActiveScanResult *)malloc(sizeof(otActiveScanResult));
    if (!new_result) {
        ESP_LOGE(TAG, "Failed to allocate memory for Thread scan result");
        RELEASE_LOCK(prov_ctx_lock);
        return;
    }
    memcpy(new_result, result, sizeof(otActiveScanResult));

    if (prov_ctx->scan_result_count < MAX_SCAN_RESULTS) {
        prov_ctx->scan_result[prov_ctx->scan_result_count] = new_result;
        prov_ctx->scan_result_count++;
    }
    RELEASE_LOCK(prov_ctx_lock);
}

esp_err_t network_prov_mgr_thread_scan_start(bool blocking, uint32_t channel_mask)
{
    if (!prov_ctx_lock) {
        ESP_LOGE(TAG, "Provisioning manager not initialized");
        return ESP_ERR_INVALID_STATE;
    }
    ACQUIRE_LOCK(prov_ctx_lock);

    if (!prov_ctx) {
        ESP_LOGE(TAG, "Provisioning manager not initialized");
        RELEASE_LOCK(prov_ctx_lock);
        return ESP_ERR_INVALID_STATE;
    }

    if (prov_ctx->prov_state != NETWORK_PROV_STATE_STARTED) {
        ESP_LOGW(TAG, "Thread scan rejected in provisioning state %d", prov_ctx->prov_state);
        RELEASE_LOCK(prov_ctx_lock);
        return ESP_ERR_INVALID_STATE;
    }

    if (prov_ctx->scanning) {
        ESP_LOGD(TAG, "Scan already running");
        RELEASE_LOCK(prov_ctx_lock);
        return ESP_OK;
    }

    /* Clear sorted list for new entries */
    for (uint8_t i = 0; i < MAX_SCAN_RESULTS; i++) {
        if (prov_ctx->scan_result[i]) {
            free(prov_ctx->scan_result[i]);
            prov_ctx->scan_result[i] = 0;
        }
    }
    prov_ctx->scan_result_count = 0;

    esp_openthread_lock_acquire(portMAX_DELAY);
    otInstance *instance = esp_openthread_get_instance();
    // Make netif enabled before start scanning
    if (!otIp6IsEnabled(instance)) {
        if (otIp6SetEnabled(instance, true) != OT_ERROR_NONE) {
            ESP_LOGE(TAG, "Failed to enable netif");
            RELEASE_LOCK(prov_ctx_lock);
            esp_openthread_lock_release();
            return ESP_FAIL;
        }
    }

    if (otThreadDiscover(instance, channel_mask, OT_PANID_BROADCAST, false, false, update_thread_scan_result, NULL) != OT_ERROR_NONE) {
        ESP_LOGE(TAG, "Failed to start scan");
        RELEASE_LOCK(prov_ctx_lock);
        esp_openthread_lock_release();
        return ESP_FAIL;
    }
    esp_openthread_lock_release();

    ESP_LOGI(TAG, "Scan started");
    prov_ctx->scanning = true;
    RELEASE_LOCK(prov_ctx_lock);

    /* If scan is to be non-blocking, return immediately */
    if (!blocking) {
        return ESP_OK;
    }

    /* Loop till scan is complete */
    bool scanning = true;
    while (scanning) {
        ACQUIRE_LOCK(prov_ctx_lock);
        scanning = (prov_ctx && prov_ctx->scanning);
        RELEASE_LOCK(prov_ctx_lock);

        /* 500ms delay is  sufficient for Thread beacons to be sent */
        vTaskDelay(500 / portTICK_PERIOD_MS);
    }
    return ESP_OK;
}

bool network_prov_mgr_thread_scan_finished(void)
{
    bool scan_finished = true;
    if (!prov_ctx_lock) {
        ESP_LOGE(TAG, "Provisioning manager not initialized");
        return scan_finished;
    }

    ACQUIRE_LOCK(prov_ctx_lock);
    if (!prov_ctx) {
        ESP_LOGE(TAG, "Provisioning manager not initialized");
        RELEASE_LOCK(prov_ctx_lock);
        return scan_finished;
    }

    scan_finished = !prov_ctx->scanning;
    RELEASE_LOCK(prov_ctx_lock);
    return scan_finished;
}

uint16_t network_prov_mgr_thread_scan_result_count(void)
{
    uint16_t rval = 0;
    if (!prov_ctx_lock) {
        ESP_LOGE(TAG, "Provisioning manager not initialized");
        return rval;
    }

    ACQUIRE_LOCK(prov_ctx_lock);
    if (!prov_ctx) {
        ESP_LOGE(TAG, "Provisioning manager not initialized");
        RELEASE_LOCK(prov_ctx_lock);
        return rval;
    }

    rval = prov_ctx->scan_result_count;
    RELEASE_LOCK(prov_ctx_lock);
    return rval;
}

const otActiveScanResult *network_prov_mgr_thread_scan_result(uint16_t index)
{
    const otActiveScanResult *rval = NULL;
    if (!prov_ctx_lock) {
        ESP_LOGE(TAG, "Provisioning manager not initialized");
        return rval;
    }

    ACQUIRE_LOCK(prov_ctx_lock);
    if (!prov_ctx) {
        ESP_LOGE(TAG, "Provisioning manager not initialized");
        RELEASE_LOCK(prov_ctx_lock);
        return rval;
    }

    if (index < MAX_SCAN_RESULTS) {
        rval = prov_ctx->scan_result[index];
    }
    RELEASE_LOCK(prov_ctx_lock);
    return rval;
}

esp_err_t network_prov_mgr_get_thread_state(network_prov_thread_state_t *state)
{
    if (!prov_ctx_lock) {
        ESP_LOGE(TAG, "Provisioning manager not initialized");
        return ESP_ERR_INVALID_STATE;
    }

    ACQUIRE_LOCK(prov_ctx_lock);
    if (prov_ctx == NULL || state == NULL) {
        RELEASE_LOCK(prov_ctx_lock);
        return ESP_FAIL;
    }

    *state = prov_ctx->thread_state;
    RELEASE_LOCK(prov_ctx_lock);
    return ESP_OK;
}

esp_err_t network_prov_mgr_get_thread_detached_reason(network_prov_thread_fail_reason_t *reason)
{
    if (!prov_ctx_lock) {
        ESP_LOGE(TAG, "Provisioning manager not initialized");
        return ESP_ERR_INVALID_STATE;
    }

    ACQUIRE_LOCK(prov_ctx_lock);
    if (prov_ctx == NULL || reason == NULL) {
        RELEASE_LOCK(prov_ctx_lock);
        return ESP_FAIL;
    }

    if (prov_ctx->thread_state != NETWORK_PROV_THREAD_DETACHED) {
        RELEASE_LOCK(prov_ctx_lock);
        return ESP_FAIL;
    }

    *reason = prov_ctx->thread_detached_reason;
    RELEASE_LOCK(prov_ctx_lock);
    return ESP_OK;
}

esp_err_t network_prov_mgr_is_thread_provisioned(bool *provisioned)
{
    if (!provisioned) {
        return ESP_ERR_INVALID_ARG;
    }

    *provisioned = false;
    otOperationalDataset dataset;
    esp_openthread_lock_acquire(portMAX_DELAY);
    otError ot_err = otDatasetGetActive(esp_openthread_get_instance(), &dataset);
    esp_openthread_lock_release();
    if (ot_err == OT_ERROR_NONE) {
        *provisioned = true;
        debug_print_thread_dataset(&dataset);
    }

    return ESP_OK;
}

esp_err_t network_prov_mgr_configure_thread_dataset(otOperationalDatasetTlvs *dataset_tlvs)
{
    esp_err_t err = ESP_OK;
    if (!prov_ctx_lock) {
        ESP_LOGE(TAG, "Provisioning manager not initialized");
        return ESP_ERR_INVALID_STATE;
    }

    ACQUIRE_LOCK(prov_ctx_lock);
    if (!prov_ctx) {
        ESP_LOGE(TAG, "Invalid state of Provisioning app");
        RELEASE_LOCK(prov_ctx_lock);
        return ESP_FAIL;
    }
    if (prov_ctx->prov_state >= NETWORK_PROV_STATE_DATASET_RECV) {
        ESP_LOGE(TAG, "Dataset already received by provisioning app");
        RELEASE_LOCK(prov_ctx_lock);
        return ESP_FAIL;
    }

    otOperationalDataset dataset;
    otError ot_err = otDatasetParseTlvs(dataset_tlvs, &dataset);
    if (ot_err != OT_ERROR_NONE) {
        prov_ctx->thread_state = NETWORK_PROV_THREAD_DETACHED;
        prov_ctx->prov_state = NETWORK_PROV_STATE_FAIL;
        prov_ctx->thread_detached_reason = NETWORK_PROV_THREAD_DATASET_INVALID;
        execute_event_cb(NETWORK_PROV_THREAD_DATASET_FAIL, (void *)&prov_ctx->thread_detached_reason,
                         sizeof(prov_ctx->thread_detached_reason));
        RELEASE_LOCK(prov_ctx_lock);
        return ESP_FAIL;
    }
    debug_print_thread_dataset(&dataset);

    err = set_thread_enable(false);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to stop Thread");
        RELEASE_LOCK(prov_ctx_lock);
        return err;
    }
    err = set_thread_dataset(dataset_tlvs);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to set Thread dataset");
        RELEASE_LOCK(prov_ctx_lock);
        return err;
    }
    err = set_thread_enable(true);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to start Thread");
        RELEASE_LOCK(prov_ctx_lock);
        return err;
    }

    /* Start the timeout timer*/
    if (esp_timer_start_once(prov_ctx->thread_timeout_timer, 20000 * 1000U) != ESP_OK) {
        ESP_LOGE(TAG, "Failed to start Thread attaching timer");
        RELEASE_LOCK(prov_ctx_lock);
        return ESP_FAIL;
    }

    /* Reset Thread state for provisioning app */
    prov_ctx->thread_state = NETWORK_PROV_THREAD_ATTACHING;
    prov_ctx->prov_state = NETWORK_PROV_STATE_DATASET_RECV;
    /* Execute user registered callback handler */
    execute_event_cb(NETWORK_PROV_THREAD_DATASET_RECV, &dataset, sizeof(dataset));
    RELEASE_LOCK(prov_ctx_lock);

    return ESP_OK;
}
#endif // CONFIG_NETWORK_PROV_NETWORK_TYPE_THREAD

static void network_prov_mgr_event_handler_internal(
    void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data)
{
    if (!prov_ctx_lock) {
        ESP_LOGE(TAG, "Provisioning manager not initialized");
        return;
    }

    ACQUIRE_LOCK(prov_ctx_lock);

    /* If pointer to provisioning application data is NULL
     * then provisioning manager is not running, therefore
     * return with error to allow the global handler to act */
    if (!prov_ctx) {
        RELEASE_LOCK(prov_ctx_lock);
        return;
    }

    if (event_base == NETWORK_PROV_MGR_PVT_EVENT && event_id == NETWORK_PROV_MGR_STOP) {
        bool should_stop = (prov_ctx->prov_state == NETWORK_PROV_STATE_STOPPING);
        RELEASE_LOCK(prov_ctx_lock);
        if (should_stop) {
            prov_stop_and_notify(true);
        }
        return;
    }

    if (prov_ctx->prov_state == NETWORK_PROV_STATE_STOPPING) {
        RELEASE_LOCK(prov_ctx_lock);
        return;
    }
#ifdef CONFIG_NETWORK_PROV_NETWORK_TYPE_WIFI
    /* If scan completed then update scan result */
    if (prov_ctx->prov_state == NETWORK_PROV_STATE_STARTED &&
            event_base == WIFI_EVENT &&
            event_id == WIFI_EVENT_SCAN_DONE) {
        update_wifi_scan_results();
    }

    /* Only handle events when credential is received and
     * Wi-Fi STA is yet to complete trying the connection */
    if (prov_ctx->prov_state < NETWORK_PROV_STATE_CRED_RECV) {
        RELEASE_LOCK(prov_ctx_lock);
        return;
    }

    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        ESP_LOGI(TAG, "STA Start");
        /* Once configuration is received through protocomm,
         * device is started as station. Once station starts,
         * wait for connection to establish with configured
         * host SSID and password */
        prov_ctx->wifi_state = NETWORK_PROV_WIFI_STA_CONNECTING;
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ESP_LOGI(TAG, "STA Got IP");
        /* Station got IP. That means configuration is successful. */
        prov_ctx->wifi_state = NETWORK_PROV_WIFI_STA_CONNECTED;
        prov_ctx->prov_state = NETWORK_PROV_STATE_SUCCESS;

        /* If auto stop is enabled (default), schedule timer to
         * stop provisioning after configured timeout. */
        if (!prov_ctx->mgr_info.capabilities.no_auto_stop) {
            ESP_LOGD(TAG, "Starting %d sec timer for stop_prov_timer_cb()",
                     CONFIG_NETWORK_PROV_AUTOSTOP_TIMEOUT);
            esp_timer_start_once(prov_ctx->autostop_timer, CONFIG_NETWORK_PROV_AUTOSTOP_TIMEOUT * 1000000ULL);
        }

        /* Execute user registered callback handler */
        execute_event_cb(NETWORK_PROV_WIFI_CRED_SUCCESS, NULL, 0);
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        if (prov_ctx->mgr_config.network_prov_wifi_conn_cfg.wifi_conn_attempts > 0) {
            prov_ctx->connection_attempts_completed += 1; /* Increasing attempt after every failure */
            if (prov_ctx->connection_attempts_completed < prov_ctx->mgr_config.network_prov_wifi_conn_cfg.wifi_conn_attempts) {
                /* Set WiFi state to NETWORK_PROV_WIFI_STA_CONN_ATTEMPT_FAILED only if the user configure wifi_conn_attempts
                 * and connection_attempts_completed are less than wifi_conn_attempts.
                 */
                prov_ctx->wifi_state = NETWORK_PROV_WIFI_STA_CONN_ATTEMPT_FAILED;
                esp_wifi_connect();
            } else {
                /* Station couldn't connect to configured host SSID */
                ESP_LOGE(TAG, "STA Disconnected");
                prov_ctx->wifi_state = NETWORK_PROV_WIFI_STA_DISCONNECTED;
            }
        } else {
            ESP_LOGE(TAG, "STA Disconnected");
            prov_ctx->wifi_state = NETWORK_PROV_WIFI_STA_DISCONNECTED;
        }

        /* In case of disconnection, update state of service and
         * run the event handler with disconnection reason as data */
        if (prov_ctx->wifi_state == NETWORK_PROV_WIFI_STA_DISCONNECTED) {
            prov_ctx->prov_state = NETWORK_PROV_STATE_FAIL;
            wifi_event_sta_disconnected_t *disconnected = (wifi_event_sta_disconnected_t *) event_data;
            ESP_LOGE(TAG, "Disconnect reason : %d", disconnected->reason);

            /* Set code corresponding to the reason for disconnection */
            switch (disconnected->reason) {
            case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
            case WIFI_REASON_AUTH_FAIL:
            case WIFI_REASON_HANDSHAKE_TIMEOUT:
            case WIFI_REASON_MIC_FAILURE:
                ESP_LOGE(TAG, "STA Auth Error");
                prov_ctx->wifi_disconnect_reason = NETWORK_PROV_WIFI_STA_AUTH_ERROR;
                break;
            case WIFI_REASON_NO_AP_FOUND:
                ESP_LOGE(TAG, "STA AP Not found");
                prov_ctx->wifi_disconnect_reason = NETWORK_PROV_WIFI_STA_AP_NOT_FOUND;
                break;
            default:
                if (prov_ctx->mgr_config.network_prov_wifi_conn_cfg.wifi_conn_attempts == 0) {
                    /* If none of the expected reasons, retry connecting to host SSID */
                    prov_ctx->wifi_state = NETWORK_PROV_WIFI_STA_CONNECTING;
                    esp_wifi_connect();
                }
            }
            if (prov_ctx->wifi_state == NETWORK_PROV_WIFI_STA_DISCONNECTED) {
                /* Execute user registered callback handler */
                network_prov_wifi_sta_fail_reason_t reason = prov_ctx->wifi_disconnect_reason;
                execute_event_cb(NETWORK_PROV_WIFI_CRED_FAIL, (void *)&reason, sizeof(reason));
            }
        }
    }
#endif // CONFIG_NETWORK_PROV_NETWORK_TYPE_WIFI
#ifdef CONFIG_NETWORK_PROV_NETWORK_TYPE_THREAD
    /* Only handle events when dataset is received and
     * Thread is yet to complete trying the connection */
    if (prov_ctx->prov_state < NETWORK_PROV_STATE_DATASET_RECV) {
        RELEASE_LOCK(prov_ctx_lock);
        return;
    }

    if (event_base == OPENTHREAD_EVENT && event_id == OPENTHREAD_EVENT_ATTACHED) {
        ESP_LOGI(TAG, "Thread attached");
        prov_ctx->thread_state = NETWORK_PROV_THREAD_ATTACHED;
        prov_ctx->prov_state = NETWORK_PROV_STATE_SUCCESS;
        /* If auto stop is enabled (default), schedule timer to
         * stop provisioning after configured timeout. */
        if (!prov_ctx->mgr_info.capabilities.no_auto_stop) {
            ESP_LOGD(TAG, "Starting %d sec timer for stop_prov_timer_cb()",
                     CONFIG_NETWORK_PROV_AUTOSTOP_TIMEOUT);
            esp_timer_start_once(prov_ctx->autostop_timer, CONFIG_NETWORK_PROV_AUTOSTOP_TIMEOUT * 1000000ULL);
        }
        esp_timer_stop(prov_ctx->thread_timeout_timer);
        /* Execute user registered callback handler */
        execute_event_cb(NETWORK_PROV_THREAD_DATASET_SUCCESS, NULL, 0);
    }

#endif // CONFIG_NETWORK_PROV_NETWORK_TYPE_THREAD

    RELEASE_LOCK(prov_ctx_lock);
}

esp_err_t network_prov_mgr_init(network_prov_mgr_config_t config)
{
    if (!prov_ctx_lock) {
        /* Create mutex if this is the first time init is being called.
         * This is created only once and never deleted because if some
         * other thread is trying to take this mutex while it is being
         * deleted from another thread then the reference may become
         * invalid and cause exception */
        prov_ctx_lock = xSemaphoreCreateMutex();
        if (!prov_ctx_lock) {
            ESP_LOGE(TAG, "Failed to create mutex");
            return ESP_ERR_NO_MEM;
        }
    }

    void *fn_ptrs[] = {
        config.scheme.prov_stop,
        config.scheme.prov_start,
        config.scheme.new_config,
        config.scheme.delete_config,
        config.scheme.set_config_service,
        config.scheme.set_config_endpoint
    };

    /* All function pointers in the scheme structure must be non-null */
    for (size_t i = 0; i < sizeof(fn_ptrs) / sizeof(fn_ptrs[0]); i++) {
        if (!fn_ptrs[i]) {
            return ESP_ERR_INVALID_ARG;
        }
    }

    if (config.mode != NETWORK_PROV_MODE_FULL &&
            config.mode != NETWORK_PROV_MODE_SESSION_ONLY) {
        ESP_LOGE(TAG, "Invalid provisioning manager mode %d", (int)config.mode);
        return ESP_ERR_INVALID_ARG;
    }

    ACQUIRE_LOCK(prov_ctx_lock);
    if (prov_ctx) {
        ESP_LOGE(TAG, "Provisioning manager already initialized");
        RELEASE_LOCK(prov_ctx_lock);
        return ESP_ERR_INVALID_STATE;
    }

    /* Allocate memory for provisioning app data */
    prov_ctx = (struct network_prov_mgr_ctx *) calloc(1, sizeof(struct network_prov_mgr_ctx));
    if (!prov_ctx) {
        ESP_LOGE(TAG, "Error allocating memory for singleton instance");
        RELEASE_LOCK(prov_ctx_lock);
        return ESP_ERR_NO_MEM;
    }

#ifdef CONFIG_NETWORK_PROV_NETWORK_TYPE_NONE
    /* No network to provision: force session-only regardless of the caller's mode, so the
     * BLE transport + protocomm session stay alive for the application's own endpoints
     * (see keep_transport_on_stop) and no network prov-config/scan/ctrl endpoints run.
     * This makes "NONE implies session-only" true for every mode check (keep_transport_on_stop
     * and network_prov_mgr_get_mode too), so callers need not set config.mode themselves. */
    config.mode = NETWORK_PROV_MODE_SESSION_ONLY;
    prov_ctx->mgr_config = config;
    prov_ctx->prov_endpoints_enabled = false;
#else
    prov_ctx->mgr_config = config;
    prov_ctx->prov_endpoints_enabled = (config.mode == NETWORK_PROV_MODE_FULL);
#endif
    prov_ctx->prov_state = NETWORK_PROV_STATE_IDLE;
    prov_ctx->mgr_info.version = NETWORK_PROV_MGR_VERSION;

    esp_err_t ret = ESP_OK;

    /* Allocate memory for provisioning scheme configuration */
    const network_prov_scheme_t *scheme = &prov_ctx->mgr_config.scheme;
    prov_ctx->prov_scheme_config = scheme->new_config();
    if (!prov_ctx->prov_scheme_config) {
        ESP_LOGE(TAG, "failed to allocate provisioning scheme configuration");
        ret = ESP_ERR_NO_MEM;
        goto exit;
    }

    /* The provisioning endpoints (prov-ctrl, prov-scan, prov-config) are
     * registered only when provisioning is enabled: always in FULL mode, or
     * via network_prov_mgr_enable_provisioning() in SESSION_ONLY mode. The
     * registration order is kept as is, since the BLE GATT handles follow it
     * and clients may cache them. */
    if (prov_ctx->prov_endpoints_enabled) {
        ret = scheme->set_config_endpoint(prov_ctx->prov_scheme_config, "prov-ctrl", 0xFF4F);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "failed to configure Network state control endpoint");
            goto exit;
        }

        ret = scheme->set_config_endpoint(prov_ctx->prov_scheme_config, "prov-scan", 0xFF50);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "failed to configure Network scanning endpoint");
            goto exit;
        }
    }

    ret = scheme->set_config_endpoint(prov_ctx->prov_scheme_config, "prov-session", 0xFF51);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "failed to configure security endpoint");
        goto exit;
    }

    if (prov_ctx->prov_endpoints_enabled) {
        ret = scheme->set_config_endpoint(prov_ctx->prov_scheme_config, "prov-config", 0xFF52);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "failed to configure Network configuration endpoint");
            goto exit;
        }
    }

    ret = scheme->set_config_endpoint(prov_ctx->prov_scheme_config, "proto-ver", 0xFF53);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "failed to configure version endpoint");
        goto exit;
    }

    /* Application specific custom endpoints will be assigned
     * incremental UUIDs starting after this value */
    prov_ctx->endpoint_uuid_used = 0xFF53;

    /* This delay is so that the client side app is notified first
     * and then the provisioning is stopped. Default is 1000ms. */
    prov_ctx->cleanup_delay = 1000;

exit:
    if (ret != ESP_OK) {
        if (prov_ctx->prov_scheme_config) {
            config.scheme.delete_config(prov_ctx->prov_scheme_config);
        }
        free(prov_ctx);
        prov_ctx = NULL;
    } else {
        s_mgr_mode = config.mode;
        execute_event_cb(NETWORK_PROV_INIT, NULL, 0);
    }
    RELEASE_LOCK(prov_ctx_lock);
    return ret;
}

void network_prov_mgr_wait(void)
{
    if (!prov_ctx_lock) {
        ESP_LOGE(TAG, "Provisioning manager not initialized");
        return;
    }

    while (1) {
        ACQUIRE_LOCK(prov_ctx_lock);
        if (prov_ctx &&
                prov_ctx->prov_state != NETWORK_PROV_STATE_IDLE) {
            RELEASE_LOCK(prov_ctx_lock);
            vTaskDelay(1000 / portTICK_PERIOD_MS);
            continue;
        }
        break;
    }
    RELEASE_LOCK(prov_ctx_lock);
}

esp_err_t network_prov_mgr_deinit(void)
{
    esp_err_t ret = ESP_FAIL;

    if (!prov_ctx_lock) {
        ESP_LOGW(TAG, "Provisioning manager not initialized");
        return ESP_OK;
    }

    ACQUIRE_LOCK(prov_ctx_lock);

    /* This will do one of these:
     * 1) if found running, stop the provisioning service (returns true)
     * 2) if service was already in the process of termination, this will
     *    wait till the service is stopped (returns false)
     * 3) if service was not running, this will return immediately (returns false)
     */
    bool service_was_running = network_prov_mgr_stop_service(1);

    /* If service was not running, its also possible that manager
     * was not even initialized */
    if (!service_was_running && !prov_ctx) {
        ESP_LOGD(TAG, "Manager already de-initialized");
        RELEASE_LOCK(prov_ctx_lock);
        vSemaphoreDelete(prov_ctx_lock);
        prov_ctx_lock = NULL;
        return ESP_OK;
    }

    if (prov_ctx->session_pc) {
        /* SESSION_ONLY mode: the transport was kept alive after provisioning
         * stopped. Tear it down now that the manager is being destroyed.
         * As in the blocking stop path, release the lock meanwhile: stopping
         * the transport waits for the BLE host task, which may be inside an
         * application endpoint handler that is waiting for this very lock. */
        protocomm_t *session_pc = prov_ctx->session_pc;
        esp_err_t (*prov_stop)(protocomm_t *) = prov_ctx->mgr_config.scheme.prov_stop;
        prov_ctx->session_pc = NULL;
        prov_ctx->prov_state = NETWORK_PROV_STATE_STOPPING;
        RELEASE_LOCK(prov_ctx_lock);
        prov_stop(session_pc);
        protocomm_delete(session_pc);
        ACQUIRE_LOCK(prov_ctx_lock);
        prov_ctx->prov_state = NETWORK_PROV_STATE_IDLE;
        /* The security handler went away with the transport, so the PoP that
         * was kept for it can be freed now */
        free_sec_params();
    }

    app_info_free_all(prov_ctx->app_info);

    if (prov_ctx->prov_scheme_config) {
        prov_ctx->mgr_config.scheme.delete_config(prov_ctx->prov_scheme_config);
    }

    /* Extract the callbacks to be called post deinit */
    network_prov_cb_func_t app_cb = prov_ctx->mgr_config.app_event_handler.event_cb;
    void *app_data = prov_ctx->mgr_config.app_event_handler.user_data;

    network_prov_cb_func_t scheme_cb = prov_ctx->mgr_config.scheme_event_handler.event_cb;
    void *scheme_data = prov_ctx->mgr_config.scheme_event_handler.user_data;

    /* If called reentrantly from prov_stop_and_notify(true)'s END callback,
     * inform that frame before freeing prov_ctx and deleting prov_ctx_lock. */
    if (prov_ctx->end_notify_task == xTaskGetCurrentTaskHandle() &&
            prov_ctx->end_notify_deinit) {
        *prov_ctx->end_notify_deinit = true;
    }

    /* Free manager context */
    free(prov_ctx);
    prov_ctx = NULL;
    RELEASE_LOCK(prov_ctx_lock);

    /* If a running service was also stopped during de-initialization
     * then NETWORK_PROV_END event also needs to be emitted before deinit */
    if (service_was_running) {
        ESP_LOGD(TAG, "execute_event_cb : %d", NETWORK_PROV_END);
        if (scheme_cb) {
            scheme_cb(scheme_data, NETWORK_PROV_END, NULL);
        }
        if (app_cb) {
            app_cb(app_data, NETWORK_PROV_END, NULL);
        }
        ret = esp_event_post(NETWORK_PROV_EVENT, NETWORK_PROV_END, NULL, 0, portMAX_DELAY);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Failed to post event NETWORK_PROV_END");
            return ret;
        }
    }

    ESP_LOGD(TAG, "execute_event_cb : %d", NETWORK_PROV_DEINIT);

    /* Execute deinit event callbacks */
    if (scheme_cb) {
        scheme_cb(scheme_data, NETWORK_PROV_DEINIT, NULL);
    }
    if (app_cb) {
        app_cb(app_data, NETWORK_PROV_DEINIT, NULL);
    }
    if (esp_event_post(NETWORK_PROV_EVENT, NETWORK_PROV_DEINIT, NULL, 0, portMAX_DELAY) != ESP_OK) {
        ESP_LOGE(TAG, "Failed to post event NETWORK_PROV_DEINIT");
    }

    vSemaphoreDelete(prov_ctx_lock);
    prov_ctx_lock = NULL;
    return ESP_OK;
}

esp_err_t network_prov_mgr_start_provisioning(network_prov_security_t security, const void *network_prov_sec_params,
                                              const char *service_name, const char *service_key)
{
    if (!prov_ctx_lock) {
        ESP_LOGE(TAG, "Provisioning manager not initialized");
        return ESP_ERR_INVALID_STATE;
    }

    ACQUIRE_LOCK(prov_ctx_lock);
    if (!prov_ctx) {
        ESP_LOGE(TAG, "Provisioning manager not initialized");
        RELEASE_LOCK(prov_ctx_lock);
        return ESP_ERR_INVALID_STATE;
    }

    if (prov_ctx->prov_state != NETWORK_PROV_STATE_IDLE) {
        ESP_LOGE(TAG, "Provisioning service already started");
        RELEASE_LOCK(prov_ctx_lock);
        return ESP_ERR_INVALID_STATE;
    }

    if (prov_ctx->session_pc) {
        ESP_LOGE(TAG, "Transport still active from the previous session, call network_prov_mgr_deinit() first");
        RELEASE_LOCK(prov_ctx_lock);
        return ESP_ERR_INVALID_STATE;
    }

    esp_err_t ret = ESP_OK;
    /* Update state so that parallel call to network_prov_mgr_start_provisioning()
     * or network_prov_mgr_stop_provisioning() or network_prov_mgr_deinit() from another
     * thread doesn't interfere with this process */
    prov_ctx->prov_state = NETWORK_PROV_STATE_STARTING;
#ifdef CONFIG_NETWORK_PROV_NETWORK_TYPE_WIFI
    uint8_t restore_wifi_flag = 0;
    wifi_config_t wifi_cfg_empty = {0}, wifi_cfg_old = {0};
    if (prov_ctx->prov_endpoints_enabled) {
        /* Start Wi-Fi in Station Mode.
         * This is necessary for scanning to work */
        ret = esp_wifi_set_mode(WIFI_MODE_STA);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Failed to set Wi-Fi mode to STA");
            goto err;
        }
        ret = esp_wifi_start();
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Failed to start Wi-Fi");
            goto err;
        }

        /* Change Wi-Fi storage to RAM temporarily and erase any old
         * credentials in RAM(i.e. without erasing the copy on NVS). Also
         * call disconnect to make sure device doesn't remain connected
         * to the AP whose credentials were present earlier */
        esp_wifi_get_config(WIFI_IF_STA, &wifi_cfg_old);
        ret = esp_wifi_set_storage(WIFI_STORAGE_RAM);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Failed to set Wi-Fi storage to RAM");
            goto err;
        }

        /* WiFi storage needs to be restored before exiting this API */
        restore_wifi_flag |= WIFI_PROV_STORAGE_BIT;
        /* Erase Wi-Fi credentials in RAM, when call disconnect and user code
         * receive WIFI_EVENT_STA_DISCONNECTED and maybe call esp_wifi_connect, at
         * this time Wi-Fi will have no configuration to connect */
        ret = esp_wifi_set_config(WIFI_IF_STA, &wifi_cfg_empty);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Failed to set empty Wi-Fi credentials");
            goto err;
        }
        /* WiFi settings needs to be restored if provisioning error before exiting this API */
        restore_wifi_flag |= WIFI_PROV_SETTING_BIT;

        ret = esp_wifi_disconnect();
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Failed to disconnect");
            goto err;
        }
    } /* prov_endpoints_enabled */
#endif // CONFIG_NETWORK_PROV_NETWORK_TYPE_WIFI

#ifdef CONFIG_ESP_PROTOCOMM_SUPPORT_SECURITY_VERSION_0
    /* Initialize app data */
    if (security == NETWORK_PROV_SECURITY_0) {
        prov_ctx->mgr_info.capabilities.no_sec = true;
    }
#endif
#ifdef CONFIG_ESP_PROTOCOMM_SUPPORT_SECURITY_VERSION_1
    if (security == NETWORK_PROV_SECURITY_1) {
        if (network_prov_sec_params) {
            static protocomm_security1_params_t sec1_params;
            // Generate internal copy of "pop", that shall be freed at the end
            char *pop = strdup(network_prov_sec_params);
            if (pop == NULL) {
                ESP_LOGE(TAG, "Failed to allocate memory for pop");
                ret = ESP_ERR_NO_MEM;
                goto err;
            }
            sec1_params.data = (const uint8_t *)pop;
            sec1_params.len = strlen(pop);
            prov_ctx->protocomm_sec_params = (const void *) &sec1_params;
        } else {
            prov_ctx->mgr_info.capabilities.no_pop = true;
        }
    }
#endif
#ifdef CONFIG_ESP_PROTOCOMM_SUPPORT_SECURITY_VERSION_2
    if (security == NETWORK_PROV_SECURITY_2) {
        if (network_prov_sec_params) {
            prov_ctx->protocomm_sec_params = network_prov_sec_params;
        }
    }
#endif
    prov_ctx->security = security;

    if (prov_ctx->prov_endpoints_enabled) {
#ifdef CONFIG_NETWORK_PROV_NETWORK_TYPE_WIFI
        esp_timer_create_args_t wifi_connect_timer_conf = {
            .callback = wifi_connect_timer_cb,
            .arg = NULL,
            .dispatch_method = ESP_TIMER_TASK,
            .name = "network_prov_wifi_connect_tm"
        };
        ret = esp_timer_create(&wifi_connect_timer_conf, &prov_ctx->wifi_connect_timer);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Failed to create Wi-Fi connect timer");
            goto err;
        }
#endif // CONFIG_NETWORK_PROV_NETWORK_TYPE_WIFI
#ifdef CONFIG_NETWORK_PROV_NETWORK_TYPE_THREAD
        esp_timer_create_args_t thread_timeout_timer_conf = {
            .callback = thread_timeout_timer_cb,
            .arg = NULL,
            .dispatch_method = ESP_TIMER_TASK,
            .name = "thread_prov_timeout_tm"
        };
        ret = esp_timer_create(&thread_timeout_timer_conf, &prov_ctx->thread_timeout_timer);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Failed to create Thread attaching timeout timer");
            goto err;
        }
#endif // CONFIG_NETWORK_PROV_NETWORK_TYPE_THREAD

        /* If auto stop on completion is enabled (default) create the stopping timer */
        if (!prov_ctx->mgr_info.capabilities.no_auto_stop) {
            /* Create timer object as a member of app data */
            esp_timer_create_args_t autostop_timer_conf = {
                .callback = stop_prov_timer_cb,
                .arg = NULL,
                .dispatch_method = ESP_TIMER_TASK,
                .name = "network_prov_autostop_tm"
            };
            ret = esp_timer_create(&autostop_timer_conf, &prov_ctx->autostop_timer);
            if (ret != ESP_OK) {
                ESP_LOGE(TAG, "Failed to create auto-stop timer");
#ifdef CONFIG_NETWORK_PROV_NETWORK_TYPE_WIFI
                esp_timer_delete(prov_ctx->wifi_connect_timer);
#endif // CONFIG_NETWORK_PROV_NETWORK_TYPE_WIFI
#ifdef CONFIG_NETWORK_PROV_NETWORK_TYPE_THREAD
                esp_timer_delete(prov_ctx->thread_timeout_timer);
#endif // CONFIG_NETWORK_PROV_NETWORK_TYPE_THREAD
                goto err;
            }
        }

        /* Used by the asynchronous stop path, see network_prov_mgr_stop_service() */
        esp_timer_create_args_t cleanup_delay_timer = {
            .callback = cleanup_delay_timer_cb,
            .arg = NULL,
            .dispatch_method = ESP_TIMER_TASK,
            .name = "cleanup_delay_tm"
        };
        ret = esp_timer_create(&cleanup_delay_timer, &prov_ctx->cleanup_delay_timer);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Failed to create cleanup delay timer");
#ifdef CONFIG_NETWORK_PROV_NETWORK_TYPE_WIFI
            if (prov_ctx->wifi_connect_timer) {
                esp_timer_delete(prov_ctx->wifi_connect_timer);
            }
#endif // CONFIG_NETWORK_PROV_NETWORK_TYPE_WIFI
#ifdef CONFIG_NETWORK_PROV_NETWORK_TYPE_THREAD
            if (prov_ctx->thread_timeout_timer) {
                esp_timer_delete(prov_ctx->thread_timeout_timer);
            }
#endif // CONFIG_NETWORK_PROV_NETWORK_TYPE_THREAD
            if (prov_ctx->autostop_timer) {
                esp_timer_delete(prov_ctx->autostop_timer);
            }
            goto err;
        }
    } /* prov_endpoints_enabled */

    /* System APIs for BLE / Wi-Fi / Thread will be called inside network_prov_mgr_start_service(),
     * which may trigger system level events. Hence, releasing the context lock will
     * ensure that network_prov_mgr_event_handler() doesn't block the global event_loop
     * handler when system events need to be handled */
    RELEASE_LOCK(prov_ctx_lock);

    /* Start provisioning service */
    ret = network_prov_mgr_start_service(service_name, service_key);
    if (ret != ESP_OK) {
        if (prov_ctx->autostop_timer) {
            esp_timer_delete(prov_ctx->autostop_timer);
        }
#ifdef CONFIG_NETWORK_PROV_NETWORK_TYPE_WIFI
        if (prov_ctx->wifi_connect_timer) {
            esp_timer_delete(prov_ctx->wifi_connect_timer);
        }
#endif
#ifdef CONFIG_NETWORK_PROV_NETWORK_TYPE_THREAD
        if (prov_ctx->thread_timeout_timer) {
            esp_timer_delete(prov_ctx->thread_timeout_timer);
        }
#endif
        if (prov_ctx->cleanup_delay_timer) {
            esp_timer_delete(prov_ctx->cleanup_delay_timer);
        }
    }
    ACQUIRE_LOCK(prov_ctx_lock);
    if (ret == ESP_OK) {
        if (prov_ctx->prov_endpoints_enabled) {
            prov_ctx->prov_state = NETWORK_PROV_STATE_STARTED;
        } else {
            /* SESSION_ONLY mode without provisioning: there is no state machine
             * to run, so land directly in the kept-alive session state that a
             * stop would otherwise reach. wait() returns at once, NETWORK_PROV_END
             * is never sent and only deinit() tears the transport down. */
            prov_ctx->session_pc = prov_ctx->pc;
            prov_ctx->pc = NULL;
            prov_ctx->prov_state = NETWORK_PROV_STATE_IDLE;
        }
        /* Execute user registered callback handler */
        execute_event_cb(NETWORK_PROV_START, NULL, 0);
        goto exit;
    }

err:
    prov_ctx->prov_state = NETWORK_PROV_STATE_IDLE;
#ifdef CONFIG_NETWORK_PROV_NETWORK_TYPE_WIFI
    if (restore_wifi_flag & WIFI_PROV_SETTING_BIT) {
        /* Restore current WiFi settings, since provisioning start has failed */
        esp_wifi_set_config(WIFI_IF_STA, &wifi_cfg_old);
    }
#endif
exit:
#ifdef CONFIG_NETWORK_PROV_NETWORK_TYPE_WIFI
    if (restore_wifi_flag & WIFI_PROV_STORAGE_BIT) {
        /* Restore WiFi storage back to FLASH */
        esp_wifi_set_storage(WIFI_STORAGE_FLASH);
    }
#endif
    RELEASE_LOCK(prov_ctx_lock);
    return ret;
}

void network_prov_mgr_stop_provisioning(void)
{
    if (!prov_ctx_lock) {
        ESP_LOGE(TAG, "Provisioning manager not initialized");
        return;
    }

    ACQUIRE_LOCK(prov_ctx_lock);

    /* Launches task for stopping the provisioning service. This will do one of these:
     * 1) start a task for stopping the provisioning service (returns true)
     * 2) if service was already in the process of termination, this will
     *    wait till the service is stopped (returns false)
     * 3) if service was not running, this will return immediately (returns false)
     */
    network_prov_mgr_stop_service(0);

    RELEASE_LOCK(prov_ctx_lock);
}

#ifdef CONFIG_NETWORK_PROV_NETWORK_TYPE_WIFI
esp_err_t network_prov_mgr_reset_wifi_provisioning(void)
{
    esp_err_t ret = esp_wifi_restore();

    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "esp_wifi_restore fail, ret is %d", ret);
        ret = ESP_FAIL;
    }

    return ret;
}

esp_err_t network_prov_mgr_reset_wifi_sm_state_on_failure(void)
{
    if (!prov_ctx_lock) {
        ESP_LOGE(TAG, "Provisioning manager not initialized");
        return ESP_ERR_INVALID_STATE;
    }

    ACQUIRE_LOCK(prov_ctx_lock);

    esp_err_t err = ESP_OK;
    if (!prov_ctx) {
        ESP_LOGE(TAG, "Provisioning manager not initialized");
        err = ESP_ERR_INVALID_STATE;
        goto exit;
    }
    /* If already in STARTED state, reset has already been performed (e.g., by firmware).
     * Return success as the device is effectively already reset and in provisioning mode. */
    if (prov_ctx->prov_state == NETWORK_PROV_STATE_STARTED) {
        ESP_LOGD(TAG, "Reset already performed, device already in provisioning mode");
        goto exit;
    }

    if (prov_ctx->prov_state != NETWORK_PROV_STATE_FAIL) {
        ESP_LOGE(TAG, "Trying reset when not in failure state. Current state: %d", prov_ctx->prov_state);
        err = ESP_ERR_INVALID_STATE;
        goto exit;
    }

    wifi_config_t wifi_cfg = {0};

    err = esp_wifi_set_config(WIFI_IF_STA, &wifi_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to set wifi config, 0x%x", err);
        goto exit;
    }

    /* Reset connection attempts counter to allow full wifi_conn_attempts retries */
    prov_ctx->connection_attempts_completed = 0;
    prov_ctx->prov_state = NETWORK_PROV_STATE_STARTED;

exit:
    RELEASE_LOCK(prov_ctx_lock);
    return err;
}

esp_err_t network_prov_mgr_reset_wifi_sm_state_for_reprovision(void)
{
    if (!prov_ctx_lock) {
        ESP_LOGE(TAG, "Provisioning manager not initialized");
        return ESP_ERR_INVALID_STATE;
    }

    ACQUIRE_LOCK(prov_ctx_lock);

    esp_err_t ret = ESP_OK;
    wifi_config_t wifi_cfg_empty = {0};
    uint8_t restore_wifi_flag = 0;

    if (!prov_ctx || prov_ctx->prov_state == NETWORK_PROV_STATE_IDLE ||
            prov_ctx->prov_state == NETWORK_PROV_STATE_STARTING ||
            prov_ctx->prov_state == NETWORK_PROV_STATE_STOPPING) {
        ESP_LOGE(TAG, "Provisioning service not active");
        ret = ESP_ERR_INVALID_STATE;
        goto exit;
    }

    if (!prov_ctx->mgr_info.capabilities.no_auto_stop) {
        ESP_LOGE(TAG, "Execute network_prov_mgr_disable_auto_stop() before calling this API");
        ret = ESP_ERR_INVALID_STATE;
        goto exit;
    }

    ret = esp_wifi_set_storage(WIFI_STORAGE_RAM);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to set Wi-Fi storage to RAM");
        goto exit;
    }
    restore_wifi_flag |= WIFI_PROV_STORAGE_BIT;

    ret = esp_wifi_set_config(WIFI_IF_STA, &wifi_cfg_empty);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to set empty Wi-Fi credentials, 0x%x", ret);
        goto exit;
    }

    ret = esp_wifi_disconnect();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to disconnect wifi, 0x%x", ret);
        goto exit;
    }

    prov_ctx->prov_state = NETWORK_PROV_STATE_STARTED;
    execute_event_cb(NETWORK_PROV_START, NULL, 0);

exit:
    if (restore_wifi_flag & WIFI_PROV_STORAGE_BIT) {
        esp_wifi_set_storage(WIFI_STORAGE_FLASH);
    }
    RELEASE_LOCK(prov_ctx_lock);
    return ret;
}
#endif // CONFIG_NETWORK_PROV_NETWORK_TYPE_WIFI

#ifdef CONFIG_NETWORK_PROV_NETWORK_TYPE_THREAD
esp_err_t network_prov_mgr_reset_thread_provisioning(void)
{
    otInstance *instance = esp_openthread_get_instance();
    esp_openthread_lock_acquire(portMAX_DELAY);
    if (otInstanceErasePersistentInfo(instance) != OT_ERROR_NONE) {
        ESP_LOGE(TAG, "Failed to Erase Thread Network Info");
        esp_openthread_lock_release();
        return ESP_FAIL;
    }
    esp_openthread_lock_release();
    return ESP_OK;
}

esp_err_t network_prov_mgr_reset_thread_sm_state_on_failure(void)
{
    if (!prov_ctx_lock) {
        ESP_LOGE(TAG, "Provisioning manager not initialized");
        return ESP_ERR_INVALID_STATE;
    }

    ACQUIRE_LOCK(prov_ctx_lock);

    esp_err_t err = ESP_OK;
    otInstance *instance = esp_openthread_get_instance();

    esp_openthread_lock_acquire(portMAX_DELAY);
    if (!prov_ctx) {
        ESP_LOGE(TAG, "Provisioning manager not initialized");
        err = ESP_ERR_INVALID_STATE;
        goto exit;
    }
    /* If already in STARTED state, reset has already been performed (e.g., by firmware).
     * Return success as the device is effectively already reset and in provisioning mode. */
    if (prov_ctx->prov_state == NETWORK_PROV_STATE_STARTED) {
        ESP_LOGD(TAG, "Reset already performed, device already in provisioning mode");
        goto exit;
    }

    if (prov_ctx->prov_state != NETWORK_PROV_STATE_FAIL) {
        ESP_LOGE(TAG, "Trying reset when not in failure state. Current state: %d", prov_ctx->prov_state);
        err = ESP_ERR_INVALID_STATE;
        goto exit;
    }

    if (otThreadSetEnabled(instance, false) != OT_ERROR_NONE) {
        ESP_LOGE(TAG, "Failed to stop Thread");
        err = ESP_FAIL;
        goto exit;
    }

    if (otIp6SetEnabled(instance, false) != OT_ERROR_NONE) {
        ESP_LOGE(TAG, "Failed to disable Thread netif");
        err = ESP_FAIL;
        goto exit;
    }

    if (otInstanceErasePersistentInfo(instance) != OT_ERROR_NONE) {
        ESP_LOGE(TAG, "Failed to erase Thread network info");
        err = ESP_FAIL;
        goto exit;
    }

    prov_ctx->prov_state = NETWORK_PROV_STATE_STARTED;

exit:
    esp_openthread_lock_release();
    RELEASE_LOCK(prov_ctx_lock);
    return err;
}

esp_err_t network_prov_mgr_reset_thread_sm_state_for_reprovision(void)
{
    if (!prov_ctx_lock) {
        ESP_LOGE(TAG, "Provisioning manager not initialized");
        return ESP_ERR_INVALID_STATE;
    }

    ACQUIRE_LOCK(prov_ctx_lock);

    esp_err_t ret = ESP_OK;
    otInstance *instance = esp_openthread_get_instance();

    esp_openthread_lock_acquire(portMAX_DELAY);
    if (!prov_ctx || prov_ctx->prov_state == NETWORK_PROV_STATE_IDLE ||
            prov_ctx->prov_state == NETWORK_PROV_STATE_STARTING ||
            prov_ctx->prov_state == NETWORK_PROV_STATE_STOPPING) {
        ESP_LOGE(TAG, "Provisioning service not active");
        ret = ESP_ERR_INVALID_STATE;
        goto exit;
    }
    if (!prov_ctx->mgr_info.capabilities.no_auto_stop) {
        ESP_LOGE(TAG, "Execute network_prov_mgr_disable_auto_stop() before calling this API");
        ret = ESP_ERR_INVALID_STATE;
        goto exit;
    }

    if (otThreadSetEnabled(instance, false) != OT_ERROR_NONE) {
        ESP_LOGE(TAG, "Failed to stop Thread");
        ret = ESP_FAIL;
        goto exit;
    }

    if (otIp6SetEnabled(instance, false) != OT_ERROR_NONE) {
        ESP_LOGE(TAG, "Failed to disable Thread netif");
        ret = ESP_FAIL;
        goto exit;
    }

    prov_ctx->prov_state = NETWORK_PROV_STATE_STARTED;
    execute_event_cb(NETWORK_PROV_START, NULL, 0);

exit:
    esp_openthread_lock_release();
    RELEASE_LOCK(prov_ctx_lock);
    return ret;
}
#endif // CONFIG_NETWORK_PROV_NETWORK_TYPE_THREAD
