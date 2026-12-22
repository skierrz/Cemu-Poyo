cmake_minimum_required(VERSION 3.20)

if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    project(wiiunet VERSION 0.1.0 LANGUAGES CXX)
    set(WIIUNET_STANDALONE ON)
else()
    set(WIIUNET_STANDALONE OFF)
endif()

option(WIIUNET_BUILD_TESTS "Build libwiiunet standalone unit tests" ${WIIUNET_STANDALONE})

find_package(Threads REQUIRED)

function(wiiunet_apply_warnings target_name)
    if(MSVC)
        target_compile_options(${target_name} PRIVATE /W4 /permissive-)
    else()
        target_compile_options(${target_name} PRIVATE -Wall -Wextra -Wpedantic)
    endif()
endfunction()

# ---------------------------------------------------------------------------
# Layer 1a: wiiunet::rollback_core
# Pure C++20 STL-only deterministic rollback state machine, S4NT wire codec,
# XOR-delta+RLE compression, InputSuggest v2 piggybacking, and 0-alloc hot path.
# ZERO OS, socket, Smash 4, or Cafe OS dependencies.
# ---------------------------------------------------------------------------
add_library(wiiunet_rollback_core STATIC
    src/rollback_core.cpp
)
add_library(wiiunet::rollback_core ALIAS wiiunet_rollback_core)

target_compile_features(wiiunet_rollback_core PUBLIC cxx_std_20)
target_include_directories(wiiunet_rollback_core
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
)
wiiunet_apply_warnings(wiiunet_rollback_core)

# ---------------------------------------------------------------------------
# Layer 1b: wiiunet::transport
# Cross-platform UDP transport, symmetric handshake with opaque peer_app_blobs,
# UPnP/PCP/NAT-PMP/STUN/IPv6 NAT traversal, and SM4R regional relay client.
# ZERO Smash 4 or Cafe OS dependencies.
# ---------------------------------------------------------------------------
add_library(wiiunet_transport STATIC
    src/transport.cpp
    src/nat_traversal.cpp
    src/relay_client.cpp
    src/loop_watch.cpp
)
add_library(wiiunet::transport ALIAS wiiunet_transport)

target_compile_features(wiiunet_transport PUBLIC cxx_std_20)
target_include_directories(wiiunet_transport
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
)
target_link_libraries(wiiunet_transport
    PUBLIC
        wiiunet::rollback_core
    PRIVATE
        Threads::Threads
)
if(WIN32)
    target_link_libraries(wiiunet_transport PUBLIC ws2_32 iphlpapi winmm)
endif()
wiiunet_apply_warnings(wiiunet_transport)

# ---------------------------------------------------------------------------
# Layer 1.5: wiiunet::smash4_compat (header-only)
# Smash 4 HPAD & Cemu-Poyo 14B VPAD input classifiers, CrossplayDigestV2,
# and pure USA v304 session_seed / guest PRNG helpers.
# ---------------------------------------------------------------------------
add_library(wiiunet_smash4_compat INTERFACE)
add_library(wiiunet::smash4_compat ALIAS wiiunet_smash4_compat)

target_compile_features(wiiunet_smash4_compat INTERFACE cxx_std_20)
target_include_directories(wiiunet_smash4_compat
    INTERFACE
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/smash4_compat/include>
        $<INSTALL_INTERFACE:include>
)
target_link_libraries(wiiunet_smash4_compat INTERFACE wiiunet::rollback_core)

# ---------------------------------------------------------------------------
# Standalone tests
# ---------------------------------------------------------------------------
if(WIIUNET_BUILD_TESTS)
    if(WIIUNET_STANDALONE)
        enable_testing()
    endif()
    add_executable(wiiunet_core_test
        tests/wiiunet_core_test.cpp
    )
    target_link_libraries(wiiunet_core_test
        PRIVATE
            wiiunet::rollback_core
            wiiunet::transport
            wiiunet::smash4_compat
    )
    wiiunet_apply_warnings(wiiunet_core_test)
    add_test(NAME wiiunet_core_test COMMAND wiiunet_core_test)
endif()
