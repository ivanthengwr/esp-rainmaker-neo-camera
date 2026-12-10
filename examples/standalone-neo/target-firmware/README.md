# C6 co-processor firmware

The `slave` SPIFFS partition (declared in `partitions.csv`) is populated from this directory
at build time, and the P4 writes it to the on-board ESP32-C6 on first boot. It expects three
files:

- `bootloader.bin`
- `partition-table.bin`
- `app.bin`

They are **not tracked** in this repository. Either download the set attached to a Release
(the release notes name the KVS SDK commit and ESP-IDF version it was built from, with
checksums), or build it yourself as below. The build fails with a clear message if a file is
missing or empty.

## Which image

The P4 host runs esp_hosted 3.1.0, so the C6 needs an esp_hosted 3.x image;
a 2.x image does not talk to a 3.x host. Build the KVS SDK `network_adapter`
for the P4-EYE pairing (ESP-IDF 6.1.1):

```
cd esp-port-for-amazon-kvs-sdk/examples/network_adapter
OV=<this directory>/sdkconfig.defaults.c6_overlay
idf.py -D "SDKCONFIG_DEFAULTS=sdkconfig.defaults;sdkconfig.defaults.esp32c6;sdkconfig.defaults.p4_eye_pair.esp32c6;$OV" set-target esp32c6
idf.py build
```

`sdkconfig.defaults.c6_overlay` is layered last. It holds what the camera needs on top of
the plain `network_adapter` defaults: the Wi-Fi transmit settings (aggregation window 32,
64 ms wait for a free TX buffer), the SDIO datapath mode the host negotiates, and the
5-second packet counters (`[SLAVE] ... ehcp_utils: STA: ... H2S(... fail[n])` on the
camera console; `fail` counts frames the C6 discarded because Wi-Fi could not take them).
The number of Wi-Fi TX buffers comes from the host (`CONFIG_WIFI_RMT_STATIC_TX_BUFFER_NUM`
in `../sdkconfig.defaults`), not from this build.

Copy `build/bootloader/bootloader.bin`, `build/partition_table/partition-table.bin`
and `build/network_adapter.bin` (renamed to `app.bin`) here. That image puts its
partition table at 0xC000, otadata at 0x11000 and the app at 0x20000, which is
what `CONFIG_SLAVE_*_ADDRESS` in `sdkconfig.defaults` expects.
