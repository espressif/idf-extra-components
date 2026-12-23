| Supported Targets | ESP32-C5 | ESP32-P4 |
| ----------------- | -------- | -------- |

# SUIT OTA: pre-encrypted app image

A signed release delivers an app encrypted at build time with
[esp_encrypted_img](../../../esp_encrypted_img) (RSA-3072 + AES-GCM). The server never sees the
plain image.

The device checks the signed digest of the encrypted bytes as they arrive, and a custom sink
(`main/pre_encrypted_example.c`) decrypts them into the spare OTA slot.

The RSA key `main/keys/rsa_private.pem` is for trying the example only. A product keeps it in the
DS peripheral or encrypted flash.

## Build and flash

Set the network and `Manifest URL` in `idf.py menuconfig`, then:

```
idf.py set-target esp32c5
idf.py -p PORT flash monitor
```

Each build also writes `build/esp_suit_ota_pre_encrypted_example_pre_enc.bin`.

## Make a release

Build a second app with another version into `build_v2`, then:

```
idf.py -B build_v2 -DSDKCONFIG=build_v2/sdkconfig menuconfig
idf.py -B build_v2 -DSDKCONFIG=build_v2/sdkconfig build
cd release && esp-suit create release.json
mkdir -p www && cp release.suit www/ && cp ../build_v2/esp_suit_ota_pre_encrypted_example_pre_enc.bin www/app_pre_enc.bin
```

Serve `www` at the configured URL.

## Expected output

```
I (9620) pre_enc_example: new app installed, restarting
```
