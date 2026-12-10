# rmaker_camera component

WebRTC camera glue for **ESP RainMaker Neo**: camera device creation, deployment settings,
AWS credentials, cloud and LAN signaling, and WebRTC start-up. Used by
`examples/standalone-neo`.

## What it provides

- **Device creation**: `esp_rmaker_camera_device_create()` adds the Name, Channel
  (`esp.param.channel` = `rmng-v1-<node id>`) and Control parameters. A node that is claimed
  during provisioning has no id yet when the device is created; the parameters start empty
  and are reported once the id exists.
- **Deployment settings** (`src/rmaker_camera_deployment.c`):
  `rmaker_camera_resolve_deployment()` finds the AWS IoT credentials endpoint, the region,
  the role aliases for video and files, and the files bucket. Each comes from its Kconfig
  override if set, else from the deployment's server config
  (`esp_rmaker_server_config_get()`), else from what an older deployment offers (the
  `mqtt_cred_host` factory key, the standard role alias names, the region in a host name).
  The answer is kept in NVS so a boot without a cloud connection still starts.
- **AWS credentials** (`src/credentials_provider.c`): a mutual-TLS GET on the AWS IoT
  credentials provider with the node certificate, for any role alias
  (`rmaker_camera_fetch_aws_credentials()`), run on an internal-RAM stack so any task may
  call it.
- **WebRTC**: `rmaker_webrtc_camera_init()` waits for the deployment settings, then starts the
  KVS WebRTC master through a signaling multiplexer (cloud KVS + local signaling).
- **Local signaling** (`src/rmaker_local_signaling.c`): a `webrtc_signal` endpoint on the
  RainMaker Neo local control service (`esp_rmaker_local_ctrl_add_endpoint()`), attached on
  every `RMAKER_EVENT_LOCAL_CTRL_STARTED`.
- **Power management**: sleep commands for split-mode designs.

## Usage

```c
#include "rmaker_camera.h"
#include "rmaker_local_signaling.h"

/* After esp_rmaker_node_init(): */
esp_rmaker_device_t *device = esp_rmaker_camera_device_create("Camera", NULL);
esp_rmaker_node_add_device(node, device);
esp_rmaker_local_ctrl_service_enable();
rmaker_local_signaling_init();
esp_rmaker_start();

/* On an application task, once the network is up: */
rmaker_webrtc_camera_config_t config = {
    .peer_connection_if = kvs_peer_connection_if_get(),
    .video_capture = camera_stream_get_video_capture(),
    .audio_capture = media_stream_get_audio_capture_if(),
    .video_player = media_stream_get_video_player_if(),
    .audio_player = media_stream_get_audio_player_if(),
};
if (rmaker_webrtc_camera_init(&config) == ESP_OK) {
    /* rmaker_camera_get_files_bucket(), rmaker_camera_get_aws_region(), ... are valid now. */
}
```

For the settings to arrive, enable the claim capabilities the node needs in the project's
`sdkconfig.defaults`: `CONFIG_ESP_RMAKER_NEO_CLAIM_VIDEOSTREAM_SUPPORT=y` and, for file
storage, `CONFIG_ESP_RMAKER_NEO_CLAIM_FILE_SUPPORT=y`. A node whose credentials are flashed at
the factory enables `CONFIG_ESP_RMAKER_NEO_SERVER_CONFIG_VIDEOSTREAM_SUPPORT` /
`_FILE_SUPPORT` instead, or sets the Kconfig overrides.

## Dependencies

`esp_rmaker_neo` and `esp_rmaker_neo_common` (path dependencies via `RMNG_FW_PATH`), the KVS
SDK port components (`KVS_SDK_PATH`), `espressif/json_parser`, `esp_http_client`,
`protobuf-c`.
