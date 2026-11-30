# SPDX-License-Identifier: Apache-2.0
cmake_minimum_required(VERSION 3.20)
project(pxa_native_emulator_probe C)
list(APPEND CMAKE_MODULE_PATH "${PXA_CMAKE_MODULE_DIR}")
include(PxaGuest)

pxa_add_component(pxa_main C COMPONENT_ID main
    SOURCES main.c src/emulator_core.c)
target_include_directories(pxa_main PRIVATE
    include vendor/peanut-gb)
target_compile_options(pxa_main PRIVATE -O2 -fno-jump-tables)
