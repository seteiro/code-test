#include "xnet_abi.h"

#include <string.h>

int xnet_wire_receive(xnet_device *device, const void *input, size_t length,
                      uint64_t now_ms)
{
    xnet_frame_header header;
    const void *payload;
    xnet_block *completed = NULL;
    int decoded;
    int result;
    if (device == NULL || device->initialized == 0) {
        return XNET_ERR_STATE;
    }
    decoded = xnet_proto_decode(input, length, &header, &payload);
    if (decoded != XNET_OK) {
        return decoded;
    }
    result = xnet_frag_input(device->fragments, header.fragment_id,
                             header.offset, header.total_length,
                             (header.flags & 1u) != 0, payload,
                             header.payload_length, now_ms, &completed);
    if (result == XNET_FRAG_COMPLETE) {
        xnet_block_release(completed);
        return XNET_OK;
    }
    return result;
}
