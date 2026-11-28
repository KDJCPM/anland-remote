/*
 * Shared value types used across the bridge components.
 */
#ifndef ALR_TYPES_H
#define ALR_TYPES_H

#include <cstdint>

namespace alr {

enum class Codec : uint32_t {
    H264 = 0,
    HEVC = 1,
};

inline const char* codec_name(Codec codec) {
    return codec == Codec::HEVC ? "hevc" : "h264";
}

/* Everything the capture -> encode pipeline needs for one configuration. */
struct PipelineConfig {
    uint32_t width = 1920;
    uint32_t height = 1080;
    uint32_t fps = 60;
    uint32_t bitrate_kbps = 12000;
    uint32_t refresh_mhz = 60000;
    bool hdr = false;
    Codec codec = Codec::H264;
    bool test_pattern = false;

    bool operator==(const PipelineConfig& o) const {
        return width == o.width && height == o.height && fps == o.fps &&
               bitrate_kbps == o.bitrate_kbps && refresh_mhz == o.refresh_mhz &&
               hdr == o.hdr && codec == o.codec && test_pattern == o.test_pattern;
    }
    bool operator!=(const PipelineConfig& o) const { return !(*this == o); }

    /* Only these fields require tearing down the Anland v3 consumer: the
     * daemon validates screen geometry and HDR storage format once per
     * connection, so a change means reconnect. */
    bool same_consumer_geometry(const PipelineConfig& o) const {
        return width == o.width && height == o.height && hdr == o.hdr &&
               refresh_mhz == o.refresh_mhz && test_pattern == o.test_pattern;
    }

    static constexpr uint32_t kDefaultWidth = 1920;
    static constexpr uint32_t kDefaultHeight = 1080;
    static constexpr uint32_t kDefaultFps = 60;
    static constexpr uint32_t kDefaultBitrateKbps = 12000;
    static constexpr uint32_t kDefaultRefreshMhz = 60000;
};

/* Anland v3 wire pixel formats (Android HAL values), not DRM fourccs.
 *
 * The producer maps these to DRM formats:
 *   1  HAL_PIXEL_FORMAT_RGBA_8888      -> DRM_FORMAT_ABGR8888 (memory R,G,B,A)
 *   2  HAL_PIXEL_FORMAT_RGBX_8888      -> DRM_FORMAT_XBGR8888 (memory R,G,B,X)
 *   5  HAL_PIXEL_FORMAT_BGRA_8888      -> DRM_FORMAT_ARGB8888 (memory B,G,R,A)
 *   43 HAL_PIXEL_FORMAT_RGBA_1010102   -> DRM_FORMAT_ABGR2101010 (R in low bits)
 *
 * We allocate our GBM buffers in DRM_FORMAT_XRGB8888 / XRGB2101010 (see
 * gbm_device.cpp), i.e. B in the low bits for 8-bit and for 10-bit. For SDR the
 * storage order of HAL 5 (B,G,R,A) matches XRGB8888's (B,G,R,X), so HAL 5 is
 * the only 8-bit variant that gives KWin/niri the correct colour order.
 * For HDR the only HDR format Anland producers accept is HAL 43, whose ABGR
 * storage puts R in the low 10 bits; the encoder therefore reads the mapped BO
 * with the ffmpeg `x2bgr10le` pack layout (R low) even though the BO was
 * requested as XRGB2101010. Both write and read agree on the bit layout the
 * producer actually uses; see capture_pipeline.cpp/encoder.cpp. */
constexpr uint32_t kAnlandFormatBgra8888 = 5;
constexpr uint32_t kAnlandFormatRgba1010102 = 43;

}  // namespace alr

#endif  // ALR_TYPES_H
