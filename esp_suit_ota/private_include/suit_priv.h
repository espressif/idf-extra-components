/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include "sdkconfig.h"
#include "esp_err.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "psa/crypto.h"
#include "esp_suit_ota.h"
#include "suit_cbor.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SUIT_TAG                "esp_suit_ota"
#define SUIT_URI_MAX            CONFIG_ESP_SUIT_OTA_URI_MAX
#define SUIT_MAX_COMP           CONFIG_ESP_SUIT_OTA_MAX_COMPONENTS
#define SUIT_DIGEST_LEN         ESP_SUIT_OTA_DIGEST_LEN
#define SUIT_UUID_LEN           ESP_SUIT_OTA_UUID_LEN
#define SUIT_ID_MAX             ESP_SUIT_OTA_ID_MAX
#define SUIT_P256_POINT_LEN     ESP_SUIT_OTA_KEY_POINT_LEN
#define SUIT_P256_POINT_UNCOMPRESSED 0x04  /* first byte of an uncompressed point */
#define SUIT_P256_KEY_BITS      256
#define SUIT_P256_SIG_LEN       64     /* COSE ECDSA signature: r || s, 32 bytes each */
#define SUIT_SHA256_BLOCK_LEN   64
#define SUIT_DIGEST_ITEMS       2      /* SUIT_Digest = [algorithm, bytes] */
#define SUIT_SEQ_ITEMS_PER_CMD  2      /* a command sequence is command, argument pairs */
#define SUIT_TRY_EACH_MAX       16     /* branches one try-each may hold */
#define SUIT_INSTALLED_ID_MAX   32     /* component identifier kept in the installed record (NVS) */
#define SUIT_INTEGRATED_KEY_MAX SUIT_URI_MAX  /* text key of an integrated payload: a URI, draft 7.5 */
#define SUIT_COMPONENT_NONE     0xFF   /* no component is current */
#define SUIT_ABORT_PHASE_ACTIVATE 0xF0 /* abort event phase: the failure happened inside activate() */
#define SUIT_PROGRESS_STEP_BYTES ((uint32_t)CONFIG_ESP_SUIT_OTA_PROGRESS_KB * 1024)
#define SUIT_MANIFEST_VERSION   1
#define SUIT_ENVELOPE_TAG       107
#define SUIT_ENVELOPE_MIN_ENTRIES 2    /* authentication wrapper and manifest */
#define SUIT_FRAME_SKIP_ITEMS_MAX 0x100000 /* nested items an unknown envelope entry may hold */
#define SUIT_COSE_SIGN1_TAG     18
#define SUIT_COSE_SIGN1_ITEMS   4      /* [protected, unprotected, payload, signature] */
#define SUIT_COSE_SIG_STRUCTURE_ITEMS 4 /* [context, protected, external_aad, payload] */
#define SUIT_COSE_HDR_ALG       1      /* COSE header label: algorithm */
#define COSE_HDR_CRIT           2      /* RFC 9052 section 3.1: critical headers */
#define SUIT_AUTH_MIN_ITEMS     2      /* the manifest digest and at least one signature block */
#define SUIT_COSE_ALG_ES256     (-7)
#define SUIT_COSE_ALG_ESP256    (-9)

/* payload encryption, draft-ietf-suit-firmware-encryption */
#define SUIT_COSE_ENCRYPT_TAG   96
#define SUIT_COSE_ENCRYPT_ITEMS 4      /* [protected, unprotected, ciphertext, recipients] */
#define SUIT_COSE_RECIPIENT_ITEMS 3    /* [protected, unprotected, wrapped key] */
#define SUIT_COSE_HDR_IV        5      /* COSE header label: IV */
#define SUIT_COSE_HDR_EPHEMERAL (-1)   /* COSE header label: ephemeral sender key */
#define SUIT_COSE_HDR_SALT      (-20)  /* COSE header label: HKDF salt, RFC 9053 table 11 */
#define SUIT_COSE_KEY_KTY       1
#define SUIT_COSE_KEY_CRV       (-1)
#define SUIT_COSE_KEY_X         (-2)
#define SUIT_COSE_KEY_Y         (-3)
#define SUIT_COSE_KTY_EC2       2
#define SUIT_COSE_CRV_P256      1
#define SUIT_COSE_ALG_A128GCM   1
#define SUIT_COSE_ALG_A256GCM   3
#define SUIT_COSE_ALG_A128CTR   (-65534)   /* RFC 9459 */
#define SUIT_COSE_ALG_A256CTR   (-65532)
#define SUIT_COSE_ALG_A128KW    (-3)
#define SUIT_COSE_ALG_A256KW    (-5)
#define SUIT_COSE_ALG_ECDH_ES_A128KW (-29)
#define SUIT_COSE_ALG_ECDH_ES_A256KW (-31)
#define SUIT_GCM_IV_LEN         12
#define SUIT_CTR_IV_LEN         16
#define SUIT_GCM_TAG_LEN        16
#define SUIT_IV_MAX             16
#define SUIT_CEK_MAX            32     /* the largest content or key encryption key */
#define SUIT_P256_SCALAR_LEN    32     /* a private scalar, and a shared secret, are 32 bytes */
#define SUIT_COSE_PROTECTED_MAX 32     /* a content protected header holds only the algorithm */
#define SUIT_KDF_CONTEXT_OVERHEAD 32   /* the fixed part of COSE_KDF_Context */
#define SUIT_KDF_CONTEXT_MAX    (SUIT_COSE_PROTECTED_MAX + 32 + SUIT_KDF_CONTEXT_OVERHEAD)
#define SUIT_ENC_STRUCTURE_OVERHEAD 8
#define SUIT_ENC_STRUCTURE_MAX  (SUIT_COSE_PROTECTED_MAX + 16 + SUIT_ENC_STRUCTURE_OVERHEAD)
#define SUIT_DECRYPT_CHUNK      256    /* plaintext produced per pass, on the stack */
#define SUIT_DIGEST_ALG_SHA256  (-16)
#define SUIT_CBOR_TAG_PEN       112   /* RFC 9090 relative OID under the IANA PEN arc, 1.3.6.1.4.1 */
#define SUIT_OID_ARC_BITS       7      /* RFC 9090: each byte of an arc carries 7 bits */
#define SUIT_OID_ARC_VALUE_MASK 0x7F
#define SUIT_OID_ARC_MORE       0x80   /* set on every byte of an arc except the last */
#define SUIT_COPY_CHUNK         4096   /* bytes a copy reads back per pass, on the heap */
#define SUIT_HEADER_PROBE_LEN   1024   /* bytes of an app or bootloader image checked before the rest is written */

/* envelope keys */
#define SUIT_ENV_DELEGATION     1
#define SUIT_ENV_AUTH           2
#define SUIT_ENV_MANIFEST       3
#define SUIT_ENV_PAYLOAD_FETCH  16
#define SUIT_ENV_INSTALL        20
#define SUIT_ENV_TEXT           23

/* manifest keys */
#define SUIT_MAN_VERSION        1
#define SUIT_MAN_SEQUENCE       2
#define SUIT_MAN_COMMON         3
#define SUIT_MAN_REFERENCE_URI  4
#define SUIT_MAN_COMPONENT_ID   5
#define SUIT_MAN_VALIDATE       7
#define SUIT_MAN_LOAD           8
#define SUIT_MAN_INVOKE         9
#define SUIT_MAN_COSWID         14
#define SUIT_MAN_DEP_RESOLUTION 15
#define SUIT_MAN_PAYLOAD_FETCH  16
#define SUIT_MAN_CANDIDATE_VERIFICATION 18
#define SUIT_MAN_INSTALL        20
#define SUIT_MAN_TEXT           23
#define SUIT_MAN_UNINSTALL      24

/* common keys */
#define SUIT_COMMON_DEPENDENCIES 1
#define SUIT_COMMON_COMPONENTS  2
#define SUIT_COMMON_SHARED_SEQ  4

/* commands */
#define SUIT_CMD_COND_VENDOR    1
#define SUIT_CMD_COND_CLASS     2
#define SUIT_CMD_COND_IMAGE_MATCH 3
#define SUIT_CMD_COND_SLOT      5
#define SUIT_CMD_COND_CHECK_CONTENT 6
#define SUIT_CMD_SET_INDEX      12
#define SUIT_CMD_COND_ABORT     14
#define SUIT_CMD_TRY_EACH       15
#define SUIT_CMD_WRITE          18
#define SUIT_CMD_OVERRIDE       20
#define SUIT_CMD_FETCH          21
#define SUIT_CMD_COPY           22
#define SUIT_CMD_INVOKE         23
#define SUIT_CMD_COND_DEVICE    24
#define SUIT_CMD_SWAP           31
#define SUIT_CMD_RUN_SEQUENCE   32

/* parameters */
#define SUIT_PARAM_VENDOR       1
#define SUIT_PARAM_CLASS        2
#define SUIT_PARAM_DIGEST       3
#define SUIT_PARAM_SLOT         5
#define SUIT_PARAM_STRICT_ORDER 12
#define SUIT_PARAM_SOFT_FAILURE 13
#define SUIT_PARAM_SIZE         14
#define SUIT_PARAM_CONTENT      18
#define SUIT_PARAM_ENCRYPTION   19
#define SUIT_PARAM_URI          21
#define SUIT_PARAM_SOURCE_COMP  22
#define SUIT_PARAM_INVOKE_ARGS  23
#define SUIT_PARAM_DEVICE       24
#define SUIT_PARAM_FETCH_ARGS   25

/* text keys */
#define SUIT_TEXT_UPDATE_DESCRIPTION 2

/* ---------- crypto ---------- */

typedef struct {
    psa_hash_operation_t op;
    bool active;
} suit_hash_t;

esp_err_t suit_hash_start(suit_hash_t *h);
esp_err_t suit_hash_update(suit_hash_t *h, const void *data, size_t len);
esp_err_t suit_hash_finish(suit_hash_t *h, uint8_t out[SUIT_DIGEST_LEN]);
void suit_hash_abort(suit_hash_t *h);
esp_err_t suit_sha256(const void *data, size_t len, uint8_t out[SUIT_DIGEST_LEN]);
esp_err_t suit_ecdsa_p256_verify(const uint8_t *point, size_t point_len, const uint8_t hash[SUIT_DIGEST_LEN],
                                 const uint8_t sig[SUIT_P256_SIG_LEN]);

/* ---------- cose ---------- */

esp_err_t suit_cose_verify(const uint8_t *auth, size_t auth_len,
                           const uint8_t *manifest_bstr, size_t manifest_bstr_len,
                           const esp_suit_ota_key_t *keys, size_t num_keys,
                           uint8_t manifest_digest[SUIT_DIGEST_LEN]);

/* ---------- parsed manifest ---------- */

typedef struct {
    const uint8_t *ptr;
    size_t len;
} suit_span_t;

typedef struct {
    bool present;
    bool severed;                  /* value is a SUIT_Digest; bytes come from the envelope */
    uint8_t digest[SUIT_DIGEST_LEN];
    suit_span_t bytes;             /* the bstr content (the command sequence or text map) */
} suit_section_t;

typedef struct {
    uint64_t sequence_number;
    size_t num_components;
    esp_suit_ota_span_t cid_parts[SUIT_MAX_COMP][ESP_SUIT_OTA_CID_MAX_PARTS];
    size_t cid_num_parts[SUIT_MAX_COMP];
    suit_span_t shared_seq;
    suit_span_t validate;
    suit_section_t payload_fetch;
    suit_section_t install;
    suit_section_t text;
} suit_manifest_t;

/* one SUIT_Digest [SHA-256, bstr .size 32]; FORMAT for its shape, UNSUPPORTED for another algorithm */
esp_err_t suit_digest_get(suit_cbor_t *c, const uint8_t **digest);
esp_err_t suit_manifest_parse(const uint8_t *manifest, size_t len, suit_manifest_t *out);
esp_err_t suit_text_description(const uint8_t *text_map, size_t len, const char *lang, char *out, size_t cap);

/* ---------- component table ---------- */

typedef enum {
    SUIT_COMP_NONE = 0,
    SUIT_COMP_INSTALLED,       /* live target already carries the digest */
    SUIT_COMP_PENDING,         /* needs bytes */
    SUIT_COMP_WRITING,         /* bytes arriving */
    SUIT_COMP_STAGED,          /* last byte landed, digest verified */
} suit_comp_state_t;

typedef struct {
    const esp_suit_ota_map_entry_t *entry;
    const esp_partition_t *staging;          /* partition written now */
    const esp_partition_t *active;           /* partition that holds the installed version */
    const esp_suit_ota_sink_ops_t *sink;
    esp_suit_ota_verify_t verify;
    const esp_partition_t *boot_partition;   /* a sink that installs an app: the slot the application boots */
    uint8_t slot_index;                      /* slot after activation: OTA slot of an app, A/B index */
    uint8_t active_index;                    /* A/B index now, for a slots target */
    char slots[ESP_SUIT_OTA_SLOT_NAME_MAX + 1]; /* target name when the slots backend resolved it */
    bool is_app;
    bool copy_to_active;                     /* staging is copied into active during activate() */
} suit_target_t;

#if CONFIG_ESP_SUIT_OTA_ENCRYPTED_PAYLOAD
/* a plaintext chunk is handed on by this, so the stream layer stays the only writer */
typedef esp_err_t (*suit_decrypt_sink_fn)(void *user, const uint8_t *data, size_t len);

typedef struct {
    bool ready;                              /* the content key is unwrapped */
    bool active;                             /* a cipher operation is running */
    bool aead;                               /* AES-GCM, so the resource ends with a tag */
    int64_t alg;                             /* COSE content encryption algorithm */
    uint8_t iv[SUIT_IV_MAX];
    size_t iv_len;
    uint8_t prot[SUIT_COSE_PROTECTED_MAX];   /* protected header, signed into the AEAD input */
    size_t prot_len;
    uint8_t cek[SUIT_CEK_MAX];
    size_t cek_len;
    uint8_t tail[SUIT_GCM_TAG_LEN];          /* bytes held back in case they are the tag */
    size_t tail_len;
    psa_key_id_t key;
    psa_aead_operation_t aead_op;
    psa_cipher_operation_t cipher_op;
} suit_decrypt_t;
#endif

typedef struct {
    suit_comp_state_t state;
    uint8_t index;                           /* position in the manifest's component list */
    bool copy_source;                        /* a staging component that a copy reads: not part of the release */
    char id[SUIT_ID_MAX];
    char uri[SUIT_URI_MAX];
    bool integrated;
    uint8_t digest[SUIT_DIGEST_LEN];
    uint32_t size;                           /* the fetched resource, tag included for an AEAD */
    uint32_t plain_size;                     /* what lands in the slot, which the digest covers */
    uint32_t bytes_fetched;                  /* resource bytes taken in, before decryption */
#if CONFIG_ESP_SUIT_OTA_ENCRYPTED_PAYLOAD
    bool encrypted;
    suit_decrypt_t decrypt;
#endif
    suit_target_t target;
    uint32_t bytes_written;
    uint32_t ota_handle;                     /* esp_ota_handle_t of the open write session */
    bool sink_open;
    bool header_checked;
    uint8_t header[SUIT_HEADER_PROBE_LEN];   /* first bytes of an app or bootloader image */
    size_t header_len;
} suit_component_t;

/*
 * One resource to bring in, in the order the install sequence asked for it. fetch is the component
 * whose target receives the bytes. copy_to, when set, is the component suit-directive-copy fills
 * from those bytes once they are verified, decrypting them when it carries encryption info
 * (draft-ietf-suit-firmware-encryption section 4). A staging component may hold several jobs one
 * after the other: each copy runs before the next fetch overwrites it.
 */
typedef struct {
    uint8_t fetch;
    uint8_t copy_to;                         /* SUIT_COMPONENT_NONE: a plain fetch */
    bool skip_fetch;                         /* the source already holds the bytes: copy only */
    bool done;
    bool integrated;
    bool encrypted;                          /* decrypted while it is fetched */
    uint32_t size;                           /* the resource */
    uint32_t plain_size;                     /* what lands in the fetch target */
    uint8_t digest[SUIT_DIGEST_LEN];
    char uri[SUIT_URI_MAX];
} suit_job_t;

/* ---------- interpreter ---------- */

typedef enum { SUIT_EXEC_PLAN = 0, SUIT_EXEC_VALIDATE } suit_exec_mode_t;

struct esp_suit_ota_ctx;

esp_err_t suit_exec_plan(struct esp_suit_ota_ctx *ctx);
esp_err_t suit_exec_validate(struct esp_suit_ota_ctx *ctx);
esp_err_t suit_exec_check_sequence_shape(struct esp_suit_ota_ctx *ctx, const suit_span_t *seq, bool is_shared);

/* ---------- map ---------- */

esp_err_t suit_map_resolve(struct esp_suit_ota_ctx *ctx, size_t index);
/* after every component is resolved: no two share a target, and at most one installs an app */
esp_err_t suit_map_check_release(struct esp_suit_ota_ctx *ctx);

/* ---------- stream and sinks ---------- */

esp_err_t suit_stream_open(struct esp_suit_ota_ctx *ctx, size_t index);
esp_err_t suit_stream_write(struct esp_suit_ota_ctx *ctx, size_t index, const uint8_t *data, size_t len);
esp_err_t suit_stream_close(struct esp_suit_ota_ctx *ctx, size_t index);
void suit_stream_abort(struct esp_suit_ota_ctx *ctx, size_t index);
esp_err_t suit_stream_digest_of_target(struct esp_suit_ota_ctx *ctx, size_t index, bool staging,
                                       uint8_t out[SUIT_DIGEST_LEN]);

/* partition sink: the staging partition written through esp_ota_begin/write/end */
esp_err_t suit_sink_part_open(suit_component_t *c);
esp_err_t suit_sink_part_write(suit_component_t *c, const uint8_t *data, size_t len);
esp_err_t suit_sink_part_close(suit_component_t *c);
esp_err_t suit_sink_part_abort(suit_component_t *c);
esp_err_t suit_sink_part_read(const esp_partition_t *p, size_t offset, void *data, size_t len);
esp_err_t suit_sink_check_header(suit_component_t *c);
/* An empty image is in place: the first erase block of p is erased. A digest of 0 bytes matches
 * any partition, so an empty image is checked this way instead. */
bool suit_part_empty_image_in_place(const esp_partition_t *p);
esp_err_t suit_sink_copy_partition(const esp_partition_t *dst, const esp_partition_t *src, size_t len);

/* ---------- persistence ---------- */

typedef struct {
    uint32_t magic;
    uint64_t sequence_number;
    uint8_t num;
    char description[CONFIG_ESP_SUIT_OTA_TEXT_CAP];
    struct {
        char id[SUIT_INSTALLED_ID_MAX];
        uint8_t digest[SUIT_DIGEST_LEN];
    } comp[SUIT_MAX_COMP];
} suit_installed_t;

/* a staged data image that goes live only once the app of its release is confirmed */
typedef struct {
    char src[17];                   /* staging partition label */
    char dst[17];                   /* live partition label */
    uint32_t len;
    uint8_t digest[SUIT_DIGEST_LEN];
} suit_copy_t;

/* ESP_ERR_NOT_FOUND: nothing installed; ESP_ERR_INVALID_SIZE or _STATE: damaged; else the NVS error */
esp_err_t suit_persist_installed_read(suit_installed_t *r);
/*
 * The anti-rollback floor. An error means nothing is accepted: ESP_ERR_SUIT_OTA_SEQUENCE when the
 * floor is missing beside an installed record, otherwise the NVS error itself.
 */
esp_err_t suit_persist_sequence_floor(uint64_t *out);
/*
 * With no app and no copies, record the release as installed now. Otherwise keep it pending, with
 * its copies: suit_persist_settle() runs them (once app is confirmed, for a release with an app)
 * and then records it. copies may be NULL when num_copies is 0.
 */
esp_err_t suit_persist_record(const suit_installed_t *r, const char *etag, const esp_partition_t *app,
                              const suit_copy_t *copies, size_t num_copies);
/* As suit_persist_record(), but a data-only release with no copies is kept pending too: the next
 * settle records it. Used when a slots backend must flip before the release counts as installed. */
esp_err_t suit_persist_record_pending(const suit_installed_t *r, const char *etag, const esp_partition_t *app,
                                      const suit_copy_t *copies, size_t num_copies);
esp_err_t suit_persist_drop_pending(void);
/*
 * The persistence lock (recursive). Activation holds it from writing the pending record until the
 * boot partition is switched, so a settle in another task never sees the record half applied.
 */
bool suit_persist_lock(void);
/* An app release was recorded as pending in this boot: settle waits for the switch and restart. */
void suit_persist_mark_activated(void);
void suit_persist_unlock(void);
/*
 * Finish a pending release: run its copies and record it, once its app (if any) is confirmed, or
 * drop it after a rollback. A damaged record is dropped, with the ETag. ESP_OK also when nothing
 * is pending or the new app has not decided. ESP_ERR_SUIT_OTA_STATE: the release was activated
 * and the device has not restarted into it yet; it stays pending. Any other error also leaves the
 * release pending: *copy_failed (may be NULL) tells a failed copy from an NVS or state-read error,
 * which is returned as itself.
 */
esp_err_t suit_persist_settle(bool *copy_failed);
/* As suit_persist_settle(), but a release with an app is left alone (ESP_OK): only a data-only
 * release has its copies tried again and is recorded. */
esp_err_t suit_persist_settle_data_only(bool *copy_failed);
/* As suit_persist_settle(), with a slots backend whose record is not pending: a data-only release
 * that waits for the verdict is recorded when ops says it was kept, and dropped when reverted. A
 * release that waits for a verdict is otherwise only copied, never recorded. */
esp_err_t suit_persist_settle_slots(const esp_suit_ota_slots_ops_t *ops, bool *copy_failed);
/* The slots backend in use, for esp_suit_ota_get_installed_info(), which has no configuration. Set
 * by esp_suit_ota_begin() and by esp_suit_ota_slots_ops(); NULL keeps the last one. */
void suit_persist_use_slots_ops(const esp_suit_ota_slots_ops_t *ops);
/* settle with the slots verdict when there is a backend; *waiting: the backend has no verdict yet */
esp_err_t suit_persist_settle_with(const esp_suit_ota_slots_ops_t *ops, bool *copy_failed, bool *waiting);
const esp_suit_ota_slots_ops_t *suit_persist_slots_ops(void);
/* The live partitions of the pending release's copies that exist and do not hold their image yet. */
esp_err_t suit_persist_pending_dsts(char dst[SUIT_MAX_COMP][17], size_t *n);
esp_err_t suit_persist_etag_read(char *out, size_t cap);

/* ---------- framer ---------- */

typedef enum {
    SUIT_FR_START = 0,
    SUIT_FR_KEY,
    SUIT_FR_TSTR_KEY,
    SUIT_FR_VALUE_HEAD,
    SUIT_FR_COLLECT,          /* copying a bstr value into the arena */
    SUIT_FR_HASH_SKIP,        /* hashing a value we do not keep (text) */
    SUIT_FR_SKIP,             /* discarding an unknown value */
    SUIT_FR_PAYLOAD,          /* integrated payload bytes into a sink */
    SUIT_FR_DONE,             /* envelope consumed; URL payloads may follow */
    SUIT_FR_URL,              /* raw payload bytes from the transport */
    SUIT_FR_READY,
    SUIT_FR_FAILED,
} suit_frame_state_t;

typedef struct {
    suit_frame_state_t state;
    uint8_t head[SUIT_CBOR_HEAD_MAX];
    uint8_t head_len;
    uint64_t remaining;        /* bytes left in the value being collected, hashed, skipped or written */
    size_t entries_left;       /* envelope map entries */
    int64_t key;
    int64_t last_int_key;
    char tkey[SUIT_INTEGRATED_KEY_MAX];
    size_t tkey_len;
    uint64_t skip_items;       /* nested items still to skip */
    size_t collect_off;        /* arena offset of the value being collected */
    size_t collect_head_len;
    suit_hash_t hash;          /* digest of a severed section while it streams */
    bool tag_seen;
    bool auth_seen;
    bool manifest_seen;
} suit_frame_t;

esp_err_t suit_frame_feed(struct esp_suit_ota_ctx *ctx, const uint8_t *data, size_t len, size_t *used);

/* ---------- the handle ---------- */

typedef enum {
    SUIT_ST_FEEDING = 0,
    SUIT_ST_READY,
    SUIT_ST_COMMITTED,
    SUIT_ST_ACTIVATED,
    SUIT_ST_FAILED,                 /* activate() failed after it began to change stored state */
} suit_handle_state_t;

struct esp_suit_ota_ctx {
    esp_suit_ota_config_t cfg;
    char stuck_dst[SUIT_MAX_COMP][17];  /* live partitions a pending copy failed to write */
    size_t num_stuck;
    esp_suit_ota_transport_t *t;
    SemaphoreHandle_t lock;
    suit_handle_state_t st;
    esp_err_t sticky_err;

    uint8_t *arena;
    size_t arena_size;
    size_t arena_used;

    suit_frame_t fr;
    suit_span_t auth;
    suit_span_t manifest_bstr;     /* head + content */
    suit_manifest_t man;
    bool manifest_verified;
    bool planned;
    uint64_t floor;            /* anti-rollback floor, read once when the manifest is verified */
    uint32_t needed_sections;      /* bit 16 and bit 20 while severed sections are outstanding */

    suit_component_t comp[SUIT_MAX_COMP];
    size_t num_comp;
    suit_job_t jobs[SUIT_MAX_COMP]; /* resources in fetch order */
    size_t num_jobs;
    size_t job_pos;                /* next job to start after the envelope */
    size_t cur_job;                /* job whose bytes arrive now, or SIZE_MAX */
    size_t current;                /* component receiving bytes, or SIZE_MAX */
    suit_hash_t stream_hash;       /* digest of the payload being written */

    char description[CONFIG_ESP_SUIT_OTA_TEXT_CAP];
    char url_buf[SUIT_URI_MAX];    /* storage for t->url */
    const char *caller_url;        /* t->url as the caller set it, given back by end() */
    char base_url[SUIT_URI_MAX];   /* URL the manifest was fetched from */

    uint32_t progress_mark;        /* bytes written when the last progress event was posted */
};

void suit_post_event(esp_suit_ota_event_id_t id, const void *data, size_t len);
/* component: the one that failed, or SIZE_MAX */
void suit_post_abort(esp_err_t err, uint8_t phase, size_t component);
/* RFC 3986 section 5.2: uri resolved against base, dot segments removed */
esp_err_t suit_resolve_uri(const char *base, const char *uri, char *out, size_t cap);
esp_err_t suit_on_manifest_complete(struct esp_suit_ota_ctx *ctx);
esp_err_t suit_on_severed_section(struct esp_suit_ota_ctx *ctx, int key, const uint8_t *bstr_with_head,
                                  size_t len, const uint8_t digest[SUIT_DIGEST_LEN]);
esp_err_t suit_on_text_bytes(struct esp_suit_ota_ctx *ctx, const uint8_t *content, size_t len,
                             const uint8_t digest[SUIT_DIGEST_LEN]);
esp_err_t suit_run_plan_if_ready(struct esp_suit_ota_ctx *ctx);
int suit_find_integrated_component(struct esp_suit_ota_ctx *ctx, const char *name, size_t name_len);
esp_err_t suit_after_envelope(struct esp_suit_ota_ctx *ctx);
esp_err_t suit_payload_write(struct esp_suit_ota_ctx *ctx, const uint8_t *data, size_t len);
esp_err_t suit_payload_boundary(struct esp_suit_ota_ctx *ctx);
void suit_cid_to_string(const esp_suit_ota_span_t *parts, size_t n, char *out, size_t cap);
void suit_ctx_free(struct esp_suit_ota_ctx *ctx);
void suit_close_getters(esp_suit_ota_transport_t *t);
bool suit_cid_equal(const esp_suit_ota_span_t *a, size_t na, const esp_suit_ota_span_t *b, size_t nb);

/* AES key unwrap, RFC 3394. out_len is the capacity on the way in and the key length on the way out. */
esp_err_t suit_aes_key_unwrap(const uint8_t *kek, size_t kek_len, const uint8_t *in, size_t in_len,
                              uint8_t *out, size_t *out_len);

#if CONFIG_ESP_SUIT_OTA_ENCRYPTED_PAYLOAD
esp_err_t suit_decrypt_init(struct esp_suit_ota_ctx *ctx, size_t index,
                            const uint8_t *info, size_t info_len);
esp_err_t suit_decrypt_start(suit_decrypt_t *d);
esp_err_t suit_decrypt_write(suit_decrypt_t *d, const uint8_t *data, size_t len,
                             suit_decrypt_sink_fn sink, void *user);
esp_err_t suit_decrypt_finish(suit_decrypt_t *d, suit_decrypt_sink_fn sink, void *user);
void suit_decrypt_abort(suit_decrypt_t *d);
#endif

#ifdef __cplusplus
}
#endif
