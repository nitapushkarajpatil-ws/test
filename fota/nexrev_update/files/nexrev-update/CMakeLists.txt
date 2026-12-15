cmake_minimum_required(VERSION 3.16)
project(nexrev_update LANGUAGES CXX)

# nexrev_update -- see docs/README.md.
#
# Production build (default) -- needs the release public key(s):
#   cmake -S cpp -B cpp/build -DCMAKE_BUILD_TYPE=Release \
#         -DNEXREV_MANIFEST_PUBKEYS="keys/release.pub"
# Debug build (development boards):
#   cmake -S cpp -B cpp/build-debug -DNEXREV_DEBUG_BUILD=ON
#
# Dependencies: libcurl, OpenSSL libcrypto >= 1.1.1 (Ed25519).

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(NEXREV_DEBUG_BUILD
       "Debug build: editable props in /etc/nexrev/props, --prop, paths from the config, optional signature, key from a file"
       OFF)
set(NEXREV_MANIFEST_PUBKEYS "" CACHE STRING
    "Semicolon-separated Ed25519 public key PEM files built into the binary (required for production builds)")
set(NEXREV_CONFIG_PATH "/etc/nexrev/nexrev_update.json" CACHE STRING "Default config file")
set(NEXREV_HANDLER_DIR "/usr/lib/nexrev/step_handlers" CACHE STRING "Step handler directory")
set(NEXREV_STATE_DIR "/var/lib/nexrev" CACHE STRING "Persistent state directory (data partition, NOT the rootfs)")
set(NEXREV_PROPS_DIR "" CACHE STRING "Device props directory (empty: build-type default)")
set(NEXREV_PUBKEY_FILE "/etc/nexrev/manifest_pubkey.pem" CACHE STRING "Debug build: public key file")

find_package(CURL REQUIRED)
find_package(OpenSSL 1.1.1 REQUIRED COMPONENTS Crypto)

# ---- built-in public keys -> generated/nexrev_pubkeys.inc
if(NOT NEXREV_DEBUG_BUILD AND NEXREV_MANIFEST_PUBKEYS STREQUAL "")
    message(FATAL_ERROR
        "A production build needs the release public key(s): -DNEXREV_MANIFEST_PUBKEYS=path/to/release.pub "
        "(or configure a development build with -DNEXREV_DEBUG_BUILD=ON)")
endif()
set(_keys_content "")
foreach(_key IN LISTS NEXREV_MANIFEST_PUBKEYS)
    get_filename_component(_key_abs "${_key}" ABSOLUTE BASE_DIR "${CMAKE_SOURCE_DIR}")
    if(NOT EXISTS "${_key_abs}")
        message(FATAL_ERROR "NEXREV_MANIFEST_PUBKEYS: ${_key_abs} not found")
    endif()
    file(READ "${_key_abs}" _pem)
    if(NOT _pem MATCHES "-----BEGIN PUBLIC KEY-----")
        message(FATAL_ERROR "NEXREV_MANIFEST_PUBKEYS: ${_key_abs} is not a PEM public key")
    endif()
    string(APPEND _keys_content "R\"NEXREVPEM(${_pem})NEXREVPEM\",\n")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_key_abs}")
endforeach()
set(_gen_dir "${CMAKE_CURRENT_BINARY_DIR}/generated")
file(WRITE "${_gen_dir}/nexrev_pubkeys.inc.tmp" "${_keys_content}")
configure_file("${_gen_dir}/nexrev_pubkeys.inc.tmp" "${_gen_dir}/nexrev_pubkeys.inc" COPYONLY)

add_executable(nexrev_update
    src/main.cpp
    src/updater.cpp
    src/step_handler.cpp
    src/manifest.cpp
    src/device_props.cpp
    src/signature.cpp
    src/state.cpp
    src/release_history.cpp
    src/config.cpp
    src/log.cpp
    src/fsutil.cpp
    src/process.cpp
    src/http.cpp
    src/json.cpp
    src/sha256.cpp
    src/failure.cpp
    src/live_status.cpp
    src/installed.cpp
    src/telemetry.cpp
)
target_include_directories(nexrev_update PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/inc" "${_gen_dir}")
target_link_libraries(nexrev_update PRIVATE CURL::libcurl OpenSSL::Crypto)
target_compile_options(nexrev_update PRIVATE -Wall -Wextra -Wpedantic)

# Optional: structured journal fields for handler output (sd_journal_send).
# Without libsystemd, handler output goes to stdout/stderr as prefixed text
# lines (which systemd also puts in the journal). sd_notify (READY / STATUS /
# WATCHDOG) needs no library.
option(NEXREV_WITH_LIBSYSTEMD "Use libsystemd for structured journal entries if found" ON)
if(NEXREV_WITH_LIBSYSTEMD)
    find_package(PkgConfig QUIET)
    if(PkgConfig_FOUND)
        pkg_check_modules(LIBSYSTEMD QUIET IMPORTED_TARGET libsystemd)
    endif()
    if(LIBSYSTEMD_FOUND)
        target_link_libraries(nexrev_update PRIVATE PkgConfig::LIBSYSTEMD)
        target_compile_definitions(nexrev_update PRIVATE NEXREV_HAVE_LIBSYSTEMD=1)
        message(STATUS "nexrev_update: structured journal output (libsystemd ${LIBSYSTEMD_VERSION})")
    else()
        message(STATUS "nexrev_update: libsystemd not found -- handler output as text lines")
    endif()
endif()
target_compile_definitions(nexrev_update PRIVATE
    "NEXREV_CONFIG_PATH=\"${NEXREV_CONFIG_PATH}\""
    "NEXREV_HANDLER_DIR=\"${NEXREV_HANDLER_DIR}\""
    "NEXREV_STATE_DIR=\"${NEXREV_STATE_DIR}\""
)
if(NOT NEXREV_PROPS_DIR STREQUAL "")
    target_compile_definitions(nexrev_update PRIVATE "NEXREV_PROPS_DIR=\"${NEXREV_PROPS_DIR}\"")
endif()
if(NEXREV_DEBUG_BUILD)
    target_compile_definitions(nexrev_update PRIVATE NEXREV_DEBUG_BUILD=1
        "NEXREV_PUBKEY_FILE=\"${NEXREV_PUBKEY_FILE}\"")
    message(STATUS "nexrev_update: DEBUG build")
else()
    message(STATUS "nexrev_update: production build")
endif()

install(TARGETS nexrev_update RUNTIME DESTINATION sbin)
install(FILES systemd/nexrev-boot-check.service systemd/nexrev-update.service DESTINATION lib/systemd/system)
install(FILES examples/nexrev-update.default DESTINATION /etc/default RENAME nexrev-update)
