# BeeDash HUD 3.49" widescreen (Waveshare ESP32-S3-Touch-LCD-3.49, 640x172)
# Shared protocol layer: ../../components/bee_proto (copies of P4 Bright HUD modules, see SOURCE.md)
cmake_minimum_required(VERSION 3.16)
# Dev builds add the git-ignored bench Wi-Fi file; customer builds have none.
if(EXISTS "${CMAKE_CURRENT_LIST_DIR}/sdkconfig.wifi")
    set(SDKCONFIG_DEFAULTS "sdkconfig.defaults;sdkconfig.wifi")
endif()
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(bee_hud_349)
