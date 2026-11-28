# Performance notes and experimental switches

These are opt-in experiments on top of the stable transport. Defaults keep the
previous behavior unless noted.

## GStreamer encoder (default since v0.2.8)

The bridge now encodes in-process:

```
appsrc → videoconvert → x264enc/x265enc → h264parse/h265parse → appsink
```

This removes the ffmpeg child process, two pipe copies and rawvideo framing.
IDR requests use GStreamer force-key-unit events, so requesting a keyframe no
longer restarts the encoder.

At startup the bridge logs a hardware capability matrix (`vaapi`, `nv`, `v4l2`)
in addition to the software `x264enc`/`x265enc` result. Hardware selection is
not automatic yet; this is the next step for zero-copy/hardware encode.

## Static-frame suppression (`ALR_SKIP_STATIC=1`)

For mostly-static desktops, the encoder can drop frames whose sampled content
has not changed. It always emits at least one frame every 500 ms and always
submits the next frame after a keyframe request.

```sh
ALR_SKIP_STATIC=1 anland-re --sock /run/display.sock
```

Trade-off: the hash is sampled (not a full content hash), so a very small
change can be delayed until the 500 ms keepalive frame. Disable with
`ALR_SKIP_STATIC=0` or by unsetting it.

## Congestion control (`ALR_CC=bbr`)

MsQuic defaults to CUBIC. BBR can be selected experimentally:

```sh
ALR_CC=bbr anland-re ...
```

The public header hides the BBR enum and the linked MsQuic build may not
contain BBR. The bridge therefore retries `ConfigurationOpen` with CUBIC if BBR
is rejected; check the startup log for `congestion control = ...` and any
fallback line.

## Planned/high-impact next experiments

- dmabuf → GStreamer `memory:DMABuf` with `glupload`/hardware encoder, removing
  the capture-thread memcpy.
- automatic hardware encoder selection with per-vendor property mapping.
- adaptive bitrate from MsQuic RTT/loss/decode feedback.
- optional QUIC-datagram touch transport (currently bare UDP remains the
  default per the original protocol requirement).
- dirty-region/damage encoding instead of sampled static-frame suppression.
