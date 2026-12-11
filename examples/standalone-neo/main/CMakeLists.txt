set(CAMERA_SRCS "app_main.c" "rmaker_cli.c" "cam_sensor.c" "camera_stream.c" "display_preview.c"
                "app_input.c" "analyzer_flow.c" "app_ui.c"
                "agent_token.c" "agent_client.c" "agent_cloud.c"
                "rec_storage.c" "rec_recorder.c" "rec_playback.c" "rec_commands.c" "rec_http.c"
                "photo_store.c" "cloud_upload.c"
                "gesture_detect.cpp" "gesture_flow.c")
set(CAMERA_PRIV_REQUIRES
    # RainMaker Neo SDK
    "esp_rmaker_neo"
    "esp_rmaker_neo_ota"
    # Network (provisioning + the Neo pre-provisioning bring-up)
    "app_network"
    "esp_wifi"
    "esp_netif"
    # Event loop helper
    "app_event_loop"
    # Buttons (hold-to-reset via app_button; shutter/knob via app_input.c)
    "app_button"
    "button"
    "espressif__rmaker_app_network"
    "espressif__qrcode"
    "espressif__network_provisioning"
    # Console: esp_cli_start() owns the REPL, Neo commands are added to it
    "console"
    # Platform
    "nvs_flash"
    "esp_http_server"
    "esp_http_client"
    "esp-tls"
    "espressif__esp_websocket_client"
    "espressif__json_parser"
    "esp_timer"
    "esp_driver_gptimer"
    "esp_event"
    "mbedtls"
    "esp_ringbuf"   # freertos/ringbuf.h (rec_recorder.c); ESP-IDF 6 no longer adds it implicitly
    "lwip"
    "esp_driver_ppa"
    "esp_driver_jpeg"
    "espressif__esp_image_effects"
    "esp_app_format"
    # SD recording + playback
    "media_stream"
    "kvs_webrtc"
    "app_webrtc"
    "fatfs"
    "espressif__json_generator"
    "osal"
    # On-device hand gesture detection (ESP-DL models in flash partitions)
    "espressif__esp-dl"
    "espressif__hand_detect"
    "espressif__hand_gesture_recognition"
    "espressif__human_face_detect"
    "esp_partition"
)

if(CONFIG_IDF_TARGET_ESP32P4)
    list(APPEND CAMERA_PRIV_REQUIRES "esp_hosted")
    # ESP-Hosted packet buffers out of the internal DMA heap (see hosted_mem.c)
    list(APPEND CAMERA_SRCS "hosted_mem.c")
endif()

idf_component_register(SRCS ${CAMERA_SRCS}
                       INCLUDE_DIRS "."
                       PRIV_REQUIRES ${CAMERA_PRIV_REQUIRES})

if(CONFIG_IDF_TARGET_ESP32P4)
    # hosted_mem.c replaces esp_hosted's eh_host_port_dma_alloc()
    target_link_libraries(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=eh_host_port_dma_alloc"
                          "-u __wrap_eh_host_port_dma_alloc")
endif()

# ESP-DL compiles every SIMD kernel unless a project says which ones it needs.
# The hand models are int8, so espdl_compile_req.yml keeps the s8 kernels only
# (the s16/w8a16 Conv kernels alone are ~660 KB of flash on the P4, which does
# not fit the 5 MB ota_0 next to the rest of this firmware).
idf_component_get_property(_espdl_dir espressif__esp-dl COMPONENT_DIR)
if(NOT COMMAND esp_dl_compile_add_yml)
    include("${_espdl_dir}/cmake/compile_register.cmake")
endif()
esp_dl_compile_add_yml("${CMAKE_CURRENT_LIST_DIR}/espdl_compile_req.yml")
