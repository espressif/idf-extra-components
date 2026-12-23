| Supported Targets | ESP32-C5 | ESP32-P4 |
| ----------------- | -------- | -------- |

# SUIT OTA: encrypted payload

A signed release carries an app encrypted with AES-128-GCM
([SUIT encryption draft](https://datatracker.ietf.org/doc/draft-ietf-suit-firmware-encryption/)).
The content key is wrapped for this device with ECDH-ES + AES key wrap.

The device unwraps the key, fetches the ciphertext into `staging`, checks its digest, then decrypts
it into the spare OTA slot and checks the GCM tag and the plain image. Only the
`suit-sha256-esp256-ecdh-a128gcm` profile is accepted.

The device key `main/keys/device_key.bin` is for trying the example only. A product sets
`cfg.decrypt_agree` and keeps the key in eFuse or the Key Manager.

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
```

Serve `release.suit` and the encrypted payloads it writes from one directory.

## Expected output

```
I (7310) esp_suit_ota: esp32c5/app: encrypted payload, the content key was unwrapped for this device
I (9840) enc_example: new app installed, restarting
```
