set(srcs
    "src/credentials_provider.c"
    "src/rmaker_camera_deployment.c"
    "src/rmaker_camera.c"
    "src/power_save_api.c"
    "src/rmaker_signaling_mux.c"
    "src/rmaker_local_signaling.c"
    "src/rmaker_webrtc_signal.pb-c.c"
)

# esp_pm: power_save_api.c (IDF 6 no longer adds it implicitly)
set(priv_requires "protobuf-c" "esp_http_client" "json_parser" "esp_pm")
if(CONFIG_IDF_TARGET_ESP32P4)
    list(APPEND priv_requires "esp_hosted")
endif()

idf_component_register(
    SRCS ${srcs}
    INCLUDE_DIRS "include"
    PRIV_REQUIRES ${priv_requires}
    REQUIRES "esp_rmaker_neo"
             "esp_rmaker_neo_common"
             "nvs_flash"
             "esp_wifi"
             "esp_timer"
             "esp_netif"
             "esp_event"
             "mbedtls"
             "lwip"
    )
