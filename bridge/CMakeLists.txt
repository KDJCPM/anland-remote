cmake_minimum_required(VERSION 3.20)
project(anland-re LANGUAGES C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

# Link the C++/GCC runtime and the pinned MsQuic/OpenSSL archives statically.
# GStreamer, GBM and libdrm stay shared: GStreamer plugins are inherently
# loadable modules, and the GPU stack must match the host driver.
option(ALR_STATIC_RUNTIME "Statically link the C++/GCC runtime where possible" OFF)

include(FetchContent)
find_package(Threads REQUIRED)
find_package(PkgConfig REQUIRED)

pkg_check_modules(DRM REQUIRED IMPORTED_TARGET libdrm)
pkg_check_modules(GBM REQUIRED IMPORTED_TARGET gbm)
pkg_check_modules(GST REQUIRED IMPORTED_TARGET
  gstreamer-1.0 gstreamer-app-1.0 gstreamer-video-1.0)

# ---------------------------------------------------------------------------
# MsQuic (pinned v2.6.4, built from source so no ABI assumptions are made).
# Only fetched when the parent project has not already provided the target.
# ---------------------------------------------------------------------------
if(NOT TARGET msquic AND NOT TARGET msquic::msquic)
  # MsQuic v2.6.4 renames the TLS selector: `QUIC_TLS` now aborts configuration
  # ("QUIC_TLS is deprecated, Use QUIC_TLS_LIB instead"). The old `QUIC_TLS=openssl`
  # requested the OpenSSL TLS provider; its v2.6.4 equivalent is QUIC_TLS_LIB=openssl.
  # With that provider MsQuic builds OpenSSL 3.5 from its pinned `submodules/openssl`
  # git submodule (system OpenSSL on Ubuntu 24.04 is 3.0 and lacks the required QUIC
  # API), so the submodule must be fetched along with the tagged source tree.
  set(QUIC_TLS_LIB "openssl" CACHE STRING "MsQuic TLS library (openssl|quictls|schannel)" FORCE)
  set(QUIC_BUILD_SHARED OFF CACHE BOOL "Build MsQuic shared library" FORCE)
  set(QUIC_BUILD_TEST OFF CACHE BOOL "Build MsQuic tests" FORCE)
  set(QUIC_BUILD_PERF OFF CACHE BOOL "Build MsQuic perf tools" FORCE)
  set(QUIC_BUILD_TOOLS OFF CACHE BOOL "Build MsQuic tools" FORCE)
  set(QUIC_ENABLE_LOGGING OFF CACHE BOOL "Enable MsQuic logging" FORCE)
  FetchContent_Declare(
    msquic
    GIT_REPOSITORY https://github.com/microsoft/msquic.git
    GIT_TAG v2.6.4
    GIT_SUBMODULES "submodules/openssl"
    GIT_SUBMODULES_RECURSE FALSE
  )
  FetchContent_MakeAvailable(msquic)
endif()

# ---------------------------------------------------------------------------
# Vendored Anland v3 consumer library (C, gnu11).
# ---------------------------------------------------------------------------
add_library(anland_vendor STATIC
  vendor/anland/common/socket_utils.c
  vendor/anland/libdisplay_consumer/display_consumer.c
  vendor/anland/libdisplay_daemon/display_daemon.c
)
target_include_directories(anland_vendor PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/vendor/anland)
target_compile_options(anland_vendor PRIVATE -std=gnu11)
target_link_libraries(anland_vendor PUBLIC Threads::Threads)

# ---------------------------------------------------------------------------
# anland-re executable.
# ---------------------------------------------------------------------------
set(ANLAND_RE_SOURCES
  src/main.cpp
  src/bridge.cpp
  src/capture_pipeline.cpp
  src/config.cpp
  src/embedded_daemon.cpp
  src/encoder.cpp
  src/gbm_device.cpp
  src/log.cpp
  src/quic_server.cpp
  src/scheduler.cpp
  src/tcp_control.cpp
  src/udp_input.cpp
  src/wire.cpp
)

add_executable(anland-re ${ANLAND_RE_SOURCES})
target_include_directories(anland-re PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src
  ${CMAKE_CURRENT_SOURCE_DIR}/../common
  ${CMAKE_CURRENT_SOURCE_DIR}/vendor/anland/libdisplay_daemon
  # Checked-in MsQuic v2.6.4 API headers (byte-identical to the pinned tag).
  ${CMAKE_CURRENT_SOURCE_DIR}/../third_party/msquic
)
# The checked-in MsQuic headers include "quic_sal_stub.h"; the static `msquic`
# target does not re-export include directories, so pick it up from the pinned
# source tree when FetchContent provided one (preferred, same version), and from
# the local MIT-licensed compatibility copy otherwise.
if(DEFINED msquic_SOURCE_DIR AND EXISTS "${msquic_SOURCE_DIR}/src/inc/quic_sal_stub.h")
  target_include_directories(anland-re PRIVATE "${msquic_SOURCE_DIR}/src/inc")
endif()
target_include_directories(anland-re PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/compat)
target_compile_options(anland-re PRIVATE -Wall -Wextra)
# Keep symbols available for the crash backtrace handler.
target_link_options(anland-re PRIVATE -rdynamic)
if(ALR_STATIC_RUNTIME)
  target_link_options(anland-re PRIVATE -static-libgcc -static-libstdc++)
endif()
target_link_libraries(anland-re PRIVATE
  anland_vendor
  Threads::Threads
  PkgConfig::DRM
  PkgConfig::GBM
  PkgConfig::GST
  dl
  m
  rt
  # MsQuic's static archive does not re-export its own system dependencies.
  numa
)
if(TARGET msquic)
  target_link_libraries(anland-re PRIVATE msquic)
  # Static archive link order: libmsquic.a references libnuma, so libnuma must
  # appear *after* the archive. Put it on MsQuic's interface (transitive deps are
  # emitted after the archive), not in anland-re's own direct dependency list.
  set_property(TARGET msquic APPEND PROPERTY INTERFACE_LINK_LIBRARIES numa)
elseif(TARGET msquic::msquic)
  target_link_libraries(anland-re PRIVATE msquic::msquic)
  set_property(TARGET msquic::msquic APPEND PROPERTY INTERFACE_LINK_LIBRARIES numa)
else()
  message(FATAL_ERROR "MsQuic target was not created by FetchContent")
endif()

# CI packages the binary straight from the build directory.
set_target_properties(anland-re PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
install(TARGETS anland-re RUNTIME DESTINATION bin)

# ---------------------------------------------------------------------------
# Optional unit test for the CLI parser.
# ---------------------------------------------------------------------------
include(CTest)
if(BUILD_TESTING)
  add_executable(anland-config-test src/config_test.cpp src/config.cpp)
  target_include_directories(anland-config-test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/../common
  )
  target_compile_options(anland-config-test PRIVATE -Wall -Wextra)
  add_test(NAME anland-config COMMAND anland-config-test)
endif()
