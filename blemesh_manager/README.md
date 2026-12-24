# blemesh_manager

State-oriented BLE Mesh provisioner facade for ESP-IDF.

Wraps the raw ESP-BLE-MESH stack so the application can talk in terms of nodes and states ("set OnOff on 0x0011 to true") instead of opcodes, AppKeys, model IDs, and publication setup. Intended as a reusable BLE-mesh provisioner backend for any consumer that wants a clean async API — a protocol bridge, a custom REST gateway, a local controller, etc.

## Scope

Owned by this component:
- ESP-BLE-MESH stack init (`esp_ble_mesh_init`)
- Provisioner role bring-up (key materialization, AppKey add)
- Unprovisioned-beacon scanning gated by a commissioning window
- Per-node Config Client sequence: Composition Data Get → AppKey Add → Model App Bind → Model Pub Set → Heartbeat Pub Set → Default TTL Set
- Outbound Set/Get translation for OnOff / Level / Lightness / CTL / HSL and Sensor Get
- Pending-confirmation tracker that escalates Set→Get on timeout, then fires `on_set_failed`
- Heartbeat-driven reachability tracking
- Restoration of provisioned nodes from NVS on reboot
- Config Node Reset on remove / abort so children don't end up orphaned

Owned by the caller:
- NVS init, BT controller init, Bluedroid init (typically shared with other components)
- Declaration of the provisioner composition (`esp_ble_mesh_comp_t`), including Config Server, Config Client, and any Client models the consumer wants the manager to drive
- Lifetimes of `esp_ble_mesh_prov_t` and `esp_ble_mesh_comp_t` (manager keeps the pointers)
- App-level event handling via the callback struct

## Layout

```
blemesh_manager/
├── CMakeLists.txt           # component build wiring
├── Kconfig.projbuild        # tunables + auto-selected ESP-BLE-MESH flags
├── idf_component.yml        # component manifest (metadata + IDF dep)
├── include/blemesh_manager.h        # public API
├── src/
│   ├── blemesh_manager.c            # public API + lifecycle glue
│   ├── blemesh_prov_task.c          # single task loop, queue dispatch
│   ├── blemesh_provisioner.c        # stack callbacks, prov state machine
│   ├── blemesh_configurator.c       # Config Client sequence per node
│   ├── blemesh_node_directory.c     # volatile in-memory node table
│   ├── blemesh_pending_confirm.c    # Set→Get escalation scheduler
│   ├── blemesh_heartbeat.c          # reachability tracker
│   ├── blemesh_initial_sync.c       # post-provisioning paced state Gets
│   ├── blemesh_publication_rx.c     # Status decode → on_state_changed
│   ├── blemesh_dispatcher.c         # outbound Set/Get encoders
│   └── blemesh_internal.h           # shared types, queue messages
├── examples/repl_demo/              # runnable demo (see examples/repl_demo/README.md)
└── test_apps/                       # Unity tests for the Composition Data parsers
```

## Threading

One internal task (`blemesh_mgr`) drains a single FreeRTOS queue. Everything routes through that queue: public API calls, ESP-BLE-MESH stack callbacks, FreeRTOS-timer ticks. Consumer callbacks fire only from that task — callbacks **must not block**.

## Required ESP-BLE-MESH Kconfig

`Kconfig.projbuild` declares an umbrella option `BLEMESH_MGR_ENABLE` (default `y`) that `select`s every upstream flag the component needs:

- `BT_ENABLED`, `BLE_MESH`, `BLE_MESH_PROVISIONER`
- `BLE_MESH_PB_ADV`, `BLE_MESH_PB_GATT`
- `BLE_MESH_CFG_CLI`, `BLE_MESH_GENERIC_ONOFF_CLI`, `BLE_MESH_GENERIC_LEVEL_CLI`, `BLE_MESH_LIGHT_*_CLI`, `BLE_MESH_SENSOR_CLI`
- `BLE_MESH_SETTINGS` (so the stack persists net keys / IV index / node table / composition data)
- `BLE_MESH_PROVISIONER_RECV_HB` (so heartbeats reach the tracker)

Only host-agnostic, value-less (bool) flags are `select`ed. **The BT host is not chosen for you** — the component works over either NimBLE or Bluedroid (it only calls `esp_ble_mesh_*`), so the application picks `CONFIG_BT_NIMBLE_ENABLED` or `CONFIG_BT_BLUEDROID_ENABLED`. Likewise these must live in your `sdkconfig.defaults`: `BLE_MESH_USE_DUPLICATE_SCAN` + the controller-level mesh scan-dedup (`BT_CTRL_BLE_MESH_SCAN_DUPL_EN` + cache size) to tame the adv flood, and the numeric tunables (`BLE_MESH_TX_SEG_MSG_COUNT` / `BLE_MESH_RX_SEG_MSG_COUNT` for multi-segment Composition Data / Pub Set, `BLE_MESH_MSG_CACHE_SIZE`, `BLE_MESH_MAX_PROV_NODES`) which can't be `select`ed. See the example `sdkconfig.defaults` for sane values.

## Public API tour

```c
#include "blemesh_manager.h"

esp_err_t blemesh_manager_init(const blemesh_manager_config_t *cfg);
esp_err_t blemesh_manager_register_callbacks(const blemesh_manager_callbacks_t *cb);
esp_err_t blemesh_manager_register_models(const blemesh_manager_models_t *models);
esp_err_t blemesh_manager_start(void);

esp_err_t blemesh_manager_enable_commissioning(bool enable, uint32_t window_seconds);
esp_err_t blemesh_manager_set_manual_approval(bool manual);
esp_err_t blemesh_manager_approve(const uint8_t uuid[16]);
esp_err_t blemesh_manager_reject(const uint8_t uuid[16]);
esp_err_t blemesh_manager_list_unprov(blemesh_unprov_device_t *out, size_t *count);
esp_err_t blemesh_manager_set_state(blemesh_addr_t addr, const blemesh_state_value_t *val, uint32_t transition_ms);
esp_err_t blemesh_manager_get_state(blemesh_addr_t addr, blemesh_state_id_t state);

esp_err_t blemesh_manager_remove_node(blemesh_addr_t addr);
esp_err_t blemesh_manager_list_nodes(blemesh_node_info_t *out, size_t *count);
esp_err_t blemesh_manager_reset(void);   /* wipes mesh NVS; caller must esp_restart() */
```

Callbacks (every event is delivered on the manager task):

```c
typedef struct {
    void (*on_node_provisioned)(const blemesh_node_info_t *info, bool is_fresh);
    void (*on_node_removed)    (blemesh_addr_t addr);
    void (*on_reachability)    (blemesh_addr_t addr, blemesh_reachability_t reachability);
    void (*on_state_changed)   (blemesh_addr_t addr, const blemesh_state_value_t *val);
    void (*on_set_failed)      (blemesh_addr_t addr, blemesh_state_id_t state);
    void (*on_vendor_message)  (blemesh_addr_t addr, uint16_t cid, uint32_t opcode, const uint8_t *data, size_t len);
    void (*on_unprov_found)    (const blemesh_unprov_device_t *dev);
    void (*on_unprov_gone)     (const uint8_t uuid[16]);
} blemesh_manager_callbacks_t;
```

State catalogue (v1):

```
BLEMESH_STATE_ONOFF        bool
BLEMESH_STATE_LEVEL        int16_t
BLEMESH_STATE_LIGHTNESS    uint16_t
BLEMESH_STATE_CTL          { uint16_t lightness, temperature; }
BLEMESH_STATE_HSL          { uint16_t l, h, s; }
BLEMESH_STATE_SENSOR_VALUE { uint16_t property_id; uint8_t data[16]; uint8_t len; }
```

Vendor opcodes are exposed through `blemesh_manager_send_vendor` + `on_vendor_message`.

## What `blemesh_manager_init` does

1. Registers all ESP-BLE-MESH stack callbacks (prov, cfg cli, generic cli, lighting cli, sensor cli, plus heartbeat-recv).
2. Calls `esp_ble_mesh_init(cfg->prov, cfg->comp)`.
3. Calls `esp_ble_mesh_provisioner_prov_enable(...)` once so the stack materializes the primary NetKey. The role stays enabled for the lifetime of the manager — `enable_commissioning(false)` does **not** call `prov_disable` because that would clear `VALID_PROV` and break unicast sends to provisioned nodes.
4. Adds the local AppKey.
5. Walks `esp_ble_mesh_provisioner_get_node_table_entry()` and rebuilds the volatile directory from NVS-persisted nodes (so devices provisioned in a previous boot are still addressable).
6. Spawns the manager task + queue + FreeRTOS timers (commissioning auto-close, and one shared timer for all deadlines).

You then `register_callbacks` and `register_models`. The latter also binds the local AppKey to every supplied Client model and subscribes the uplink Clients to `cfg->uplink_group_addr` (so Status publications from all nodes fan in). Then `start()` replays restored nodes to the consumer via `on_node_provisioned` and arms the heartbeat tracker. A replayed node has `reachability = BLEMESH_REACH_UNKNOWN`. Its first message reports it reachable. A silence reports it unreachable (see [Heartbeats and reachability](#heartbeats-and-reachability)).

## Heartbeats and reachability

Start from `BLEMESH_MANAGER_CONFIG_DEFAULT()`, then change only the values that you need:

```c
blemesh_manager_config_t cfg = BLEMESH_MANAGER_CONFIG_DEFAULT();
cfg.prov = &provision;
cfg.comp = &composition;
/* ... keys and addresses ... */
cfg.heartbeat_period_s       = 32;
cfg.heartbeat_loss_threshold = 4;
```

| Field | Default | `0` means | Effect |
| --- | --- | --- | --- |
| `heartbeat_period_s` | 16 | 16 | Each node sends 1 heartbeat each 16 s. Must be a power of 2, from 1 to 65536. |
| `heartbeat_loss_threshold` | 6 | 6 | A node is unreachable after 6 missed heartbeats in a row. |
| `heartbeats_per_state_read` | 2 | never | The manager reads the states of a node again at each 2nd heartbeat. |
| `status_repeat_count` | 2 | no repeats | A node sends each status report 3 times: once, then 2 repeats. 0 to 7. |
| `status_repeat_interval_ms` | 100 | not valid with repeats | Time between the repeats. 50 to 1600, in steps of 50. |
| `set_confirm_timeout_ms` | 4000 | 4000 | Time to wait for the Status that confirms a Set, before the retry. |
| `set_retries` | 1 | 1 | Set retries before the manager reads the state with a Get. |
| `set_settle_ms` | 500 | off | Time after a Set in which another value does not confirm it. |

"Default" is the value in the macro. `blemesh_manager_init()` returns `ESP_ERR_INVALID_ARG` for a value out of its range. It never rounds a value.

With the defaults, this happens after the last message from a node:

| Time | Event |
| --- | --- |
| 0 s | The last message arrives. |
| 16, 32, 48, 64, 80, 96 s | A heartbeat is due and does not arrive. |
| 104 s | The manager calls `on_reachability()` with `BLEMESH_REACH_UNREACHABLE`, once. |
| Next message | The manager calls `on_reachability()` with `BLEMESH_REACH_REACHABLE`, then reads the states of the node. |

- **The time is `heartbeat_period_s × (heartbeat_loss_threshold + 0.5)`.** The half period lets a late heartbeat arrive. `blemesh_manager_init()` prints the result.
- **Every message counts**, not only a heartbeat: a status report also restarts the time.
- **Heartbeats have no reply and no retry**, so some are lost. A higher threshold prevents false reports. It also makes the report of a node that is really off later.
- **Traffic:** N nodes send N / `heartbeat_period_s` heartbeats each second: 8 each second for 128 nodes and 16 s.
- **A node keeps the values of its provisioning.** The heartbeat and status repeat values go to a node only when it is provisioned. After a change of `heartbeat_period_s`, provision the existing nodes again, or keep the time of the manager long enough for their old period.

### Status repeats and Set confirmation

A node reports a change with a status message that has no reply. The mesh stack of the node sends its copies close together, so one gap in the radio reception can lose all of them. The repeats come later and close this gap.

A new change on the node stops the repeats of the old one, and the mesh stack drops a message that is older than the last one. A repeat therefore never replaces a newer state of the node.

A late repeat can arrive just after the consumer sends a Set. It carries the old value, so during `set_settle_ms` only the requested value confirms the Set, or a transition to it. A Light HSL Status has no target value, so any HSL transition confirms an HSL Set. After that time, any value confirms it. A retry then does not override a change that a user makes on the device. `on_state_changed` still reports the late repeat. Keep `set_settle_ms` longer than `status_repeat_count × status_repeat_interval_ms`.

## Initial-state synchronization

Every time `on_node_provisioned` fires — either for a fresh leaf finishing configuration or for a node replayed from NVS at boot — the manager schedules paced Get requests so the consumer learns the leaf's actual current state instead of seeing whatever default / stale value its own NVS may have persisted. Without this layer the consumer's first user-driven Set after reboot is often a no-op (the leaf is already at the requested value).

Per profile:

| Profile                    | Gets issued                                     |
| ---                        | ---                                              |
| `BLEMESH_DEV_ONOFF`        | OnOff                                            |
| `BLEMESH_DEV_DIMMABLE`     | OnOff + Lightness                                |
| `BLEMESH_DEV_COLOR_TEMP`   | OnOff + CTL  (lightness + temperature in one Status reply) |
| `BLEMESH_DEV_COLOR_HSL`    | OnOff + HSL  (L + H + S in one Status reply)     |
| `BLEMESH_DEV_OCCUPANCY` / `BLEMESH_DEV_TEMPERATURE` / `BLEMESH_DEV_SENSOR` | Sensor |

The Gets go into the TX layer at low priority (see [Outbound messages](#outbound-messages)), so a busy boot — many nodes restored at once — does not overrun the mesh stack's advertising buffers, and user messages go first. Status replies arrive through the regular RX path and surface to the consumer via `on_state_changed`. If a Status never arrives the consumer stays un-synced until the next leaf-side change reaches it; there is no Get-retry layer.

The same paced Gets also fire whenever the heartbeat tracker flips a node from unknown or unreachable to reachable, **and** at each `heartbeats_per_state_read`-th heartbeat that arrives. The unreachable-to-reachable trigger catches leaves that were silent for too long; the heartbeat trigger catches the harder case of a leaf that reboots and rejoins before that (so the node was never marked unreachable in the first place). Without the latter the consumer silently keeps using its stale cache and the next write to that leaf produces a no-op `Set`.

The heartbeat trigger means that the manager keeps re-pulling each leaf's state once per `heartbeats_per_state_read × heartbeat_period_s` seconds (32 s by default) even when nothing changed. To keep that bounded, the TX layer deduplicates queued Gets by `(addr, state_id)` — if a previous round of Gets has not yet drained, redundant heartbeat-driven enqueues are silently skipped. Steady-state air-time cost is therefore at most `n_states_for_profile` Gets plus their Status replies per node in that time, all paced by the TX layer; a higher `heartbeats_per_state_read` directly reduces the steady-state sync traffic, and 0 stops it.

## Manual approval

By default the open commissioning window provisions every device whose beacon arrives. Call
`blemesh_manager_set_manual_approval(true)` to approve each device first:

1. A beacon from a new device puts it on the list of unprovisioned devices, and
   `on_unprov_found` fires.
2. `blemesh_manager_approve(uuid)` lets the manager provision the device at its next beacon, also
   after the window closes. The [provisioning serialization](#provisioning-serialization) below
   still applies.
3. `blemesh_manager_reject(uuid)` removes the device from the list and keeps only its UUID, so its
   beacons are ignored until the window closes. An approved device can be rejected until its
   provisioning starts; then the call returns `ESP_ERR_INVALID_STATE`. A reject frees the list
   entry: rejected devices do not block a new device. The manager keeps up to `BLEMESH_MGR_UNPROV_REJECT_LIST_SIZE` rejected
   UUIDs; when that list is full, a new reject overwrites the oldest one.

A window close drops the devices that are not approved and forgets the rejected UUIDs. Approved
devices stay on the list, and each one still provisions at its next beacon. A closed window lists
no new device. To cancel an approved device, reject it.

`on_unprov_gone` fires when a listed device leaves the list: it is provisioned or rejected, it
sends no beacon for `BLEMESH_MGR_UNPROV_STALE_S`, the window closes before its approval, or the
mode changes to automatic. The device in provisioning does not go stale, because its beacons stop
when the link opens.
`blemesh_manager_list_unprov()` gives a snapshot of the list, up to
`BLEMESH_MGR_UNPROV_LIST_SIZE` devices.

The mode is not stored. Set it after `blemesh_manager_init()` and before the window opens.

## Provisioning serialization

Only one device is provisioned + configured at a time:

- A `provisioning_busy` flag in the context is set when the stack cb calls `add_unprov_dev` and cleared when the configurator finishes (success, abort, or the queue drains).
- New unprovisioned-beacon events are silently dropped while busy.
- The configurator keeps an 8-entry FIFO so that if a second `PROV_COMPLETE` arrives mid-configuration (e.g. two nodes were already in the stack's add_unprov queue), it is processed serially after the current one finishes.

This avoids the SeqAuth collisions and segment-buffer exhaustion that parallel configurations produce.

## Persistence

The component is volatile in its own state but relies on the stack's NVS storage (`CONFIG_BLE_MESH_SETTINGS=y`) for net keys, IV index, sequence numbers, the node list, and (when explicitly stored) composition data.

After every successful Composition Data Get the configurator calls `esp_ble_mesh_provisioner_store_node_comp_data` so that on next boot the restore step can re-classify each node's profile correctly.

Composition Data shows only that a node has a Sensor Server, not what it measures. For a node that classifies as a sensor, the configurator sends a Sensor Descriptor Get as its last step. The first known property gives the profile:

| Property IDs | Profile |
| --- | --- |
| Motion Sensed (0x0042), People Count (0x004C), Presence Detected (0x004D) | `BLEMESH_DEV_OCCUPANCY` |
| Present Ambient / Indoor / Outdoor Ambient Temperature (0x004F, 0x0056, 0x005B) | `BLEMESH_DEV_TEMPERATURE` |
| Other, or no Sensor Descriptor Status after the retries | `BLEMESH_DEV_SENSOR` |

The manager stores this profile in NVS, because the restore step cannot read it from the Composition Data. A sensor node from a firmware before this change has no stored profile, so it restores as `BLEMESH_DEV_SENSOR`. Provision that node again to classify it.

`blemesh_manager_reset()` first removes each node in the stack node table through the same path as `blemesh_manager_remove_node()`: it sends Node Reset and calls `on_node_removed` for each node in the directory. Each Node Reset uses a client timeout of `CONFIG_BLEMESH_MGR_RESET_ALL_TRY_MS` (2000 ms), so it can retry. All Node Resets share one deadline: `N × CONFIG_BLEMESH_MGR_TX_PACE_MS + CONFIG_BLEMESH_MGR_RESET_ALL_TIMEOUT_S` for N nodes. At that deadline, the manager deletes each node that did not answer. The call blocks until each node confirms the reset or the deadline ends, plus at most 2 s. With the defaults and 10 nodes, that is 12.7 s. From a manager callback, the call returns `ESP_ERR_INVALID_STATE`; never call it from the BTC task. Then it calls `esp_ble_mesh_deinit({.erase_flash = true})` — that wipes everything mesh-related from NVS, including the stored sensor profiles. The call does **not** reboot the device; the caller is responsible for invoking `esp_restart()` (after wiping any sibling NVS namespaces it owns). The standalone REPL example calls `esp_restart()` immediately after this function returns.

## Outbound messages

Every outbound message goes through one TX layer (`src/blemesh_tx.c`):

- **Two priorities.** High: user Set, Get and vendor messages, Set retries, the configurator and Node Reset. Low: initial sync and heartbeat re-sync Gets. A low message goes out only when no high message is ready.
- **Pacer.** A token bucket gives the stack at most `CONFIG_BLEMESH_MGR_TX_BURST` (24) messages at once, and one more each `CONFIG_BLEMESH_MGR_TX_PACE_MS` (70 ms). Low messages use only the top `CONFIG_BLEMESH_MGR_TX_LOW_BURST` (4) tokens, so a sync never delays a user message by more than 4 messages.
- **One acknowledged message for each destination.** The stack refuses a second acknowledged message to a destination with `-EBUSY`, so the TX layer holds the next one until the first completes. If `-EBUSY` comes anyway, the message waits 500 ms and goes again.
- **Back-stop.** Each acknowledged message gets a deadline of its client timeout plus `CONFIG_BLEMESH_MGR_CFG_STEP_WATCHDOG_MARGIN_S` when it is sent. If no status and no timeout event arrive, the sender gets a timeout.
- **Coalescing.** A new Set for the same address and state overwrites a queued Set. A Get that is already queued is not queued again.
- **Pool.** Low messages can use `2 × CONFIG_BLEMESH_MGR_MAX_NODES` entries; `CONFIG_BLEMESH_MGR_TX_HIGH_RESERVE` (8) more are kept for high messages. When the pool is full, a user Set fires `on_set_failed`, and a sync Get is dropped until the next state read.

All deadlines (the pacer, the back-stops, Set confirmation, Node Reset and the reachability tracker) share one FreeRTOS timer (`src/blemesh_deadline.c`).

## Open design notes

- `heartbeat_period_s` allows only powers of 2, because the Config Heartbeat Publication message has no other periods. A rounded period would make the reachability time wrong.
- With `status_repeat_count` above 0, `on_state_changed` fires again for each repeat that arrives, with the same value.
- Foundation models (Cfg Srv/Cli, Health Srv/Cli) are skipped during AppKey-Bind / Pub-Set because they use DevKey.
- Configurator timeout / failure path sends Config Node Reset to the child, so half-configured nodes wipe themselves and re-appear as unprovisioned next time the window opens.
- Node Reset keeps the node's device key until the node confirms the reset. A timeout resends it, up to `CONFIG_BLEMESH_MGR_CFG_STEP_RETRIES` times. An NVS mark lets the next boot finish a reset that a reboot interrupted.

## Example

See [`examples/repl_demo/README.md`](examples/repl_demo/README.md) for a runnable demo with an `esp_console` REPL exposing every API command.

## Tests

`test_apps/` is a Unity target app covering the radio-free Composition Data (Page 0) parsers — logical-element derivation and the CTL/HSL channel-element offsets — which is the deterministic, hardware-independent logic most prone to byte-offset regressions. Build and flash to any BLE-capable target, then run the cases from the Unity menu:

```sh
cd test_apps
idf.py set-target esp32c3        # or esp32 / esp32c6 / esp32s3 / esp32h2
idf.py -p PORT build flash monitor
```
