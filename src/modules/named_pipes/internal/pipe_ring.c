#include "named_pipes_internal.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>

static size_t message_bitmap_size(uint32_t capacity)
{
    return (capacity + CHAR_BIT - 1) / CHAR_BIT;
}

bool pipe_ring_initialize(PipeRing *ring, uint32_t capacity, bool message_type)
{
    if (!capacity) {
        return true;
    }

    size_t bitmap_size = message_type ? message_bitmap_size(capacity) : 0;
    ring->storage = malloc(capacity + bitmap_size);
    if (!ring->storage) {
        return false;
    }
    ring->capacity = capacity;
    if (bitmap_size) {
        ring->message_ends = ring->storage + capacity;
        memset(ring->message_ends, 0, bitmap_size);
    }
    return true;
}

void pipe_ring_destroy(PipeRing *ring)
{
    free(ring->storage);
}

void pipe_ring_reset(PipeRing *ring)
{
    ring->head = 0;
    ring->used = 0;
    ring->messages = 0;
    if (ring->message_ends) {
        memset(ring->message_ends, 0, message_bitmap_size(ring->capacity));
    }
}

uint32_t pipe_ring_space(const PipeRing *ring)
{
    return ring->capacity - ring->used;
}

static uint32_t ring_position(const PipeRing *ring, uint32_t offset)
{
    uint32_t position = ring->head + offset;
    return position >= ring->capacity ? position - ring->capacity : position;
}

static unsigned char message_bit(uint32_t position)
{
    return (unsigned char)(1u << (position % CHAR_BIT));
}

uint32_t pipe_ring_message_length(const PipeRing *ring, uint32_t limit)
{
    if (!ring->messages) {
        return 0;
    }
    uint32_t count = limit < ring->used ? limit : ring->used;
    for (uint32_t offset = 0; offset < count; ++offset) {
        uint32_t position = ring_position(ring, offset);
        if (ring->message_ends[position / CHAR_BIT] & message_bit(position)) {
            return offset + 1;
        }
    }
    return 0;
}

uint32_t pipe_ring_peek(const PipeRing *ring, void *buffer, size_t size)
{
    uint32_t count = size < ring->used ? (uint32_t)size : ring->used;
    if (count) {
        uint32_t before_wrap = ring->capacity - ring->head;
        uint32_t first = count < before_wrap ? count : before_wrap;
        memcpy(buffer, ring->storage + ring->head, first);
        memcpy((unsigned char *)buffer + first, ring->storage, count - first);
    }
    return count;
}

static void consume_message_ends(PipeRing *ring, uint32_t count)
{
    uint32_t remaining = count;
    while (remaining && ring->messages) {
        uint32_t position = ring_position(ring, count - remaining);
        uint32_t bitmap_index = position / CHAR_BIT;
        uint32_t bit_offset = position % CHAR_BIT;
        uint32_t span = CHAR_BIT - bit_offset;
        if (span > ring->capacity - position) {
            span = ring->capacity - position;
        }
        if (span > remaining) {
            span = remaining;
        }
        unsigned char mask = (unsigned char)(((1u << span) - 1u) << bit_offset);
        unsigned char ends = ring->message_ends[bitmap_index] & mask;
        ring->message_ends[bitmap_index] &= (unsigned char)~mask;
        while (ends) {
            ends &= (unsigned char)(ends - 1u);
            --ring->messages;
        }
        remaining -= span;
    }
}

uint32_t pipe_ring_read(PipeRing *ring, void *buffer, size_t size)
{
    uint32_t count = pipe_ring_peek(ring, buffer, size);
    if (count) {
        consume_message_ends(ring, count);
        ring->head = ring_position(ring, count);
        ring->used -= count;
    }
    return count;
}

uint32_t pipe_ring_write(PipeRing *ring, const void *buffer, size_t size)
{
    uint32_t space = pipe_ring_space(ring);
    uint32_t count = size < space ? (uint32_t)size : space;
    if (count) {
        uint32_t tail = ring_position(ring, ring->used);
        uint32_t before_wrap = ring->capacity - tail;
        uint32_t first = count < before_wrap ? count : before_wrap;
        memcpy(ring->storage + tail, buffer, first);
        memcpy(ring->storage, (const unsigned char *)buffer + first, count - first);
        if (ring->message_ends) {
            uint32_t last = ring_position(ring, ring->used + count - 1);
            ring->message_ends[last / CHAR_BIT] |= message_bit(last);
            ++ring->messages;
        }
        ring->used += count;
    }
    return count;
}
