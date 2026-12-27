#include "xnet_abi.h"

#include <string.h>

#define XNET_FRAME_MAGIC UINT32_C(0x584e5603)
#define XNET_FRAME_VERSION 1u
#define XNET_FINAL_FLAG 1u

static void put_u32(unsigned char *output, uint32_t value)
{
    output[0] = (unsigned char)(value >> 24);
    output[1] = (unsigned char)(value >> 16);
    output[2] = (unsigned char)(value >> 8);
    output[3] = (unsigned char)value;
}

static uint32_t get_u32(const unsigned char *input)
{
    return ((uint32_t)input[0] << 24) | ((uint32_t)input[1] << 16) |
           ((uint32_t)input[2] << 8) | (uint32_t)input[3];
}

int xnet_proto_encode(const xnet_frame_header *header,
                      const void *payload, void *output, size_t capacity,
                      size_t *output_length)
{
    unsigned char *bytes = output;
    size_t needed;
    if (output_length != NULL) {
        *output_length = 0;
    }
    if (header == NULL || output == NULL || output_length == NULL ||
        header->version != XNET_FRAME_VERSION ||
        header->header_bytes != XNET_FRAME_HEADER_SIZE ||
        header->total_length == 0 || header->total_length > XNET_MAX_REASSEMBLED ||
        header->payload_length > XNET_MAX_FRAGMENT ||
        header->offset > header->total_length ||
        header->payload_length > header->total_length - header->offset) {
        return XNET_ERR_ARGUMENT;
    }
    needed = XNET_FRAME_HEADER_SIZE + header->payload_length;
    if (capacity < needed) {
        return XNET_ERR_CAPACITY;
    }
    memset(bytes, 0, needed);
    put_u32(bytes, XNET_FRAME_MAGIC);
    bytes[4] = XNET_FRAME_VERSION;
    bytes[5] = header->flags & XNET_FINAL_FLAG;
    bytes[6] = (unsigned char)(XNET_FRAME_HEADER_SIZE >> 8);
    bytes[7] = (unsigned char)XNET_FRAME_HEADER_SIZE;
    put_u32(bytes + 8, header->fragment_id);
    put_u32(bytes + 12, header->offset);
    put_u32(bytes + 16, header->total_length);
    put_u32(bytes + 20, header->payload_length);
    if (header->payload_length != 0) {
        memcpy(bytes + XNET_FRAME_HEADER_SIZE, payload, header->payload_length);
    }
    put_u32(bytes + 24, xnet_crc32(bytes, 24) ^
                       xnet_crc32(bytes + XNET_FRAME_HEADER_SIZE,
                                  header->payload_length));
    *output_length = needed;
    return XNET_OK;
}

int xnet_proto_decode(const void *input, size_t input_length,
                      xnet_frame_header *header, const void **payload)
{
    const unsigned char *bytes = input;
    uint32_t stored_checksum;
    uint32_t actual_checksum;
    if (payload != NULL) {
        *payload = NULL;
    }
    if (input == NULL || header == NULL || payload == NULL ||
        input_length < XNET_FRAME_HEADER_SIZE) {
        return XNET_ERR_MALFORMED;
    }
    header->magic = get_u32(bytes);
    header->version = bytes[4];
    header->flags = bytes[5];
    header->header_bytes = (uint16_t)(((uint16_t)bytes[6] << 8) | bytes[7]);
    header->fragment_id = get_u32(bytes + 8);
    header->offset = get_u32(bytes + 12);
    header->total_length = get_u32(bytes + 16);
    header->payload_length = get_u32(bytes + 20);
    stored_checksum = get_u32(bytes + 24);
    if (header->magic != XNET_FRAME_MAGIC ||
        header->version != XNET_FRAME_VERSION ||
        header->header_bytes != XNET_FRAME_HEADER_SIZE ||
        (header->flags & (unsigned char)~XNET_FINAL_FLAG) != 0 ||
        header->total_length == 0 || header->total_length > XNET_MAX_REASSEMBLED ||
        header->payload_length > XNET_MAX_FRAGMENT ||
        input_length != XNET_FRAME_HEADER_SIZE + header->payload_length ||
        header->offset > header->total_length ||
        header->payload_length > header->total_length - header->offset) {
        return XNET_ERR_MALFORMED;
    }
    *payload = bytes + XNET_FRAME_HEADER_SIZE;
    actual_checksum = xnet_crc32(bytes, 24) ^
                      xnet_crc32(*payload, header->payload_length);
    header->checksum = stored_checksum;
    if (actual_checksum != stored_checksum) {
        return XNET_ERR_CHECKSUM;
    }
    return XNET_OK;
}
