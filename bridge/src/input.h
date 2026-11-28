/*
 * Imported input batches.
 *
 * Touch/pointer/tablet records arrive over bare UDP, keyboard/text/clipboard
 * records over the QUIC keyboard stream. Both are converted into the vendored
 * Anland v3 `struct InputEvent` layout and forwarded by a single worker thread
 * so that ordering between streams and the atomicity of a tablet sample packet
 * are preserved and the network callbacks never block on the daemon socket.
 */
#ifndef ALR_INPUT_H
#define ALR_INPUT_H

#include <cstdint>
#include <vector>

#include "common/protocol.h"  // vendored Anland v3: struct InputEvent

namespace alr {

struct InputBatch {
    std::vector<struct InputEvent> events;
    /* Only the last event may carry a payload (text / clipboard). */
    std::vector<uint8_t> payload;
    bool has_payload = false;

    void clear() {
        events.clear();
        payload.clear();
        has_payload = false;
    }
};

}  // namespace alr

#endif  // ALR_INPUT_H
