#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "protocol_codec_internal.h"

enum {
    WIRE_TICKS_PER_SECOND = 10000000,
    WIRE_NANOSECONDS_PER_TICK = 100
};

#define WIRE_UNIX_EPOCH_OFFSET_SECONDS UINT64_C(11644473600)

RuntimeStatus wire_attributes(WineBridgeBytes data, WireAttributes *out_attributes)
{
    *out_attributes = (WireAttributes){0};
    if (!data.size)
        return RUNTIME_STATUS_OK;
    if (data.size < sizeof(WireObjectAttributes))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    WireObjectAttributes *attributes = &out_attributes->value;
    memcpy(attributes, data.data, sizeof(*attributes));
    size_t remaining = data.size - sizeof(*attributes);
    if (attributes->name_len >= WIRE_OBJECT_NAME_LIMIT || (attributes->name_len & 1u) ||
        attributes->sd_len > remaining || attributes->name_len > remaining - attributes->sd_len)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    const unsigned char *name = (const unsigned char *)data.data + sizeof(*attributes) + attributes->sd_len;
    out_attributes->name = (WineBridgeBytes){name, attributes->name_len};
    size_t trailing = remaining - attributes->sd_len - attributes->name_len;
    size_t padding = (4u - ((attributes->name_len + attributes->sd_len) & 3u)) & 3u;
    if (trailing > padding)
        out_attributes->remaining = (WineBridgeBytes){name + attributes->name_len + padding, trailing - padding};
    else if (trailing && trailing != padding)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    return RUNTIME_STATUS_OK;
}

RuntimeStatus wire_utf16(WineBridgeBytes input, uint16_t **out_name, size_t *out_units)
{
    *out_name = NULL;
    *out_units = 0;
    if (input.size % sizeof(uint16_t))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    if (!input.size)
        return RUNTIME_STATUS_OK;
    uint16_t *name = malloc(input.size);
    if (!name)
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    memcpy(name, input.data, input.size);
    *out_name = name;
    *out_units = input.size / sizeof(uint16_t);
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus next_codepoint(const uint8_t **cursor, size_t *remaining, uint32_t *codepoint)
{
    enum {
        HIGH_SURROGATE = 0xd800,
        LOW_SURROGATE = 0xdc00,
        SURROGATE_END = 0xe000,
        SUPPLEMENTARY_START = 0x10000,
        SURROGATE_SHIFT = 10
    };
    uint16_t character;
    memcpy(&character, *cursor, sizeof(character));
    *cursor += sizeof(character);
    *remaining -= sizeof(character);
    *codepoint = character;
    if (character >= HIGH_SURROGATE && character < LOW_SURROGATE && *remaining) {
        uint16_t trail;
        memcpy(&trail, *cursor, sizeof(trail));
        if (trail >= LOW_SURROGATE && trail < SURROGATE_END) {
            *cursor += sizeof(trail);
            *remaining -= sizeof(trail);
            *codepoint = SUPPLEMENTARY_START + ((character - HIGH_SURROGATE) << SURROGATE_SHIFT) +
                         (trail - LOW_SURROGATE);
            return RUNTIME_STATUS_OK;
        }
    }
    return !character || (character >= HIGH_SURROGATE && character < SURROGATE_END) ?
           RUNTIME_STATUS_INVALID_ARGUMENT : RUNTIME_STATUS_OK;
}

static size_t encode_utf8(char *output, uint32_t codepoint)
{
    enum { UTF8_PAYLOAD_MASK = 0x3f, UTF8_CONTINUATION = 0x80, UTF8_PAYLOAD_BITS = 6 };
    size_t length = codepoint < 0x80 ? 1 : codepoint < 0x800 ? 2 : codepoint < 0x10000 ? 3 : 4;
    for (size_t index = length; index > 1; --index) {
        output[index - 1] = (char)(UTF8_CONTINUATION | (codepoint & UTF8_PAYLOAD_MASK));
        codepoint >>= UTF8_PAYLOAD_BITS;
    }
    static const uint8_t prefixes[] = {0, 0, 0xc0, 0xe0, 0xf0};
    output[0] = (char)(prefixes[length] | codepoint);
    return length;
}

RuntimeStatus wire_utf8(WineBridgeBytes input, char **out_name)
{
    *out_name = NULL;
    if (input.size % sizeof(uint16_t))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    if (!input.size)
        return RUNTIME_STATUS_OK;
    size_t units = input.size / sizeof(uint16_t);
    if (units > (SIZE_MAX - 1) / 3)
        return RUNTIME_STATUS_LIMIT_REACHED;
    char *name = malloc(units * 3 + 1);
    if (!name)
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    const uint8_t *cursor = input.data;
    size_t remaining = input.size;
    size_t written = 0;
    while (remaining) {
        uint32_t codepoint;
        RuntimeStatus status = next_codepoint(&cursor, &remaining, &codepoint);
        if (status != RUNTIME_STATUS_OK) {
            free(name);
            return status;
        }
        written += encode_utf8(name + written, codepoint);
    }
    name[written] = 0;
    *out_name = name;
    return RUNTIME_STATUS_OK;
}

RuntimeStatus wire_timeout(int64_t ticks, bool absolute, uint64_t *out_nanoseconds)
{
    if (ticks == WIRE_INFINITE) {
        *out_nanoseconds = UINT64_MAX;
        return RUNTIME_STATUS_OK;
    }
    uint64_t remaining = 0;
    if (!absolute && ticks <= 0) {
        remaining = UINT64_C(0) - (uint64_t)ticks;
    } else if (ticks < 0) {
#ifdef CARAFE_SWITCH_WINE_FRONTEND
        extern unsigned long long horizon_interrupt_time(void);
        uint64_t now = horizon_interrupt_time();
#else
        struct timespec monotonic;
        if (clock_gettime(CLOCK_MONOTONIC, &monotonic))
            return RUNTIME_STATUS_IO_ERROR;
        uint64_t now = (uint64_t)monotonic.tv_sec * WIRE_TICKS_PER_SECOND +
                       (uint64_t)monotonic.tv_nsec / WIRE_NANOSECONDS_PER_TICK;
#endif
        uint64_t deadline = UINT64_C(0) - (uint64_t)ticks;
        remaining = deadline > now ? deadline - now : 0;
    } else if (ticks > 0) {
        struct timespec realtime;
        if (clock_gettime(CLOCK_REALTIME, &realtime))
            return RUNTIME_STATUS_IO_ERROR;
        uint64_t now = ((uint64_t)realtime.tv_sec + WIRE_UNIX_EPOCH_OFFSET_SECONDS) * WIRE_TICKS_PER_SECOND +
                       (uint64_t)realtime.tv_nsec / WIRE_NANOSECONDS_PER_TICK;
        remaining = (uint64_t)ticks > now ? (uint64_t)ticks - now : 0;
    }
    *out_nanoseconds = remaining > (UINT64_MAX - 1) / WIRE_NANOSECONDS_PER_TICK ? UINT64_MAX - 1 :
                       remaining * WIRE_NANOSECONDS_PER_TICK;
    return RUNTIME_STATUS_OK;
}
