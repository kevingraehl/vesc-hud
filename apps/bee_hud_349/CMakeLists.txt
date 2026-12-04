# BeeDash HUD 3.49" widescreen (Waveshare ESP32-S3-Touch-LCD-3.49, 640x172)
# Shared protocol layer: ../../components/bee_proto (copies of P4 Bright HUD modules, see SOURCE.md)
cmake_minimum_required(VERSION 3.16)
# Dev builds add the git-ignored bench Wi-Fi file; customer builds have none.
if(EXISTS "${CMAKE_CURRENT_LIST_DIR}/sdkconfig.wifi")
    set(SDKCONFIG_DEFAULTS "sdkconfig.defaults;sdkconfig.wifi")
endif()
# EMG remote support library (private, next to this repo on Kevin's Mac). Missing = built without remote support.
set(EMG_RS_DIR "${CMAKE_CURRENT_LIST_DIR}/../../../../EMG Remote Support/components")
if(EXISTS "${EMG_RS_DIR}/emg_remote/include/emg_remote.h")
    set(EXTRA_COMPONENT_DIRS "${EMG_RS_DIR}")
endif()
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(bee_hud_349)
