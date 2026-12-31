## 0.1.0

### Features:
- First release: a SUIT manifest processor (draft-ietf-suit-manifest-38, updater role) for releases that update the app and data partitions together
- Native write path through esp_ota_begin, esp_ota_write and esp_ota_end for every flash target
- Targets named by a map: the spare OTA slot for the app, data partitions written in place or staged and copied into place, custom sinks, and pairs of a slots backend
- esp-ota-slots backend (inside the component): A/B, COPY and single data pairs and the OTA app slots, with a power-safe NVS record, groups that move together, and rollback of the data with the app
- Encrypted payloads (draft-ietf-suit-firmware-encryption): ECDH-ES + AES-KW, AES-GCM and AES-CTR, with an algorithm policy; decrypted by suit-directive-copy from a staging component, or while fetched
- suit-directive-copy with source-component, verified like a fetch
- Anti-rollback floor in NVS that fails closed, and app releases recorded only once the new app is confirmed; staged data goes live only after that, and a failed copy is retried
- Transport struct with one getter per link (HTTPS, BLE, MQTT, custom), selected by the URI scheme
- HTTPS getter with Range resume, Range chunking and ETag polling
- Stream mode for envelopes that carry their payloads, from any transport
- Compliance tests for the draft and Appendix B (test_apps), on ESP32-C5 and ESP32-P4
- Examples: app and data release with the esp-ota-slots backend over HTTPS and BLE, SUIT signing key rotation (Secure Boot V2 optional, off by default), SUIT encrypted payload, esp_encrypted_img pre-encrypted image
