#include "xnet_abi.h"

#include <stdio.h>

size_t xnet_hex_dump(char *output, size_t capacity,
                     const void *data, size_t length)
{
    const unsigned char *bytes = data;
    size_t used = 0;
    size_t index;
    if (output == NULL || capacity == 0) {
        return 0;
    }
    output[0] = '\0';
    for (index = 0; index < length && used + 1 < capacity; ++index) {
        int written = snprintf(output + used, capacity - used,
                               "%02x%s", bytes[index],
                               index + 1 == length ? "" : " ");
        if (written < 0) {
            break;
        }
        used += (size_t)written;
        if (used >= capacity) {
            used = capacity - 1;
            break;
        }
    }
    return used;
}
