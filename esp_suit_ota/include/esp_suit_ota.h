/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "esp_event.h"
#include "esp_partition.h"
#include "esp_app_desc.h"
#include "sdkconfig.h"
#include "esp_suit_ota_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---------- identifiers, keys, targets ---------- */

typedef struct {
    const uint8_t *ptr;
    size_t len;
} esp_suit_ota_span_t;

#define ESP_SUIT_OTA_SPAN(lit)  { (const uint8_t *)(lit), sizeof(lit) - 1 }

/** @brief A SUIT component identifier: an array of byte strings, for example ["esp32c5", "app"]. */
typedef struct {
    const esp_suit_ota_span_t *parts;
    size_t num_parts;
} esp_suit_ota_cid_t;

#define ESP_SUIT_OTA_CID_MAX_PARTS  4
#define ESP_SUIT_OTA_UUID_LEN       16    /*!< Vendor, class and device identifiers are UUIDs */
#define ESP_SUIT_OTA_DIGEST_LEN     32    /*!< SHA-256 */
#define ESP_SUIT_OTA_KEY_POINT_LEN  65    /*!< Uncompressed P-256 public key: 0x04 || X || Y */
#define ESP_SUIT_OTA_SHARED_LEN     32    /*!< X coordinate of an ECDH shared point */
#define ESP_SUIT_OTA_SLOT_NAME_MAX  15    /*!< Longest target name handed to a slots backend */
#define ESP_SUIT_OTA_APP_SLOT_NONE  0xFF  /*!< commit() of a release without an app */

/* COSE algorithm identifiers an encryption policy may name, draft-ietf-suit-mti profiles */
#define ESP_SUIT_OTA_ALG_A128GCM            1
#define ESP_SUIT_OTA_ALG_A256GCM            3
#define ESP_SUIT_OTA_ALG_A128CTR            (-65534)
#define ESP_SUIT_OTA_ALG_A256CTR            (-65532)
#define ESP_SUIT_OTA_ALG_ECDH_ES_A128KW     (-29)
#define ESP_SUIT_OTA_ALG_ECDH_ES_A256KW     (-31)
#define ESP_SUIT_OTA_ID_MAX         64    /*!< Component identifier as text, parts joined with '/' */
#define ESP_SUIT_OTA_EVENT_URI_MAX  128   /*!< URI carried in a component event */
#define ESP_SUIT_OTA_ETAG_MAX       64    /*!< Manifest ETag kept by a getter */

/** @brief A trusted P-256 public key as an uncompressed point (65 bytes, 0x04 || X || Y). */
typedef struct {
    const uint8_t *point;
    size_t point_len;
} esp_suit_ota_key_t;

typedef enum {
    ESP_SUIT_VERIFY_DIGEST = 0,      /*!< Manifest digest only (data partitions) */
    ESP_SUIT_VERIFY_APP_IMAGE,       /*!< Digest plus esp_ota_end() app image verification */
} esp_suit_ota_verify_t;

/**
 * @brief A place bytes go when the target is not a flash partition.
 *
 * The core computes the SUIT digest over the bytes it writes, so a sink cannot misreport
 * what it received. open, write and close are required.
 *
 * read is optional (NULL, or a call that returns ESP_ERR_NOT_SUPPORTED). Without it, image-match
 * on a component staged in this campaign uses the digest the core verified when the resource
 * ended; an installed image cannot be recognized, so the component is always fetched, and the
 * sink cannot be the source of suit-directive-copy. close() may return the digest the target
 * computed, or ESP_ERR_NOT_SUPPORTED. abort is optional.
 */
typedef struct {
    esp_err_t (*open)(void *ctx, size_t total_size);
    esp_err_t (*write)(void *ctx, size_t offset, const void *data, size_t len);
    esp_err_t (*read)(void *ctx, size_t offset, void *data, size_t len);
    esp_err_t (*close)(void *ctx, uint8_t digest_out[ESP_SUIT_OTA_DIGEST_LEN]);
    esp_err_t (*abort)(void *ctx);
    void *ctx;
} esp_suit_ota_sink_ops_t;

typedef struct esp_suit_ota_transport esp_suit_ota_transport_t;

/**
 * @brief Read up to cap bytes of the resource the context points at.
 *
 * state is this getter's own slot: NULL on the first call of a campaign, and whatever the getter
 * stored there afterwards. close() receives the same pointer and owns freeing it.
 *
 * @param[out] out_len  Bytes placed in buf. 0 together with ESP_OK means the resource ended.
 * @return ESP_OK, ESP_ERR_SUIT_OTA_NOT_MODIFIED when the server answered 304 for the manifest, or any
 *         other error, which ends the campaign. out_len is 0 whenever the return is not ESP_OK.
 */
typedef esp_err_t (*esp_suit_ota_get_fn)(esp_suit_ota_transport_t *t, void **state, uint8_t *buf, size_t cap,
                                         size_t *out_len);
typedef void (*esp_suit_ota_close_fn)(void *state);

/* ---------- slots backend ---------- */

/**
 * @brief What a slots backend says about one named target.
 *
 * staging is where the new image is written. active is where the installed image is now; the core
 * reads it back to decide whether the component is already installed.
 */
typedef struct {
    const esp_partition_t *staging;
    const esp_partition_t *active;
    uint8_t slot_index;       /*!< Index the target takes after activation */
    uint8_t active_index;     /*!< Index the target is at now */
    bool is_app;              /*!< An OTA app slot: verified as an app image, selected by otadata */
    bool copy_to_active;      /*!< Copy staging into active, as copy_to_live does for a map entry */
} esp_suit_ota_target_t;

/** @brief One line of the flip the core asks the backend to record. */
typedef struct {
    const char *name;
    uint8_t new_index;
} esp_suit_ota_flip_t;

/**
 * @brief A backend that owns A/B slot selection, the flip and the rollback of data partitions.
 *
 * The core never reads or writes the backend's own record. resolve() gives the partitions of a
 * named target (esp_suit_ota_map_entry_t.slots). During activate(), after the release is recorded
 * pending, commit() records the new indices and activated() says the release waits for the
 * application's verdict; both run before the release goes live, and when either or a later step
 * fails, revert() undoes the flip.
 * Only resolve() and commit() are required. The esp-ota-slots directory of this component holds
 * one backend: esp_suit_ota_slots_ops().
 *
 * A backend that cannot work at all returns ESP_ERR_INVALID_STATE from resolve(), check_set() or
 * commit(); the core reports that as ESP_ERR_SUIT_OTA_SLOTS.
 */
typedef struct {
    /** @brief Partitions of the named target. ESP_ERR_NOT_FOUND for an unknown name. */
    esp_err_t (*resolve)(void *user, const char *name, esp_suit_ota_target_t *out);
    /** @brief Optional: refuse a release that updates part of a set that must move together. */
    esp_err_t (*check_set)(void *user, const char *const *names, size_t n);
    /** @brief Record the flip. app_slot is ESP_SUIT_OTA_APP_SLOT_NONE for a data-only release. */
    esp_err_t (*commit)(void *user, const esp_suit_ota_flip_t *flips, size_t n, uint8_t app_slot,
                        uint32_t campaign_id);
    /** @brief Optional: the activation finished and the release waits for a verdict. */
    esp_err_t (*activated)(void *user);
    /** @brief Optional: undo the last commit(), called when a later step of activate() fails. */
    esp_err_t (*revert)(void *user);
    /** @brief Optional: true while a release waits for a verdict; begin() then refuses. */
    bool (*is_pending)(void *user);
    /**
     * @brief Optional: the verdict on the campaign commit() recorded. *kept is true when the
     * application confirmed it, false when it was reverted. Without it a confirmed data-only
     * release counts as kept.
     */
    esp_err_t (*outcome)(void *user, uint32_t campaign_id, bool *kept);
    void *user;
} esp_suit_ota_slots_ops_t;

/**
 * @brief Binds one component identifier to a target.
 *
 * Set exactly one of target_partition, slots or sink. live_partition and copy_to_live belong to
 * a data target_partition:
 *
 *   app, no live_partition      target_partition is the spare OTA slot (ota_0 to ota_15); otadata
 *                               switches the app
 *   data, no live_partition     target_partition is the live partition, written in place
 *   data, live_partition        target_partition is a staging partition, live_partition is live
 *   data, live_partition
 *       plus copy_to_live       the same, and the staged bytes are copied into live and re-verified:
 *                               during activate() for a data-only release, after the new app is
 *                               confirmed for a release with an app
 *   slots                       a target name the slots backend (cfg.slots_ops) resolves: an A/B
 *                               pair, a staging/live COPY pair, or the OTA app slots
 *   sink                        a target that is not a flash partition
 *   sink plus boot_partition    a sink that installs an app into boot_partition (for example one
 *                               that decrypts a pre-encrypted image into an OTA slot)
 *
 * No two components of a release may map to the same partition or sink, and a release has at
 * most one app component (an app target_partition, or a sink with boot_partition).
 *
 * A staging component of an encrypted release (draft-ietf-suit-firmware-encryption section 4)
 * is an ordinary data entry: the ciphertext is fetched into it, then suit-directive-copy decrypts
 * it into the real component. It is not recorded as installed.
 */
typedef struct {
    esp_suit_ota_cid_t id;
    esp_suit_ota_verify_t verify;
    const esp_partition_t *target_partition;  /*!< Bytes are written here */
    const esp_partition_t *live_partition;    /*!< Optional, data only: where the installed image is now; must be a data partition */
    bool copy_to_live;                        /*!< Copy target_partition into live_partition during activate(); needs live_partition */
    const char *slots;                        /*!< Target name handed to cfg.slots_ops->resolve() */
    const esp_suit_ota_sink_ops_t *sink;      /*!< Custom target */
    /**
     * Optional, with sink only: the app slot the sink's image boots from. The release is then an
     * app release: activate() records it pending and sets restart_needed, but does not touch
     * otadata. The application calls esp_ota_set_boot_partition(boot_partition) and restarts; the
     * release is recorded once that app is confirmed, and dropped if it rolls back.
     */
    const esp_partition_t *boot_partition;
} esp_suit_ota_map_entry_t;

/**
 * @brief Agree a shared secret with the ephemeral public key of a release.
 *
 * peer is an uncompressed P-256 point, 65 bytes starting with 0x04. Write the 32-byte X
 * coordinate of the shared point to out. Return ESP_ERR_SUIT_OTA_DECRYPT when this device
 * holds no key for the release; anything else is reported as it is.
 *
 * This exists so the private key can stay in hardware. A production build points it at eFuse
 * or at the Key Manager, and the key never reaches the SUIT code.
 */
typedef esp_err_t (*esp_suit_ota_agree_fn)(void *user, const uint8_t peer[ESP_SUIT_OTA_KEY_POINT_LEN],
                                           uint8_t out[ESP_SUIT_OTA_SHARED_LEN]);

typedef struct {
    const esp_suit_ota_key_t *keys;
    size_t num_keys;
    const uint8_t (*vendor_ids)[ESP_SUIT_OTA_UUID_LEN];       /*!< Accepted vendor UUIDs */
    size_t num_vendor_ids;
    const uint32_t *vendor_pens;           /*!< Accepted vendor private enterprise numbers, 1.3.6.1.4.1.<pen> */
    size_t num_vendor_pens;
    const uint8_t (*class_ids)[ESP_SUIT_OTA_UUID_LEN];
    size_t num_class_ids;
    const uint8_t *device_id;              /*!< Optional 16-byte device identifier */
    const esp_suit_ota_map_entry_t *map;   /*!< Every component of a release needs an entry here */
    size_t map_len;
    const esp_suit_ota_slots_ops_t *slots_ops;  /*!< Optional slots backend for map entries that name slots */
    /*
     * Encrypted payloads, draft-ietf-suit-firmware-encryption. A release wraps its content key
     * for this device with ECDH-ES, so the device needs its own P-256 private key. Give the raw
     * 32-byte scalar in decrypt_key, or leave that NULL and set decrypt_agree, which lets the
     * key stay in eFuse or in the Key Manager and never enter memory. Both NULL means the device
     * takes plaintext payloads only, and an encrypted one fails with ESP_ERR_SUIT_OTA_DECRYPT.
     */
    const uint8_t *decrypt_key;            /*!< 32-byte P-256 private scalar, big endian */
    esp_suit_ota_agree_fn decrypt_agree;   /*!< ECDH with the manifest's ephemeral key; preferred in production */
    void *decrypt_user;                    /*!< Handed to decrypt_agree */
    /*
     * The algorithm policy of draft-ietf-suit-firmware-encryption section 11. The recipient
     * verifies that the algorithms a release names are the ones it expects, and rejects the
     * release otherwise, which stops a downgrade such as an AEAD cipher swapped for one with no
     * integrity. Leave a list NULL to accept every algorithm this build supports.
     *
     * Example, to accept nothing but the suit-sha256-esp256-ecdh-a128gcm profile:
     *   static const int64_t content[] = { ESP_SUIT_OTA_ALG_A128GCM };
     *   static const int64_t kex[]     = { ESP_SUIT_OTA_ALG_ECDH_ES_A128KW };
     */
    const int64_t *content_algs;           /*!< Accepted content encryption algorithms */
    size_t num_content_algs;
    const int64_t *kex_algs;               /*!< Accepted key exchange algorithms */
    size_t num_kex_algs;
} esp_suit_ota_config_t;

/* ---------- transport context ---------- */

/** @brief Which registered getter a resource travels through. Chosen from the scheme of its URI. */
typedef enum {
    ESP_SUIT_MODE_HTTPS = 0,      /*!< "https" and "http" */
    ESP_SUIT_MODE_BLE,            /*!< "ble" */
    ESP_SUIT_MODE_CUSTOM,         /*!< every other scheme */
} esp_suit_ota_mode_t;

typedef struct {
    esp_suit_ota_get_fn get;      /*!< NULL: this device has no such link */
    esp_suit_ota_close_fn close;
    void *cfg;                    /*!< Yours: certificates, link parameters */
    void *state;                  /*!< The getter's connection state, owned by the getter */
} esp_suit_ota_getter_t;

/**
 * @brief The links this device has, and what the running getter is told.
 *
 * You register the getters you have and set url to the manifest. From there feed() maintains it:
 * at every component it sets url to that component's URI and mode to the getter its scheme names.
 */
struct esp_suit_ota_transport {
    esp_suit_ota_getter_t https, ble, custom;   /*!< Set by you: register what this device has */
    /* ---- destination: url is yours for the manifest, then feed() owns all of it ---- */
    esp_suit_ota_mode_t mode;     /*!< Which of the three is fetching now */
    const char *url;              /*!< Current URI; a relative one is resolved against the manifest's URL */
    size_t offset;                /*!< Byte offset inside url: resume, or a one-file envelope */
    size_t len;                   /*!< Bytes remaining for this resource, ESP_SUIT_OTA_LEN_UNKNOWN for the manifest */
    size_t component;             /*!< Index of the component being fetched */
    uint32_t epoch;               /*!< Incremented on every redirect; a getter reopens when it changes */
    bool done;                    /*!< Nothing left to fetch: call esp_suit_ota_commit() */
    bool allow_not_modified;      /*!< Getter may answer ESP_ERR_SUIT_OTA_NOT_MODIFIED (manifest only) */
    char manifest_etag[ESP_SUIT_OTA_ETAG_MAX];       /*!< A getter may leave the manifest's ETag here; kept at activation */
    char manifest_url[CONFIG_ESP_SUIT_OTA_URI_MAX];  /*!< A getter may leave the manifest's final URL here, after
                                                          redirects; relative URIs resolve against it (RFC 3986 5.1.3) */
};

#define ESP_SUIT_OTA_LEN_UNKNOWN  SIZE_MAX

/**
 * @brief Dispatch to the getter of the resource being fetched.
 *
 * @param t        The campaign's transport.
 * @param buf      Where the bytes go.
 * @param cap      Size of buf.
 * @param[out] out_len  Bytes placed in buf; 0 with ESP_OK means the resource ended, so feed() is
 *                      called with len 0 next.
 * @return ESP_OK; ESP_ERR_SUIT_OTA_NO_TRANSPORT when no getter serves the current URI;
 *         ESP_ERR_INVALID_ARG; ESP_ERR_INVALID_SIZE when a getter reports more than cap; or the
 *         getter's own error.
 */
esp_err_t esp_suit_ota_transport_get(esp_suit_ota_transport_t *t, uint8_t *buf, size_t cap, size_t *out_len);

/* ---------- what the manifest says ---------- */

typedef enum {
    ESP_SUIT_COMP_NEEDED = 0,
    ESP_SUIT_COMP_ALREADY_INSTALLED,
    ESP_SUIT_COMP_STAGED_VERIFIED,
} esp_suit_ota_comp_state_t;

typedef struct {
    char id[ESP_SUIT_OTA_ID_MAX]; /*!< Identifier parts joined with '/' */
    char uri[CONFIG_ESP_SUIT_OTA_URI_MAX];
    bool integrated;              /*!< Payload travels inside the envelope */
    uint32_t size;
    uint8_t digest[ESP_SUIT_OTA_DIGEST_LEN];
    esp_suit_ota_verify_t verify;
    esp_suit_ota_comp_state_t state;
    uint32_t bytes_written;
} esp_suit_ota_component_t;

typedef struct {
    uint64_t sequence_number;
    size_t num_components;
    size_t num_pending;           /*!< Components that still need bytes */
    char description[CONFIG_ESP_SUIT_OTA_TEXT_CAP];
} esp_suit_ota_info_t;

typedef struct esp_suit_ota_ctx *esp_suit_ota_handle_t;

/* ---------- the campaign ---------- */

/**
 * @brief Start a campaign. t may be NULL for a stream the transport's own engine delivers.
 *
 * A campaign always starts from the first byte. Nothing is kept across a power cut, and a
 * campaign that is cut short leaves the live partitions untouched, except a data target that is
 * written in place. t->url is the manifest's URL; feed() then points it at each resource, and
 * end() gives the caller's pointer back.
 *
 * @param cfg  Keys, identities and the component map. Copied; the arrays it points to must
 *             outlive the handle.
 * @param t    Transport, or NULL for a stream.
 * @param[out] out  The handle.
 * @return ESP_OK; ESP_ERR_INVALID_ARG, also for a t->url longer than CONFIG_ESP_SUIT_OTA_URI_MAX - 1;
 *         ESP_ERR_SUIT_OTA_STATE while the running app is PENDING_VERIFY, or while an activated app release waits for the restart,
 *         or while a slots backend waits for its verdict (the feed reports it too, when a release does not update a live
 *         partition that a failed pending copy was writing);
 *         ESP_ERR_SUIT_OTA_NO_TRANSPORT when no getter serves t->url;
 *         ESP_ERR_NO_MEM; or the NVS error when the stored release state cannot be read or written, or
 *         the error reading the running app's state.
 */
esp_err_t esp_suit_ota_begin(const esp_suit_ota_config_t *cfg, esp_suit_ota_transport_t *t,
                             esp_suit_ota_handle_t *out);

/**
 * @brief Consume bytes. Payload bytes go to their targets, boundaries are verified.
 *
 * In stream mode *used may be less than len when an integrated payload ended and the rest
 * belongs to the next envelope entry: feed the remainder again. In URL mode a resource longer
 * than its declared size is an error. len == 0 means "this resource ended".
 * @param h     The handle.
 * @param data  Bytes, may be NULL when len is 0.
 * @param len   Number of bytes; 0 ends the current resource.
 * @param[out] used  Bytes consumed.
 * @return ESP_OK continue; ESP_SUIT_OTA_READY all staged and verified; ESP_ERR_SUIT_OTA_UP_TO_DATE
 *         when every component is already installed (not a failure, no abort event); another
 *         error otherwise, which every later call returns too.
 */
esp_err_t esp_suit_ota_feed(esp_suit_ota_handle_t h, const void *data, size_t len, size_t *used);

/**
 * @brief The gate: runs the validate sequence over the staged targets. Activates nothing.
 *
 * @param h  The handle, after feed() returned ESP_SUIT_OTA_READY.
 * @return ESP_OK; ESP_ERR_SUIT_OTA_STATE when the campaign is not ready; ESP_ERR_SUIT_OTA_DIGEST
 *         when a validate image-match fails; or the campaign's earlier error.
 */
esp_err_t esp_suit_ota_commit(esp_suit_ota_handle_t h);

/**
 * @brief Close the getters and free the handle. Call it after activate(), and after a failure.
 *
 * Staged partitions keep whatever was written to them. They are inert until the next campaign
 * stages them again, so there is nothing to clean up. t->url is set back to the caller's pointer.
 *
 * @param h  The handle; invalid afterwards.
 * @return ESP_OK, or ESP_ERR_INVALID_ARG for a NULL handle.
 */
esp_err_t esp_suit_ota_end(esp_suit_ota_handle_t h);

/**
 * @brief The release the campaign carries, once its manifest is verified.
 *
 * @param h  The handle.
 * @param[out] info  Sequence number, components, those still to fetch, description.
 * @return ESP_OK; ESP_ERR_INVALID_ARG; ESP_ERR_SUIT_OTA_STATE before the manifest is verified.
 */
esp_err_t esp_suit_ota_get_info(esp_suit_ota_handle_t h, esp_suit_ota_info_t *info);

/**
 * @brief One component of the release, once the manifest is verified.
 *
 * @param h      The handle.
 * @param index  Component index in the manifest.
 * @param[out] out  Identifier, URI, size, digest and state.
 * @return ESP_OK; ESP_ERR_INVALID_ARG for a NULL argument or an index out of range;
 *         ESP_ERR_SUIT_OTA_STATE before the manifest is verified.
 */
esp_err_t esp_suit_ota_get_component(esp_suit_ota_handle_t h, size_t index, esp_suit_ota_component_t *out);

/**
 * @brief Record the release, run or defer its copy_to_live copies, and switch the app.
 *
 * Call once, after commit() returned ESP_OK. The handle stays open: release it with
 * esp_suit_ota_end(). A failed activate() is not retried on the same handle (it returns
 * ESP_ERR_SUIT_OTA_STATE): start a new campaign, whose begin() settles what is left.
 *
 * A data-only release: the copy_to_live copies run now and are verified, then the release is
 * recorded, and it is live at once. A copy that fails returns its error and stays pending: the
 * next esp_suit_ota_begin() or esp_suit_ota_get_installed_info() tries it again.
 *
 * A release with an app: the release and its copies are recorded as pending and the boot
 * partition is switched (for a sink with boot_partition, the application switches it). After the
 * restart and esp_ota_mark_app_valid_cancel_rollback(), the next esp_suit_ota_begin() or
 * esp_suit_ota_get_installed_info() runs the copies and records the release; after a rollback it
 * is dropped and the live data is never touched.
 *
 * With a slots backend, the flip is recorded before the release goes live. A step that fails
 * before that reverts the flip and drops the pending release. A data-only release then stays
 * pending until the application's verdict: the next esp_suit_ota_begin() after
 * esp_ota_slots_confirm() records it, and after esp_ota_slots_revert() drops it (with the ETag),
 * so the sequence number and the installed record always describe the live data. A data-only copy that fails keeps
 * the flip; while the slots record waits for its verdict, esp_suit_ota_begin() retries the copy and
 * returns ESP_ERR_SUIT_OTA_STATE.
 *
 * @param h  The handle.
 * @param[out] restart_needed  May be NULL. true when the release has an app and the device must restart.
 * @return ESP_OK; ESP_ERR_SUIT_OTA_STATE when not committed or activated already; the error of
 *         esp_ota_set_boot_partition(); a copy or NVS error; ESP_ERR_SUIT_OTA_SLOTS when the slots
 *         backend failed, or could not undo its flip after another step failed (with an app, its
 *         next init undoes the flip; data only, call its revert).
 */
esp_err_t esp_suit_ota_activate(esp_suit_ota_handle_t h, bool *restart_needed);

/*
 * After activate(), the verdict belongs to the application: it cancels the app rollback with
 * esp_ota_mark_app_valid_cancel_rollback(), or rolls back with
 * esp_ota_mark_app_invalid_rollback_and_reboot().
 */

/* ---------- boot time ---------- */

/**
 * @brief The installed release, after settling one that waited for a restart.
 *
 * A release that waits for its restart, or whose data copy failed and is retried later, is not
 * installed yet, so the installed record before it is returned. With a slots backend (the one
 * esp_suit_ota_slots_ops() returned, or the last one passed to esp_suit_ota_begin()), nothing is
 * recorded while the slots record waits for its verdict; after it, a kept data-only release is
 * recorded and a reverted one dropped. Confirm the app and the slots record together.
 *
 * @param[out] info  The sequence number, component count and description of the installed release.
 * @return ESP_OK; ESP_ERR_NOT_FOUND when nothing is installed; ESP_ERR_INVALID_SIZE or
 *         ESP_ERR_INVALID_STATE when the record is damaged; otherwise the NVS error, or the error
 *         reading the state of the new app. On an error, info->sequence_number is the Kconfig
 *         initial value.
 */
esp_err_t esp_suit_ota_get_installed_info(esp_suit_ota_info_t *info);

/* ---------- events ---------- */

ESP_EVENT_DECLARE_BASE(ESP_SUIT_OTA_EVENT);

typedef enum {
    ESP_SUIT_OTA_EVENT_MANIFEST_VERIFIED,   /*!< esp_suit_ota_event_manifest_t */
    ESP_SUIT_OTA_EVENT_COMPONENT_NEXT,      /*!< esp_suit_ota_event_component_t */
    ESP_SUIT_OTA_EVENT_COMPONENT_SKIPPED,   /*!< esp_suit_ota_event_component_t */
    ESP_SUIT_OTA_EVENT_COMPONENT_HEADER,    /*!< esp_suit_ota_event_header_t */
    ESP_SUIT_OTA_EVENT_PROGRESS,            /*!< esp_suit_ota_event_progress_t */
    ESP_SUIT_OTA_EVENT_COMPONENT_STAGED,    /*!< esp_suit_ota_event_component_t */
    ESP_SUIT_OTA_EVENT_READY,               /*!< no data */
    ESP_SUIT_OTA_EVENT_ACTIVATED,           /*!< esp_suit_ota_event_manifest_t */
    ESP_SUIT_OTA_EVENT_ABORTED,             /*!< esp_suit_ota_event_abort_t */
    ESP_SUIT_OTA_EVENT_CONNECTED,           /*!< posted by the HTTPS getter, no data */
} esp_suit_ota_event_id_t;

typedef struct {
    uint64_t sequence_number;
    uint8_t num_components;
    uint8_t num_pending;
    char description[CONFIG_ESP_SUIT_OTA_TEXT_CAP];
} esp_suit_ota_event_manifest_t;

typedef struct {
    uint8_t index;
    char id[ESP_SUIT_OTA_ID_MAX];
    char uri[ESP_SUIT_OTA_EVENT_URI_MAX];
    uint32_t size;
} esp_suit_ota_event_component_t;

typedef struct {
    uint8_t index;
    uint16_t chip_id;
    uint16_t min_chip_rev_full;
    esp_app_desc_t app_desc;
} esp_suit_ota_event_header_t;

typedef struct {
    uint8_t index;
    uint32_t bytes_written;
    uint32_t size;                /*!< Bytes that land in the target: bytes_written reaches it */
} esp_suit_ota_event_progress_t;

typedef struct {
    esp_err_t err;
    uint8_t phase;
    uint8_t component;            /*!< The component being written when it failed, or 0xFF */
} esp_suit_ota_event_abort_t;

#ifdef __cplusplus
}
#endif
