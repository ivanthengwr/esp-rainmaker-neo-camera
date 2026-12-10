cmake_minimum_required(VERSION 3.16)

# RainMaker Neo WebRTC camera on the ESP32-P4X-EYE (single firmware; the C6
# runs network_adapter as the Wi-Fi/BT pipe).

# The two SDKs this example builds on are expected as sibling checkouts of this
# repository (see the README for where to get them). Override with the
# environment variables if your clones live elsewhere.
set(_ws "${CMAKE_CURRENT_LIST_DIR}/../../..")
if(NOT DEFINED ENV{KVS_SDK_PATH})
    set(ENV{KVS_SDK_PATH} "${_ws}/esp-port-for-amazon-kvs-sdk")
endif()
if(NOT DEFINED ENV{RMNG_FW_PATH})
    set(ENV{RMNG_FW_PATH} "${_ws}/esp-rainmaker-neo-firmware")
endif()
foreach(_v KVS_SDK_PATH RMNG_FW_PATH)
    if(NOT EXISTS "$ENV{${_v}}")
        message(FATAL_ERROR "${_v}='$ENV{${_v}}' not found. Clone it there or export ${_v} (see the README).")
    endif()
endforeach()
# The camera uses KVS port features that are on its camera-features branch
# (speaker service, snapshots, playback sessions): fail here, not 400 files in.
if(NOT EXISTS "$ENV{KVS_SDK_PATH}/components/media_stream/include/audio_out.h")
    message(FATAL_ERROR
        "KVS_SDK_PATH='$ENV{KVS_SDK_PATH}' is not the camera-features branch of the KVS SDK port "
        "(components/media_stream/include/audio_out.h is missing). See the README, \"Sources\".")
endif()
if(NOT EXISTS "$ENV{RMNG_FW_PATH}/components/esp_rmaker_neo/include/esp_rmaker_server_config.h")
    message(FATAL_ERROR
        "RMNG_FW_PATH='$ENV{RMNG_FW_PATH}' is too old: this example needs the RainMaker Neo firmware SDK "
        "with server config (esp_rmaker_server_config.h). Update it to the commit named in the README.")
endif()

# A cloud OTA job's fw_version must equal this string exactly, so raise it for
# every image that goes out over the air. It is a cache entry: an existing
# build dir keeps the old value until `idf.py -DPROJECT_VER=x.y.z build`.
set(PROJECT_VER "1.0.8" CACHE STRING "Firmware version")

set(COMPONENTS main espcoredump spiffs)  # espcoredump: core dump over the console on panic/abort (see sdkconfig.defaults); spiffs: slave_flasher image
include($ENV{IDF_PATH}/tools/cmake/project.cmake)

# LVGL's object pool (CONFIG_LV_MEM_SIZE) is a static internal-RAM
# array by default. Internal RAM is the scarce resource on this firmware (TLS
# task stacks, SD and codec DMA), so hand LVGL a PSRAM pool instead. These are
# LVGL's own hooks for its builtin allocator (LV_MEM_POOL_INCLUDE/ALLOC, read
# by lv_mem_core_builtin.c in LVGL 9); they are not exposed through Kconfig.
# Object-like macros only: CMake silently drops function-style definitions.
idf_build_set_property(INCLUDE_DIRECTORIES "${CMAKE_CURRENT_SOURCE_DIR}/main/lvgl_pool" APPEND)
idf_build_set_property(COMPILE_DEFINITIONS "-DLV_MEM_POOL_INCLUDE=<lvgl_pool_psram.h>" APPEND)
idf_build_set_property(COMPILE_DEFINITIONS "-DLV_MEM_POOL_ALLOC=lvgl_pool_psram_alloc" APPEND)

project(standalone_camera_neo)

# C6 co-processor image: slave_flasher (KVS SDK) packs target-firmware/ into the
# `slave` SPIFFS partition itself and fails the build if an image is missing or
# empty. It needs `spiffs` in the build, hence its place in COMPONENTS above.
