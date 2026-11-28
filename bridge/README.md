# anland-re — Anland Remote Linux bridge

`anland-re` is an **Anland v3 Consumer** that runs on the Linux host with the
compositor. It takes ownership of the compositor-rendered dmabufs (through the
Anland daemon), captures them with GBM/DRM, encodes in-process with GStreamer, and serves
the result to the Android client over QUIC:

```
compositor ── Anland v3 dmabufs ──► anland-re ── QUIC  (alre port) ──► Android app
                                        │  ├─ control stream (HELLO/STATUS/…)
                                        │  ├─ reliable video stream (config, keyframes)
                                        │  ├─ QUIC datagrams (non-key frames)
                                        │  └─ QUIC clipboard stream
                                        ├─ bare UDP (touch/pointer/tablet)
                                        └─ TCP (settings / keyboard / foreground scheduling)
```

The wire protocol is documented in [`../docs/PROTOCOL.md`](../docs/PROTOCOL.md);
the packed structs live in [`../common/anland_remote_protocol.h`](../common/anland_remote_protocol.h).

## Build

Ubuntu 24.04 (the CI image):

```sh
sudo apt-get install -y \
  build-essential cmake ninja-build pkg-config git ca-certificates \
  libssl-dev libdrm-dev libgbm-dev libnuma-dev libnl-route-3-dev libxdp-dev \
  libgstreamer1.0-dev libgstreamer-plugins-base1.0-dev

cmake -S bridge -B bridge/build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build bridge/build --parallel
bridge/build/anland-re --help
```

MsQuic `v2.6.4` is fetched from GitHub by CMake (`FetchContent`) and built
statically. Its v2.6.4 release renamed the TLS selector (`QUIC_TLS` is
deprecated and now aborts configuration in favour of `QUIC_TLS_LIB`), and its
`openssl` provider builds OpenSSL 3.5 from the `submodules/openssl` git
submodule (the system OpenSSL on Ubuntu 24.04 is 3.0, which lacks the required
QUIC API). The submodule is therefore fetched with the pinned source tree, and
the first configure/build takes a few extra minutes while OpenSSL is compiled.
Nothing else is vendored at build time; the Anland v3 consumer library sources
are compiled from `bridge/vendor/anland` with `-std=gnu11`.

The optional CLI-parser test is built when `BUILD_TESTING` is on (the default):

```sh
ctest --test-dir bridge/build -R anland-config
```

`cmake --install bridge/build --prefix <dir>` installs the binary to `<dir>/bin`.

## Run

```sh
anland-re --sock /run/display.sock --alre-ip 0.0.0.0 --alre-port 8080 --udp 8081
# compact form:
anland-re -c sock:/run/display.sock,alre:"0.0.0.0\:8080",udp:8081
```

Options:

| Option | Default | Meaning |
|---|---|---|
| `--sock PATH` | `/run/display.sock` | Anland v3 daemon socket |
| `--alre-ip IP` | `0.0.0.0` | QUIC + TCP bind address |
| `--alre-port PORT` | `8080` | QUIC (UDP) and TCP settings port |
| `--udp PORT` | `8081` | touch/pointer/tablet input port |
| `--cert FILE` / `--key FILE` | generated | TLS PEM cert/key pair |
| `-c, --compact SPEC` | — | compact config string |
| `-v, --verbose` | off | verbose logging |

All logs go to stderr with an `[anland-re]` prefix. `--help` exits 0 and prints
usage; any invalid argument exits non-zero with usage on stderr.

### Runtime dependencies

* A working **DRM render node** exposing linear, CPU-mappable GBM buffers.
  The bridge tries `ALR_DRM_DEVICE` first, then `/dev/dri/renderD128`,
  `/dev/dri/renderD129`, … If no render node is usable it logs a clear fatal
  error and exits non-zero.
* **GStreamer 1.0** with `x264enc` (SDR H.264) and, for HDR, `x265enc`
  (10-bit HEVC). If x265 is missing the bridge still runs and reports SDR
  H.264 to clients that request HDR.
* The **Anland v3 daemon** and a patched compositor backend (KWin/niri/…)
  providing the producer side of the protocol.
* Permission to write the configured cgroup when foreground scheduling is
  enabled (otherwise the scheduler falls back to `setpriority`).

### Environment variables

| Variable | Default | Meaning |
|---|---|---|
| `ALR_DRM_DEVICE` | autodetect | DRM render node path |
| `ALR_GBM_FORCE_MAP` | unset | force the `gbm_bo_map` fallback (diagnostics) |
| `ALR_SKIP_STATIC` | unset | drop unchanged frames; one keepalive frame per 500 ms (experimental) |
| `ALR_CC` | `cubic` | set to `bbr` to request BBR congestion control (experimental, CUBIC fallback) |
| `ALR_TOPAPP_CGROUP` | `/sys/fs/cgroup` | cgroup v2 directory whose `cgroup.procs` receives promoted PIDs (may also point directly at a `…/cgroup.procs` file) |

## Pixel formats and Anland format codes

Anland v3 carries Android HAL pixel-format numbers in `screen_info.format` and
`buf_info.format`, not DRM fourccs. The producer maps them as:

| HAL | Name | DRM (memory order) |
|---|---|---|
| 1 | `RGBA_8888` | `ABGR8888` (R,G,B,A) |
| 2 | `RGBX_8888` | `XBGR8888` (R,G,B,X) |
| 5 | `BGRA_8888` | `ARGB8888` (B,G,R,A) |
| 43 | `RGBA_1010102` | `ABGR2101010` (R in the low 10 bits) |

The bridge allocates its GBM buffers as `DRM_FORMAT_XRGB8888` (SDR) and
`DRM_FORMAT_ABGR2101010` (HDR), and reports the HAL code that makes the
producer's byte order match: **5** for SDR and **43** for HDR. For HDR this
means the producer writes an R-low 10:10:10:2 word, so GStreamer receives the
mapped BO as `BGR10A2_LE`; SDR is fed as `BGRA`. This is the only combination
that preserves colour order end-to-end with the unmodified Anland producers
(HAL 43 is also the only HDR format they accept).

## Embedded display_daemon

`anland-re` does not require a separately launched `display_daemon`. On startup
it probes `--sock` with a Unix `connect()`:

* a live daemon there is used as-is;
* otherwise `anland-re` starts the vendored daemon in-process, binding the same
  path, and its Consumer side connects to it.

The compositor backend therefore keeps connecting to the usual socket path, and
one `anland-re` process is enough for both roles. Pass a different `--sock` if
another daemon owns the default path.

## TCP settings protocol

```
ALR1 HELLO  [client=<name>]              -> ALR1 OK protocol=1 bridge=anland-re
ALR1 STATUS                             -> ALR1 OK width=… height=… codec=h264|hevc hdr=0|1
                                                    fps=… bitrate=… frames=… dropped=…
                                                    clients=… uptime=…
ALR1 SET resolution=auto|WxH hdr=0|1 codec=h264|hevc bitrate=<kbps> fps=<n>
ALR1 SET foreground=off|focused|session [stops=a,b,c]
ALR1 TEST [hdr=0|1] [on=0|1]             -> switch (or leave) the built-in test pattern
ALR1 KEYFRAME                           -> force an IDR
ALR1 PING                               -> ALR1 OK pong=1
ALR1 DISCONNECT                         -> drop the active QUIC session
```

One or more requests per connection; lines are bounded to 1024 bytes and idle
connections are closed after 30 s. Errors are
`ALR1 ERR code=<code> msg=<text>` (spaces in the message are replaced with `_`).

## Design notes

* One capture thread owns the Anland v3 connection and drives the whole
  buffer/fence cycle: `select_dmabuf` → `refresh_done` (render fence) → map the
  linear BO → copy into a packed frame → GStreamer `appsrc`. A bounded
  encoder queue drops the oldest frame rather than blocking capture.
* The vendored library starts each connection in its "fallback" state and only
  becomes active once the daemon acknowledges the buffer handoff; the bridge
  mirrors that state through the library's fallback/exit-fallback callbacks so a
  frame without a render fence is never confused with "no buffer selected yet".
* All network callbacks (MsQuic worker threads) only enqueue work. HELLO is
  processed on a dedicated control worker so it may wait (bounded) for a
  pipeline reconfiguration; input is forwarded to Anland by a single worker
  thread to preserve ordering and tablet-sample atomicity.
* The reliable video stream is fed by its own bounded sender queue; reliable
  sends are tracked and non-key frames travel as QUIC datagrams fragmented to
  ≤1100 payload bytes. Datagram buffers are owned until MsQuic reports a final
  send state and are bounded, so a slow link cannot grow memory without limit.
* A new QUIC connection replaces the previous one. The bridge keeps only one
  active session.
* Foreground scheduling consumes Anland `OUTPUT_TYPE_SCHEDULING` events and
  writes the target PID (and its subtree when requested) to the cgroup v2
  `cgroup.procs`; on failure it falls back to `setpriority()` once per process
  and restores every promoted PID on focus loss, disconnect and shutdown.

## Security

TLS uses a self-signed certificate. Without `--cert/--key` a throwaway
certificate is generated at startup under `/tmp/anland-re.XXXXXX`; the Android
app does not validate it. This protocol is intended for trusted LANs or a
WireGuard/Tailscale link — do not expose the bridge directly to the internet.
Bare-UDP touch input is unauthenticated but is accepted only from the IP
address of the connected QUIC peer. Every network input is bounds-checked.
