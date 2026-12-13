# SPDX-License-Identifier: Apache-2.0
cmake_minimum_required(VERSION 3.20.0)
include(../../support/debug.cmake)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(mgmt LANGUAGES C)
include("${zlrs_root}/app/CMakeLists.txt")
target_sources(app PRIVATE
  "${zlrs_root}/tests/app/mgmt/hardware/fixture.c"
)
target_link_options(app PUBLIC "-Wl,--wrap=boot_set_next"
 "-Wl,--wrap=zlrs_lifecycle_check_rollback" "-Wl,--wrap=bootmode_set" "-Wl,--wrap=settings_save_one")
