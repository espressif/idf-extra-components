# esp_suit_ota

[![Component Registry](https://components.espressif.com/components/espressif/esp_suit_ota/badge.svg)](https://components.espressif.com/components/espressif/esp_suit_ota)

SUIT manifest based OTA for ESP-IDF. One signed manifest describes a whole release: the app, data partitions, or both. The device verifies the manifest before it downloads a payload byte. It writes every payload to its target, verifies every payload, and activates the release only when all of them passed.

The component implements [draft-ietf-suit-manifest-38](https://datatracker.ietf.org/doc/draft-ietf-suit-manifest/) for the updater role. The draft is in the RFC Editor queue. Payloads go through the native `app_update` API (`esp_ota_begin`, `esp_ota_write`, `esp_ota_end`). App images therefore get the same checks as with `esp_https_ota`: Secure Boot signature, anti-rollback, chip ID and chip revision.

Supported: ESP-IDF 6.0 and later. Tested on ESP32-C5 and ESP32-P4.

The component owns the manifest, the verification, the downloads and the digests. It does not own
the partition layout: a map in the configuration names the target of every component, which is the
spare OTA slot for the app, a data partition, a staging partition copied into place at activation,
or a sink of your own.

## How a release works

```
release.json       build/app.bin     f1.bin
     │                   │             │
     └──── esp-suit create ────────────┘
                   │
                   ▼
   release.suit (signed manifest, about 500 bytes)  +  app.bin, f1.bin on the server
```

The device fetches `release.suit`. It verifies the COSE signature, the vendor and class identifiers and the sequence number. Then it runs the manifest and fetches only the components that are not already installed.

## Install

```
idf.py add-dependency "espressif/esp_suit_ota"
pip install -e path/to/esp_suit_ota/tools        # the esp-suit command
```

The `esp-suit` host tool makes the keys, the identifiers and the signed releases. It lives in `tools/`, and [tools/README.md](tools/README.md) describes it.

## Quick start

1. Make a partition table with an OTA app pair and the data partitions the release updates.

   ```
   # Name,     Type, SubType,   Offset,   Size
   nvs,        data, nvs,       0x9000,   24K
   otadata,    data, ota,       0xf000,   8K
   phy_init,   data, phy,       0x11000,  4K
   ota_0,      app,  ota_0,     0x20000,  1536K
   ota_1,      app,  ota_1,     ,         1536K
   f1,         data, 0x41,      ,         256K
   ```

2. Make the signing key and the device identity. Do this once per product.

   ```
   esp-suit keygen keys/manifest_key.pem --anchor main/keys/anchor_p256.bin
   esp-suit ids --vendor example.com --class my-product-hw2 -o main/suit_identity.h
   ```

   Keep `manifest_key.pem` secret. Embed `anchor_p256.bin` in the firmware with `EMBED_FILES`.

3. Add the boot code: the self-test decides about a new app.

   ```c
   nvs_flash_init();
   if (self_test_ok()) {
       esp_ota_mark_app_valid_cancel_rollback(); /* keep the new app */
   } else {
       esp_ota_mark_app_invalid_rollback_and_reboot();
   }
   ```

   Set `CONFIG_BOOTLOADER_APP_ROLLBACK_CONFIRM_BY_APP=y`. In the default mode, the bootloader confirms the new app before `app_main()` runs, and your self-test cannot stop a bad app.

4. Run the update. The application owns the loop, the buffer and the task.

   ```c
   static const esp_suit_ota_key_t keys[] = { { .point = anchor, .point_len = 65 } };
   static const esp_suit_ota_span_t cid_app[] = { ESP_SUIT_OTA_SPAN("board"), ESP_SUIT_OTA_SPAN("app") };
   static const esp_suit_ota_span_t cid_f1[] = { ESP_SUIT_OTA_SPAN("board"), ESP_SUIT_OTA_SPAN("f1") };
   static esp_suit_ota_map_entry_t map[] = {
       { .id = { cid_app, 2 }, .verify = ESP_SUIT_VERIFY_APP_IMAGE },   /* target: the spare OTA slot */
       { .id = { cid_f1, 2 },  .verify = ESP_SUIT_VERIFY_DIGEST },      /* target: the f1 partition */
   };
   static esp_suit_ota_config_t cfg = {
       .keys = keys, .num_keys = 1,
       .vendor_ids = &vendor_uuid, .num_vendor_ids = 1,
       .class_ids = &class_uuid, .num_class_ids = 1,
       .map = map, .map_len = 2,
   };
   /* at boot: map[0].target_partition = esp_ota_get_next_update_partition(NULL);
    *          map[1].target_partition = esp_partition_find_first(ESP_PARTITION_TYPE_DATA,
    *                                         ESP_PARTITION_SUBTYPE_ANY, "f1"); */
   static esp_http_client_config_t http = { .crt_bundle_attach = esp_crt_bundle_attach };
   static esp_suit_ota_https_cfg_t https = { .http_config = &http };

   esp_err_t update(const char *url, bool *restart)
   {
       esp_suit_ota_transport_t t = {
           .https = { .get = esp_suit_ota_https_get, .close = esp_suit_ota_https_close, .cfg = &https },
           .url = url,
       };
       static uint8_t buf[4096];
       esp_suit_ota_handle_t h;
       esp_err_t err = esp_suit_ota_begin(&cfg, &t, &h);
       if (err != ESP_OK) {
           return err;
       }
       for (;;) {
           size_t n = 0;
           err = esp_suit_ota_transport_get(&t, buf, sizeof(buf), &n);
           if (err != ESP_OK) {
               break;
           }
           size_t off = 0;
           do {                                  /* feed() stops where the next resource begins */
               size_t used = 0;
               err = esp_suit_ota_feed(h, buf + off, n - off, &used);
               off += used;
           } while (err == ESP_OK && off < n);
           if (err != ESP_OK || (n == 0 && t.done)) {
               break;
           }
       }
       if (err == ESP_SUIT_OTA_READY) {
           err = esp_suit_ota_commit(h);         /* read every staged image back and check it */
           if (err == ESP_OK) {
               err = esp_suit_ota_activate(h, restart);
           }
       }
       esp_suit_ota_end(h);                      /* close the getters and free the handle */
       return err;
   }
   ```

   `ESP_ERR_SUIT_OTA_UP_TO_DATE` and `ESP_ERR_SUIT_OTA_NOT_MODIFIED` mean that there is nothing to do. If `restart` is true, restart the device. The self-test in step 3 then decides about the new app. If `restart` is false, the release changed only data and the new data is live now.

5. Make the release on the build machine.

   ```json
   {
     "sequence_number": "auto-utc",
     "vendor": "example.com",
     "class": "my-product-hw2",
     "text": { "en": { "update-description": "1.2.3: fixes" } },
     "components": [
       { "id": ["board", "app"], "file": "build/app.bin", "uri": "app.bin", "skip_if_installed": true },
       { "id": ["board", "f1"],  "file": "f1.bin",        "uri": "f1.bin" }
     ],
     "signing": { "keys": ["keys/manifest_key.pem"] }
   }
   ```

   Every key is listed in [tools/docs/release_json.md](tools/docs/release_json.md).

   ```
   esp-suit create release.json --build-dir build
   esp-suit verify release.suit --key main/keys/anchor_p256.bin --payload app.bin=build/app.bin
   ```

   Put `release.suit`, `app.bin` and `f1.bin` in the same directory on the server. A relative URI resolves against the URL of the manifest.

## Transports

The transport struct has one getter slot per link: `https`, `ble`, `mqtt` and `custom`. Register the links that the device has. The scheme of each URI selects the slot:

| Scheme | Slot |
|---|---|
| `https`, `http` | `https` |
| `ble` | `ble` |
| `mqtt`, `mqtts` | `mqtt` |
| any other | `custom` |

A URI with no registered getter fails with `ESP_ERR_SUIT_OTA_NO_TRANSPORT` before a byte moves. One release can bring the app over HTTPS and a data payload over BLE.

A getter reads bytes of `t->url`, starting at `t->offset`. It returns `ESP_OK` and the byte count in `*out_len`, `ESP_OK` with 0 at the end of the resource, or an error, which ends the campaign. When `t->epoch` changes, the getter must close its old resource and open the new one.

The built-in HTTPS getter supports Range requests for resume and for chunked downloads (`max_request_size`). It sends the stored ETag of the manifest as `If-None-Match`, so a poll that finds no new release costs one small request. The getter always uses TLS and needs a way to verify the server: `cert_pem`, `crt_bundle_attach` or `use_global_ca_store`. It refuses a redirect to `http:` as well. `CONFIG_ESP_SUIT_OTA_HTTPS_ALLOW_HTTP` removes both rules, for a test setup only. After a redirect, the final URL of the manifest is the base for relative payload URIs. A response whose length differs from the size in the manifest fails with `ESP_ERR_SUIT_OTA_SIZE`; a chunked response must end where the resource does. A manifest URL longer than `CONFIG_ESP_SUIT_OTA_URI_MAX - 1` is refused by `esp_suit_ota_begin()` with `ESP_ERR_INVALID_ARG`. An ETag longer than 63 bytes is not stored, and the next poll fetches the manifest in full. The `user_data` of your `http_config` reaches your `event_handler` unchanged.

For a stream that another engine delivers, for example a UART or a Matter BDX transfer, pass `t = NULL` to `esp_suit_ota_begin()`. Then feed the envelope with its payloads inside it. A component whose URI is `#name` carries its payload inside the envelope.

## What the device keeps

NVS namespace `esp_suit`:

| Key | Holds |
|---|---|
| `seq` | the anti-rollback floor: the sequence number of the last confirmed release |
| `inst` | the installed record: sequence number, description, component digests |
| `etag` | the ETag of the installed manifest, sent back as `If-None-Match` |
| `pend` | an activated release that is not recorded yet, with its staged data copies: it waits for its app to be confirmed, or for a copy that failed to be tried again |

A release with an app is kept in `pend` until the new app runs and is valid. Between `esp_suit_ota_activate()` and the restart, the boot partition is already the new app, so a settle in that window keeps the release pending, and `esp_suit_ota_begin()` refuses with `ESP_ERR_SUIT_OTA_STATE` until the device restarts. This also holds for an app a sink installed, while the application has not yet selected its boot partition. A failed read of the new app's state keeps the release pending too, and the error is returned. The next `esp_suit_ota_begin()` or `esp_suit_ota_get_installed_info()` after the restart copies its staged data into place and moves it to `seq`, `inst` and `etag`. If the bootloader rolled the app back, the release is dropped and the ETag is cleared, so the next poll fetches the manifest again. A data-only release copies its staged data during `esp_suit_ota_activate()` and is recorded once every copy is in place. If a copy fails, activation returns the error, the release stays in `pend`, and the next `esp_suit_ota_begin()` or `esp_suit_ota_get_installed_info()` tries the copy again. A copy already in place is skipped. If the copy fails again in `esp_suit_ota_begin()`, the release is dropped, because the new campaign writes the staging partitions again. The new release then fetches only what does not match.

The floor fails closed. An installed record without a floor refuses every release with `ESP_ERR_SUIT_OTA_SEQUENCE`. An NVS error refuses every release with the NVS error itself (for example `ESP_ERR_NVS_NOT_INITIALIZED`), so the log shows the cause. A damaged `pend` record (wrong size or bad magic) is dropped with the ETag, so the next poll fetches the manifest again. `nvs_flash_erase()` deletes all of it, and the device then accepts any sequence number at or above `CONFIG_ESP_SUIT_OTA_INITIAL_SEQ` (0 to 2147483647). Erase NVS only when you mean to reset the floor. Settling, recording and dropping a release are serialised across tasks, so two tasks cannot run the same copies at once.

## Mapping components to targets

Every component of a release needs an entry in `cfg.map`; one without an entry fails with `ESP_ERR_SUIT_OTA_MAP`. An entry sets the verification rule and names a partition or a custom sink:

```c
static const esp_suit_ota_span_t cid_dsp[] = { ESP_SUIT_OTA_SPAN("esp32p4"), ESP_SUIT_OTA_SPAN("dsp") };
esp_suit_ota_map_entry_t map[] = {
    { .id = { cid_app, 2 }, .verify = ESP_SUIT_VERIFY_APP_IMAGE, .target_partition = spare_slot, .bulk_erase = true },
    { .id = { cid_dsp, 2 }, .verify = ESP_SUIT_VERIFY_DIGEST, .sink = &my_ddr_sink },
};
```

Each entry names a target in one of two ways: `sink`, or `target_partition`. A `target_partition` entry has three forms. For an app, it is the spare OTA slot, and `otadata` switches the app. For data on its own, it is the live partition, written in place. With `live_partition` beside it, it is a staging partition, and `live_partition` is where the installed image is now, which is what makes `skip_if_installed` work. Add `copy_to_live` and the staged bytes are copied into the live partition and hashed back, so the live partition is written only after the download verified. In a data-only release, `esp_suit_ota_activate()` does the copy. In a release with an app, the copy waits until the new app is confirmed, so the old app never runs with the new data:

```c
{ .id = { cid_cfg, 2 }, .verify = ESP_SUIT_VERIFY_DIGEST,
  .target_partition = cfg_stage, .live_partition = cfg, .copy_to_live = true },
```

A data partition written in place, or copied into place, has no previous copy to return to. A power cut during the copy leaves the live partition part written. For a release with an app, the next settle sees that the copy is not complete and runs it again.

A sink is five functions (`open`, `write`, `read`, `close`, `abort`) for a target that is not a flash partition. `open`, `write` and `close` are required. The core computes the digest over the bytes that it writes, so a sink cannot misreport what it received. The device cannot read an installed image back from a sink, so a sink component is always fetched. Without `read`, an image match on a component staged in this campaign uses the digest the core checked when the resource ended, and the sink cannot be the source of a copy. A sink that installs an app, such as one that decrypts a pre-encrypted image into an OTA slot, sets `boot_partition` to that slot: the release then waits for the app to be confirmed, like any app release, and the application sets the boot partition itself.

No two components may map to the same partition or sink, and a release has at most one app component. Both are checked when the manifest is verified, before a byte is written.

## Behavior

- Sequence number: a manifest below the installed number is refused with `ESP_ERR_SUIT_OTA_SEQUENCE`. An equal number is accepted. If every component is already installed, the run ends with `ESP_ERR_SUIT_OTA_UP_TO_DATE` and nothing is fetched.
- Signatures: the authentication wrapper can carry one COSE_Sign1 block per signer. One block that verifies with a trusted key is enough. ES256 (-7) and ESP256 (-9) are accepted. The wrapper must be well formed in full. A `crit` header, or a label that appears twice in a header, is refused; the unprotected header is checked even when the protected one carries the `kid`. Every recipient must be a well-formed COSE_recipient, including those after the one this device uses. A trusted key that is malformed is logged and skipped, and the other keys are still tried.
- Skip if installed: a component whose installed image matches the manifest digest is not fetched. The device hashes the live partition to decide.
- Power loss: a campaign keeps no state across a reset, and the next run starts at the first byte again. A campaign that is cut short writes only staging partitions and the spare app slot, except a data target written in place: that live partition is left part written.
- Activation order, data only: the release and its staged copies are recorded as pending, the copies run and are verified, then the release is recorded. A copy that fails stays pending and is tried again, so a data release with more than one copy can be part applied until that retry.
- Activation order, with an app: the release and its staged copies are recorded as pending, then `esp_ota_set_boot_partition()` runs. If that fails, the pending record is dropped and the live data is not touched. After the restart, the new app calls `esp_ota_mark_app_valid_cancel_rollback()`. The next `esp_suit_ota_begin()` or `esp_suit_ota_get_installed_info()` then copies the data into place, verifies it, and records the release. After a rollback, the copies are dropped and the live data stays as it was.
- Order of calls: `esp_suit_ota_begin()` refuses with `ESP_ERR_SUIT_OTA_STATE` while the running app waits for confirmation. `esp_suit_ota_activate()` runs once per handle. `esp_suit_ota_end()` sets `t->url` back to the pointer the caller gave.
- Up to date: `ESP_ERR_SUIT_OTA_UP_TO_DATE` is not a failure. It is logged as information and posts no `ESP_SUIT_OTA_EVENT_ABORTED`.
- URIs: a relative URI resolves against the URL the manifest came from, after redirects, as RFC 3986 section 5.2 says. The manifest URL's query and fragment are not carried over.

## Conformance

The component follows draft-ietf-suit-manifest-38 for the updater role. The test app checks each rule below.

Supported, from the conformance matrix in section 8.5:

- Conditions: vendor identifier (UUID or `cbor-pen`, tag 112), class identifier, device identifier, image match, component slot, abort.
- Directives: set component index (integer, array and `true`), override parameters, fetch, copy, try-each, run-sequence.
- Parameters: vendor and class identifier, image digest and image size (both required for a fetch), URI, source component, component slot, device identifier, fetch arguments, strict order, soft failure, encryption info.

Copy reads the source component once its resource has arrived and been verified, and writes it into the destination through the same path as a fetch, so the destination is verified the same way. With encryption info on the destination, the copy decrypts: this is the layout of draft-ietf-suit-firmware-encryption section 4, and the one `esp-suit create` builds. The ciphertext is fetched into a staging component and checked against its own digest, then the copy decrypts it and the plaintext digest is checked. One staging component can serve several payloads, one after another: each copy runs before the next fetch writes the staging component again. A staging component is a plain data entry in `cfg.map`, such as a spare data partition or a RAM sink with `read`. It is not recorded as installed. The source must be a partition or a sink with `read`, never an app slot, and never a resource that was decrypted while it was fetched.

Soft failure is accepted only inside try-each and run-sequence; set at the top level of a sequence it makes the manifest fail. A failed vendor, class or device check is never softened by it: only a try-each that moves on to its next branch passes over one.

Not supported. Each of these makes the manifest fail and is never ignored, as section 6.1 of revision 38 requires:

- The directives `write`, `swap` and `invoke`, and the condition `check-content`.
- A copy with no source component, from itself, from a component that holds no verified resource, or a second fetch into a component before its copy.
- Custom commands and custom parameters.
- `dependencies` in the common block, and the trust-domain members 15 and 18.

An updater does not run the `load` and `invoke` procedures. The device parses them for shape only. The members `reference-uri`, `component-id`, `coswid` and `uninstall` are metadata for the updater, and the device skips them. Unknown envelope members are envelope extensions, and the device skips them. Unknown manifest members make the manifest fail.

Algorithms: SHA-256 for every digest, and ES256 or ESP256 for signatures. With `CONFIG_ESP_SUIT_OTA_ENCRYPTED_PAYLOAD`, payloads may also be encrypted, with ECDH-ES and AES key wrap for the content key and AES-CTR or AES-GCM for the payload. That completes two profiles of draft-ietf-suit-mti: `suit-sha256-esp256-ecdh-a128ctr` and `suit-sha256-esp256-ecdh-a128gcm`. The EdDSA, HMAC and HSS-LMS profiles are not implemented. A recipient may choose which profile it implements, so this is a conformant choice.

Encrypted payloads: the manifest carries `suit-parameter-encryption-info` (19), which holds `#6.96(COSE_Encrypt)` with a detached ciphertext. A fresh content key is wrapped for the device with ECDH-ES, and the device unwraps it with its own P-256 private key before a byte is fetched. Encryption info works in two places. On a copy, the staging component's digest and size cover the ciphertext, and the destination's cover the plaintext. On a fetch, the device decrypts as the bytes arrive: the image digest covers the plaintext, and the image size covers the fetched resource, so for AES-GCM it includes the 16-byte tag. Set `esp_suit_ota_config_t.decrypt_key` to the raw scalar, or `decrypt_agree` to keep the key in eFuse or in the Key Manager. `content_algs` and `kex_algs` pin the algorithms the device accepts, which section 11 of the encryption draft requires.

The COSE headers are strict. A label appears once in a header map, and in the protected or the unprotected header, never both. AES-GCM states its algorithm in the protected header. A `crit` header, or bytes after the recipients, make the payload fail with `ESP_ERR_SUIT_OTA_FORMAT`. Recipients for other devices are skipped, including ones with an algorithm this device does not support; if none is for this device, the result is `ESP_ERR_SUIT_OTA_DECRYPT`, or `ESP_ERR_SUIT_OTA_UNSUPPORTED` when no recipient used a supported algorithm. A missing or invalid `decrypt_key` returns `ESP_ERR_INVALID_ARG`. The ephemeral key is checked to be a point on P-256 before `decrypt_agree` sees it.

Encoding: every item must be deterministic CBOR (RFC 8949 section 4.2.1). Lengths are definite, integers and lengths take their shortest form, map keys are in canonical order and never repeat, and there are no floats. The envelope must carry tag 107 (`SUIT_Envelope_Tagged`). The envelope key of an integrated payload must equal the URI of its component byte for byte. Text keys follow the same canonical order (shorter first, then bytewise) and never repeat. A key longer than `CONFIG_ESP_SUIT_OTA_URI_MAX` is skipped with its value.

A post-fetch image match inside try-each is accepted only in the last branch. These Kconfig options set the limits:

| Option | Limit |
|---|---|
| `CONFIG_ESP_SUIT_OTA_ENVELOPE_BUF` | the arena for the authentication wrapper, the manifest and the severed members |
| `CONFIG_ESP_SUIT_OTA_AUTH_MAX` | the authentication wrapper |
| `CONFIG_ESP_SUIT_OTA_MAX_COMPONENTS` | the component count |
| `CONFIG_ESP_SUIT_OTA_MAX_NESTING` | the depth of try-each and run-sequence |
| `CONFIG_ESP_SUIT_OTA_URI_MAX` | the URI length |
| `CONFIG_ESP_SUIT_OTA_TEXT_CAP` | the kept update description |

## API

- `include/esp_suit_ota.h`: the campaign, the transport struct, the map and the events.
- `include/esp_suit_ota_helpers.h`: the built-in HTTPS getter.
- `include/esp_suit_ota_err.h`: the error codes, and `esp_suit_ota_err_to_name()`.

The component posts events on the default event loop under `ESP_SUIT_OTA_EVENT`. The events are `MANIFEST_VERIFIED`, `COMPONENT_NEXT`, `COMPONENT_SKIPPED`, `COMPONENT_HEADER`, `PROGRESS`, `COMPONENT_STAGED`, `READY`, `ACTIVATED`, `ABORTED` and `CONNECTED`. `COMPONENT_HEADER` carries the chip ID, the chip revision and the app descriptor of a new app image.

The task that calls `esp_suit_ota_feed()` needs about 8 KB of stack.

## Example

- [examples/suit_ota_example](examples/suit_ota_example): an app and two data partitions in one release, over HTTPS and BLE. One data partition is written in place, the other staged and copied into place; the self-test checks both.
- [examples/esp_suit_ota_sign_verify_example](examples/esp_suit_ota_sign_verify_example): SUIT signatures and rotation of the SUIT signing key. Secure Boot V2 is off by default; the example README describes how to turn it on, which burns eFuses on the first boot.
- [examples/esp_suit_ota_enc_payload_example](examples/esp_suit_ota_enc_payload_example): an app encrypted with draft-ietf-suit-firmware-encryption (ECDH-ES + A128KW, A128GCM), decrypted by the component.
- [examples/esp_suit_ota_pre_encrypted_example](examples/esp_suit_ota_pre_encrypted_example): an `esp_encrypted_img` pre-encrypted app delivered by a signed SUIT release and decrypted in a sink.

## Tests

- `test_apps/` has the compliance tests. Each one names the draft rule that it checks. They run on an ESP32-C5 or an ESP32-P4 board:

  ```
  cd test_apps
  idf.py -B build_esp32c5 -DIDF_TARGET=esp32c5 build
  pytest --target esp32c5 --build-dir build_esp32c5 --port PORT
  ```

  `test_apps/main/vectors/gen_vectors.py` makes the test envelopes. Run it after you change a vector.

- `test_apps/main/vectors/gen_vectors.py --check` confirms that the committed vectors match a fresh run of the `esp-suit` library.

## License

Apache-2.0
