cmake_minimum_required(VERSION 3.16.0)
# Make sure local components/ and managed_components/ are picked up (esp32-camera, esp_jpeg, etc.)
set(EXTRA_COMPONENT_DIRS
    ${CMAKE_SOURCE_DIR}/managed_components
)
set(PROJECT_VER "9.0.0")
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(esp32-s3-firmware)
