#include "hot_path.h"

void hot_path_initialize(HotPath *hot_path)
{
    *hot_path = (HotPath){0};
}

RuntimeStatus hot_path_register_graphics(HotPath *hot_path, const GraphicsHotPath *graphics)
{
    if (!hot_path || !graphics || (!graphics->submit && !graphics->present)) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    if (hot_path_get_graphics(hot_path)) {
        return RUNTIME_STATUS_ALREADY_EXISTS;
    }
    hot_path->graphics = *graphics;
    return RUNTIME_STATUS_OK;
}

RuntimeStatus hot_path_register_translation(HotPath *hot_path, const TranslationHotPath *translation)
{
    if (!hot_path || !translation || (!translation->execute && !translation->handle_exception)) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    if (hot_path_get_translation(hot_path)) {
        return RUNTIME_STATUS_ALREADY_EXISTS;
    }
    hot_path->translation = *translation;
    return RUNTIME_STATUS_OK;
}

RuntimeStatus hot_path_register_memory(HotPath *hot_path, const MemoryHotPath *memory)
{
    if (!hot_path || !memory || (!memory->allocate && !memory->release)) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    if (hot_path_get_memory(hot_path)) {
        return RUNTIME_STATUS_ALREADY_EXISTS;
    }
    hot_path->memory = *memory;
    return RUNTIME_STATUS_OK;
}

RuntimeStatus hot_path_register_synchronization(HotPath *hot_path,
                                                const SynchronizationHotPath *synchronization)
{
    if (!hot_path || !synchronization || (!synchronization->wait && !synchronization->wake)) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    if (hot_path_get_synchronization(hot_path)) {
        return RUNTIME_STATUS_ALREADY_EXISTS;
    }
    hot_path->synchronization = *synchronization;
    return RUNTIME_STATUS_OK;
}

const GraphicsHotPath *hot_path_get_graphics(const HotPath *hot_path)
{
    if (!hot_path || (!hot_path->graphics.submit && !hot_path->graphics.present)) {
        return NULL;
    }
    return &hot_path->graphics;
}

const TranslationHotPath *hot_path_get_translation(const HotPath *hot_path)
{
    if (!hot_path || (!hot_path->translation.execute && !hot_path->translation.handle_exception)) {
        return NULL;
    }
    return &hot_path->translation;
}

const MemoryHotPath *hot_path_get_memory(const HotPath *hot_path)
{
    if (!hot_path || (!hot_path->memory.allocate && !hot_path->memory.release)) {
        return NULL;
    }
    return &hot_path->memory;
}

const SynchronizationHotPath *hot_path_get_synchronization(const HotPath *hot_path)
{
    if (!hot_path || (!hot_path->synchronization.wait && !hot_path->synchronization.wake)) {
        return NULL;
    }
    return &hot_path->synchronization;
}
