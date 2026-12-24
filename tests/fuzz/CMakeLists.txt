# SPDX-License-Identifier: MPL-2.0 OR GPL-3.0-or-later
cmake_minimum_required(VERSION 3.20)
project(cemu_poyo_fuzz LANGUAGES C CXX)

# Standalone CMake root for Cemu-Poyo ASan + UBSan + libFuzzer harnesses.
# Compiles directly against live dependencies/wiiunet, ForGlory/Smash4Online
# headers/sources, and libs/smash4_online with zero Vulkan, SDL3, or GUI deps.

get_filename_component(CEMU_REPO_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../.." ABSOLUTE)

set(FOURGLORY_FUZZ_ENGINE "AUTO" CACHE STRING "Fuzz driver mode: AUTO, libfuzzer, or standalone")
set_property(CACHE FOURGLORY_FUZZ_ENGINE PROPERTY STRINGS AUTO libfuzzer standalone)
option(FOURGLORY_FUZZ_ENABLE_SAN "Enable ASan (MSVC) or ASan+UBSan (Clang) in standalone mode" OFF)
set(FORGLORY_SMASH4_ONLINE_DIR "" CACHE PATH "Path to shared libs/smash4_online library")

# Auto-locate companion libs/smash4_online (supports main checkout & worktrees/*).
if(NOT FORGLORY_SMASH4_ONLINE_DIR)
    foreach(_cand IN ITEMS
        "${CEMU_REPO_ROOT}/../sm4shnet/libs/smash4_online"
        "${CEMU_REPO_ROOT}/../../sm4shnet/libs/smash4_online"
    )
        if(EXISTS "${_cand}/CMakeLists.txt")
            get_filename_component(FORGLORY_SMASH4_ONLINE_DIR "${_cand}" REALPATH)
            break()
        endif()
    endforeach()
endif()
if(NOT EXISTS "${FORGLORY_SMASH4_ONLINE_DIR}/CMakeLists.txt")
    message(FATAL_ERROR "Missing libs/smash4_online CMakeLists.txt; pass -DFORGLORY_SMASH4_ONLINE_DIR=<path>")
endif()

set(_effective_engine "${FOURGLORY_FUZZ_ENGINE}")
if(_effective_engine STREQUAL "AUTO")
    if(UNIX AND NOT APPLE AND CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        set(_effective_engine "libfuzzer")
    else()
        set(_effective_engine "standalone")
    endif()
endif()
if(NOT _effective_engine STREQUAL "libfuzzer" AND NOT _effective_engine STREQUAL "standalone")
    message(FATAL_ERROR "Invalid FOURGLORY_FUZZ_ENGINE='${_effective_engine}'")
endif()

message(STATUS "cemu_poyo_fuzz: repo_root=${CEMU_REPO_ROOT}")
message(STATUS "cemu_poyo_fuzz: smash4_online=${FORGLORY_SMASH4_ONLINE_DIR}")
message(STATUS "cemu_poyo_fuzz: compiler=${CMAKE_CXX_COMPILER_ID} engine=${_effective_engine} san=${FOURGLORY_FUZZ_ENABLE_SAN}")

find_package(Threads REQUIRED)

set(FOURGLORY_FUZZ_LINK_FLAGS "")
if(_effective_engine STREQUAL "libfuzzer")
    if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        message(FATAL_ERROR "FOURGLORY_FUZZ_ENGINE=libfuzzer requires Clang")
    endif()
    add_compile_definitions(FOURGLORY_LIBFUZZER=1)
    add_compile_options(
        -O2
        -g
        -fno-omit-frame-pointer
        -fsanitize=fuzzer-no-link,address,undefined
        -fno-sanitize-recover=undefined
    )
    set(FOURGLORY_FUZZ_LINK_FLAGS
        -fsanitize=fuzzer,address,undefined
        -fno-sanitize-recover=undefined
        -fno-omit-frame-pointer
    )
else()
    if(MSVC)
        add_compile_options(/O2 /W4 /permissive- /utf-8 /EHsc)
        if(FOURGLORY_FUZZ_ENABLE_SAN)
            add_compile_options(/fsanitize=address /Zi)
        endif()
    else()
        add_compile_options(-O2 -g -fno-omit-frame-pointer)
        if(FOURGLORY_FUZZ_ENABLE_SAN)
            add_compile_options(-fsanitize=address,undefined -fno-sanitize-recover=undefined)
            set(FOURGLORY_FUZZ_LINK_FLAGS -fsanitize=address,undefined -fno-sanitize-recover=undefined)
        endif()
    endif()
endif()

if(WIN32)
    add_compile_definitions(NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
endif()

# 1. Live dependencies/wiiunet
set(WIIUNET_BUILD_TESTS OFF CACHE BOOL "" FORCE)
add_subdirectory("${CEMU_REPO_ROOT}/dependencies/wiiunet" "${CMAKE_CURRENT_BINARY_DIR}/wiiunet" EXCLUDE_FROM_ALL)

# 2. Live libs/smash4_online (core + pure ruleset_json, zero ImGui/GUI deps)
set(SMASH4_ONLINE_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(SMASH4_ONLINE_BUILD_UI OFF CACHE BOOL "" FORCE)
set(SMASH4_ONLINE_WITH_IMGUI OFF CACHE BOOL "" FORCE)
set(SMASH4_ONLINE_WERROR OFF CACHE BOOL "" FORCE)
add_subdirectory("${FORGLORY_SMASH4_ONLINE_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/smash4_online" EXCLUDE_FROM_ALL)

add_library(cemu_fuzz_ruleset_json STATIC
    "${FORGLORY_SMASH4_ONLINE_DIR}/src/ruleset_json.cpp"
    "${FORGLORY_SMASH4_ONLINE_DIR}/src/plugins/mod_ruleset_plugin.cpp"
    "${FORGLORY_SMASH4_ONLINE_DIR}/src/plugins/rules_plugin.cpp"
    "${FORGLORY_SMASH4_ONLINE_DIR}/src/plugins/save_unlock_plugin.cpp"
)
target_compile_features(cemu_fuzz_ruleset_json PUBLIC cxx_std_20)
target_link_libraries(cemu_fuzz_ruleset_json PUBLIC smash4_online::core)

# 3. Live CoreBackendMmSocket + ForGloryChatText pure sources
add_library(cemu_fuzz_forglory_parsers STATIC
    "${CEMU_REPO_ROOT}/src/Cafe/Online/ForGlory/CoreBackendMmSocket.cpp"
    "${CEMU_REPO_ROOT}/src/Cafe/Online/ForGlory/ForGloryChatText.cpp"
)
target_compile_features(cemu_fuzz_forglory_parsers PUBLIC cxx_std_20)
target_compile_definitions(cemu_fuzz_forglory_parsers PUBLIC ENABLE_4GLORY_PLUGIN=1)
target_include_directories(cemu_fuzz_forglory_parsers PUBLIC
    "${CEMU_REPO_ROOT}/src"
    "${CEMU_REPO_ROOT}/dependencies/brawlonline/picojson"
)
target_link_libraries(cemu_fuzz_forglory_parsers PUBLIC
    smash4_online::core
    wiiunet::rollback_core
    wiiunet::transport
    wiiunet::smash4_compat
)

enable_testing()

function(fourglory_add_fuzz_target target_name source_file)
    add_executable(${target_name} ${source_file})
    target_compile_features(${target_name} PRIVATE cxx_std_20)
    if(MSVC)
        target_compile_options(${target_name} PRIVATE /W4 /WX /wd4324)
    else()
        target_compile_options(${target_name} PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    if(FOURGLORY_FUZZ_LINK_FLAGS)
        target_link_options(${target_name} PRIVATE ${FOURGLORY_FUZZ_LINK_FLAGS})
    endif()
    if(_effective_engine STREQUAL "standalone")
        if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/seeds/${target_name}")
            add_test(
                NAME "${target_name}_standalone"
                COMMAND ${target_name} "${CMAKE_CURRENT_SOURCE_DIR}/seeds/${target_name}"
            )
        else()
            add_test(NAME "${target_name}_standalone" COMMAND ${target_name})
        endif()
    endif()
endfunction()

# Target 1: dependencies/wiiunet + SM4M/S4CP/S4MS/S4SS/S4RM wire parsers
fourglory_add_fuzz_target(fuzz_wiiunet_wire fuzz_wiiunet_wire.cpp)
target_link_libraries(fuzz_wiiunet_wire PRIVATE
    cemu_fuzz_forglory_parsers
    smash4_online::core
    wiiunet::rollback_core
    wiiunet::transport
    wiiunet::smash4_compat
)

# Target 2: ForGlory IPC JSON, RoomRoster, Chat, Handover, and Smash4Online pure parsers
fourglory_add_fuzz_target(fuzz_forglory_ipc_and_chat fuzz_forglory_ipc_and_chat.cpp)
target_link_libraries(fuzz_forglory_ipc_and_chat PRIVATE
    cemu_fuzz_forglory_parsers
    smash4_online::core
    wiiunet::rollback_core
    wiiunet::transport
    wiiunet::smash4_compat
)

# Target 3: libs/smash4_online (ruleset_json, replay_spectate, mii_sync, nametag_filter)
fourglory_add_fuzz_target(fuzz_smash4_online_lib fuzz_smash4_online_lib.cpp)
target_link_libraries(fuzz_smash4_online_lib PRIVATE
    cemu_fuzz_ruleset_json
    smash4_online::core
    wiiunet::rollback_core
    wiiunet::smash4_compat
)
