cmake_minimum_required(VERSION 3.16)
set(IDF_TARGET esp32s3)
set(COMPONENTS main)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(farid)

if(NOT CONFIG_PARTITION_TABLE_CUSTOM)
    message(FATAL_ERROR "FARID needs partitions.csv. Run idf.py set-target esp32s3 to regenerate sdkconfig.")
endif()
