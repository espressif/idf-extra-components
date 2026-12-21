# Changelog

## 0.2.0

- Add the EtherCAT CoE example demonstrating automatic PDO mapping, cyclic PDO exchange, and concurrent CoE SDO communication.
- Demonstrate built-in and interactive device control with an RT/NRT PDO bridge and ESP-IDF Console commands.
- Serialize Ethernet transmissions using the existing TX mutex to prevent race conditions between concurrent SOEM callers.
- Replace sub-tick busy-waiting in OSAL sleeps with FreeRTOS tick-based delays to avoid starving the Idle task.

## 0.1.0

- Initial ESP-IDF port of SOEM v2.0.0.
- Add the EtherCAT digital I/O example demonstrating slave discovery, state transitions, and cyclic LRW communication.
