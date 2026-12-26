# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
# SPDX-License-Identifier: Apache-2.0
"""SUIT and COSE code points, draft-ietf-suit-manifest-38 Appendix A."""

ENVELOPE_TAG = 107
COSE_SIGN1_TAG = 18
COSE_MAC0_TAG = 17
PEN_TAG = 112                       # cbor-pen: RFC 9090 relative OID under 1.3.6.1.4.1

SHA256 = -16
SHA384 = -43                        # manifest-38 suit-cose-hash-algs
# SUIT uses one digest algorithm for the whole manifest: the authentication digest, the digests of
# severed members and every image digest
DIGEST_ALGS = {'SHA-256': SHA256, 'SHA-384': SHA384}
DIGEST_BYTES = {SHA256: 32, SHA384: 48}
ES256 = -7
ESP256 = -9
# ECDSA on P-384. ESP384 (RFC 9864) names the curve; ES384 (RFC 9053) does not and is deprecated,
# but it is what libcsuit, Arm's suit-tool and Nordic's suit-generator sign with. Neither is part
# of a draft-ietf-suit-mti profile.
ES384 = -35
ESP384 = -51
ED25519 = -19                       # RFC 9864 fully specified EdDSA
# RFC 9053 EdDSA, which leaves the curve to the key. RFC 9864 deprecates it for Ed25519 (-19), but
# older manifests (libcsuit, earlier drafts) are signed with it: verify checks it with an Ed25519
# key, and create never makes it. It is in no draft-ietf-suit-mti profile.
EDDSA = -8
VERIFY_ONLY_ALGS = {EDDSA: 'EdDSA'}
HSS_LMS = -46                       # RFC 8778
HMAC256 = 5                         # HMAC 256/256, RFC 9053 section 3.1
SIGNATURE_ALGS = {'ESP256': ESP256, 'ES256': ES256, 'ESP384': ESP384, 'ES384': ES384, 'Ed25519': ED25519,
                  'HSS-LMS': HSS_LMS}
ECDSA_P256_ALGS = (ESP256, ES256)
ECDSA_P384_ALGS = (ESP384, ES384)
ECDSA_ALGS = ECDSA_P256_ALGS + ECDSA_P384_ALGS
MAC_ALGS = {'HMAC-256': HMAC256}
AUTH_ALGS = {**SIGNATURE_ALGS, **MAC_ALGS}

# envelope
ENV_AUTH, ENV_MANIFEST, ENV_PAYLOAD_FETCH, ENV_INSTALL, ENV_TEXT = 2, 3, 16, 20, 23
SEVERABLE = (ENV_PAYLOAD_FETCH, ENV_INSTALL, ENV_TEXT)

# manifest
MAN_VERSION, MAN_SEQUENCE, MAN_COMMON, MAN_REFERENCE_URI = 1, 2, 3, 4
MAN_VALIDATE, MAN_LOAD, MAN_INVOKE = 7, 8, 9
MAN_PAYLOAD_FETCH, MAN_INSTALL, MAN_TEXT = 16, 20, 23
COMMON_COMPONENTS, COMMON_SHARED = 2, 4
COMMON_DEPENDENCIES = 1                 # suit-dependencies, draft-ietf-suit-trust-domains
COND_DEPENDENCY_INTEGRITY = 7           # draft-ietf-suit-trust-domains

# commands
COND_VENDOR, COND_CLASS, COND_IMAGE_MATCH = 1, 2, 3
COND_SLOT, COND_CHECK_CONTENT, COND_ABORT, COND_DEVICE = 5, 6, 14, 24
SET_INDEX, TRY_EACH, WRITE, OVERRIDE, FETCH, COPY, INVOKE, SWAP, RUN_SEQUENCE = 12, 15, 18, 20, 21, 22, 23, 31, 32

# parameters
P_VENDOR, P_CLASS, P_DIGEST, P_SLOT, P_STRICT_ORDER, P_SOFT_FAILURE, P_SIZE = 1, 2, 3, 5, 12, 13, 14
P_CONTENT, P_URI, P_SOURCE, P_INVOKE_ARGS, P_DEVICE, P_FETCH_ARGS = 18, 21, 22, 23, 24, 25

# text
TEXT_MANIFEST_DESCRIPTION, TEXT_UPDATE_DESCRIPTION = 1, 2
TEXT_KEYS = {'manifest-description': 1, 'update-description': 2, 'manifest-json-source': 3, 'manifest-yaml-source': 4}

# reporting policy bits: record on success, record on failure, system info on success, on failure
REP_ALL = 15
REP_FAIL = 2

ENV_NAMES = {2: 'authentication-wrapper', 3: 'manifest', 16: 'payload-fetch', 20: 'install', 23: 'text'}
MAN_NAMES = {1: 'manifest-version', 2: 'manifest-sequence-number', 3: 'common', 4: 'reference-uri',
             7: 'validate', 8: 'load', 9: 'invoke', 16: 'payload-fetch', 20: 'install', 23: 'text'}
COMMON_NAMES = {2: 'components', 4: 'shared-sequence'}
CMD_NAMES = {1: 'condition-vendor-identifier', 2: 'condition-class-identifier', 3: 'condition-image-match',
             5: 'condition-component-slot', 6: 'condition-check-content', 12: 'directive-set-component-index',
             14: 'condition-abort', 15: 'directive-try-each', 18: 'directive-write',
             20: 'directive-override-parameters', 21: 'directive-fetch', 22: 'directive-copy',
             23: 'directive-invoke', 24: 'condition-device-identifier', 31: 'directive-swap',
             32: 'directive-run-sequence'}
PARAM_NAMES = {1: 'vendor-id', 2: 'class-id', 3: 'image-digest', 5: 'component-slot', 12: 'strict-order',
               13: 'soft-failure', 14: 'image-size', 18: 'content', 19: 'encryption-info', 21: 'uri',
               22: 'source-component', 23: 'invoke-args', 24: 'device-id', 25: 'fetch-arguments'}
# Text about one component, keyed by its identifier inside a language map. Keys 1 to 6 are
# draft-ietf-suit-manifest-38 section 8.4.4 (Table 4); 7 and 8 are draft-ietf-suit-update-management-17
# section 3.3 and 3.4 (suit-text-version-required, suit-text-current-version). All eight are in
# the IANA "SUIT Component Text Values" registry.
MANIFEST_COMPONENT_TEXT_KEYS = {'vendor-name': 1, 'model-name': 2, 'vendor-domain': 3, 'model-info': 4,
                                'component-description': 5, 'component-version': 6}
UPDATE_MANAGEMENT_COMPONENT_TEXT_KEYS = {'version-required': 7, 'current-version': 8}
COMPONENT_TEXT_KEYS = {**MANIFEST_COMPONENT_TEXT_KEYS, **UPDATE_MANAGEMENT_COMPONENT_TEXT_KEYS}
TEXT_NAMES = {1: 'manifest-description', 2: 'update-description', 3: 'manifest-json-source',
              4: 'manifest-yaml-source'}
ALG_NAMES = {-16: 'sha-256', -43: 'sha-384', -7: 'ES256', -9: 'ESP256', -35: 'ES384', -51: 'ESP384',
             -19: 'Ed25519', -8: 'EdDSA', -46: 'HSS-LMS', 5: 'HMAC 256/256',
             1: 'A128GCM', 3: 'A256GCM', 24: 'ChaCha20/Poly1305', -65534: 'A128CTR', -65532: 'A256CTR',
             -3: 'A128KW', -5: 'A256KW', -29: 'ECDH-ES + A128KW', -31: 'ECDH-ES + A256KW'}

# payload encryption, draft-ietf-suit-firmware-encryption
P_ENCRYPTION_INFO = 19
COSE_ENCRYPT_TAG = 96

# COSE header labels
HDR_ALG, HDR_CRIT, HDR_CONTENT_TYPE, HDR_KID, HDR_IV, HDR_PARTIAL_IV = 1, 2, 3, 4, 5, 6
HDR_SALT = -20                         # RFC 9053 table 11: the HKDF salt
HDR_EPHEMERAL_KEY = -1

# content encryption algorithms
A128GCM, A256GCM = 1, 3
CHACHA20_POLY1305 = 24
A128CTR, A256CTR = -65534, -65532      # RFC 9459, the values the draft's examples use

# key wrap and key agreement
A128KW, A256KW = -3, -5
ECDH_ES_A128KW, ECDH_ES_A256KW = -29, -31

CONTENT_ALGS = {'A128GCM': A128GCM, 'A256GCM': A256GCM, 'A128CTR': A128CTR, 'A256CTR': A256CTR,
                'ChaCha20/Poly1305': CHACHA20_POLY1305}
KW_ALGS = {'A128KW': A128KW, 'A256KW': A256KW}
ESDH_FOR_KW = {A128KW: ECDH_ES_A128KW, A256KW: ECDH_ES_A256KW}
KEY_BYTES = {A128GCM: 16, A256GCM: 32, A128CTR: 16, A256CTR: 32, CHACHA20_POLY1305: 32, A128KW: 16, A256KW: 32}
IV_BYTES = {A128GCM: 12, A256GCM: 12, A128CTR: 16, A256CTR: 16, CHACHA20_POLY1305: 12}
AEAD_ALGS = (A128GCM, A256GCM, CHACHA20_POLY1305)
AEAD_TAG_BYTES = GCM_TAG_BYTES = 16     # the same for AES-GCM and ChaCha20/Poly1305

# COSE_Key members of an ephemeral key: EC2 on P-256 or P-384, or OKP on X25519 (x only)
KEY_KTY, KEY_CRV, KEY_X, KEY_Y, KEY_D = 1, -1, -2, -3, -4
KTY_OKP, KTY_EC2 = 1, 2
CRV_P256, CRV_P384, CRV_X25519 = 1, 2, 4               # RFC 9053 section 7.1

# draft-ietf-suit-mti-23 section 3: the six profiles, all MANDATORY for manifest authors.
# key_exchange: 'ecdh-p256' or 'ecdh-x25519' (ECDH-ES + key wrap), or 'aes-kw' (a shared key wrap key)
PROFILES = {
    'suit-sha256-hmac-a128kw-a128ctr':
        {'auth': HMAC256, 'key_exchange': 'aes-kw', 'key_wrap': A128KW, 'content': A128CTR},
    'suit-sha256-esp256-ecdh-a128ctr':
        {'auth': ESP256, 'key_exchange': 'ecdh-p256', 'key_wrap': A128KW, 'content': A128CTR},
    'suit-sha256-ed25519-ecdh-a128ctr':
        {'auth': ED25519, 'key_exchange': 'ecdh-x25519', 'key_wrap': A128KW, 'content': A128CTR},
    'suit-sha256-esp256-ecdh-a128gcm':
        {'auth': ESP256, 'key_exchange': 'ecdh-p256', 'key_wrap': A128KW, 'content': A128GCM},
    'suit-sha256-ed25519-ecdh-chacha-poly':
        {'auth': ED25519, 'key_exchange': 'ecdh-x25519', 'key_wrap': A128KW, 'content': CHACHA20_POLY1305},
    'suit-sha256-hsslms-a256kw-a256ctr':
        {'auth': HSS_LMS, 'key_exchange': 'aes-kw', 'key_wrap': A256KW, 'content': A256CTR},
}

# esp-suit's own profiles: the two ESP256 profiles above with P-384 in both places, ESP384
# signing and ECDH-ES on P-384. They are NOT draft-ietf-suit-mti profiles and not in the IANA
# registry (a new entry there needs an RFC); the "esp-" prefix keeps them from passing for one.
# A device built for the registered profiles will not take them.
PRIVATE_PROFILES = {
    'esp-sha256-esp384-ecdh-a128ctr':
        {'auth': ESP384, 'key_exchange': 'ecdh-p384', 'key_wrap': A128KW, 'content': A128CTR},
    'esp-sha256-esp384-ecdh-a128gcm':
        {'auth': ESP384, 'key_exchange': 'ecdh-p384', 'key_wrap': A128KW, 'content': A128GCM},
}
ALL_PROFILES = {**PROFILES, **PRIVATE_PROFILES}

# draft section 5.2.4: the constant that goes in SuppPubInfo.other
KDF_OTHER = b'SUIT Payload Encryption'

# Commands of the SUIT extension drafts, from their IANA sections. They are valid SUIT, but this
# tool does not follow them and esp_suit_ota does not run them; verify lists them apart from the
# commands no draft defines.
UPDATE_MANAGEMENT = 'draft-ietf-suit-update-management'
TRUST_DOMAINS = 'draft-ietf-suit-trust-domains'
EXTENSION_CMDS = {
    4: ('condition-use-before', UPDATE_MANAGEMENT),
    7: ('condition-dependency-integrity', TRUST_DOMAINS),
    8: ('condition-is-dependency', TRUST_DOMAINS),
    11: ('directive-process-dependency', TRUST_DOMAINS),
    19: ('directive-set-parameters', TRUST_DOMAINS),
    25: ('condition-image-not-match', UPDATE_MANAGEMENT),
    26: ('condition-minimum-battery', UPDATE_MANAGEMENT),
    27: ('condition-update-authorized', UPDATE_MANAGEMENT),
    28: ('condition-version', UPDATE_MANAGEMENT),
    29: ('directive-wait', UPDATE_MANAGEMENT),
    33: ('directive-unlink', TRUST_DOMAINS),
    34: ('directive-override-multiple', UPDATE_MANAGEMENT),
    35: ('directive-copy-params', UPDATE_MANAGEMENT),
}

# a command whose argument is a reporting policy, as opposed to a directive with its own argument
CONDITIONS = (COND_VENDOR, COND_CLASS, COND_IMAGE_MATCH, COND_SLOT, COND_CHECK_CONTENT, COND_ABORT, COND_DEVICE)
