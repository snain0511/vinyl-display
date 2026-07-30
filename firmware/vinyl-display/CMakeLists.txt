cmake_minimum_required(VERSION 3.16)

# Config layering. ESP-IDF appends ".<target>" itself, so listing
# "sdkconfig.defaults" also pulls in "sdkconfig.defaults.esp32s3"; the local
# credentials file has to be named explicitly. Later files win.
#
#   sdkconfig.defaults          tracked: perf tuning, feature switches
#   sdkconfig.defaults.esp32s3  tracked: PSRAM / target specifics (implicit)
#   sdkconfig.defaults.local    NOT tracked: WiFi SSID + password
#
# The .local file is optional; without it the build is display-only and the UI
# reports "WiFi not set". See sdkconfig.defaults.local.example.
if(EXISTS "${CMAKE_CURRENT_LIST_DIR}/sdkconfig.defaults.local")
    set(SDKCONFIG_DEFAULTS "sdkconfig.defaults;sdkconfig.defaults.local")
endif()

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(ESP32-S3-LCD-2.8C-Test)
