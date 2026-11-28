# Building

All artifacts are built by GitHub Actions; the workflows are the supported
build path.

## GitHub Actions

The workflows are split as follows:

* `Build-Linux` — matrix `x86_64` on `ubuntu-24.04` and `aarch64` on
  `ubuntu-24.04-arm`; produces `anland-re-linux-<arch>.tar.gz`.
* `Build-Linux-Static` — same two-container matrix, builds with
  `-DALR_STATIC_RUNTIME=ON`; the C++/GCC runtime and MsQuic/OpenSSL are linked
  statically. GStreamer, GBM and libdrm remain shared because GStreamer plugins
  and the GPU driver stack must be loaded by the host.
* `Build_APK` — JDK/Android SDK/NDK job; produces debug and signed-release APKs.

`.github/workflows/protocol.yml` compiles and runs the packed-layout tests.

The Android job downloads the prebuilt MsQuic `libmsquic.so` from the
`VpnHood.Net.Quic.MsQuic.AndroidNative` NuGet package (version pinned in the
workflow) for `arm64-v8a` and `x86_64`, then runs Gradle 8.11.1 / AGP 8.7.0.
The bridge job builds MsQuic v2.6.4 from source with the system OpenSSL.

## Bridge (manual, for development only)

Requirements (Ubuntu 24.04):

```
build-essential cmake ninja-build pkg-config git \
libssl-dev libdrm-dev libgbm-dev libnuma-dev libnl-route-3-dev libxdp-dev \
libgstreamer1.0-dev libgstreamer-plugins-base1.0-dev
```

Runtime:

* a working DRM render node (`/dev/dri/renderD128`, or `ALR_DRM_DEVICE`)
* GStreamer 1.0 with `x264enc` (SDR) and ideally `x265enc` (HDR),
  e.g. `libgstreamer1.0-dev libgstreamer-plugins-base1.0-dev` plus
  `gstreamer1.0-plugins-ugly` / `gstreamer1.0-plugins-bad`
* the Anland v3 daemon and compositor backend
* permission to write the top-app cgroup if foreground scheduling is enabled

```sh
cmake -S bridge -B bridge/build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build bridge/build
bridge/build/anland-re --help
```

## Android

The APK is built with JDK 17, Android SDK 36 and NDK 29.0.13113456. CI performs
the MsQuic download and `./gradlew assembleDebug assembleRelease`. There is no
checked-in binary dependency.
