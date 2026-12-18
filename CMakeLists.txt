# pocket-adblock — DNS ad-blocker + Wake-on-LAN node for ESP32-C3 (ESP-IDF v6.1)
cmake_minimum_required(VERSION 3.22)

# Firmware version shown in the UI and embedded in the OTA image. CI overrides it
# from the git tag (-DPROJECT_VER=...).
if(NOT DEFINED PROJECT_VER)
    set(PROJECT_VER "0.1.0")
endif()

# Optional features: FEATURES.cfg (custom builds) or -D FEATURES_FILE=flavours/<lite|pro>.cfg
# for the release editions. See tools/features.cmake.
include(tools/features.cmake)

# MicroLink (unofficial Tailscale client), cloned next to this project.
set(EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_LIST_DIR}/../microlink/components")

include($ENV{IDF_PATH}/tools/cmake/project.cmake)

project(pocket-adblock)
