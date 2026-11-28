#include "wire.h"

#include <cstring>

namespace alr {

std::vector<uint8_t> build_frame(uint16_t type, uint32_t flags, uint64_t seq,
                                 int64_t pts_us, const void* payload, size_t size) {
    std::vector<uint8_t> out(sizeof(struct alr_frame_hdr) + size);
    struct alr_frame_hdr hdr;
    std::memset(&hdr, 0, sizeof(hdr));
    hdr.magic = ALR_FRAME_MAGIC;
    hdr.version = static_cast<uint16_t>(ALR_PROTOCOL_VERSION);
    hdr.type = type;
    hdr.flags = flags;
    hdr.size = static_cast<uint32_t>(size);
    hdr.seq = seq;
    hdr.pts_us = pts_us;
    std::memcpy(out.data(), &hdr, sizeof(hdr));
    if (size != 0 && payload != nullptr)
        std::memcpy(out.data() + sizeof(hdr), payload, size);
    return out;
}

bool parse_frame_header(const uint8_t* data, size_t size, struct alr_frame_hdr& hdr) {
    if (data == nullptr || size < sizeof(struct alr_frame_hdr)) return false;
    std::memcpy(&hdr, data, sizeof(hdr));
    if (hdr.magic != ALR_FRAME_MAGIC) return false;
    if (hdr.version != ALR_PROTOCOL_VERSION) return false;
    if (hdr.size > ALR_MAX_FRAME_PAYLOAD) return false;
    return true;
}

}  // namespace alr
