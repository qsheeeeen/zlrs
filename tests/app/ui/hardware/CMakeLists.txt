# SPDX-License-Identifier: Apache-2.0
cmake_minimum_required(VERSION 3.20.0)
include(../../support/debug.cmake)
list(APPEND CONF_FILE "${CMAKE_CURRENT_SOURCE_DIR}/prj.conf")
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(button LANGUAGES C)
include("${zlrs_root}/app/CMakeLists.txt")
target_sources(app PRIVATE
  "${zlrs_root}/tests/app/ui/hardware/control.c"
)
