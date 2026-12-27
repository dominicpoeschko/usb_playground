cmake_minimum_required(VERSION 3.28)

# Kvasir_SDK: KVASIR_ROOT (variable or environment), else the checkout next to this repository, else fetched; the chip
# package and kvasir_devices the same way, below once the board is known (kvasir_locate: Kvasir_SDK
# cmake/kvasir_locate.cmake)
if(NOT KVASIR_ROOT AND DEFINED ENV{KVASIR_ROOT})
    set(KVASIR_ROOT "$ENV{KVASIR_ROOT}")
endif()
if(NOT KVASIR_ROOT AND EXISTS "${CMAKE_CURRENT_LIST_DIR}/../Kvasir_SDK/cmake/kvasir_locate.cmake")
    get_filename_component(KVASIR_ROOT "${CMAKE_CURRENT_LIST_DIR}/../Kvasir_SDK" ABSOLUTE)
elseif(NOT KVASIR_ROOT)
    include(FetchContent)
    FetchContent_Declare(
        kvasir_sdk
        GIT_REPOSITORY https://github.com/kvasir-io/Kvasir_SDK.git
        GIT_TAG master
        GIT_SHALLOW TRUE
        GIT_SUBMODULES "" SOURCE_SUBDIR fetch-only)
    FetchContent_MakeAvailable(kvasir_sdk)
    set(KVASIR_ROOT "${kvasir_sdk_SOURCE_DIR}")
endif()
include("${KVASIR_ROOT}/cmake/kvasir_locate.cmake")

# The board decides the chip, and the chip package has to be known before kvasir.cmake is included. The justfile passes
# the matching CHIP_ROOT (chip_rp2040 for pico, chip_rp2350 for pico2, chip_atsamd21 for samd21); without one,
# kvasir_locate takes that package next to the SDK or fetches it. A mismatch is refused here rather than compiling one
# chip against the other's headers.
set(USB_PLAYGROUND_BOARD
    "pico2"
    CACHE STRING "Which board: pico (RP2040), pico2 (RP2350) or samd21 (ATSAMD21G18A)")
set_property(CACHE USB_PLAYGROUND_BOARD PROPERTY STRINGS pico pico2 samd21)
if(USB_PLAYGROUND_BOARD STREQUAL "pico")
    set(USB_PLAYGROUND_BOARD_HEADER "boards/Pico.hpp")
    set(_chip_header "rp2040.hpp")
    set(_chip_repo chip_rp2040)
elseif(USB_PLAYGROUND_BOARD STREQUAL "pico2")
    set(USB_PLAYGROUND_BOARD_HEADER "boards/Pico2.hpp")
    set(_chip_header "rp2350.hpp")
    set(_chip_repo chip_rp2350)
elseif(USB_PLAYGROUND_BOARD STREQUAL "samd21")
    set(USB_PLAYGROUND_BOARD_HEADER "boards/Samd21.hpp")
    set(_chip_header "Usb_Traits.hpp")
    set(_chip_repo chip_atsamd21)
    # chip_atsamd21 defaults to the ATSAMD21G17L, which has no USB.
    set(KVASIR_ATSAMD21_MPU ATSAMD21G18A)
else()
    message(FATAL_ERROR "USB_PLAYGROUND_BOARD must be pico, pico2 or samd21, not '${USB_PLAYGROUND_BOARD}'")
endif()
kvasir_locate(USE_ENVIRONMENT SDK_SUBMODULES ALL CHIP ${_chip_repo} DEVICES)
if(NOT CHIP_ROOT OR NOT EXISTS "${CHIP_ROOT}/src/chip/${_chip_header}")
    message(FATAL_ERROR "board ${USB_PLAYGROUND_BOARD} needs a chip package with src/chip/${_chip_header}: CHIP_ROOT="
                        "'${CHIP_ROOT}'")
endif()

include(${KVASIR_ROOT}/cmake/kvasir.cmake)

project(
    "usb_playground"
    VERSION 0.1.0
    DESCRIPTION "Stress firmware for the Kvasir USB stack: a CDC-ACM and a vendor bulk device on the Pico and Pico 2")

include(${KVASIR_ROOT}/cmake/util.cmake)

message(STATUS "usb_playground: board ${USB_PLAYGROUND_BOARD}, chip package ${CHIP_ROOT}")

# The SAM D21 has 32 KB of RAM in all; the RP boards give the stack what the SAM's buffers get.
if(USB_PLAYGROUND_BOARD STREQUAL "samd21")
    set(_stack 8k)
else()
    set(_stack 16k)
endif()

# log: the log over the board's own USB (src/UsbLog.hpp, read by host/usblog). logb: the same main with one more line
# (another catalog and CRC, for image switches); logmix: RTT and USB at once. All IMAGE_CRC.
foreach(main tty bulk log logb logmix)
    set(_source ${main})
    set(_image_crc "")
    set(_log_over_usb 0)
    if(main STREQUAL "log"
       OR main STREQUAL "logb"
       OR main STREQUAL "logmix")
        set(_source log)
        set(_image_crc IMAGE_CRC)
        set(_log_over_usb 1)
    endif()
    # One config header per board target (the log sink and clock, src/config/): no board #if in a header.
    kvasir_executable_variants(
        ${main}
        CONFIG_HEADER
        src/config/kvasir_config_${USB_PLAYGROUND_BOARD}.hpp
        SOURCES
        src/${_source}_main.cpp
        MIN_STACK_SIZE
        ${_stack}
        OPTIMIZATION
        size
        ${_image_crc}
        LIBRARIES
        kvasir::devices)
    add_custom_target(${main})
    foreach(variant debug release release_log sanitize)
        target_include_directories(${main}_${variant} PRIVATE ${CMAKE_CURRENT_LIST_DIR}/src
                                                              ${CMAKE_CURRENT_LIST_DIR}/protocol)
        target_compile_definitions(
            ${main}_${variant}
            PRIVATE USB_PLAYGROUND_BOARD_HEADER="${USB_PLAYGROUND_BOARD_HEADER}"
                    USB_PLAYGROUND_BOARD_NAME="${USB_PLAYGROUND_BOARD}"
                    USB_PLAYGROUND_VARIANT="${variant}"
                    USB_PLAYGROUND_LOG_OVER_USB=${_log_over_usb}
                    USB_PLAYGROUND_LOG_IMAGE_B=$<STREQUAL:${main},logb>
                    USB_PLAYGROUND_LOG_MIXED=$<STREQUAL:${main},logmix>)
        add_dependencies(${main} ${main}_${variant})
    endforeach()
endforeach()
