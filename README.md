# ESP RainMaker Neo camera for the ESP32-P4X-EYE

A WebRTC camera for [ESP RainMaker Neo](https://github.com/espressif/esp-rainmaker-neo-firmware)
on the ESP32-P4X-EYE: live view and two-way talk from the phone, recording to the SD card with
playback over the same connection, photos, copies in the deployment's cloud storage, and
on-device face or gesture alerts described by an AI agent.

This is a personal project built on Espressif's public SDKs. It is **not an official Espressif
product** and comes with no support commitment. Licence: Apache-2.0 (see `LICENSE`).

## What it does

| Feature | Notes |
| --- | --- |
| Live view | H.264 720p at 25 fps over WebRTC (Amazon KVS signaling, STUN/TURN), or over the LAN with no cloud hop |
| Two-way talk | Opus both ways; an echo gate keeps the viewer's own voice out of what they hear back. Needs the speaker sub-board |
| Phone camera on the LCD | The viewer's camera shown on the camera's 240x240 screen |
| SD recording and playback | Records the outgoing stream to the SD card; a viewer plays a recording over the live connection or downloads it on the LAN |
| Photos | Full-size JPEG and thumbnail on the SD card, taken from the phone or the shutter button |
| Cloud copies | Photos and recordings copied on request to the deployment's file storage (S3), listed by the app even when the camera is off |
| Image analyzer | Shutter button sends a picture to an ESP Private Agents agent; the reply appears on the LCD |
| Face / gesture alerts | On-device detection (ESP-DL); the picture goes to the agent for a one-line description and to the phone |
| On-device UI | LVGL menu on the LCD with the knob and buttons: live preview, recordings, photos, analyzer, settings |
| OTA | RainMaker Neo OTA with two application slots |

Nothing about a particular cloud deployment is compiled in. The camera is claimed by the phone
app during provisioning and then asks its deployment for the credentials endpoint, the role
aliases, the region and the files bucket (see `docs/protocol.md`, "Deployment settings").

## Hardware

- **ESP32-P4X-EYE** (P4 silicon revision v3.1 or later). An ESP32-P4-EYE engineering board with
  pre-v3 silicon needs `CONFIG_ESP32P4_SELECTS_REV_LESS_V3=y`.
- A **microSD card** for recordings and photos (recording refuses to start under 1 GB free).
- Optional **speaker sub-board** (ES8311 + amplifier on the 20-pin header) for talkback, UI
  sounds and voice replies: schematic and case files are in `hardware/speaker-subboard/`.
  Without it everything else works and received audio is discarded.

## Sources

The example builds from three checkouts placed side by side:

```
<workspace>/
  <this repository>/
  esp-port-for-amazon-kvs-sdk/     KVS WebRTC SDK port, branch `camera-features`
  esp-rainmaker-neo-firmware/      RainMaker Neo firmware SDK, `main`
```

```bash
git clone --recursive -b camera-features https://github.com/ivanthengwr/esp-port-for-amazon-kvs-sdk.git
git clone https://github.com/espressif/esp-rainmaker-neo-firmware.git
```

The KVS SDK branch is Espressif's public port plus the camera features this example uses
(speaker service, snapshots, playback sessions, talk-audio handling); they are not in an
upstream release yet. The Neo SDK needs to be recent enough to have server config
(`esp_rmaker_server_config.h`). If the clones live elsewhere, export `KVS_SDK_PATH` and
`RMNG_FW_PATH`.

Toolchain: **ESP-IDF v6.1.1**.

## Build, flash, provision

See [`examples/standalone-neo/README.md`](examples/standalone-neo/README.md) for the steps,
including the co-processor (C6) image and the phone app.

## Documents

- [`examples/standalone-neo/README.md`](examples/standalone-neo/README.md): build, flash, provision, use.
- [`docs/agent-setup.md`](docs/agent-setup.md): the agent to create (its configuration is in
  [`docs/image-analyzer-agent.json`](docs/image-analyzer-agent.json)) and giving it to the camera, from the app or the console.
- [`docs/protocol.md`](docs/protocol.md): node parameters, data-channel commands, SD card and
  cloud storage layout, deployment settings.
- [`docs/troubleshooting.md`](docs/troubleshooting.md).
- [`components/rmaker_camera/README.md`](components/rmaker_camera/README.md): the reusable
  camera component.

## Security notes

- A built image and the generated `sdkconfig` contain whatever was typed into menuconfig. Do
  not publish a `build/` directory or an `sdkconfig`; both are git-ignored here.
- The agent refresh token is stored in the camera's NVS without encryption, and it is the
  sign-in of the account that set it (picking an agent in the app stores the one you signed
  in to ESP Private Agents with).
  Enable flash encryption or NVS encryption on a camera that leaves your hands; a factory
  reset removes the token.
- The LAN file server for recordings (port 8090) is plain HTTP, gated by the node's
  local-control proof of possession. Use it on a network you trust.
