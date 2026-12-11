# Cache Compensated Timer

[![Component Registry](https://components.espressif.com/components/espressif/ccomp_timer/badge.svg)](https://components.espressif.com/components/espressif/ccomp_timer)

The **Cache Compensated Timer** is a timer that tries to account for instruction and data stall cycles caused by cache misses. It is useful for measuring the time spent in a function or a block of code.

On Xtensa targets (e.g. ESP32), the timer is built on top of the debug module's performance monitor counters. It counts the cycles in which the CPU commits an instruction or has a pipeline bubble, including the cycles in which the CPU waits for an interrupt (WAITI), and leaves out the cycles in which the CPU stalls for instruction fetches or data accesses. Stalls that are not caused by memory, such as iterative multiply or divide, are also left out. Code that runs without cache misses can read a few percent lower than the wall-clock time. In one measurement on ESP32, `esp_rom_delay_us()` read about 6 % lower.

Due to hardware limitations, on RISC-V targets this driver falls back to using the CPU's cycle counter, which actually **doesn't** account for the cache misses. To achieve a measurement that is independent of cache misses you could place the code is to be measured into IRAM.
