| Supported Targets | ESP32 | ESP32-C2 | ESP32-C3 | ESP32-C5 | ESP32-C6 | ESP32-C61 | ESP32-H2 | ESP32-S3 |
| ----------------- | ----- | -------- | -------- | -------- | -------- | --------- | -------- | -------- |

# Transport-Only Provisioning Manager Example

(See the README.md file in the upper level 'examples' directory for more information about examples.)

`transport_only_prov` demonstrates `CONFIG_NETWORK_PROV_NETWORK_TYPE_NONE`: a device that wants the Bluetooth LE transport and the secure protocomm session of `network_provisioning`, but has no Wi-Fi or Thread network to provision. Amazon Sidewalk over Bluetooth LE is the motivating case — it carries application data over its own link and only borrows the provisioning session to be set up and to serve its endpoints.

With this network type the manager is built transport-only:

* `prov-session` (secure session) and `proto-ver` (version and capabilities) are registered, as always.
* `prov-config`, `prov-scan` and `prov-ctrl` are **not compiled in**, so they never appear in the Bluetooth LE service table, and `proto-ver` advertises neither `wifi_prov`/`wifi_scan` nor `thread_prov`.
* No `esp_wifi_*` or OpenThread call is made anywhere in the manager, and no provisioning state machine runs. `NETWORK_PROV_END` is never emitted.
* `network_prov_mgr_enable_provisioning()` returns `ESP_ERR_NOT_SUPPORTED` — there is nothing to provision, so the endpoints it would add have no handlers that could succeed. The example calls it once to show this.

This is `NETWORK_PROV_MODE_SESSION_ONLY` with the Wi-Fi/Thread code compiled out rather than merely left idle. Session-only is implied, so `network_prov_mgr_config_t::mode` is ignored and `network_prov_mgr_get_mode()` always reports `NETWORK_PROV_MODE_SESSION_ONLY`. The example leaves `.mode` unset to make that visible.

The application's own endpoints are unaffected by the network type. This example registers one, `custom-data`, in the usual two steps:

* `network_prov_mgr_endpoint_create()` **before** `network_prov_mgr_start_provisioning()`, to reserve the Bluetooth LE characteristic — the scheme takes its table at start, so a later entry could never be served.
* `network_prov_mgr_endpoint_register()` from the `NETWORK_PROV_START` handler, to bind the handler once protocomm is active.

`network_prov_mgr_deinit()` is never called, because it is the only call that stops the transport.

Use the Bluetooth LE scheme (`network_prov_scheme_ble`). It is the only scheme that fits a device with no network to provision: `network_prov_scheme_softap` brings up SoftAP with `esp_wifi_set_mode()` of its own accord, which is precisely what this network type exists to avoid. The manager does not reject the other schemes, so this is the application's choice to make.

## How to use example

### Hardware Required

Any development board with a target that has Bluetooth LE. Wi-Fi is not required: on ESP32-H2, which has no Wi-Fi and has OpenThread disabled by default, `NETWORK_PROV_NETWORK_TYPE_NONE` is already the Kconfig default.

On a Wi-Fi capable target the example selects it explicitly in `sdkconfig.defaults`. `CONFIG_ESP_WIFI_ENABLED` is not user-settable — it follows the SoC — so a transport-only build is expressed by choosing the network type, not by removing Wi-Fi from the build. That is also what a real Sidewalk node on an ESP32-C6 does: the silicon has Wi-Fi, the node just never provisions it.

### Script Required

The `esp_prov.py` [script](../../tool/esp_prov/esp_prov.py) is used to open a session and exercise the `custom-data` endpoint. See the `wifi_prov` example [README](../wifi_prov/README.md#script-required) for its dependencies.

### Configure the project

```
idf.py menuconfig
```

Under `Example Configuration`, choose the protocomm security version. Security 2 (SRP6a + AES-GCM) is the default and uses the shared development salt/verifier for username `wifiprov`, password `abcd1234`. Security 1 uses the proof of possession `abcd1234`.

### Build and Flash

```
idf.py -p PORT build flash monitor
```

(To exit the serial monitor, type ``Ctrl-]``.)

## Example Output

```
I (353) main_task: Calling app_main()
I (363) transport_only_prov: Provisioning manager initialized
E (363) network_prov_mgr: Provisioning endpoints are not available with network type NONE
I (363) transport_only_prov: network_prov_mgr_enable_provisioning() -> ESP_ERR_NOT_SUPPORTED (expected)
I (453) protocomm_nimble: BLE Host Task Started
I (463) NimBLE: GAP procedure initiated: advertise;
I (473) network_prov_mgr: Provisioning started with service name : PROV_A1B2C3
I (473) transport_only_prov: Transport started, registering "custom-data"
I (483) transport_only_prov: Session is up as "PROV_A1B2C3" (username: wifiprov, pop: abcd1234)
I (493) transport_only_prov: "custom-data" stays reachable until network_prov_mgr_deinit()
I (503) main_task: Returned from app_main()
```

The `E (363)` line is expected: the example calls `network_prov_mgr_enable_provisioning()` on purpose to show that it is refused.

Note what is absent. No provisioning ever starts or ends, `NETWORK_PROV_END` is never emitted, and there is no `wifi:` line anywhere -- the Wi-Fi driver is never started, even though `CONFIG_ESP_WIFI_ENABLED` is still `y` on a Wi-Fi capable target.

### Service table

Reading the GATT characteristics off the device shows the same thing from the other side:

```
1775ff51-6b43-439b-877c-060f2d9bed07   prov-session
1775ff53-6b43-439b-877c-060f2d9bed07   proto-ver
1775ff54-6b43-439b-877c-060f2d9bed07   custom-data
```

`0xFF4F` (prov-ctrl), `0xFF50` (prov-scan) and `0xFF52` (prov-config) are not in the table at all. In a Wi-Fi or Thread build they would be, and in `NETWORK_PROV_MODE_SESSION_ONLY` they would appear as soon as `network_prov_mgr_enable_provisioning()` was called.

### Sending custom data

```
python esp_prov.py --transport ble --service_name PROV_A1B2C3 \
    --sec_ver 2 --sec2_username wifiprov --sec2_pwd abcd1234 \
    --custom_data "Hello"
```

The device logs the received string and replies `SUCCESS`.

Listing the device's capabilities shows the difference from a Wi-Fi build — `proto-ver` reports no provisioning capability, and `prov-config`, `prov-scan` and `prov-ctrl` are absent from the service table.
