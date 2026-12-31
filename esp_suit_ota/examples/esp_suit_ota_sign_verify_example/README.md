| Supported Targets | ESP32-C5 | ESP32-P4 |
| ----------------- | -------- | -------- |

# SUIT OTA: signature verification and key rotation

A signed release updates the app. The device accepts two trust anchors
(`main/keys/anchor_p256.bin`, `anchor_p256_next.bin`), so the signing key can be rotated over the
air: `release/release.json` uses the current key, `release/release_rotated.json` the next one.

The keys in `main/keys` are for trying the example only. Secure Boot is **off** by default.

## Build and flash

Set the network and `Manifest URL` in `idf.py menuconfig`, then:

```
idf.py set-target esp32c5
idf.py -p PORT flash monitor
```

## Make a release

Build a second app with another version into `build_v2`, then:

```
idf.py -B build_v2 -DSDKCONFIG=build_v2/sdkconfig menuconfig
idf.py -B build_v2 -DSDKCONFIG=build_v2/sdkconfig build
cd release && esp-suit create release.json
mkdir -p www && cp release.suit www/ && cp ../build_v2/esp_suit_ota_sign_verify_example.bin www/app.bin
```

Serve `www` at the configured URL. Build `release_rotated.json` the same way to try rotation.

## Expected output

```
I (6230) sign_example: SUIT: COSE signature, vendor, class and sequence 2 verified
I (9410) sign_example: SUIT digest of esp32c5/app verified
I (9420) sign_example: new app installed, restarting
```

## Optional: Secure Boot V2

> **Warning:** the first boot burns the key digest into eFuse. This cannot be undone.

1. `espsecure generate-signing-key --version 2 --scheme rsa3072 secure_boot_signing_key.pem` (keep it
   out of version control).
2. In `menuconfig`, enable Secure Boot V2 with `Sign binaries during build`, and set the partition
   table offset to `0xD000`.
3. Build `build_v2` with the same options, then make the release.

`esp_ota_end()` and the bootloader then also check the Secure Boot signature.
