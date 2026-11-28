#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "anland_remote_protocol.h"

int main(void)
{
    assert(sizeof(struct alr_frame_hdr) == 32);
    assert(sizeof(struct alr_input_event) == 20);
    assert(sizeof(struct alr_input_packet) == 16);
    assert(sizeof(struct alr_datagram_hdr) == 32);
    assert(sizeof(struct alr_hello_req) == 48);
    assert(sizeof(struct alr_hello_resp) == 96);
    assert(sizeof(struct alr_video_config) == 32);
    assert(sizeof(struct alr_hdr_metadata) == 32);
    assert(sizeof(struct alr_key_event) == 16);
    assert(sizeof(struct alr_status) == 48);
    assert(sizeof(struct alr_consumer_var) == 8);

    struct alr_frame_hdr h;
    memset(&h, 0, sizeof(h));
    h.magic = ALR_FRAME_MAGIC;
    h.version = ALR_PROTOCOL_VERSION;
    h.type = ALR_MSG_KEYFRAME_REQ;
    h.size = 0;
    assert(alr_get_u32(&h.magic) == ALR_FRAME_MAGIC);
    assert(alr_get_u16(&h.version) == ALR_PROTOCOL_VERSION);
    assert(alr_get_u16(&h.type) == ALR_MSG_KEYFRAME_REQ);

    assert(ALR_DGRAM_MAX_PAYLOAD + sizeof(struct alr_datagram_hdr) <= 1200);

    puts("protocol tests passed");
    return 0;
}
