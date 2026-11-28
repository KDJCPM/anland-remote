cmake_minimum_required(VERSION 3.18)

# The remote Android client is plain C11: no C++ runtime, no Tracy client, no
# local Anland display consumer.  It talks to the anland-re bridge over QUIC +
# bare UDP and decodes with the NDK MediaCodec.
project(anland_consumer C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

# jni/ -> main/ -> src/ -> app/ -> android/ -> repo root
set(ALR_COMMON_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../../../../../common)
set(ALR_APP_JNI_DIR ${CMAKE_CURRENT_SOURCE_DIR})
set(ALR_CPP_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../cpp)
set(ALR_MSQUIC_INCLUDE_DIR ${ALR_CPP_DIR}/third_party/msquic)
set(ALR_MSQUIC_LIB ${ALR_APP_JNI_DIR}/../jniLibs/${ANDROID_ABI}/libmsquic.so)

# Retained so an externally-supplied -DANLAND_TRACY=... does not warn; the
# remote client does not build or link Tracy.
option(ANLAND_TRACY "Ignored: the remote C client has no Tracy integration" OFF)

if(NOT EXISTS "${ALR_COMMON_DIR}/anland_remote_protocol.h")
    message(FATAL_ERROR "anland_remote_protocol.h not found at ${ALR_COMMON_DIR}")
endif()
if(NOT EXISTS "${ALR_MSQUIC_INCLUDE_DIR}/msquic.h")
    message(FATAL_ERROR "MsQuic public headers not found at ${ALR_MSQUIC_INCLUDE_DIR}")
endif()

# The CI job downloads the prebuilt MsQuic Android AAR and copies
# libmsquic.so into app/src/main/jniLibs/<abi>/ before Gradle runs.  Binaries are
# never committed.  If the library is absent we still produce a buildable
# project (the shared object would have unresolved MsQuic symbols at runtime),
# so a plain source build does not fail at configure time.
if(EXISTS "${ALR_MSQUIC_LIB}")
    add_library(msquic SHARED IMPORTED)
    set_target_properties(msquic PROPERTIES IMPORTED_LOCATION "${ALR_MSQUIC_LIB}")
    set(ALR_MSQUIC_TARGET msquic)
else()
    message(WARNING
        "Prebuilt ${ALR_MSQUIC_LIB} not found; the APK will build but "
        "libanland_consumer.so will not be able to load libmsquic.so at runtime. "
        "GitHub Actions downloads it before Gradle runs.")
    set(ALR_MSQUIC_TARGET "")
endif()

add_library(anland_consumer SHARED
    "${ALR_CPP_DIR}/native_remote.c"
)

target_include_directories(anland_consumer PRIVATE
    "${ALR_COMMON_DIR}"
    "${ALR_MSQUIC_INCLUDE_DIR}"
)

target_compile_options(anland_consumer PRIVATE
    -O2
    -Wall
    -Wextra
)

target_link_libraries(anland_consumer
    android
    log
    nativewindow
    mediandk
)

if(ALR_MSQUIC_TARGET)
    target_link_libraries(anland_consumer ${ALR_MSQUIC_TARGET})
endif()

# ---------------------------------------------------------------------------
# Root helper for "immersive mode": grabs EVIOCGRAB input devices and streams
# their events to the app, which forwards them over the remote transport.
# Shipped as lib*.so so Android extracts an executable into nativeLibraryDir.
# ---------------------------------------------------------------------------
add_executable(inputgrab
    input_grab.c
    anland_common/socket_utils.c
)
target_include_directories(inputgrab PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/anland_common
)
set_target_properties(inputgrab PROPERTIES
    PREFIX "lib"
    OUTPUT_NAME "inputgrab"
    SUFFIX ".so"
)
target_link_libraries(inputgrab log)
