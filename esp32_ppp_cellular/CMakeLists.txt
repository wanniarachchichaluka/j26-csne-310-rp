# The following five lines of boilerplate have to be in your project's
# CMakeLists in this exact order for cmake to work correctly
cmake_minimum_required(VERSION 3.22)

# Firmware version string reported in /state and in OTA events.
# Override per build:  idf.py -DPROJECT_VER=1.0.1 build
if(NOT DEFINED PROJECT_VER)
    set(PROJECT_VER "1.0.0")
endif()

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(esp32_ppp_cellular)
