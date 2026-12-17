## 1.1.0

- Xtensa: the timer counts committed instructions and pipeline bubbles instead of CCOUNT minus the cycles in which instruction fetches and data accesses wait. Stalls not caused by memory, such as iterative multiply or divide, are no longer counted. Code without overlapping cache misses reads up to about 6 % lower than with 1.0.0
- Xtensa: fixed negative or too short times when an instruction fetch and a data access wait for the cache in the same cycle
- Xtensa: fixed counter overflow handling. An overflow now adds 2^32 counts instead of 16

## 1.0.0

- Move the cache compensated timer from `esp-idf/tools/unit-test-app/components` to component registry.
