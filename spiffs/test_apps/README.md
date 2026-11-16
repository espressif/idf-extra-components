This is a test app for spiffs component.

# Building
Several configurations are provided as `sdkconfig.ci.XXX` and serve as a template.

## Example with configuration "release" for target ESP32

```bash
rm -rf sdkconfig build
idf.py -DIDF_TARGET=esp32 -DSDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.ci.release" build
```

# Running

To run locally:

```bash
idf.py flash monitor
```

The tests will be executed and the summary will be printed:

```
-----------------------
21 Tests 0 Failures 0 Ignored
OK
```

Note, when the Python test script is executed in CI, it will test each configuration one by one. When executing this script locally, it will use whichever binary is already built and available in `build` directory.
