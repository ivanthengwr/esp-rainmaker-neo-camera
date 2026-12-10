# How the camera and the phone app talk

Four channels carry everything beyond the video itself. This is a reference for what each
one carries; the source files named in each section are the authority.

## 1. Deployment settings

Nothing about the cloud is compiled into the firmware. After the node is claimed and
connected it learns:

| Setting | Server config key | Kconfig override |
| --- | --- | --- |
| AWS IoT credentials endpoint | `CredentialProviderEndpoint` | `RMAKER_CAMERA_IOT_CRED_ENDPOINT` |
| Region | `StackRegion` | `RMAKER_CAMERA_AWS_REGION` |
| Role alias for video (KVS) | `NodeVideoRoleAliases` | `RMAKER_CAMERA_KVS_ROLE_ALIAS` |
| Role alias for files (S3) | `NodeFileRoleAliases` | `RMAKER_CAMERA_FILE_ROLE_ALIAS` |
| Files bucket | `FilesBucketName` | `RMAKER_CAMERA_FILES_BUCKET` |

An override wins when set. Otherwise the value comes from the deployment's server config,
which the RainMaker Neo SDK requests because the claim capabilities for video streaming and
file storage are enabled (`CONFIG_ESP_RMAKER_NEO_CLAIM_VIDEOSTREAM_SUPPORT`,
`CONFIG_ESP_RMAKER_NEO_CLAIM_FILE_SUPPORT`). A deployment that serves none falls back to the
`mqtt_cred_host` factory key, the standard role alias names and the region in a host name;
with no bucket, cloud copies are off. The resolved values are kept in NVS (`cam_cloud`) for a
boot without a cloud connection.

With these the camera gets temporary AWS credentials from the IoT credentials provider using
its node certificate, one set per role alias.

Source: `components/rmaker_camera/src/rmaker_camera_deployment.c`, `credentials_provider.c`.

## 2. Node parameters

Parameters of the `esp.device.camera` device. The hidden ones are read by the camera panel of
the app, not by the generic parameter list.

| Parameter | Type | Access | Meaning |
| --- | --- | --- | --- |
| `Name` | string | read/write | Device name |
| `Channel` | `esp.param.channel` | read | KVS signaling channel, `rmng-v1-<node id>` |
| `Control` | `esp.param.camera-control` | read | Same value; selects the camera control UI |
| `Recording` | bool | read/write | An SD recording is running; write to start or stop |
| `Recordings` | string, hidden | read | List of recordings on the card |
| `RecordingCmd` | string, hidden | write | Recording commands when no live connection is up |
| `Photos` | string, hidden | read | List of photos on the card |
| `PhotoCmd` | string, hidden | write | `take`, or delete a photo, when no live connection is up |
| `CloudFiles` | string, hidden | read | `bucket=<name>;region=<region>;prefix=<prefix>`; empty when the deployment offers no file storage |
| `GestureDetect` | bool, hidden | read/write, stored | Face or gesture detection on |
| `GestureAlert` | string, hidden | read | The latest alert |
| `Microphone` | bool, hidden | read/write, stored | The camera's own microphone on |

String values contain no quotes: the node reporter embeds a string parameter as is.

Source: `examples/standalone-neo/main/app_main.c`.

## 3. Data channel `rec`

During a live connection the app opens a WebRTC data channel and sends JSON requests; the
camera answers each and pushes events.

```
request   {"id": <n>, "cmd": "<name>", "args": { ... }}
reply     {"id": <n>, "ok": true, "result": { ... }}
          {"id": <n>, "ok": false, "error": "<code>", "message": "<text>"}
event     {"evt": "<name>", ...}
```

A data channel opened with the label `rec-playback` asks for a playback-only session: the
camera sends no live media on it until a recording is played.

| Group | Commands | Events |
| --- | --- | --- |
| Recording | `rec.status`, `rec.start`, `rec.stop`, `rec.list`, `rec.rm` | `rec.recording` |
| Playback over the connection | `rec.play`, `rec.pause`, `rec.resume`, `rec.seek`, `rec.live` | `rec.progress`, `rec.ended` |
| Files of a recording | `rec.poster`, `rec.fetch` (chunked) | |
| Photos | `snap.take`, `snap.list`, `snap.thumb`, `snap.fetch`, `snap.rm` | |
| Detection | `det.status`, `det.enable`, `det.alerts`, `det.photo` | `det.enabled`, `det.boxes`, `det.trigger`, `det.partial`, `det.alert` |
| Cloud copies | `cloud.upload`, `cloud.presign`, `cloud.status` | `cloud.progress`, `cloud.done`, `cloud.error` |

`rec.play` switches that viewer's video and audio from live to the recording, on the same
tracks, and asks the viewer to hold a short receive buffer; `rec.live` switches back. The
camera sends one file transfer at a time, so the app queues poster and thumbnail fetches.

Source: `examples/standalone-neo/main/rec_commands.c`.

## 4. LAN file server

On the same network the app downloads files directly instead of through the data channel:

```
GET http://<camera ip>:8090/rec/<recording id>/<file>?t=<token>
GET http://<camera ip>:8090/photo/<photo id>.jpg?t=<token>       (…_t.jpg for the thumbnail)
```

The token is the node's local-control proof of possession, which only users of the node can
read. Plain HTTP.

Source: `examples/standalone-neo/main/rec_http.c`.

## SD card layout

```
/sdcard/rec/<id>/manifest.json   metadata
                 v_000.h264      Annex-B video, 60 s segments
                 v_000.idx       one index entry per video frame
                 a_000.opus      raw Opus frames of the same segment
                 a_000.idx       one index entry per audio frame
                 poster.jpg      JPEG taken at record start
                 s_000.bin/.idx  LCD-size JPEG storyboard, for playback on the device
```

Photos are stored as a full-size JPEG and a thumbnail per photo id.

Source: `examples/standalone-neo/main/rec_format.h`, `photo_store.c`.

## Cloud copies

Objects in the deployment's files bucket, under the prefix the node's file role allows:

```
node-data/<node id>/photos/<photo id>.jpg
node-data/<node id>/photos/<photo id>_t.jpg
node-data/<node id>/rec/<recording id>/manifest.json, poster.jpg, v_*.h264, v_*.idx, a_*.opus, a_*.idx
```

The camera uploads with its own file-role credentials (`cloud.upload`), or signs a PUT URL
for the phone (`cloud.presign`). The app lists and downloads with the user's own assumed
role for that node, so the gallery works with the camera switched off.

Source: `examples/standalone-neo/main/cloud_upload.c`.
