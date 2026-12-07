#include <malloc.h>
#include <stdatomic.h>

#include "memory.h"

static _Atomic(MemoryCacheReclaimer) cache_reclaimer;

void memory_switch_set_cache_reclaimer(MemoryCacheReclaimer reclaim)
{
    atomic_store(&cache_reclaimer, reclaim);
}

void *memory_switch_allocate_backing(size_t alignment, size_t size)
{
    void *backing = memalign(alignment, size);
    if (backing)
        return backing;
    MemoryCacheReclaimer reclaim = atomic_load(&cache_reclaimer);
    if (!reclaim)
        return NULL;
    reclaim();
    return memalign(alignment, size);
}
