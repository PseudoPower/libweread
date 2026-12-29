# Dual-mode build file:
#   1) ESP-IDF component (when ESP_PLATFORM is defined)
#   2) Standard CMake project for Raspberry Pi / Linux / macOS

set(WR_CORE_SRCS
    src/core/wr_client.c
    src/core/wr_buffer.c
    src/api/wr_http.c
    src/api/wr_auth.c
    src/api/wr_shelf.c
    src/api/wr_book.c
    src/storage/wr_cache.c
    src/storage/wr_store.c
    src/download/wr_chapter.c
    src/download/wr_image.c
    src/reader/wr_xhtml.c
    src/reader/wr_element.c
    src/epub/zip.c
    src/epub/writer.c
    src/epub/reader.c
    src/utils/wr_archive.c
    src/utils/wr_crypto.c
    src/utils/wr_json.c
)

if(ESP_PLATFORM)
    idf_component_register(
        SRCS
            ${WR_CORE_SRCS}
            ports/esp32/wr_hal_esp32.c
        INCLUDE_DIRS
            include
            ports/esp32
        PRIV_INCLUDE_DIRS
            src src/core
        REQUIRES
            esp_http_client
            mbedtls
            nvs_flash
            esp-tls
            esp_timer
            esp_rom
    )
    target_compile_options(${COMPONENT_LIB} PRIVATE -std=gnu11 -Wall -Wextra)
    return()
endif()

cmake_minimum_required(VERSION 3.16)
project(libweread VERSION 0.1.0 LANGUAGES C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

option(WEREAD_BUILD_CLI "Build desktop/Raspberry Pi CLI reader" ON)
option(WEREAD_BUILD_TESTS "Build offline unit tests" ON)

find_package(ZLIB REQUIRED)
find_package(CURL REQUIRED)

# Platform-agnostic core library (only depends on C11 stdlib + zlib)
add_library(weread STATIC ${WR_CORE_SRCS})
target_include_directories(weread
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src ${CMAKE_CURRENT_SOURCE_DIR}/src/core
)
target_link_libraries(weread PRIVATE ZLIB::ZLIB)
target_compile_options(weread PRIVATE -Wall -Wextra -Wpedantic)

# POSIX HAL port (macOS / Raspberry Pi / Linux)
add_library(weread_posix STATIC ports/posix/wr_hal_posix.c)
target_include_directories(weread_posix
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/ports/posix>
)
target_link_libraries(weread_posix PUBLIC weread CURL::libcurl)
target_compile_options(weread_posix PRIVATE -Wall -Wextra -Wpedantic)

if(WEREAD_BUILD_CLI)
    add_executable(weread_cli examples/cli_reader/main.c)
    target_link_libraries(weread_cli PRIVATE weread_posix)
    target_compile_options(weread_cli PRIVATE -Wall -Wextra -Wpedantic)
endif()

if(WEREAD_BUILD_TESTS)
    enable_testing()
    add_executable(test_weread_core tests/test_core.c)
    target_include_directories(test_weread_core PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src ${CMAKE_CURRENT_SOURCE_DIR}/src/core)
    target_link_libraries(test_weread_core PRIVATE weread ZLIB::ZLIB)
    target_compile_options(test_weread_core PRIVATE -Wall -Wextra -Wpedantic)
    add_test(NAME test_weread_core COMMAND test_weread_core)
endif()
