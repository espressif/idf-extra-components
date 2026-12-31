# 1.5.1 (30-December-2026)

- Fix `esp_prov` Security 2 (SRP6a) client dropping leading zero bytes from the
  salt and from `SHA512(I ":" p)` when computing `x` and `M`, which caused
  authentication to fail for affected salts/passwords (~1 in 256 username/password pairs on
  current firmware, ~1 in 128 on older firmware). `generate_salt_and_verifier()`
  now generates exact `len_s`-byte salts with a non-zero first byte, matching
  `esp_srp.c` for compatibility with legacy clients.
- Add `tool/esp_prov/requirements.txt` and standalone virtual environment setup
  instructions in `tool/esp_prov/README.md`.

# 1.5.0 (8-December-2026)

- Add `NETWORK_PROV_NETWORK_TYPE_NONE`, a third network type for a data
  transport that reuses the provisioning session but has no Wi-Fi or Thread
  network to provision, such as Amazon Sidewalk over Bluetooth LE. The manager
  registers `prov-session`, `proto-ver` and the application's own endpoints and
  nothing else: `prov-config`, `prov-scan` and `prov-ctrl` are not compiled in,
  no `esp_wifi_*` or OpenThread call is made, and no provisioning state machine
  runs, so `NETWORK_PROV_END` is never emitted.
- Session-only behaviour is implied by that network type, so
  `network_prov_mgr_config_t::mode` is ignored and `network_prov_mgr_get_mode()`
  always reports `NETWORK_PROV_MODE_SESSION_ONLY`.
- `network_prov_mgr_enable_provisioning()` returns `ESP_ERR_NOT_SUPPORTED` under
  `NETWORK_PROV_NETWORK_TYPE_NONE`: with no network to provision, the endpoints
  it would add have no handler that could succeed.
- The `NETWORK_PROV_NETWORK_TYPE` choice now defaults to `NONE` on a target with
  neither Wi-Fi nor OpenThread enabled, where it previously had no satisfiable
  entry. Wi-Fi and Thread still take precedence wherever they apply.
- Add the `transport_only_prov` example, which also gives CI its first build
  with neither network type defined.
- `esp_prov` can talk to a device that has no `prov-config` endpoint. The
  Bluetooth LE client no longer requires that endpoint before it will use the
  endpoint table it discovered, and the tool now stops after the
  `--custom_data` exchange instead of going on to a Wi-Fi scan such a device
  cannot serve.

# 1.4.0 (14-October-2026)

- Add `NETWORK_PROV_MODE_SESSION_ONLY`, selected through the new `mode` field
  of `network_prov_mgr_config_t`. With the BLE scheme, the transport and the
  protocomm session stay up after provisioning, and on already-provisioned
  boots, until `network_prov_mgr_deinit()`, so the application can serve its
  own endpoints on the same secure session. The default
  `NETWORK_PROV_MODE_FULL` keeps the existing behaviour.
- Add `network_prov_mgr_enable_provisioning()` to turn on the provisioning
  endpoints (`prov-config`, `prov-scan`, `prov-ctrl`) and capabilities in
  SESSION_ONLY mode. Until it is called, these are neither registered nor
  advertised in `proto-ver`.
- Add `network_prov_mgr_get_mode()`, which can be called from event handlers
  even after `network_prov_mgr_deinit()`.
- Add the `wifi_prov_ext_protocomm` example.
- Fix `network_prov_mgr_init()` leaving the manager unusable after a failed
  initialization: the next `init()` reported "already initialized" and other
  APIs could read freed memory.

# 1.3.2 (20-October-2026)
- Updates teardown behaviour to stop transport before protocomm state.

# 1.3.1 (1-October-2026)

- Depend on `json_generator` 2.0.0, which replaces 1.3.0 under a new major
  version. No functional change.

# 1.3.0 (27-September-2026)

- Generate the `proto-ver` version document with `json_generator` instead of
  cJSON, removing cJSON from the component's dependencies. The document is
  now compact (no indentation); its content is unchanged.
- `network_prov_mgr_set_app_info()` called again with the same label now
  replaces the earlier entry instead of adding a duplicate key.

# 1.2.5 (9-September-2026)

- Fix buffer overreads when Wi-Fi SSIDs or passwords are not null-terminated.

# 1.2.4 (14-April-2026)

- Fix incorrect fail reason reported in `NETWORK_PROV_WIFI_CRED_FAIL` event.

# 1.2.3 (2-April-2026)
- Fix possible NULL pointer dereference with malformed protobuf messages
- Fix possible buffer overflow in Thread provisioning
- Fix potential memory leaks

# 1.2.2 (18-Dec-2025)

- Fix connection attempts counter not being reset on state reset or new credentials
  - Reset `connection_attempts_completed` to 0 in `network_prov_mgr_reset_wifi_sm_state_on_failure()`
    and `network_prov_mgr_configure_wifi_sta()` to ensure full `wifi_conn_attempts` retries
    after reset or when applying new credentials.

# 1.2.1 (15-Dec-2025)

- Fix prov-ctrl reset handler to return success when device is already in provisioning mode
  - If firmware has already called `network_prov_mgr_reset_wifi_sm_state_on_failure()` or
    `network_prov_mgr_reset_thread_sm_state_on_failure()`, the device state is already reset
    to provisioning mode. The prov-ctrl handler now returns success in this case instead of
    an invalid state error, allowing phone apps to successfully reset even if firmware has
    already performed the reset operation.

# 07-October-2025

- Use managed cJSON component for IDF v6.0 and above

# 01-April-2025

- Extend provisioning check for `ESP_WIFI_REMOTE_ENABLED` as well along with existing `ESP_WIFI_ENABLED`
- This enables provisioning for the devices not having native Wi-Fi (e.g., ESP32-P4) and using external/remote Wi-Fi solution such as esp-hosted for Wi-Fi connectivity.

# 17-March-2025

- Update the network provisioning component to work with the protocomm component which fixes incorrect AES-GCM IV usage in security2 scheme.

# 19-June-2024

- Change the proto files to make the network provisioning component stay backward compatible with the wifi_provisioing

# 23-April-2024

- Add `wifi_prov` or `thread_prov` in provision capabilities in the network provisioning manager for the provisioner to distinguish Thread or Wi-Fi devices

# 16-April-2024

- Move wifi_provisioning component from ESP-IDF at commit 5a40bb8746 and rename it to network_provisioning with the addition of Thread provisioning support.
- Update esp_prov tool to support both Wi-Fi provisioning and Thread provisioning.
- Create thread_prov and wifi_prov examples
