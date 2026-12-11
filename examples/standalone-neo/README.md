# RainMaker Neo camera: standalone (ESP32-P4X-EYE)

One firmware on the ESP32-P4: camera, H.264 encoder, WebRTC, RainMaker Neo node, SD recording
and the LCD menu. The on-board ESP32-C6 runs a network co-processor image (`network_adapter`)
and is the Wi-Fi and Bluetooth radio; the P4 flashes it on first boot.

## Before you build

- ESP-IDF **v6.1.1**, with its environment active (`. $IDF_PATH/export.sh`).
- The two SDK checkouts next to this repository, as described in the top-level README
  ("Sources"). The build stops with a message if either is missing or the wrong version.
- The C6 image in `target-firmware/`: three files, `bootloader.bin`, `partition-table.bin`
  and `app.bin`. They are not tracked; unpack `c6-coprocessor-esp_hosted-<version>.zip` from
  this repository's [Releases page](https://github.com/ivanthengwr/esp-rainmaker-neo-camera/releases/latest)
  there, or build them as [`target-firmware/README.md`](target-firmware/README.md) describes.
- An ESP32-P4X-EYE (silicon v3.1 or later). For a pre-v3 ESP32-P4-EYE set
  `CONFIG_ESP32P4_SELECTS_REV_LESS_V3=y` in `sdkconfig.defaults` and delete `sdkconfig` before
  rebuilding; the bootloader refuses the wrong revision at boot.

## Build and flash

```bash
cd examples/standalone-neo
idf.py set-target esp32p4
idf.py build
idf.py -p <port> erase-flash      # first time, or when the board ran other firmware
idf.py -p <port> flash monitor
```

The first boot writes the C6 image before anything else, which takes about a minute.

## Provision and claim

The camera has no credentials after a flash. It gets them from the deployment while it is being
provisioned ("assisted claiming"):

1. Install the app build that has the camera screens (`rm-camera-<version>.apk` on the
   Releases page; see the top-level README), choose **ESP RainMaker Neo** and sign in.
2. In the app, add a device. Scan the QR code the camera shows on its LCD (also printed on the
   console), and give it your Wi-Fi.
3. During that Bluetooth session the app relays the camera's claim to the cloud. The claim asks
   for two capabilities: `kvs` (a signaling channel and video credentials for this node) and
   `s3` (file storage under `node-data/<node id>/`). The camera stores the certificate it gets
   back in its `fctry` partition.
4. The camera connects, reads the deployment's settings and starts WebRTC. The console prints
   the credentials endpoint, region, role aliases and files bucket it was given.

To provision again: `reset-network` at the `esp>` prompt, or hold BOOT for 5 seconds. Wi-Fi
credentials live on the C6, so erasing the P4's flash alone does not clear them.

## Use

Open the camera in the app and tap play. On the same network the app talks to the camera
directly (local control session, `webrtc_signal` endpoint); otherwise it goes through KVS
signaling with the deployment region's STUN/TURN.

| In the app | What happens on the camera |
| --- | --- |
| Talk / Sound | Two-way Opus audio. While your voice plays on the camera's speaker its microphone is turned down, so you do not hear yourself back |
| Record | Starts or stops an SD recording of the outgoing stream |
| Photo | Saves a full-size JPEG and a thumbnail to the SD card |
| Recordings / Photos | Lists what is on the card; plays a recording over the live connection, downloads on the LAN, copies to the cloud |
| Video call | Shows the phone's camera on the LCD |
| Face alerts | Switches on-device detection on; an alert carries a picture and, with an agent set up, a description |

On the device: the knob moves through the menu, the shutter button selects (and takes a photo
or an analyzer shot), BACK goes up. The talk button toggles the microphone; hold it for
push-to-talk.

## Cloud copies

No bucket is configured anywhere. If the deployment granted the `s3` capability, the camera
receives the bucket name with its other settings and reports it to the app in the hidden
`CloudFiles` parameter; "Copy to cloud" then appears in the app. If the deployment offers no
file storage the feature is simply absent. Objects are written as
`node-data/<node id>/photos/<id>.jpg` and `node-data/<node id>/rec/<recording id>/<file>`.

## AI agent (optional)

The image analyzer and the alert descriptions call an agent on ESP Private Agents. Nothing is
built in: in the app (camera screen, **AI Vision**, **AI agent**) sign in to ESP Private Agents
and pick one of your agents; the app hands the camera that sign-in and the agent id. The
console can set both too.
See [`../../docs/agent-setup.md`](../../docs/agent-setup.md). Without them the rest of the
camera works as usual.

## Console

The USB serial console (`esp>`) has the RainMaker Neo commands (`reset-network`,
`reset-to-factory`, ...) and these:

| Command | Purpose |
| --- | --- |
| `rec start\|stop\|status\|ls` | Drive the SD recorder |
| `photo take\|ls\|rm <id>` | Take, list or delete photos |
| `cloud up photo\|rec <id>`, `cloud status`, `cloud prefix [<p>]` | Copy to the cloud, status, key prefix |
| `agent-token id <agent id>`, `agent-token begin\|add\|end\|status\|clear` | Agent id and refresh token |
| `analyze`, `agent-connect`, `agent-ask` | Exercise the agent path |
| `gesture on\|off\|status` | Detection switch (more options in `help`) |
| `volume [0-100]`, `tone [hz] [ms]` | Speaker |
| `echo-gate [on\|off]`, `mic-gain [0-24]` | Microphone echo gate and gain (not stored) |
| `cam-wb [firmware\|sensor]`, `cam-reg r\|w <hex addr> ...` | Image sensor: white balance state and who sets the gains; raw registers |
| `heap`, `tasks`, `wifi-status`, `link-test`, `ui-status`, `ui-dump`, `key` | Diagnostics |

## Other deployments

For a self-hosted RainMaker Neo deployment that provisions nodes from a factory partition
instead of claiming, put the differences in a local file that is not tracked, for example
`sdkconfig.defaults.local`:

```
CONFIG_ESP_RMAKER_NEO_ASSISTED_CLAIM=n
# Only what your deployment does not serve through server config:
CONFIG_RMAKER_CAMERA_IOT_CRED_ENDPOINT="<id>.credentials.iot.<region>.amazonaws.com"
CONFIG_RMAKER_CAMERA_AWS_REGION="<region>"
CONFIG_RMAKER_CAMERA_FILES_BUCKET="<bucket>"
```

and build with
`idf.py -D "SDKCONFIG_DEFAULTS=sdkconfig.defaults;sdkconfig.defaults.local" build` after
deleting `sdkconfig`. Flash the node's factory image to the `fctry` partition (0x520000). The
role aliases default to the standard RainMaker Neo names when the deployment serves none.
Server config needs a RainMaker Neo cloud of version 0.8.1 or later.

## Known limits

- The speaker path has no acoustic echo canceller; talk is half duplex for the moment the
  remote voice plays.
- Uploads to the cloud need the camera online; the phone cannot push a recording itself.
- The LAN file server is plain HTTP on port 8090.
- The application is about 4.9 MB in a 5 MB slot.
