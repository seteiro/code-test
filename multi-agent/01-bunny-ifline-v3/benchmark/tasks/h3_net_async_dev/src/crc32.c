#include "xnet_abi.h"

uint32_t xnet_crc32(const void *data, size_t length)
{
    const unsigned char *bytes = data;
    uint32_t crc = UINT32_C(0xffffffff);
    size_t index;
    for (index = 0; index < length; ++index) {
        unsigned bit;
        crc ^= bytes[index];
        for (bit = 0; bit < 8; ++bit) {
            uint32_t mask = (uint32_t)-(int32_t)(crc & 1u);
            crc = (crc >> 1) ^ (UINT32_C(0xedb88320) & mask);
        }
    }
    return ~crc;
}
