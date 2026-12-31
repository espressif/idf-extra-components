| Supported Targets | ESP32-C5 | ESP32-P4 |
| ----------------- | -------- | -------- |

# SUIT OTA example

One signed release updates an app and two data partitions. Each target is a pair of the
[esp-ota-slots](../../esp-ota-slots/README.md) backend, so the data rolls back with the app.

| Component | Pair | Partitions |
| --- | --- | --- |
| `app` | `APP` | `ota_0`, `ota_1` |
| `f1` | `AB` | `f1_0`, `f1_1` |
| `cfg` | `COPY` | `cfg` (live), `cfg_staging` |

After an update, the app checks the data, then confirms the app and the slots record together, or
rolls both back. Payloads come over HTTPS, or over BLE for a `ble://` URI (ESP32-C5).

## Build and flash

Set the network and `Manifest URL` in `idf.py menuconfig` (`FROM_STDIN` asks on the console), then:

```
idf.py set-target esp32c5
idf.py -p PORT flash monitor
```

The signing key in `main/keys` is for trying the example only.

## Make a release

Build a second app with another version (`Application manager`) into `build_v2`, then use the
[esp-suit](../../tools/README.md) tool:

```
idf.py -B build_v2 -DSDKCONFIG=build_v2/sdkconfig menuconfig
idf.py -B build_v2 -DSDKCONFIG=build_v2/sdkconfig build
cd release && esp-suit create release.json
mkdir -p www && cp release.suit www/ && cp ../build_v2/suit_ota_example.bin www/app.bin
cp f1_v2.bin www/f1.bin && cp cfg_v1.bin www/cfg.bin
```

Serve `www` and enter the URL of `release.suit`. For plain HTTP on a local network, set
`CONFIG_ESP_SUIT_OTA_HTTPS_ALLOW_HTTP`. `release/partial_release.json` updates `f1` alone, without a
restart.

## BLE transport

Set a component URI to `ble://f1.bin`. The device (`suit-ota`) notifies `GET <uri> <offset> <length>`
on the request characteristic, and the peer writes the bytes to the data characteristic.

| | UUID |
|---|---|
| service | `3a2b1c0d-5e4f-6071-8293-a4b5c6d70001` |
| request (notify) | `3a2b1c0d-5e4f-6071-8293-a4b5c6d70002` |
| data (write) | `3a2b1c0d-5e4f-6071-8293-a4b5c6d70003` |

## Expected output

```
I (5012) suit_example: event: manifest 2001, 3 components, 3 to fetch
I (31002) esp_suit_ota: esp32c5/app staged and verified (1601840 bytes)
I (31702) esp_suit_ota: esp32c5/f1 staged and verified (6300 bytes)
I (32352) esp_suit_ota: esp32c5/cfg staged and verified (2055 bytes)
I (32652) esp_suit_ota: release 2001 activated, restart to run the new app
...
I (512) suit_example: RESULT: release confirmed, f1 is in f1_1
```

## Test

`pytest_suit_ota_example.py` needs a board on a network, so CI skips it:

```
idf.py -B build -DSDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.ci" build
SUIT_OTA_TEST=1 SUIT_OTA_TEST_WIFI="<ssid> <password>" pytest --target esp32c5 --build-dir build
```

On ESP32-P4 (Ethernet), leave out `SUIT_OTA_TEST_WIFI`.
