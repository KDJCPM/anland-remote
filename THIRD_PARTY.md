# Third-party components

| Component | Version / source | License | Use |
|---|---|---|---|
| Anland | `SuperTurtleDev/anland` branch `legacy`, commit `c1f3916` | GPL-3.0 | Anland v3 consumer library (`bridge/vendor/anland`) and the Android application template (`android/`) |
| MsQuic | v2.6.4, https://github.com/microsoft/msquic | MIT | QUIC server (bridge, built in CI) and QUIC client headers |
| MsQuic Android prebuilt | `VpnHood.Net.Quic.MsQuic.AndroidNative` 9.0.17, https://github.com/vpnhood/VpnHood.Net.Quic.MsQuic.AndroidNative | MIT (MsQuic) / Apache-2.0 (OpenSSL) | `libmsquic.so` downloaded by CI for the APK |
| GBM / libdrm | system packages | MIT | dmabuf allocation in the bridge |
| FFmpeg | runtime executable, not linked | LGPL/GPL depending on build | H.264/H.265 encoding via pipes |

The Android template and vendored Anland code retain their original GPL-3.0
licensing. See `NOTICE` and `LICENSE`.
