// SPDX-License-Identifier: GPL-2.0
#include <stddef.h>
#include <stdint.h>
#include <string.h>

static int is_t3u_descriptor(const uint8_t *raw, size_t len)
{
    static const uint8_t t3u_id[] = {0x57, 0x23, 0x2d, 0x01};
    return len >= 18 && raw[0] == 18 && raw[1] == 1 && memcmp(raw + 8, t3u_id, 4) == 0;
}

static int is_current_t3u_configuration(const uint8_t *raw, size_t len, const uint8_t setup[8])
{
    // The Android side already claimed the interface in the one physical configuration.
    return is_t3u_descriptor(raw, len) && len >= 27 && raw[17] == 1 &&
        raw[18] >= 9 && raw[19] == 2 && raw[23] != 0 &&
        setup[0] == 0 && setup[1] == 9 && setup[2] == raw[23] &&
        !setup[3] && !setup[4] && !setup[5] && !setup[6] && !setup[7];
}

static size_t t3u_cached_descriptor(const uint8_t *raw, size_t len,
                                    const uint8_t setup[8], uint8_t *data, size_t capacity)
{
    if (!is_t3u_descriptor(raw, len) || setup[0] != 0x80 ||
        setup[1] != 6 || setup[4] || setup[5])
        return 0;

    const uint8_t *descriptor = raw;
    size_t size = 18;
    if (setup[3] == 2) { // USB_DT_CONFIG
        unsigned index = setup[2];
        for (size_t offset = 18;;) {
            if (offset + 9 > len || raw[offset] < 9 || raw[offset + 1] != 2)
                return 0;
            size = raw[offset + 2] | ((unsigned)raw[offset + 3] << 8);
            if (size < raw[offset] || size > len - offset)
                return 0;
            if (index == 0) {
                descriptor = raw + offset;
                break;
            }
            --index;
            offset += size;
        }
    } else if (setup[3] != 1 || setup[2] != 0) { // USB_DT_DEVICE
        return 0;
    }

    size_t requested = setup[6] | ((unsigned)setup[7] << 8);
    if (size > requested)
        size = requested;
    if (size > capacity)
        size = capacity;
    memcpy(data, descriptor, size);
    return size;
}
