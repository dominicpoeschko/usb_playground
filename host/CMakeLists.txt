cmake_minimum_required(VERSION 3.28)

project(
    usbstress
    VERSION 0.1.0
    DESCRIPTION "Host side of usb_playground: stress suites for the Kvasir USB stack"
    LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
# No build type is CI's build (.github/workflows/ci.yml): Release with its asserts, -O3 without NDEBUG - the libraries'
# assert()s run, as they do in the firmware.
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE
        Release
        CACHE STRING "" FORCE)
    set(CMAKE_CXX_FLAGS_RELEASE
        -O3
        CACHE STRING "" FORCE)
endif()

find_package(PkgConfig REQUIRED)
pkg_check_modules(LIBUSB REQUIRED IMPORTED_TARGET libusb-1.0)
find_package(Threads REQUIRED)
find_package(Boost 1.80 REQUIRED CONFIG COMPONENTS headers)

add_executable(usbstress src/main.cpp src/Suites.cpp src/RealWorldSuites.cpp)
target_include_directories(usbstress PRIVATE ${CMAKE_CURRENT_LIST_DIR}/../protocol)
target_link_libraries(usbstress PRIVATE PkgConfig::LIBUSB Boost::headers Threads::Threads)
target_compile_options(usbstress PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion -Wshadow)

# ---- usblog: the USB log reader (src/usblog.cpp), and its host tests -------------------------------------------------
# It decodes with uc_log's and remote_fmt's host libraries (the parser, the catalog, LogEntry), as the J-Link printer
# does. The sibling checkout in kvasir_work wins; a lone checkout of usb_playground (CI) fetches uc_log.
set(USB_PLAYGROUND_UC_LOG_DIR
    "${CMAKE_CURRENT_LIST_DIR}/../../Kvasir_SDK/uc_log"
    CACHE PATH "uc_log checkout the host tools decode with (fetched when it does not exist)")
set(UC_LOG_BUILD_PRINTER
    OFF
    CACHE BOOL "" FORCE)
set(UC_LOG_BUILD_TESTS
    OFF
    CACHE BOOL "" FORCE)
if(EXISTS "${USB_PLAYGROUND_UC_LOG_DIR}/CMakeLists.txt")
    add_subdirectory("${USB_PLAYGROUND_UC_LOG_DIR}" uc_log EXCLUDE_FROM_ALL SYSTEM)
else()
    include(FetchContent)
    FetchContent_Declare(
        uc_log
        GIT_REPOSITORY https://github.com/dominicpoeschko/uc_log.git
        GIT_TAG master
        GIT_SUBMODULES_RECURSE TRUE EXCLUDE_FROM_ALL SYSTEM)
    FetchContent_MakeAvailable(uc_log)
endif()

set(usb_playground_warnings -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion -Wshadow)

add_executable(usblog src/usblog.cpp)
target_include_directories(usblog PRIVATE ${CMAKE_CURRENT_LIST_DIR}/../protocol ${CMAKE_CURRENT_LIST_DIR}/src)
target_link_libraries(usblog PRIVATE PkgConfig::LIBUSB remote_fmt::parser uc_log::host)
target_compile_options(usblog PRIVATE ${usb_playground_warnings})

option(USB_PLAYGROUND_BUILD_TESTS "build the host tests (ctest)" ON)
if(USB_PLAYGROUND_BUILD_TESTS)
    enable_testing()
    add_executable(usblog_tests tests/usblog_tests.cpp)
    target_include_directories(usblog_tests PRIVATE ${CMAKE_CURRENT_LIST_DIR}/../protocol
                                                    ${CMAKE_CURRENT_LIST_DIR}/../src ${CMAKE_CURRENT_LIST_DIR}/src)
    target_link_libraries(usblog_tests PRIVATE remote_fmt::parser uc_log::host)
    # inline strings (no catalog to generate) and every field its own write(): the most places for a preemption
    target_compile_definitions(usblog_tests PRIVATE USE_UC_LOG REMOTE_FMT_USE_CATALOG=false REMOTE_FMT_STAGING_BYTES=0)
    target_compile_options(usblog_tests PRIVATE ${usb_playground_warnings})
    add_test(NAME usblog_tests COMMAND usblog_tests)
    # the program end to end: a recorded stream (cut start, garbage, drops, a restart) through `usblog --replay`; exit 0
    # = every counter step explained by the announced losses, every record decoded
    add_test(NAME usblog_fixture COMMAND usblog_tests --fixture ${CMAKE_CURRENT_BINARY_DIR})
    set_tests_properties(usblog_fixture PROPERTIES FIXTURES_SETUP usblog_stream)
    add_test(NAME usblog_replay
             COMMAND usblog --catalog ${CMAKE_CURRENT_BINARY_DIR}/usblog_fixture_string_constants.json --replay
                     ${CMAKE_CURRENT_BINARY_DIR}/usblog_fixture.raw --expect-counter "SOAK\\|T\\|([0-9]+)")
    set_tests_properties(
        usblog_replay
        PROPERTIES FIXTURES_REQUIRED usblog_stream FAIL_REGULAR_EXPRESSION
                   "COUNTER FAIL|: not decoded|SEQUENCE WENT BACK|its records are not decoded|never decoded")
endif()
