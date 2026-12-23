# SOEM for ESP-IDF

This component ports [SOEM](https://github.com/OpenEtherCATsociety/SOEM), the Simple Open EtherCAT Master library, to ESP-IDF.

The component is based on SOEM v2.0.0 and uses the ESP-IDF Ethernet driver to transmit and receive raw EtherCAT frames. The application owns the Ethernet driver and must not run an IP stack on the same port.

Requires ESP-IDF 6.0 or later.

For SOEM protocol details, use the upstream [SOEM documentation](https://docs.rt-labs.com/soem) and headers.

## Add the component

```bash
idf.py add-dependency "espressif/soem^0.2.0"
```

Include the public header:

```c
#include "esp_soem.h"
```

## Basic usage

The application is responsible for initializing and starting the Ethernet driver.

Initialize SOEM with the Ethernet driver handle:

```c
ecx_contextt *context = esp_soem_init(eth_handle);
```

The returned context can be used with standard SOEM context APIs:

```c
int slave_count = ecx_config_init(context);
```

Stop Ethernet reception before releasing the SOEM context:

```c
ESP_ERROR_CHECK(esp_eth_stop(eth_handle));
esp_soem_deinit(context);
```

## Configuration

Open **SOEM Configuration** in `idf.py menuconfig` to set resource limits and timeouts.

The precision of SOEM blocking waits and OSAL sleeps depends on `CONFIG_FREERTOS_HZ`. A tick rate of 1000 Hz is recommended, providing 1 ms scheduling granularity. OSAL sleeps round positive remaining intervals up to FreeRTOS ticks to avoid busy-waiting. Sub-tick scheduling precision is not guaranteed.

`CONFIG_SOEM_EC_MAXSLAVE` controls the upstream `EC_MAXSLAVE` limit and defaults to 32 (range 2–200). Index 0 in SOEM's slave list is reserved for broadcast, so the minimum usable value is 2 (one real slave). Lower this on memory-constrained targets; the SOEM context is allocated on the heap.

With the default configuration the heap allocation is large: `sizeof(ecx_contextt)` is roughly 124 KB, dominated by the mailbox pool (`EC_MBXPOOLSIZE` x `EC_MAXMBX`), the port frame buffers (`EC_MAXBUF` x `EC_BUFSIZE`) and the slave list. Verify the target has enough contiguous internal RAM, or shrink the resource limits.

CoE enumeration structures are likewise oversized for task stacks: `ec_ODlistt` is about 48 KB at the default `CONFIG_SOEM_EC_MAXODLIST`. Allocate `ec_ODlistt`/`ec_OElistt` statically or on the heap, never as a local variable, or the task stack overflows.

Concurrent mapping is intentionally disabled (`EC_MAX_MAPT` is fixed to `1`) following [upstream SOEM maintainer guidance](https://github.com/OpenEtherCATsociety/SOEM/issues/535), because values greater than 1 have known race conditions.

## Scope and limitations

What is compiled into the component is not automatically what has been validated on ESP-IDF.

### Validated

The following features have been tested on ESP32-P4 using its internal EMAC, with one slave per setup.

The [ecat_io](examples/ecat_io) example, tested with a LAN9252 digital I/O slave, validates:

- Raw EtherCAT frame transmission and reception through `esp_eth`
- Slave discovery with `ecx_config_init()`
- INIT → PRE-OP → SAFE-OP → OP state transitions
- Process-data exchange with cyclic LRW

The [ecat_coe](examples/ecat_coe) example, tested with an EV1616DP digital I/O slave, additionally validates:

- Automatic PDO mapping and IOmap construction with `ecx_config_map_group()`
- Cyclic PDO exchange with `ecx_send_processdata()` and `ecx_receive_processdata()`
- CoE SDO uploads and Object Dictionary index enumeration via SDO Info
- Concurrent cyclic PDO exchange and CoE mailbox communication using SOEM's cyclic mailbox handler
- CoE SDO downloads (`ecx_SDOwrite()`), verified during development

Both examples demonstrate functional cyclic communication, without hard real-time or Distributed Clocks guarantees.

### Compiled but not validated

The following features have not been verified on ESP-IDF in this port:

- Automatic PDO mapping from SII alone
- Mailbox protocols: FoE, EoE, SoE
- Distributed Clocks
- ENI-based configuration
- Slave recovery / hot-connect
- Ethernet drivers other than ESP32-P4 internal EMAC

### Not supported

- Redundant NICs (`ecx_init_redundant`)
- Hard real-time cycle guarantees
- Parallel PDO mapping across multiple slaves (disabled due to [known race conditions in upstream SOEM](https://github.com/OpenEtherCATsociety/SOEM/issues/535))

## Examples

The two examples demonstrate different levels of SOEM integration.

- [ecat_io](examples/ecat_io): A low-level introduction to EtherCAT communication using a LAN9252 digital I/O slave. It demonstrates manual SM/FMMU configuration based on a known process-data layout and cyclic exchange through `ecx_LRW()`. It also serves as a reference for slaves lacking sufficient information for automatic process-data mapping.

- [ecat_coe](examples/ecat_coe): An application-oriented example modeled on the upstream SOEM `ec_sample`. It demonstrates automatic PDO mapping, cyclic process-data exchange in a dedicated RT task, and concurrent CoE SDO communication. It also provides integration patterns for real-time device control and non-real-time application interaction through an RT/NRT PDO bridge, with `esp_console` as an interactive client.

> [!NOTE]
> Simple slaves without a microcontroller enable ESC device emulation
> (`0x0141[0] = 1`). For those devices the master must not leave the
> AL Status Error/Ack bit set. By default, `ecx_config_init()` writes `PRE-OP | ACK`
> and does not wait. Request plain PRE-OP afterwards and wait until the
> slave state is exactly `EC_STATE_PRE_OP` (no error bit). See ETG ESC
> documentation, Device emulation (ESM emulation).

## License

The upstream SOEM library and adapted OSAL/OSHW files are dual-licensed under GPLv3 and a commercial license. Using this component in a commercial product typically requires a SOEM commercial license from RT-Labs.

The independently developed ESP-IDF wrapper (`esp_soem.c`, `esp_soem.h`) and examples are licensed under the Apache License 2.0.

See [LICENSE](LICENSE) for details.
