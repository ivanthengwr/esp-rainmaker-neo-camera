# ESP RainMaker Neo camera for the ESP32-P4X-EYE

A WebRTC camera for [ESP RainMaker Neo](https://github.com/espressif/esp-rainmaker-neo-firmware)
on the ESP32-P4X-EYE: live view and two-way talk from the phone, recording to the SD card with
playback over the same connection, photos, copies in the deployment's cloud storage, and
on-device face or gesture alerts described by an AI agent.

This is a personal project built on Espressif's public SDKs. It is **not an official Espressif
product** and comes with no support commitment. Licence: Apache-2.0 (see `LICENSE`).

## Repositories

This repository is the starting point. The project is made of four source trees:

| Component | Repository | Branch |
| --- | --- | --- |
| Camera firmware (this repository) | [ivanthengwr/esp-rainmaker-neo-camera](https://github.com/ivanthengwr/esp-rainmaker-neo-camera) | `main` |
| KVS WebRTC SDK port, with the camera features | [ivanthengwr/esp-port-for-amazon-kvs-sdk](https://github.com/ivanthengwr/esp-port-for-amazon-kvs-sdk/tree/camera-features) (fork of [espressif/esp-port-for-amazon-kvs-sdk](https://github.com/espressif/esp-port-for-amazon-kvs-sdk)) | `camera-features` |
| Phone app, with the camera screens | [ivanthengwr/esp-rainmaker-home](https://github.com/ivanthengwr/esp-rainmaker-home/tree/esp-camera) (fork of [espressif/esp-rainmaker-home](https://github.com/espressif/esp-rainmaker-home)) | `esp-camera` |
| RainMaker Neo firmware SDK, unmodified | [espressif/esp-rainmaker-neo-firmware](https://github.com/espressif/esp-rainmaker-neo-firmware) | `main` |

Ready-made builds of the firmware and the Android app are on the
[Releases page](https://github.com/ivanthengwr/esp-rainmaker-neo-camera/releases/latest).

## Try it

Nothing to build: a ready-made firmware image and app.

**You need**

- An **ESP32-P4X-EYE** (P4 silicon revision v3.1 or later) and a USB-C cable.
- A **microSD card** with at least 1 GB free, for recordings and photos.
- An **Android phone** (ARM) and a **2.4 GHz Wi-Fi** network.
- Optional: the **speaker sub-board** (`hardware/speaker-subboard/`) for talkback and sounds.

**1. Download** from the [latest release](https://github.com/ivanthengwr/esp-rainmaker-neo-camera/releases/latest):

- `neo-camera-p4x-eye-v<version>.bin`: the camera firmware, one file.
- `rm-camera-<version>.apk`: the phone app.

**2. Flash the camera.** Connect the board's USB debug port (USB Serial/JTAG) to the computer.

```bash
pip install esptool
python -m esptool --chip esp32p4 -p <port> write_flash 0x0 neo-camera-p4x-eye-v<version>.bin
```

`<port>` is `/dev/cu.usbmodem*` on macOS, `/dev/ttyACM0` on Linux, `COM<n>` on Windows. This
replaces everything on the board, its previous settings included.

**3. Wait for the first boot.** The camera writes the firmware of its Wi-Fi co-processor
before anything else, which takes about a minute. Then the LCD shows a **QR code**. Insert the
microSD card.

**4. Install the app.** Either `adb install rm-camera-<version>.apk`, or copy the file to the
phone, open it and allow the installation. It installs as **RM Camera**, beside the store
version of ESP RainMaker Home if that is on the phone.

**5. Sign in.** Open RM Camera, choose **ESP RainMaker Neo**, and sign up or sign in (an
existing ESP RainMaker account works).

**6. Add the camera.** Tap add device, scan the QR code on the camera's LCD and give it your
Wi-Fi. The app claims the camera for your account in the same step; no certificate has to be
flashed.

**7. Watch.** Open the camera in the app and tap play. Then try:

| In the app | What happens |
| --- | --- |
| Talk / Sound | Two-way audio (needs the speaker sub-board to hear the phone on the camera) |
| Record | Starts or stops a recording on the SD card |
| Photo | Saves a photo to the SD card |
| Recordings / Photos | Lists the card; plays a recording, downloads it, copies it to the cloud |
| Video call | Shows the phone's camera on the camera's LCD |
| Face alerts | On-device detection; an alert arrives with a picture |

**8. Optional: AI descriptions.** In the camera screen, under **AI Vision**, tap **AI agent**,
sign in to ESP Private Agents and pick an agent. The camera then describes alert pictures and
analyzer shots. Creating the agent is described in [`docs/agent-setup.md`](docs/agent-setup.md).

To start over, hold BOOT for 5 seconds (Wi-Fi only) or type `reset-to-factory` on the USB
console. Problems: [`docs/troubleshooting.md`](docs/troubleshooting.md).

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
  pre-v3 silicon needs a build from source with `CONFIG_ESP32P4_SELECTS_REV_LESS_V3=y`.
- A **microSD card** for recordings and photos (recording refuses to start under 1 GB free).
- Optional **speaker sub-board** (ES8311 + amplifier on the 20-pin header) for talkback, UI
  sounds and voice replies: schematic and case files are in `hardware/speaker-subboard/`.
  Without it everything else works and received audio is discarded.

## Build from source

**Firmware.** ESP-IDF **v6.1.1**, and three checkouts side by side:

```bash
git clone https://github.com/ivanthengwr/esp-rainmaker-neo-camera.git
git clone --recursive -b camera-features https://github.com/ivanthengwr/esp-port-for-amazon-kvs-sdk.git
git clone https://github.com/espressif/esp-rainmaker-neo-firmware.git
```

Then follow [`examples/standalone-neo/README.md`](examples/standalone-neo/README.md): the
co-processor (C6) images from the release, `idf.py build`, flash, provision. If the clones
live elsewhere, export `KVS_SDK_PATH` and `RMNG_FW_PATH`. The KVS SDK branch is Espressif's
public port plus the camera features this example uses (speaker service, snapshots, playback
sessions, talk-audio handling); they are not in an upstream release yet.

**App.** Clone the `esp-camera` branch of the app fork and follow "Building an APK of this
fork" in its
[`docs/CAMERA.md`](https://github.com/ivanthengwr/esp-rainmaker-home/blob/esp-camera/docs/CAMERA.md).
iOS has not been tested.

## Documents

- [`examples/standalone-neo/README.md`](examples/standalone-neo/README.md): build, flash, provision, use, console commands.
- [`docs/agent-setup.md`](docs/agent-setup.md): the agent to create (its configuration is in
  [`docs/image-analyzer-agent.json`](docs/image-analyzer-agent.json)) and giving it to the camera, from the app or the console.
- [`docs/protocol.md`](docs/protocol.md): node parameters, data-channel commands, SD card and
  cloud storage layout, deployment settings.
- [`docs/troubleshooting.md`](docs/troubleshooting.md).
- [`components/rmaker_camera/README.md`](components/rmaker_camera/README.md): the reusable
  camera component.
- [`hardware/speaker-subboard/`](hardware/speaker-subboard/): schematic, case files and pin map.

## Security notes

- A built image and the generated `sdkconfig` contain whatever was typed into menuconfig. Do
  not publish a `build/` directory or an `sdkconfig`; both are git-ignored here. The release
  images are built with no agent id, token or bucket set.
- The agent refresh token is stored in the camera's NVS without encryption, and it is the
  sign-in of the account that set it (picking an agent in the app stores the one you signed
  in to ESP Private Agents with).
  Enable flash encryption or NVS encryption on a camera that leaves your hands; a factory
  reset removes the token.
- The LAN file server for recordings (port 8090) is plain HTTP, gated by the node's
  local-control proof of possession. Use it on a network you trust.
