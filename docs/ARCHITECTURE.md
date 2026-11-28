# Architecture

```
┌──────────────────────────── Linux host (Wayland compositor) ───────────────────────────┐
│                                                                                        │
│  KWin / Weston / Mango / ...                                                           │
│        │  Anland v3 producer (renders desktop into consumer dmabufs)                   │
│        ▼                                                                                │
│  display_daemon (in-process, or external) ── AF_UNIX ──►  anland-re                   │
│                                   ├─ Anland v3 consumer (buffer ownership, fences)     │
│                                   ├─ GBM linear dmabuf capture                          │
│                                   ├─ GStreamer H.264 / HEVC encoder (Annex-B AUs)          │
│                                   ├─ QUIC server  (control, video, clipboard, datagrams) │
│                                   ├─ TCP listener (settings / foreground scheduler)     │
│                                   └─ UDP listener (touch / pointer / tablet)            │
└───────────────────────────────────────┬────────────────────────────────────────────────┘
                                        │  LAN / VPN
                          QUIC (alre port) + bare UDP (touch port) + TCP (settings)
                                        │
┌───────────────────────────────────────▼────────────────────────────────────────────────┐
│ Android 12+ app (Anland template)                                                       │
│  MainActivity / Settings / HUD / touchpad / keyboard / immersive input                 │
│        │                                                                               │
│  Native.java  ── JNI ──►  native_remote.c                                              │
│                             ├─ MsQuic client (control, video, keyboard)                 │
│                             ├─ UDP touch sender                                         │
│                             ├─ MediaCodec decoder → Surface                            │
│                             └─ RemoteControl.java (TCP settings)                        │
└─────────────────────────────────────────────────────────────────────────────────────────┘
```

## Why the bridge is an Anland v3 Consumer

Anland v3 is a zero-copy buffer-sharing protocol. The *Consumer* allocates the
display buffers, deposits them with the daemon, and presents the compositor's
frames. On a phone that consumer is the Android Surface. In this project the
consumer is `anland-re` on the host:

1. `anland-re` ensures a daemon exists: it uses a live external daemon on
   `--sock`, otherwise it hosts the vendored display_daemon in-process. It then
   connects to that daemon as the Consumer and allocates GBM dmabufs in the
   requested resolution and format.
2. The daemon hands the compositor the same fds; the compositor renders its
   desktop directly into them.
3. The bridge selects a buffer, waits for the render fence, maps the linear
   buffer, and feeds the pixels to the encoder.
4. Encoded access units are sent to the app. Composition therefore happens
   entirely on the bridge host, and the phone only decodes video.

The bridge never proxies Anland v3 over the network. It terminates the protocol
locally and exposes a much simpler stream-oriented protocol. This keeps the
daemon, compositor backend, and existing Anland setup unchanged.

## Video path

* **Reliable QUIC stream** — codec configuration (SPS/PPS/VPS), HDR metadata and
  every keyframe. Keyframes are large and must not be lost; HDR metadata must
  arrive before the frame it describes.
* **QUIC datagrams** — non-key access units. They are fragmented to <= 1100
  bytes, never retransmitted, and dropped on gaps. The app requests a fresh
  keyframe when it detects a gap.
* The encoder runs in-process in GStreamer: `appsrc` → `videoconvert` →
  `x264enc`/`x265enc` → parser → `appsink`. SDR is H.264
  (`x264enc tune=zerolatency speed-preset=ultrafast`); HDR is 10-bit HEVC
  (`x265enc`, BT.2020/PQ). IDR requests use GStreamer force-key-unit events
  rather than restarting the encoder. `ALR_MSG_HDR_METADATA` carries H.273 and
  mastering-display values.

## Input path

* **Touch, pointer, pen** → bare UDP. `InputEvent` records are sent in batches
  of up to 8. Pen samples are one atomic packet containing TOOL/POSITION/TILT/
  FRAME (types 13–16) so pressure and tilt survive; pen input is never
  downgraded to touch. Bare UDP keeps latency minimal and avoids QUIC
  head-of-line blocking for `move` events.
* **Keyboard, text** → persistent TCP connection on the settings port. TCP is
  lossless, ordered, and independent of the video QUIC stream lifecycle.
* **Clipboard** → QUIC reliable bidirectional clipboard stream.
* **Settings / foreground scheduling** → private TCP control channel on the
  same port number as QUIC. The channel is not part of Anland v3 and is
  implemented by the bridge. Foreground scheduling is executed on the bridge
  host by consuming Anland v3 `OUTPUT_TYPE_SCHEDULING` events; the app only
  sends policy.

## Foreground scheduling

The compositor reports the focused PID through the Anland v3 output event
`OUTPUT_TYPE_SCHEDULING`. `anland-re` reads that event on its output thread and,
when the app has enabled remote foreground scheduling over TCP, moves that PID
(or its whole subtree when `SCHEDULING_FLAG_SETTREE` is set) into the host's
top-app cgroup. On focus loss, disconnect or shutdown all promoted PIDs are
restored. This replaces the Android-side `settopapp` root helper from the
original consumer, which cannot affect the host scheduler.

## Audio / camera

The original Anland consumer forwards PipeWire/AAudio and camera fds. This
revision intentionally removes audio, microphone and camera, as requested.
The corresponding JNI entry points remain as no-ops so the template UI code
keeps linking.

## Threading model

* **Bridge**: Anland output-event thread, capture/encode thread, encoder reader
  thread, QUIC callback workers, UDP input thread, TCP accept/worker threads.
  Shared session state is mutex-protected; capture never blocks on the network.
* **Android**: UI thread calls input senders; a QUIC callback worker enqueues
  video to a MediaCodec decode thread; a separate thread owns the UDP touch
  socket. JNI callbacks to Java are marshalled through the stored global refs
  and never called after `nativeStop`.
* **Android rendering**: decoded MediaCodec output buffers are not released
  inline by the decode thread.  A dedicated `alr-render` thread holds a small
  PTS-ordered queue, schedules presentation at `first_frame_arrival + 25 ms +
  (pts - first_pts)`, and releases buffers to the Surface.  Late frames are
  shown immediately; a PTS discontinuity re-anchors the clock.  This is the
  jitter buffer / render-pacing stage for network-delivered video.
