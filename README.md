# Anland Remote

Remote transport for [Anland v3](https://github.com/SuperTurtleDev/anland):
an **`anland-re` bridge** that consumes the Anland v3 display protocol on a
Linux host and a **Android 12+ client** derived from the Anland consumer app.

- `bridge/` — `anland-re`, an Anland v3 Consumer that captures the composited
  desktop from its dmabufs, encodes it, and serves QUIC (control / video /
  keyboard text), bare UDP (touch) and TCP (settings / keyboard / foreground
  scheduling).
  It also hosts the Anland `display_daemon` rendezvous logic in-process when
  no external daemon is listening on `--sock`, so one binary is enough.
- `android/` — the Android application, based on the Anland consumer template.
  It replaces the local Unix-socket consumer with the remote QUIC/UDP client,
  keeps multi-touch, the on-screen touchpad, HUD/keyboard bindings, display
  presets, HDR output and immersive mode. A dedicated native render thread adds
  a small PTS jitter buffer before releasing MediaCodec output to the Surface.
- `common/` — the packed wire protocol shared by both sides.
- `docs/` — [architecture](docs/ARCHITECTURE.md), [protocol](docs/PROTOCOL.md),
  [build instructions](docs/BUILD.md), [feature mapping](docs/FEATURES.md).

The bridge is the only component that speaks Anland v3. Picture composition
happens on the bridge host; the Android app decodes and presents the encoded
frames.

## Quick start

```sh
# On the Linux host running the Anland producer:
# anland-re starts its own display_daemon on /run/display.sock if none is
# already listening there.
anland-re --sock /run/display.sock --alre-ip 0.0.0.0 --alre-port 8080 --udp 8081
# or the compact form:
anland-re -c sock:/run/display.sock,alre:"0.0.0.0\:8080",udp:8081
```

Install the APK, open **Settings → Connection**, set
`quic://<host>:8080`, then open the desktop.

## Builds

All builds are produced by GitHub Actions
([`.github/workflows/build.yml`](.github/workflows/build.yml)): a Linux bridge
tarball and debug plus signed-release APKs are attached to every successful
run. No local Android SDK is required. The release APK is signed with the CI
debug key so it is directly installable for testing; replace the signing key
for any real distribution.

## Status

This is an independent re-implementation of the transport. It targets protocol
v1; audio, microphone and camera are intentionally out of scope in this
revision.
