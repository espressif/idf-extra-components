# esp-ota-slots

Partition pairs with a power-safe NVS record of which slot is live. Part of
[esp_suit_ota](../README.md), not a separate component; unused, it is left out by the linker.

- `esp_ota_slots.c`: the pairs and the record (no SUIT code).
- `esp_suit_ota_slots.c`: the adapter for `esp_suit_ota_config_t.slots_ops`.

## Kinds of pair

| Kind | Partitions (default labels) | Release is written |
| --- | --- | --- |
| `ESP_OTA_SLOTS_AB` | `<name>_0`, `<name>_1` | to the spare slot, then the record flips |
| `ESP_OTA_SLOTS_COPY` | `<name>`, `<name>_staging` | to staging, then copied into place |
| `ESP_OTA_SLOTS_SINGLE` | `<name>` | in place (no rollback) |
| `ESP_OTA_SLOTS_APP` | OTA app slots | by otadata |

Pairs sharing a `group` must be updated together (`ESP_ERR_SUIT_OTA_GROUP` otherwise).

## Use with esp_suit_ota

```c
static const esp_ota_slots_decl_t slots[] = {
    { .name = "app", .kind = ESP_OTA_SLOTS_APP },
    { .name = "f1",  .kind = ESP_OTA_SLOTS_AB },
};
static const esp_suit_ota_map_entry_t map[] = {
    { .id = { cid_app, 2 }, .verify = ESP_SUIT_VERIFY_APP_IMAGE, .slots = "app" },
    { .id = { cid_f1, 2 },  .verify = ESP_SUIT_VERIFY_DIGEST,    .slots = "f1" },
};

esp_ota_slots_init(slots, 2);            /* at boot, before reading the data */
cfg.slots_ops = esp_suit_ota_slots_ops();
const esp_partition_t *f1 = esp_ota_slots_get_active("f1");
```

## Record states

```
CONFIRMED --activate--> ACTIVATING --> PENDING --confirm()--> CONFIRMED
                            |             |
                 power cut: init() undoes  +--revert()--> CONFIRMED (previous slots)
```

After an update, check the data, then call `esp_ota_mark_app_valid_cancel_rollback()` and
`esp_ota_slots_confirm()`, or roll both back with `esp_ota_slots_revert()`.

- `esp_suit_ota_begin()` refuses with `ESP_ERR_SUIT_OTA_STATE` while the record is `PENDING`.
- The release (data-only too) is recorded as installed only after `confirm()`; after `revert()` it
  is dropped.
- `esp_ota_slots_init()` restores the previous slots after a power cut during activation, or when
  the bootloader rolled the app back.
- `esp_ota_slots_revert_group()` reverts one group; it refuses a group that contains the app.
