# Anland Remote protocol v1

`anland-re` (the bridge) is an **Anland v3 Consumer**. It owns the display
buffers that the host compositor renders into. The Android application never
speaks Anland v3: it is a thin QUIC/UDP client. This document is the normative
description of the link between `anland-re` and the Android app. The packed
definitions live in [`common/anland_remote_protocol.h`](../common/anland_remote_protocol.h).

## 1. Transports and ports

| Transport | Port | Direction | Carries |
|---|---|---|---|
| QUIC over UDP | `alre` (default 8080) | bidirectional | control, clipboard, reliable video stream, QUIC datagrams |
| Bare UDP | `udp` (default 8081) | app → bridge | touch, pointer and tablet input only |
| TCP | `alre` (same number as QUIC) | bidirectional | private settings / foreground scheduling |

`anland-re` listens on QUIC and TCP with the *same* port number; the two
protocols have separate socket namespaces. The bare UDP touch port is chosen by
the bridge and returned to the app in `HELLO_RESP.udp_port`, so Android never
needs to know the `--udp` value in advance.

Protocol v1 is IPv4-only: `--alre-ip` must be an IPv4 literal. The bridge
binds `--alre-ip` and `--udp` on `0.0.0.0` by default. The QUIC listener
advertises `ALPN = "anland-remote/1"`.

## 2. QUIC streams

After the TLS handshake the app opens one client-initiated **bidirectional
control stream** and sends `HELLO_REQ`; the bridge replies with
`HELLO_RESP`. The control stream stays open for `KEYFRAME_REQ`, `PING` and
bridge-initiated `STATUS` / `CONSUMER_VAR`.

The bridge opens one **server-initiated unidirectional reliable video stream**.
It carries `VIDEO_CONFIG`, `HDR_METADATA` and every keyframe
(`VIDEO_FRAME` with `ALR_VIDEO_FLAG_KEYFRAME`). It is the only path for HDR
metadata, as required.

The app opens a second client-initiated **bidirectional clipboard stream** for
`CLIPBOARD_SET` / `CLIPBOARD_DATA`; keyboard and text input use TCP (section 6). The bridge sends
`CLIPBOARD_DATA` back on the same stream. Stream data is a sequence of frames;
each frame is exactly `struct alr_frame_hdr` followed by `hdr.size` payload bytes.
A stream is not reset between messages.

Non-key video frames travel as QUIC **datagrams**. A frame is split into
`frag_count` fragments of at most `ALR_DGRAM_MAX_PAYLOAD` (1100) bytes, each
with `struct alr_datagram_hdr` and `payload_size` payload bytes. Fragment 0
should carry the beginning of the access unit. A receiver reassembles by
`(seq, frag_index)` and drops incomplete or late frames. Loss is recovered by
requesting a keyframe; non-key frames are never retransmitted by the bridge.

## 3. Hello and negotiation

`HELLO_REQ` (payload `alr_hello_req`) requests the stream geometry, refresh rate
and HDR mode. Width/height are the desired *encoded* size; 0 means "bridge
default". The bridge may restart its Anland consumer to satisfy a new geometry.
`flags`:

* `0x1 HDR` — request a 10-bit HDR stream.
* `0x2 TOUCHPAD` — advisory, the client is in touchpad mode.
* `0x4 PREFER_HEVC` — allow HEVC if the bridge has it enabled.
* `0x8 TEST_PATTERN` — use the bridge's built-in HDR/SDR test pattern.

`HELLO_RESP` returns the actual `udp_port`, encoded geometry, refresh rate,
codec (`ALR_CODEC_H264` or `ALR_CODEC_HEVC`), bitrate, fps and HDR flag. The
app must not send touch input before it has parsed `HELLO_RESP`.

## 4. Video framing

* `VIDEO_CONFIG` payload: `struct alr_video_config` followed by `extradata_size`
  Annex-B bytes (SPS/PPS, or VPS/SPS/PPS). It precedes the first keyframe and
  again after any encoder restart.
* `VIDEO_FRAME` payload: one complete Annex-B access unit. `seq` increases by
  one per access unit. `pts_us` is the capture timestamp.
* `HDR_METADATA` payload: `struct alr_hdr_metadata`. Sent before the first
  keyframe of an HDR stream and whenever it changes. It carries H.273 colour
  primaries/transfer/matrix, range and mastering-display/CLL values.
* `VIDEO_FLAG_KEYFRAME` frames are sent on the reliable video stream, never as
  datagrams. Datagrams carry `ALR_DGRAM_FLAG_HDR` when the stream is HDR.

The receiver decodes in `seq` order. A gap triggers exactly one
`KEYFRAME_REQ`; frames older than the newest received keyframe are discarded.

## 5. Input

### 5.1 Touch / pointer / tablet — bare UDP

Every datagram is a `struct alr_input_packet` followed by `count`
`struct alr_input_event` records (maximum 8). It has no acknowledgement and no
retransmission. The bridge takes the source address of the first valid packet
as the session's input address and drops packets from any other address.

A tablet sample is atomic: `TOOL`, `POSITION`, `TILT`, `FRAME` (types 13–16)
must be sent in one UDP packet so pressure/tilt cannot be reordered or mixed
with touch. Tablet events must never be translated into touch events.

### 5.2 Keyboard / text — TCP; clipboard — QUIC

Keyboard and text input use a persistent TCP connection on the `alre` port
(the same listener as the settings protocol), with newline-delimited
fire-and-forget commands:

```
KB <action> <evdev-keycode>\n
TX <utf8-bytes-as-lowercase-hex>\n
```

The bridge does not reply on this connection. `action` is 0 (down), 1 (up) or
2 (move); key codes use the Anland v3 convention: **Linux evdev keycodes**,
mapped by the app before transmission. Text is chunked so each line stays below
`ALR_TCP_MAX_LINE`; hex avoids escaping UTF-8/newlines. The Android client keeps
one connection open with a small bounded queue and reconnects on failure.

Clipboard stays on the QUIC bidirectional clipboard stream: `CLIPBOARD_SET`
payload is UTF-8, and the bridge pushes desktop clipboard updates as
`CLIPBOARD_DATA` in the reverse direction.

## 6. Settings and foreground scheduling — TCP

TCP on the `alre` port speaks one request line / one response line per
connection (or several on a kept-alive connection):

```
ALR1 <COMMAND> [key=value ...]\n
ALR1 OK [key=value ...]\n
ALR1 ERR code=<code> msg=<text>\n
```

Commands:

| Command | Arguments | Meaning |
|---|---|---|
| `HELLO` | `client=<name>` | liveness / version check |
| `STATUS` | — | returns `width`, `height`, `codec`, `hdr`, `fps`, `bitrate`, `frames`, `dropped`, `clients`, `udp_port`, `uptime` |
| `SET` | `resolution=auto\|WxH`, `hdr=0\|1`, `codec=h264\|hevc`, `bitrate=<kbps>`, `fps=<n>` | reconfigure the encode pipeline (may restart the Anland consumer) |
| `SET` | `foreground=off\|focused\|session`, `stops=<comma-separated>` | foreground scheduling |
| `KEYFRAME` | — | request an IDR; requests within 750 ms are coalesced (`keyframe=coalesced`) |
| `TEST` | `hdr=0\|1` | switch to the test-pattern source |
| `PING` | — | returns `pong=1` |
| `DISCONNECT` | — | drop the active session |

The TCP listener is deliberately decoupled from Anland v3: it is a private
control extension of the bridge and is not visible to the compositor.

Keyboard input is intentionally **not** carried on QUIC: TCP gives a lossless,
ordered, low-overhead path without head-of-line blocking video, and avoids the
QUIC stream lifecycle/classification path.

Foreground scheduling is implemented **on the bridge host**. The bridge consumes
Anland v3 `OUTPUT_TYPE_SCHEDULING` events and moves the reported PID (or its
subtree) into the host's top-app cgroup (or restores it on focus loss). The
Android app only sends the `SET foreground=...` policy over TCP; it no longer
runs a local `settopapp` helper.

## 7. Failure and reconnect

QUIC connection loss, control-stream EOF or an encoder failure puts the app
into the fallback state. The app reconnects with exponential backoff. A bridge
restart invalidates the UDP port, so the app must perform a new `HELLO` before
sending touch again. The bridge keeps at most one active session; a new
`HELLO` replaces the previous one.

## 8. Security notes

v1 uses TLS 1.3 with a self-signed bridge certificate and the app disables
certificate validation (as Anland v3 has no authenticated channel either).
Deployments on untrusted networks should pin the certificate fingerprint
(`--cert-fingerprint` support is reserved for a later protocol revision) or run
the bridge behind WireGuard/Tailscale. Touch UDP is unauthenticated and is
accepted only from the QUIC peer's IP address.
