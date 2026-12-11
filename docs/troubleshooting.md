# Troubleshooting

| Symptom | Likely cause and fix |
| --- | --- |
| Build stops: `KVS_SDK_PATH ... is not the camera-features branch` | The KVS SDK checkout is upstream `main` or missing. Clone the branch named in the top-level README, with `--recursive`. |
| Build stops in `slave_flasher`: image missing or empty | `examples/standalone-neo/target-firmware/` needs `bootloader.bin`, `partition-table.bin` and `app.bin` (see its README). |
| `bootloader.bin requires chip revision in range [v3.1 - v3.99]` | The image is for P4X silicon and the board is pre-v3. Set `CONFIG_ESP32P4_SELECTS_REV_LESS_V3=y`, delete `sdkconfig`, rebuild. |
| No QR code, the camera goes straight to "Connecting" | The C6 still has Wi-Fi credentials. `reset-network` on the console or hold BOOT 5 s. |
| The camera restarts by itself right after joining Wi-Fi and shows the QR code again | It was on the network without having been claimed (log: `On the network but not claimed`), for example after its flash was erased while the radio kept the Wi-Fi settings. It clears them and waits to be added from the app. |
| Provisioning ends but the node never appears in the app | The claim failed. Check the console for the claim result; the account must be on a deployment that offers assisted claiming, and the phone must stay near the camera until it finishes. |
| `Deployment settings incomplete` or `Still waiting for the deployment's settings` | The cloud has not sent server config: no connection yet, or a cloud older than RainMaker Neo 0.8.1. For the latter use the Kconfig overrides ("Other deployments" in the example README). |
| Live view never starts; `signalingFetchSync ... 0x5d000002` repeats | No valid AWS credentials for the signaling channel: the node was claimed without the `kvs` capability, or the clock is not synced yet (wait 30 s). |
| "Copy to cloud" is missing in the app | The deployment gave no files bucket (boot log: `files bucket: (none: cloud copies off)`), or the node was claimed without the `s3` capability. Re-provision to claim again. |
| The viewer hears themselves back | The echo gate is off (`echo-gate` on the console), or the phone is in the same room as the camera with its speaker on. |
| Camera audio is very quiet or very loud on the phone | `mic-gain [0-24]` changes the microphone gain (12 dB by default). |
| Talk audio from the phone arrives late | Read the `Playout:` line (every 5 s while audio is received): `backlog` is the delay ahead of the speaker and `target` follows the link. A weak link raises it to at most 200 ms. |
| The picture has a strong yellow cast (live view, photos and recordings alike) | The OV2710's own white balance has stopped correcting; blue is left at its power-on gain. The firmware checks for this every 2 s, logs `Sensor white balance is not correcting the picture (...)` with the sensor's registers, and puts it right by itself within about 15 s. `cam-wb` on the console shows the gains and averages; `cam-wb firmware` makes the firmware set the gains until the next boot. If you see the log line, please keep it: what puts the sensor in that state is not known yet. |
| Recording will not start | No SD card, or less than 1 GB free (`rec status`). |
| Thumbnails load slowly away from home | They travel over the live connection one at a time; start the live view first. |
| Analyzer: "not ready", `No refresh token stored`, `No agent set` | Pick an agent in the app's camera screen (AI Vision, AI agent); see `docs/agent-setup.md`. |
| Analyzer: authorisation failure after it used to work | The refresh token expired or the account was signed out; store a new one. |

## Reading the console

Lines worth knowing while a viewer is connected:

- `tx video (2s): fps=... | viewer RR: ... loss=...% rtt=...ms`: what leaves the camera and
  what the viewer reports back.
- `Playout: ... backlog avg=..ms max=..ms target=..ms | underruns=.. dropped=..ms | far level ...`:
  the talk audio on its way to the speaker.
- `Mic level: avg=.. peak=.. | gain .. dB, sent avg=.. | echo gate on, closed ..%`: the
  microphone before and after the gain and the echo gate.
- `heap: internal free=... largest=...`: internal RAM is the scarce one; TLS handshakes fail
  when the largest block falls under about 40 KB.
- `ui-status` prints the LVGL pool (used, largest free block, peak).

A panic writes a core dump to the `coredump` partition. Read it with
`esptool read_flash 0x800000 0x10000 core.bin` and
`esp-coredump info_corefile --core core.bin --core-format raw build/standalone_camera_neo.elf`.
