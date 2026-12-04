#include "memory_internal.h"

bool memory_heap_can_charge(const RuntimeMemoryState *state, size_t size)
{
    return size <= SIZE_MAX - state->heap.backing_bytes;
}

void memory_heap_charge(RuntimeMemoryState *state, size_t size)
{
    state->heap.backing_bytes += size;
    if (state->heap.backing_bytes > state->heap.peak_backing_bytes)
        state->heap.peak_backing_bytes = state->heap.backing_bytes;
}

void memory_heap_uncharge(RuntimeMemoryState *state, size_t size)
{
    state->heap.backing_bytes -= size;
}

RuntimeStatus memory_native_heap_stats(RuntimeContext *runtime, MemoryNativeHeapStats *out_stats)
{
    if (!runtime || !out_stats)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    memory_lock();
    RuntimeMemoryState *state = memory_find_state_locked(runtime);
    if (state)
        *out_stats = state->heap;
    memory_unlock();
    return state ? RUNTIME_STATUS_OK : RUNTIME_STATUS_NOT_FOUND;
}
