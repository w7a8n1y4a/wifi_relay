cmake_minimum_required(VERSION 3.16)

set(PEPEUNIT_CLIENT_DIR "" CACHE PATH "Directory containing the Pepeunit ESP-IDF client")
if(NOT EXISTS "${PEPEUNIT_CLIENT_DIR}/include/pu_client.h")
    message(FATAL_ERROR "Set PEPEUNIT_CLIENT_DIR to the Pepeunit ESP-IDF client source")
endif()
list(APPEND EXTRA_COMPONENT_DIRS "${PEPEUNIT_CLIENT_DIR}")

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(wifi_relay)
