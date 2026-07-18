#/*
# * The MIT License (MIT)
# *
# * Copyright (c) 2020-2025 Patrick Dussud
# *
# * Permission is hereby granted, free of charge, to any person obtaining a copy
# * of this software and associated documentation files (the "Software"), to deal
# * in the Software without restriction, including without limitation the rights
# * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
# * copies of the Software, and to permit persons to whom the Software is
# * furnished to do so, subject to the following conditions:
# *
# * The above copyright notice and this permission notice shall be included in
# * all copies or substantial portions of the Software.
# *
# * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
# * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
# * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
# * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
# * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
# * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
# * THE SOFTWARE.
# *
# */

# == DO NOT EDIT THE FOLLOWING LINES for the Raspberry Pi Pico VS Code Extension to work ==
if(WIN32)
    set(USERHOME $ENV{USERPROFILE})
else()
    set(USERHOME $ENV{HOME})
endif()
set(sdkVersion 2.2.0)
set(toolchainVersion 14_2_Rel1)
set(picotoolVersion 2.2.0)
set(picoVscode ${USERHOME}/.pico-sdk/cmake/pico-vscode.cmake)
if (EXISTS ${picoVscode})
    include(${picoVscode})
endif()
# ====================================================================================
set(PICO_BOARD pico CACHE STRING "Board type")

# Generated Cmake Pico project file

cmake_minimum_required(VERSION 3.13)

set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 17)
#set(CMAKE_BUILD_TYPE "Release")
#set(TINYUSB_DEBUG_LEVEL 0)

# initalize pico_sdk from installed location
# (note this can come from environment, CMake cache etc)
#set(PICO_SDK_PATH $ENV{PICO_SDK_PATH})

# Pull in Raspberry Pi Pico SDK (must be before project)
include(pico_sdk_import.cmake)
#set(PICO_SDK_VERSION_REVISION 0) #hack to SDK is versioned as 2.1.1, and therefore currently requires a pioasm version of 2.1.1

project(dirtyJtag C CXX ASM)

# Initialise the Raspberry Pi Pico SDK
pico_sdk_init()

option(LIME_DUT_POWER_CONTROL_ENABLE "Enable guarded V0 DUT 5V power-cycle command" OFF)
set(LIME_DUT_POWER_CONTROL_ENABLE_VALUE 0)
if (LIME_DUT_POWER_CONTROL_ENABLE)
    set(LIME_DUT_POWER_CONTROL_ENABLE_VALUE 1)
endif()

option(LIME_INA236_ENABLE "Enable LimeJig V0 INA236 current telemetry" OFF)
set(LIME_INA236_ENABLE_VALUE 0)
if (LIME_INA236_ENABLE)
    set(LIME_INA236_ENABLE_VALUE 1)
endif()

set(DIRTYJTAG_SOURCES
    dirtyJtag.c
    usb_descriptors.c
    pio_jtag.c
    cdc_uart.c
    get_serial.c
    cmd.c
    analog_probe.c
    ina236.c
    qspi_service.c
    led.c
)

function(add_limejig_dirtyjtag_target target_name program_name test_build qspi_service_build unified_build exclude_from_all)
    if (${exclude_from_all})
        add_executable(${target_name} EXCLUDE_FROM_ALL ${DIRTYJTAG_SOURCES})
    else()
        add_executable(${target_name} ${DIRTYJTAG_SOURCES})
    endif()

    target_include_directories(${target_name} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_compile_definitions(${target_name} PRIVATE
        LIME_JIG_TEST_BUILD=${test_build}
        LIME_JIG_QSPI_SERVICE_BUILD=${qspi_service_build}
        LIME_JIG_UNIFIED_BUILD=${unified_build}
        LIME_DUT_POWER_CONTROL_ENABLE=${LIME_DUT_POWER_CONTROL_ENABLE_VALUE}
        LIME_INA236_ENABLE=${LIME_INA236_ENABLE_VALUE}
    )
    #target_compile_definitions(${target_name} PRIVATE SYS_CLK_MHZ=200)

    pico_generate_pio_header(${target_name} ${CMAKE_CURRENT_LIST_DIR}/jtag.pio)

    pico_set_program_name(${target_name} "${program_name}")
    pico_set_program_version(${target_name} "0.1")

    #pico_enable_stdio_uart(${target_name} 0)
    #pico_enable_stdio_usb(${target_name} 0)

    # Add the standard library to the build
    target_link_libraries(${target_name} PRIVATE pico_stdlib)

    # Add any user requested libraries
    target_link_libraries(${target_name} PRIVATE
        hardware_pio
        hardware_dma
        hardware_adc
        hardware_i2c
        hardware_watchdog
        pico_unique_id
        tinyusb_device
        tinyusb_board
        pico_multicore
    )

    pico_add_extra_outputs(${target_name})
endfunction()

# Production DirtyJTAG-compatible firmware.
add_limejig_dirtyjtag_target(dirtyJtag "dirtyJtag" 0 0 0 FALSE)

# Explicit test firmware target. It keeps the same USB VID:PID/product string
# for OpenFPGALoader compatibility, but reports LIMET1 on CMD_LIME_TEST_INFO.
add_limejig_dirtyjtag_target(dirtyJtag_test "dirtyJtag-test" 1 0 0 TRUE)

# Legacy service-only recovery firmware. It has a private command contract and
# does not expose generic DirtyJTAG transfers; production uses limejig_unified.
add_limejig_dirtyjtag_target(dirtyJtag_qspi_service "dirtyJtag-qspi-service" 0 1 0 TRUE)

# Production carrier firmware.  All eleven-step fixture functions live in this
# one image; generic host-driven DirtyJTAG transfers remain rejected.
add_limejig_dirtyjtag_target(limejig_unified "limejig-unified" 1 1 1 TRUE)
