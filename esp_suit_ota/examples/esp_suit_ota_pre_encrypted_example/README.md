| Supported Targets | ESP32-C5 | ESP32-P4 |
| ----------------- | -------- | -------- |

# SUIT OTA: pre-encrypted app image

A signed SUIT release delivers an app image that was encrypted at build time with [esp_encrypted_img](../../../esp_encrypted_img) (RSA-3072 and AES-GCM). The release server stores and serves the encrypted image as it is, and never sees the plain image.

The device checks the COSE signature, the vendor and class identifiers and the sequence number, then compares the signed digest with the encrypted bytes as they arrive. It hands those bytes to a sink in `main/pre_encrypted_example.c`, which decrypts them with esp_encrypted_img and writes the plain app to the spare OTA slot. `esp_ota_end()` then verifies the app image.

The RSA private key is `main/keys/rsa_private.pem`, embedded in the app so that you can try it. A product keeps it in the DS peripheral or in encrypted flash storage.

## Configure, build and flash

Run `idf.py menuconfig` and set the network (Example Connection Configuration) and `Manifest URL` (Example Configuration).

```
idf.py set-target esp32c5
idf.py -p PORT flash monitor
```

Every build also writes `build/esp_suit_ota_pre_encrypted_example_pre_enc.bin`, the same app encrypted with esp_encrypted_img (`create_esp_enc_img()` in `main/CMakeLists.txt`).

## Make a release

Build a second app with another version string into `build_v2`, then make the release over the encrypted image:

```
idf.py -B build_v2 -DSDKCONFIG=build_v2/sdkconfig menuconfig    # Application manager: set the version
idf.py -B build_v2 -DSDKCONFIG=build_v2/sdkconfig build
cd release
esp-suit create release.json
mkdir -p www && cp release.suit www/ && cp ../build_v2/esp_suit_ota_pre_encrypted_example_pre_enc.bin www/app_pre_enc.bin
```

Serve `www` over HTTPS at the configured URL.

## Expected output

```
I (4120) pre_enc_example: running app version 1
I (9620) pre_enc_example: new app installed, restarting
```
