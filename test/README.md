# esp32_iap Tests

## Host unit tests (`test/`)

The platform-free logic in `src/logic.c` (version grammar and order, image verdicts, session accounting, URL checks and
resolution, fetch decisions), built for ESP-IDF's `linux` target and run on the computer with Unity:

```
cd components/esp32_iap/test
idf.py build
./build/iap_image_test.elf
```

The run ends with `<n> Tests 0 Failures 0 Ignored` and exit code 0. The `linux` target builds on Linux and macOS.

## On-device test (`test/target/`)

The session core on hardware: `iap_init()`, `iap_begin()` / `iap_write()` / `iap_end()` / `iap_abort()`, the refusals
of each image check, declared and sent sizes, an abort from another task, the idle timeout, an OTA outside the library,
the floor for test builds, and write speed. The image fed in is the running firmware itself, read from its partition,
with header bytes changed to make each refusal.

`sdkconfig.defaults` and `partitions.csv` are set for an ESP32-S3 with 16 MB of flash and the console on USB
Serial/JTAG; for another board, change the target, the flash size, the console and the partition table there.

```
cd components/esp32_iap/test/target
idf.py -p <port> flash monitor
```

- The test writes into the OTA partition that is not running; what that partition held is lost.
- `idf.py flash` writes the initial otadata, so the test starts from the first OTA partition with no update waiting.
- NVS is kept. When NVS needs erasing, the test stops with `IAPTEST ABORT` instead of erasing it.

Each check prints `IAPTEST PASS <name>` or `IAPTEST FAIL <name> (line <n>) ...`, the write timings come as
`IAPTEST PERF` lines, and the run ends with `IAPTEST SUMMARY pass=<n> fail=0`.
