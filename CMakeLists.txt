cmake_minimum_required(VERSION 3.16)
set(IDF_TARGET esp32s3)
set(COMPONENTS main)
option(FARID_V3 "Build for the GNSS-less Heltec WiFi LoRa 32 V3" OFF)
if(FARID_V3)
    set(SDKCONFIG "${CMAKE_BINARY_DIR}/sdkconfig")
    set(SDKCONFIG_DEFAULTS "${CMAKE_CURRENT_SOURCE_DIR}/sdkconfig.v3.defaults")
endif()
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(farid)

if(NOT CONFIG_PARTITION_TABLE_CUSTOM)
    message(FATAL_ERROR "FARID needs partitions.csv. Run idf.py set-target esp32s3 to regenerate sdkconfig.")
endif()

if(FARID_V3 AND (NOT CONFIG_FARID_V3 OR NOT CONFIG_ESPTOOLPY_FLASHSIZE_8MB
                OR CONFIG_SPIRAM OR NOT CONFIG_ESP_CONSOLE_UART_DEFAULT
                OR NOT CONFIG_PARTITION_TABLE_CUSTOM_FILENAME STREQUAL "partitions-v3.csv"))
    message(FATAL_ERROR "V3 configuration mismatch. Use a fresh -B build-v3 -DFARID_V3=ON build directory.")
elseif(NOT FARID_V3 AND CONFIG_FARID_V3)
    message(FATAL_ERROR "Use -B build-v3 -DFARID_V3=ON to select the complete V3 profile.")
endif()
