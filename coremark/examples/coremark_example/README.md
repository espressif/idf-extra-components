# CoreMark example

This example can be used to run CoreMark benchmark on an Espressif chip.

The example doesn't require any special hardware and can run on any development board.

## Building and running

Run the application as usual for an ESP-IDF project. For example, for ESP32-C3:
```
idf.py set-target esp32c3
idf.py -p PORT flash monitor
```

After launching, the benchmark runs for at least 10 seconds as required by the CoreMark rules; the iteration count is calibrated automatically, so the whole run takes roughly 15-30 seconds.

## Example output

Running on ESP32-C3, we can obtain the following output:

```
Running coremark...
2K performance run parameters for coremark.
CoreMark Size    : 666
Total ticks      : 14225647
Total time (secs): 14.225647
Iterations/Sec   : 421.773435
Iterations       : 6000
Compiler version : GCC16.2.0
Compiler flags   : -march=rv32imc_zicsr_zifencei -mtune=esp32c3 -ffunction-sections -fdata-sections -fstrict-volatile-bitfields -std=gnu23 -fzero-init-padding-bits=all -fno-malloc-dce -O3 -fshrink-wrap -fjump-tables -ftree-switch-conversion -flto
Memory location  : IRAM
seedcrc          : 0xe9f5
[0]crclist       : 0xe714
[0]crcmatrix     : 0x1fd7
[0]crcstate      : 0x8e3a
[0]crcfinal      : 0xa14c
Correct operation validated. See README.md for run and reporting rules.
CoreMark 1.0 : 421.773435 / GCC16.2.0 -march=rv32imc_zicsr_zifencei -mtune=esp32c3 -ffunction-sections -fdata-sections -fstrict-volatile-bitfields -std=gnu23 -fzero-init-padding-bits=all -fno-malloc-dce -O3 -fshrink-wrap -fjump-tables -ftree-switch-conversion -flto / IRAM
CPU frequency: 160 MHz
```
