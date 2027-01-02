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
    src/api/wr_notes.c
    src/storage/wr_cache.c
    src/storage/wr_store.c
    src/storage/wr_sync.c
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
    set(_wr_requires
        esp_http_client
        mbedtls
        nvs_flash
        esp-tls
        esp_timer
        esp_rom
    )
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
            ${_wr_requires}
    )
    # Only executed in Pass 2 (idf_component_register returns early during Pass 1).
    # When CONFIG_WR_WITH_IKB is disabled, libweread adds NO dependency on inkbook
    # even if the inkbook component is present in the ESP-IDF project.
    if(CONFIG_WR_WITH_IKB)
        idf_build_get_property(_wr_build_components BUILD_COMPONENTS)
        if(NOT "inkbook" IN_LIST _wr_build_components)
            message(FATAL_ERROR
                "CONFIG_WR_WITH_IKB is enabled, but the 'inkbook' component is not in "
                "BUILD_COMPONENTS. Add 'inkbook' to EXTRA_COMPONENT_DIRS/components "
                "(and REQUIRES if trimming COMPONENTS) or set CONFIG_WR_WITH_IKB=n.")
        endif()
        idf_component_get_property(_wr_ikb_lib inkbook COMPONENT_LIB)
        if(NOT _wr_ikb_lib)
            message(FATAL_ERROR
                "CONFIG_WR_WITH_IKB is enabled, but 'inkbook' did not expose COMPONENT_LIB.")
        endif()
        target_sources(${COMPONENT_LIB} PRIVATE src/ikc/wr_ikc.c)
        target_compile_definitions(${COMPONENT_LIB} PUBLIC WR_WITH_IKB=1)
        # Attach via properties (exact same mechanism as ESP-IDF PUBLIC REQUIRES) so
        # target resolution succeeds even if inkbook is processed later in Pass 2.
        set_property(TARGET ${COMPONENT_LIB} APPEND PROPERTY LINK_LIBRARIES ${_wr_ikb_lib})
        set_property(TARGET ${COMPONENT_LIB} APPEND PROPERTY INTERFACE_LINK_LIBRARIES ${_wr_ikb_lib})
    endif()
    target_compile_options(${COMPONENT_LIB} PRIVATE -std=gnu11 -Wall -Wextra)
    return()
endif()

cmake_minimum_required(VERSION 3.16)
project(libweread VERSION 0.1.0 LANGUAGES C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

option(WR_WITH_IKB "Enable InkBook .ikc/.ikb support" OFF)
set(WEREAD_INKBOOK_DIR "" CACHE PATH "Path to inkbook source directory (used only when WR_WITH_IKB=ON)")
option(WEREAD_SANITIZE "Enable AddressSanitizer and UndefinedBehaviorSanitizer" OFF)
option(WEREAD_BUILD_CLI "Build desktop/Raspberry Pi CLI reader" ON)
option(WEREAD_BUILD_TESTS "Build offline unit tests" ON)

if(WEREAD_SANITIZE)
    if(WR_WITH_IKB)
        set(IKB_SANITIZE ON CACHE BOOL "Propagated from WEREAD_SANITIZE" FORCE)
    endif()
    add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer -g)
    add_link_options(-fsanitize=address,undefined)
elseif(WR_WITH_IKB)
    set(IKB_SANITIZE OFF CACHE BOOL "Propagated from WEREAD_SANITIZE" FORCE)
endif()

if(WR_WITH_IKB)
    if(NOT TARGET inkbook::ikb)
        set(_wr_ikb_dir "${WEREAD_INKBOOK_DIR}")
        if(NOT _wr_ikb_dir)
            foreach(_wr_ikb_cand IN ITEMS
                "${CMAKE_CURRENT_SOURCE_DIR}/../external/inkbook"
                "${CMAKE_CURRENT_SOURCE_DIR}/external/inkbook"
                "${CMAKE_CURRENT_SOURCE_DIR}/../../inkbook"
            )
                if(EXISTS "${_wr_ikb_cand}/CMakeLists.txt")
                    set(_wr_ikb_dir "${_wr_ikb_cand}")
                    break()
                endif()
            endforeach()
        endif()
        if(NOT _wr_ikb_dir OR NOT EXISTS "${_wr_ikb_dir}/CMakeLists.txt")
            message(FATAL_ERROR
                "WR_WITH_IKB is ON, but InkBook (inkbook::ikb) was not found "
                "(WEREAD_INKBOOK_DIR='${WEREAD_INKBOOK_DIR}'). "
                "Set -DWEREAD_INKBOOK_DIR=<path-to-inkbook> or pass -DWR_WITH_IKB=OFF.")
        endif()
        add_subdirectory("${_wr_ikb_dir}" "${CMAKE_CURRENT_BINARY_DIR}/inkbook" EXCLUDE_FROM_ALL)
    endif()
endif()

find_package(ZLIB REQUIRED)
find_package(CURL REQUIRED)

# Platform-agnostic core library (only depends on C11 stdlib + zlib, plus inkbook::ikb if WR_WITH_IKB)
add_library(weread STATIC ${WR_CORE_SRCS})
target_include_directories(weread
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src ${CMAKE_CURRENT_SOURCE_DIR}/src/core
)
target_link_libraries(weread PRIVATE ZLIB::ZLIB)
target_compile_options(weread PRIVATE -Wall -Wextra -Wpedantic)

if(WR_WITH_IKB)
    target_sources(weread PRIVATE src/ikc/wr_ikc.c)
    target_link_libraries(weread PUBLIC inkbook::ikb)
    target_compile_definitions(weread PUBLIC WR_WITH_IKB=1)
endif()

if(NOT WEREAD_SANITIZE AND NOT CMAKE_C_FLAGS MATCHES "fsanitize")
    include(CheckCCompilerFlag)
    check_c_compiler_flag("-Wframe-larger-than=512" WR_HAS_FRAME_LIMIT_FLAG)
    if(WR_HAS_FRAME_LIMIT_FLAG)
        set_source_files_properties(src/storage/wr_sync.c PROPERTIES COMPILE_OPTIONS "-Wframe-larger-than=512")
        if(WR_WITH_IKB)
            set_source_files_properties(src/ikc/wr_ikc.c PROPERTIES COMPILE_OPTIONS "-Wframe-larger-than=512")
        endif()
    endif()
endif()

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
    set(WR_TEST_WARN_FLAGS -Wall -Wextra -Wpedantic -Werror)

    add_executable(test_weread_core tests/test_core.c)
    target_include_directories(test_weread_core PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src ${CMAKE_CURRENT_SOURCE_DIR}/src/core)
    target_link_libraries(test_weread_core PRIVATE weread ZLIB::ZLIB)
    target_compile_options(test_weread_core PRIVATE ${WR_TEST_WARN_FLAGS})
    add_test(NAME test_weread_core COMMAND test_weread_core)

    add_executable(test_weread_sync tests/test_sync.c)
    target_include_directories(test_weread_sync PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src ${CMAKE_CURRENT_SOURCE_DIR}/src/core)
    target_link_libraries(test_weread_sync PRIVATE weread ZLIB::ZLIB)
    target_compile_options(test_weread_sync PRIVATE ${WR_TEST_WARN_FLAGS})
    add_test(NAME test_weread_sync COMMAND test_weread_sync)

    if(WR_WITH_IKB)
        add_executable(test_weread_ikc tests/test_ikc.c)
        target_include_directories(test_weread_ikc PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src ${CMAKE_CURRENT_SOURCE_DIR}/src/core)
        target_link_libraries(test_weread_ikc PRIVATE weread ZLIB::ZLIB)
        target_compile_options(test_weread_ikc PRIVATE ${WR_TEST_WARN_FLAGS})
        add_test(NAME test_weread_ikc COMMAND test_weread_ikc)
    endif()
endif()
