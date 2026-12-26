| Supported Targets | ESP32-C5 | ESP32-P4 |
| ----------------- | -------- | -------- |

# SUIT OTA: encrypted payload

A signed SUIT release carries an app encrypted with AES-128-GCM, as draft-ietf-suit-firmware-encryption describes. The release wraps a fresh content key for this device with ECDH-ES and AES key wrap.

The device:

1. Checks the COSE signature, the vendor and class identifiers and the sequence number.
2. Unwraps the content key with its own key, before the download starts.
3. Fetches the encrypted app into the `staging` partition and checks it against the signed digest of the ciphertext.
4. Copies it from `staging` into the spare OTA slot, decrypting it on the way, then checks the GCM tag, the signed digest of the plain image and the app image.

This is the layout of draft-ietf-suit-firmware-encryption section 4, the one `esp-suit create` builds for an encrypted release. `partitions.csv` has a `staging` data partition as large as an OTA slot, and the map has an entry for the component `["staging"]`. The staging partition only ever holds ciphertext, and it is not recorded as part of the release.

It accepts only the `suit-sha256-esp256-ecdh-a128gcm` profile, so a release cannot swap the AEAD cipher for one without integrity.

The device key is `main/keys/device_key.bin`, set in `cfg.decrypt_key`. It is in the example so that you can try it: a product sets `cfg.decrypt_agree` instead, so the key stays in eFuse or in the Key Manager. The release encrypts for `main/keys/device_pub.bin`.

## Configure, build and flash

Run `idf.py menuconfig` and set the network (Example Connection Configuration) and `Manifest URL` (Example Configuration).

```
idf.py set-target esp32c5
idf.py -p PORT flash monitor
```

## Make a release

Build a second app with another version string into `build_v2`, then make the release. `esp-suit` encrypts the app with the `encryption` settings of `release/release.json`:

```
idf.py -B build_v2 -DSDKCONFIG=build_v2/sdkconfig menuconfig    # Application manager: set the version
idf.py -B build_v2 -DSDKCONFIG=build_v2/sdkconfig build
cd release
esp-suit create release.json
```

Put `release.suit` and the encrypted payloads that `esp-suit create` writes in one directory, and serve it over HTTPS at the configured URL.

## Expected output

```
I (4120) enc_example: running app version 1
I (7310) esp_suit_ota: esp32c5/app: encrypted payload, the content key was unwrapped for this device
I (9840) enc_example: new app installed, restarting
```
