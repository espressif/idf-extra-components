| Supported Targets | ESP32-P4 |
| ----------------- | -------- |

# EtherCAT CoE Example

(For general overview of examples and their usage, see the [SOEM component README](../../README.md).)

> [!NOTE]
> After you click any link to [ESP-IDF Programming Guide](https://docs.espressif.com/projects/esp-idf/en/latest/index.html), go to the top of the sidebar, then make sure you have the appropriate **Espressif chip** (target) and **ESP-IDF version** selected in the dropdown menus.

This example runs a SOEM EtherCAT master and demonstrates cyclic PDO exchange while CoE SDO mailbox communication runs concurrently. It discovers EtherCAT slaves, inspects their SII data, CoE capabilities, and Object Dictionaries, and automatically constructs the IOmap based on their PDO mappings. It exchanges raw frames through the ESP-IDF Ethernet Driver and provides an ESP-IDF Console for runtime interaction.

The bring-up sequence and cyclic PDO flow are modeled on the upstream SOEM `ec_sample`, retaining its minimal master structure. On top of this baseline, the example adds diagnostic helpers for SOEM's online discovery results and slave CoE capabilities, and presents an application-layer integration pattern for field-device control.

Two build-time device-control modes are provided:

- **Built-in control** executes device-specific logic directly in the PDO task; the example runs a DO1–DO8 chase light and mirrors the externally looped-back DI1–DI8 signals to DO9–DO16.
- **Interactive control** lets the Console exchange PDO data with the PDO task through an RT/NRT bridge.

In both modes, the Console can issue CoE SDO reads while cyclic PDO communication continues.


## Usage

The subsections below give only absolutely necessary information. For full steps to configure ESP-IDF and use it to build and run projects, see [ESP-IDF Getting Started](https://docs.espressif.com/projects/esp-idf/en/latest/get-started/index.html#get-started).


### Hardware Required

**Master:** An [ESP32-P4-Function-EV-Board](https://docs.espressif.com/projects/esp-dev-kits/en/latest/esp32p4/esp32-p4-function-ev-board/index.html) using its internal EMAC and an external IP101 PHY at address 1, with GPIO 51 as the PHY reset pin.

**Slave:** A powered EtherCAT slave supporting CoE SDO access and automatic PDO mapping by SOEM. The tested setup uses one EV1616DP digital I/O module with its default byte-aligned mapping: two output bytes for DO1–DO16 and two input bytes for DI1–DI16.

For built-in control, slaves are matched solely by their SII Product Code. To use another slave with the same PDO mapping and channel assignments, update `EV1616DP_PRODUCT_CODE` in [ecat_coe_example_app.c](./main/ecat_coe_example_app.c). Otherwise, adapt the device-specific control logic to your slave's PDO mapping and application requirements.

Users are expected to understand their connected devices beforehand using vendor-provided offline engineering information, such as ESI files, device manuals, and Object Dictionary descriptions. SOEM online discovery should not be treated as a TwinCAT-style engineering database or device browser.

Connect the master Ethernet port to the slave **IN** port. For built-in control, connect DO1–DO8 to DI1–DI8 respectively.


### Set Chip Target

First of all, your target must be supported by both:

- **By your ESP-IDF version**: For the full list of supported targets, run:
  ```
  idf.py --list-targets
  ```
- **By this example**: For the full list of supported targets, refer to the supported targets table at the top of this README.

After you make sure that your target is supported, go to your example project directory and [set the chip target](https://docs.espressif.com/projects/esp-idf/en/latest/api-guides/tools/idf-py.html#select-the-target-chip-set-target):

```
idf.py set-target <target>
```


### Configure the Project

This example does not need configuration. The required Kconfig options differing from the ESP-IDF defaults are pre-set for this particular example in [sdkconfig.defaults](./sdkconfig.defaults).

For information about Kconfig options, see [Project Configuration](https://docs.espressif.com/projects/esp-idf/en/latest/api-reference/kconfig.html).

To conveniently check or modify Kconfig options for this example in a project configuration menu, run:

```
idf.py menuconfig
```

Interactive control is selected by default under `Example Configuration > Device control mode`. Select built-in control there to enable the digital I/O chase-light and loopback control path.

The **Example Configuration** menu also provides settings for the PDO cycle period, IOmap size, PDO task stack size, maximum Console SDO read size, and maximum number of logged Object Dictionary indexes. SOEM resource limits can be adjusted separately under **SOEM Configuration**.


### Build and Flash

Execute the following command to build the project, flash it to your development board, and run the monitor tool to view the serial output:

```
idf.py build flash monitor
```

If the above command fails, check the log on the serial monitor which usually provides information on the possible cause of the issue.

To exit the serial monitor, use `Ctrl` + `]`.


## Example Output

If you see the following console output, your example should be running correctly:

```text
I (2332) ecat_coe: Ethernet Link Up!
I (2333) ecat_coe: SOEM component initialized!
I (2354) ecat_coe: 1 EtherCAT slave(s) found
I (2354) ecat_coe_diag: Slave 1: name="ECAT IO", configured address=0x1001
I (2354) ecat_coe_diag: SII identity: vendor=0x00000d37, product=0x010f0001, revision=0x00000100, serial=0x00000000
I (2355) ecat_coe_diag: SII mailbox protocols: 0x0004 CoE
I (2355) ecat_coe_diag: CoE details: 0x23 <SDO> <SDO Info> <Complete Access>
I (2356) ecat_coe: Requesting PRE-OP...
I (2367) ecat_coe: All slaves reached PRE-OP!
I (2367) ecat_coe_diag: Validating CoE SDO access...
I (2369) ecat_coe_diag: Slave 1: SDO Info found 20 OD objects
...
I (2374) ecat_coe_diag: CoE SDO validation in PRE-OP completed!
I (2382) ecat_coe_diag: Group 0 IOmap: total=5, outputs=2, inputs=2, mailbox status=1, expected WKC=3
I (2384) ecat_coe_diag: IOmap construction completed in PRE-OP!
I (2385) ecat_coe: Slave 1 added to cyclic mailbox handling!
I (2385) ecat_coe_app: Device control mode: interactive (RT/NRT PDO bridge enabled)
I (2385) ecat_coe_app: Slave 1: enabled 16-bit PDO input bridge
I (2385) ecat_coe_app: Slave 1: enabled 16-bit PDO output bridge
I (2385) ecat_coe: Requesting SAFE-OP...
I (2397) ecat_coe: All slaves reached SAFE-OP!
I (2397) ecat_coe: Cyclic PDO started in SAFE-OP: period=1000 us, expected WKC=3...
I (2399) ecat_coe: Requesting OP...
I (2410) ecat_coe: All slaves reached OP!
Available Console commands: help, sdo-read, pdo-out, pdo-in
...
ecat>
```

The exact slave identity, Object Dictionary, PDO mapping, IOmap size, and expected WKC depend on the connected EtherCAT network.


### Console Commands

**Interactive device-control mode (default):** The Console provides `help`, `sdo-read`, `pdo-out`, and `pdo-in`.

When the `ecat>` prompt appears, use `sdo-read` to read an Object Dictionary entry:

```text
ecat> sdo-read --slave 1 --index 0x1000 --subindex 0x00 --size 4
Slave 1 SDO 0x1000:00, 4 byte(s), raw data (hex): 89 13 00 00
```

Use `pdo-out` to submit the PDO output request and `pdo-in` to fetch the latest PDO input snapshot:

```text
ecat> pdo-out --slave 1 --data 0xABCD
PDO output request submitted: slave=1
ecat> pdo-in --slave 1
Slave 1 PDO input snapshot: cycle=46278, 2 byte(s), raw data (hex): ab 00
```

EtherCAT multi-byte scalar values use little-endian encoding. The Console handles PDO and SDO data as raw bytes without byte-order conversion.

Here, OD entry `0x1000:00` is a 32-bit value, so raw bytes `89 13 00 00` represent `0x00001389`. For PDO output, `--data 0xABCD` specifies raw bytes `ab cd` in increasing IOmap-offset order. With only DO1–DO8 looped back to DI1–DI8 and the remaining inputs inactive, the resulting input snapshot is `ab 00`.

Run `help <command>` for command syntax and parameter details.

**Built-in device-control mode:** The Console provides only `help` and `sdo-read`. PDO data is controlled directly by the built-in field-device logic.


## Example Breakdown

### Source Organization

- `_main.c`: Classic SOEM master bring-up and the real-time (RT) PDO task with cyclic mailbox handling.
- `_diag.c`: Diagnostics for SOEM discovery and mapping results, and slave CoE capabilities.
- `_app.c`: Integration points for user-defined field-device control logic and a ready-to-use RT/NRT PDO bridge.
- `_console.c`: An interactive non-real-time (NRT) client providing PDO and CoE SDO commands.


### EtherCAT Bring-up

1. Initialize SOEM with `esp_soem_init()` and discover slaves with `ecx_config_init()`.
2. Inspect slave capabilities, request PRE-OP, and validate CoE SDO access.
3. Construct the group-0 IOmap with `ecx_config_map_group()`.
4. Enable cyclic mailbox handling with `ecx_slavembxcyclic()`.
5. Initialize the application layer and request SAFE-OP.
6. Start the RT PDO task and wait for the first valid PDO exchange before requesting OP.
7. Activate application processing and start the Console.


### Cyclic PDO and Mailbox Processing

The RT PDO task exclusively owns the IOmap. Cyclic PDO exchange runs independently of application-layer processing, even when no device-control logic is implemented.

Each cycle follows this sequence:

1. Receive the preceding process-data response with `ecx_receive_processdata()`.
2. Execute application-defined input processing logic.
3. Advance a limited number of mailbox operations with `ecx_mbxhandler()`.
4. Execute application-defined output processing logic.
5. Transmit the updated process data with `ecx_send_processdata()`.

At runtime, the Console calls `ecx_SDOread()` to submit an SDO request through SOEM's internal mailbox queue. The caller blocks until completion or timeout, while the RT PDO task advances the transfer alongside cyclic PDO exchange.


### Application Layer Integration

`example_app_handle_inputs()` and `example_app_handle_outputs()` are the application integration points. Users can customize field-device behavior in `_app.c` without modifying the underlying SOEM communication flow.

**Built-in control:** For timing-critical applications, implement device-specific logic directly in the RT PDO task, accessing the IOmap each cycle. Keep this logic bounded and non-blocking.

**Interactive control:** For applications without cycle-level timing requirements, use the RT/NRT PDO bridge. NRT clients must not access the IOmap directly.

- **PDO inputs:** The RT task publishes mutex-protected snapshots, which NRT clients fetch on demand. The RT task never waits for the mutex.
- **PDO outputs:** A single NRT producer submits asynchronous requests through a FreeRTOS MessageBuffer. The RT task applies at most one request per cycle.

The Console is just one NRT client. Users can replace it with a dedicated application task, a web interface, or a monitoring service, reusing or adapting the PDO bridge APIs.


## Troubleshooting

- **SDO read failure or size mismatch:** Verify the index, subindex, access permissions, and entry size against the device's Object Dictionary. As a diagnostic aid, specifying a larger `--size` may reveal the actual entry size reported in the size mismatch message.
- **Unexpected PDO data:** Verify the PDO mapping and byte order against the device documentation. The interactive PDO bridge supports only byte-aligned mappings.
- **Digital input filtering:** In a loopback setup, input filtering may briefly activate two mirrored outputs simultaneously during transitions. This can be normal. If supported by the device, the input filter can be adjusted by writing the corresponding OD entry with `ecx_SDOwrite()`.

For any technical queries, please open an [issue](https://github.com/espressif/idf-extra-components/issues) on GitHub.


## Reference

- [Upstream SOEM `ec_sample`](https://github.com/OpenEtherCATsociety/SOEM/blob/304d1c05eab77dc0d426f1a5cf09c8cc7dc03713/samples/ec_sample/ec_sample.c)
- [ESP-IDF Ethernet Driver](https://docs.espressif.com/projects/esp-idf/en/latest/api-reference/network/esp_eth.html)
- [ESP-IDF Console](https://docs.espressif.com/projects/esp-idf/en/latest/api-reference/system/console.html)
