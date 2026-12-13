cmake_minimum_required(VERSION 3.16)

# Optional, git-ignored overrides (e.g. WiFi credentials) on top of the defaults
if(EXISTS "${CMAKE_CURRENT_LIST_DIR}/sdkconfig.local")
    set(SDKCONFIG_DEFAULTS "sdkconfig.defaults;sdkconfig.local")
endif()

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(audio_sync)
