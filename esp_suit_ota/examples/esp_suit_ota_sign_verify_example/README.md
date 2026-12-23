| Supported Targets | ESP32-C5 | ESP32-P4 |
| ----------------- | -------- | -------- |

# SUIT OTA: signature verification and key rotation

A signed SUIT release updates the app over HTTPS. The device checks the COSE signature of the manifest before it acts on anything, then the vendor and class identifiers, the sequence number and the digest of the app.

The example shows:

- Two trust anchors in `cfg.keys`, `main/keys/anchor_p256.bin` and `main/keys/anchor_p256_next.bin`. A release signed with either key is accepted, so the signing key can be rotated over the air.
- `release/release.json`, signed with the current key, and `release/release_rotated.json`, signed with the next key and a higher sequence number.
- An optional second signature, ESP-IDF Secure Boot V2, checked by `esp_ota_end()` and by the bootloader. It is **not** enabled by default (see below).

The signing keys in `main/keys` are in the example so that you can try it. Make your own keys for a product, as the component README describes.

## Configure, build and flash

Run `idf.py menuconfig` and set the Wi-Fi network or Ethernet PHY (Example Connection Configuration) and `Manifest URL` (Example Configuration).

```
idf.py set-target esp32c5
idf.py -p PORT flash monitor
```

## Make a release

Build a second app with another version string into `build_v2`, then make the release:

```
idf.py -B build_v2 -DSDKCONFIG=build_v2/sdkconfig menuconfig    # Application manager: set the version
idf.py -B build_v2 -DSDKCONFIG=build_v2/sdkconfig build
cd release
esp-suit create release.json
mkdir -p www && cp release.suit www/ && cp ../build_v2/esp_suit_ota_sign_verify_example.bin www/app.bin
```

Serve `www` over HTTPS at the configured URL. To try key rotation, build `release_rotated.json` the same way.

## Expected output

```
I (4120) sign_example: running app version 1, Secure Boot NOT enabled
I (6230) sign_example: SUIT: COSE signature, vendor, class and sequence 2 verified
I (9410) sign_example: SUIT digest of esp32c5/app verified
I (9420) sign_example: new app installed, restarting
```

## Optional: add ESP-IDF Secure Boot V2

> **Warning:** the first boot with Secure Boot burns the key digest into eFuse. This cannot be undone. The chip then boots only apps signed with that key. Do it only on a board you are ready to lock, and keep the key safe.

1. Make a signing key and keep it out of version control:
   ```
   espsecure generate-signing-key --version 2 --scheme rsa3072 secure_boot_signing_key.pem
   ```
2. In `idf.py menuconfig`:
   - Security features: enable `Enable hardware Secure Boot in bootloader`, `Secure Boot V2`, `Sign binaries during build`, and set the signing key to `secure_boot_signing_key.pem`.
   - Partition Table: set `Offset of partition table` to `0xD000`, because the signed bootloader is larger. `partitions.csv` places the data partitions after the table.
3. Build and flash. Build `build_v2` with the same options, so the release app is signed too, then make the release over the signed binary.

With Secure Boot on, `esp_ota_end()` refuses a new app whose signature does not match the key digest in eFuse, and the log reports both signatures as verified.
