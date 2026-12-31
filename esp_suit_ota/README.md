# esp_suit_ota

[![Component Registry](https://components.espressif.com/components/espressif/esp_suit_ota/badge.svg)](https://components.espressif.com/components/espressif/esp_suit_ota)

SUIT manifest based OTA for ESP-IDF ([draft-ietf-suit-manifest-38](https://datatracker.ietf.org/doc/draft-ietf-suit-manifest/), updater role). One signed manifest updates the app, data partitions, or both. Nothing is fetched before the manifest is verified, and nothing goes live before every payload is verified.

App images are written through `app_update` (`esp_ota_begin/write/end`), so Secure Boot, anti-rollback and chip checks still apply.

## Workflow section

1. The `esp-suit` host tool builds a signed SUIT envelope (manifest and payload references) from a `release.json`.
2. The application feeds the envelope to the component (`esp_suit_ota_feed()`), from HTTPS, BLE or its own transport.
3. The component parses the envelope, verifies the signature and the device conditions, then fetches each payload and checks its digest. Perform the manifest directives.
4. It writes every payload through the native ESP-IDF APIs (`esp_ota_begin/write/end`, `esp_partition_*`) and activates the release with `esp_ota_set_boot_partition()`.

The diagram below shows this workflow inside the core component.

![How esp_suit_ota works](docs/suit_ota_flow.svg)

## Install

```
idf.py add-dependency "espressif/esp_suit_ota"
```

Releases, keys and identifiers are made with the `esp-suit` host tool: see [tools/README.md](tools/README.md).

## Features

- **Signed manifests:** COSE_Sign1 with ES256 (P-256, SHA-256) or with other supported algorithms; nothing is fetched until the signature checks against a trusted key, and several trusted keys can be configured.
- **Payload integrity:** every payload is hashed while it streams and checked against the manifest digest; app images are also checked by `esp_ota_end()`, so Secure Boot and chip checks still apply.
- **Encrypted payloads:** SUIT encryption draft (ECDH-ES + AES-KW, AES-GCM or AES-CTR); the device key can stay in a hook (`decrypt_agree`), for example backed by the HMAC peripheral.
- **Applicability checks:** vendor, class and optional device identifiers are checked before anything is written, so a release only installs on the devices it was built for.
- **Anti-rollback:** the manifest sequence number must be above the installed one, and is recorded only after the new release is confirmed.
- **Multi-partition releases:** one manifest updates the app, data partitions, or both, with A/B slots, copy-to-live and `skip_if_installed` to fetch only what changed.
- **Component dependencies:** components of one manifest are a set: all of them are verified before any switches, and they are confirmed or rolled back together; an esp-ota-slots group also refuses releases that update only part of it.
- **Multi-chip OTA:** a custom sink (`esp_suit_ota_sink_ops_t`) sends a component to a coprocessor or any non-flash target, with the same digest checks.
- **Any transport:** built-in HTTPS getter, BLE in the example, or the application's own transport through `esp_suit_ota_feed()`; downloads can resume from a byte offset.

## Crypto Profiles

The device verifies SHA-256 digests and P-256 signatures, and decrypts with ECDH-ES on P-256. Profiles from [draft-ietf-suit-mti](https://datatracker.ietf.org/doc/html/draft-ietf-suit-mti-23):

| Profile | Signature | Key exchange | Payload cipher | Device |
|---|---|---|---|---|
| `suit-sha256-esp256-ecdh-a128ctr` | ESP256 (P-256) | ECDH-ES + A128KW | AES-128-CTR | Supported |
| `suit-sha256-esp256-ecdh-a128gcm` | ESP256 (P-256) | ECDH-ES + A128KW | AES-128-GCM | Supported |
| Signed only, no encryption | ES256 or ESP256 (P-256) | - | - | Supported |
| `suit-sha256-hmac-a128kw-a128ctr` | HMAC-256 | AES-KW | AES-128-CTR | Not supported |
| `suit-sha256-ed25519-ecdh-a128ctr` | Ed25519 | ECDH-ES X25519 | AES-128-CTR | Not supported |
| `suit-sha256-ed25519-ecdh-chacha-poly` | Ed25519 | ECDH-ES X25519 | ChaCha20/Poly1305 | Not supported |
| `suit-sha256-hsslms-a256kw-a256ctr` | HSS-LMS | AES-KW | AES-256-CTR | Not supported |

- Beyond the two profiles, the device also accepts ECDH-ES + A256KW and AES-256-GCM / AES-256-CTR; `cfg` can restrict the accepted key exchange and content algorithms.
- The `esp-suit` tool can build every profile above (and P-384 / SHA-384 releases), but only the supported rows install on the device.

## References

**SUIT drafts**
- [draft-ietf-suit-manifest-38](https://datatracker.ietf.org/doc/html/draft-ietf-suit-manifest-38): the SUIT manifest format this component implements (updater role).
- [draft-ietf-suit-firmware-encryption-26](https://datatracker.ietf.org/doc/html/draft-ietf-suit-firmware-encryption-26): encrypted payloads (ECDH-ES + AES-KW).
- [draft-ietf-suit-mti-23](https://datatracker.ietf.org/doc/html/draft-ietf-suit-mti-23): mandatory-to-implement algorithm profiles.
- [draft-ietf-suit-trust-domains](https://datatracker.ietf.org/doc/draft-ietf-suit-trust-domains/) and [draft-ietf-suit-update-management-17](https://datatracker.ietf.org/doc/html/draft-ietf-suit-update-management-17): extensions the tool recognizes but the device does not run.

