# Feature mapping

This revision keeps the Anland consumer template as the Android UI and replaces
only its transport. The table maps the requested features to their
implementation.

| Requirement | Where | Notes |
|---|---|---|
| Anland v3 → network bridge, composition on bridge host | `bridge/` | `anland-re` is an Anland v3 Consumer; GBM dmabuf capture + ffmpeg encode |
| `anland-re` CLI (`--sock`, `--alre-ip`, `--alre-port`, `--udp` and `-c` form, defaults) | `bridge/src/config.*` | exact defaults per request |
| Android 12+ | `android/app/build.gradle` | `minSdk 31` |
| Anland app as template | `android/` | copied from `SuperTurtleDev/anland` `legacy` branch, Java package `com.anland.consumer`, application id `com.anland.remote` |
| Multi-touch | UDP InputEvent batch | all active pointers, `TOUCH_FRAME` batches |
| Touchpad mode | existing `Touchpad.java` | relative motion, tap/scroll/right-click/drag; output over UDP pointer events |
| Keyboard & key bindings (all) | existing `SettingsActivity`, `VirtualKeyboardView`, `Hud*` | HUD editor, chords, soft keyboard, accessibility interception unchanged; key events over QUIC reliable stream |
| Touch & mouse (all) | existing `SettingsActivity` | touchpad mode, pointer capture, sensitivity/acceleration, reverse scroll, multi-finger disable, scroll/gesture thresholds |
| Display resolution | `SettingsActivity` + TCP `SET resolution` | auto/0.25×/0.5×/0.75×/1.0×/480p/720p/1080p/2K/4K/custom; bridge restarts its Anland consumer |
| 10-bit HDR | HDR switch, `HDR 测试图案` + TCP `TEST hdr=1` | BT.2020/PQ, HEVC Main10, HDR metadata on reliable QUIC stream |
| Connection uses URL | `Settings → Connection` | `quic://host:8080`, default touch UDP port returned by bridge |
| Foreground scheduling on bridge host | TCP `SET foreground`, `bridge/src/scheduler.*` | replaces local `settopapp`; bridge consumes Anland `OUTPUT_TYPE_SCHEDULING` |
| Immersive mode | existing `ImmersiveMode` / root `inputgrab` | local input grab still forwards to the remote desktop; remote foreground scheduling is independent |
| Remove audio / mic / camera | native no-ops, removed UI | no AAudio/Camera2 pipelines |
| Touch over bare UDP incl. move | `bridge/src/udp_input.*`, `native_remote.c` | no retransmission, low latency |
| Control/picture over QUIC | `bridge/src/quic_server.*` | control stream + video streams/datagrams |
| Settings needing bridge interaction over TCP | `RemoteControl.java` | same port number as QUIC, private protocol |
| Keyboard over QUIC reliable bidirectional stream | keyboard stream | key/text/clipboard both directions |
| Non-key frames over QUIC datagrams | datagram fragmenter/reassembler | keyframe request on gap |
| Keyframes + HDR metadata over QUIC reliable video stream | server-initiated uni stream | config before first keyframe |
| Pen/tablet events 13–16 | UDP packet, atomic sample | never mixed with touch |

## Deliberate scope changes

* Audio, microphone and camera are removed for this revision.
* The Android-side "connect with root" and `settopapp` helpers are no longer
  used for connection/scheduling; root is still used by immersive input grab.
* Anland v3 daemon/compositor changes are not required.
