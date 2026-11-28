/*
 * Helpers for the packed ALR frame protocol (see common/anland_remote_protocol.h).
 */
#ifndef ALR_WIRE_H
#define ALR_WIRE_H

#include <cstddef>
#include <cstdint>
#include <vector>

#include "anland_remote_protocol.h"

namespace alr {

/* Serialize one `alr_frame_hdr` + payload into a contiguous buffer. */
std::vector<uint8_t> build_frame(uint16_t type, uint32_t flags, uint64_t seq,
                                 int64_t pts_us, const void* payload, size_t size);

/* Parse a frame header. Returns false when the buffer is too short or the
 * header is not a valid ALR frame header. On success `payload_size` is
 * validated against ALR_MAX_FRAME_PAYLOAD. */
bool parse_frame_header(const uint8_t* data, size_t size, struct alr_frame_hdr& hdr);

}  // namespace alr

#endif  // ALR_WIRE_H
