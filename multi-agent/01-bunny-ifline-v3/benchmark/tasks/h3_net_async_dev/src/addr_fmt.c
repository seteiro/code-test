#include "xnet_abi.h"

#include <stdio.h>

size_t xnet_addr_format(char *output, size_t capacity,
                        uint32_t address, uint16_t port)
{
    int written;
    if (output == NULL || capacity == 0) {
        return 0;
    }
    written = snprintf(output, capacity, "%u.%u.%u.%u:%u",
                       (unsigned)(address >> 24) & 255u,
                       (unsigned)(address >> 16) & 255u,
                       (unsigned)(address >> 8) & 255u,
                       (unsigned)address & 255u, (unsigned)port);
    if (written < 0) {
        output[0] = '\0';
        return 0;
    }
    return (size_t)written < capacity ? (size_t)written : capacity - 1;
}
