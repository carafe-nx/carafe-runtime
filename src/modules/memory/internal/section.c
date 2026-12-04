#include <stdlib.h>

#include "memory_internal.h"

RuntimeStatus memory_register_section_backing(RuntimeContext *runtime,
                                              const MemorySectionBackingOps *operations, void *context)
{
    if (!runtime || !operations || !operations->acquire || !operations->release ||
        !operations->map || !operations->unmap)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    memory_lock();
    RuntimeMemoryState *state = memory_find_state_locked(runtime);
    RuntimeStatus status = RUNTIME_STATUS_NOT_FOUND;
    if (state) {
        status = RUNTIME_STATUS_ALREADY_EXISTS;
        if (!state->file_operations.acquire) {
            state->file_operations = *operations;
            state->file_context = context;
            status = RUNTIME_STATUS_OK;
        }
    }
    memory_unlock();
    return status;
}

static RuntimeStatus create_section(RuntimeContext *runtime, GuestProcess *process, ServerHandle file,
                                    size_t size, MemoryProtection maximum_protection, SectionObject **out_section)
{
    const MemoryProtection allowed = MEMORY_PROTECTION_READ | MEMORY_PROTECTION_WRITE | MEMORY_PROTECTION_EXECUTE;
    size_t rounded_size;
    if (!runtime || !out_section || !memory_round_size(size, &rounded_size) || (maximum_protection & ~allowed))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    *out_section = NULL;
    SectionObject *section = calloc(1, sizeof(*section));
    if (!section)
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    section->references = 1;
    section->size = rounded_size;
    section->maximum_protection = maximum_protection;
    section->file_backed = file != SERVER_HANDLE_INVALID;

    memory_lock();
    RuntimeMemoryState *state = memory_find_state_locked(runtime);
    RuntimeStatus status = state ? RUNTIME_STATUS_OK : RUNTIME_STATUS_NOT_FOUND;
    if (state && section->file_backed) {
        status = state->file_operations.acquire
            ? state->file_operations.acquire(state->file_context, process, file, size, maximum_protection,
                                             &section->file)
            : RUNTIME_STATUS_NOT_SUPPORTED;
    }
    if (status == RUNTIME_STATUS_OK) {
        section->state = state;
        ++state->sections;
        *out_section = section;
    }
    memory_unlock();
    if (status != RUNTIME_STATUS_OK)
        free(section);
    return status;
}

RuntimeStatus memory_section_create(RuntimeContext *runtime, size_t size, MemoryProtection maximum_protection,
                                    SectionObject **out_section)
{
    return create_section(runtime, NULL, SERVER_HANDLE_INVALID, size, maximum_protection, out_section);
}

RuntimeStatus memory_section_create_file(RuntimeContext *runtime, GuestProcess *process, ServerHandle file,
                                         size_t size, MemoryProtection maximum_protection,
                                         SectionObject **out_section)
{
    if (file == SERVER_HANDLE_INVALID)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    return create_section(runtime, process, file, size, maximum_protection, out_section);
}

static RuntimeStatus retain_section(SectionObject *section)
{
    if (section->references == SIZE_MAX)
        return RUNTIME_STATUS_LIMIT_REACHED;
    ++section->references;
    return RUNTIME_STATUS_OK;
}

RuntimeStatus memory_section_retain(SectionObject *section)
{
    if (!section)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    memory_lock();
    RuntimeStatus status = retain_section(section);
    memory_unlock();
    return status;
}

RuntimeStatus memory_section_release_locked(SectionObject *section)
{
    if (section->references > 1) {
        --section->references;
        return RUNTIME_STATUS_OK;
    }
    RuntimeMemoryState *state = section->state;
    if (section->file_backed) {
        state->file_operations.release(state->file_context, section->file);
    } else if (section->backing_ready || section->anonymous.needs_cleanup) {
        RuntimeStatus status = memory_platform_backing_destroy(section);
        if (status != RUNTIME_STATUS_OK)
            return status;
    }
    --state->sections;
    free(section);
    return RUNTIME_STATUS_OK;
}

RuntimeStatus memory_section_release(SectionObject *section)
{
    if (!section)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    memory_lock();
    RuntimeStatus status = memory_section_release_locked(section);
    memory_unlock();
    return status;
}

static RuntimeStatus map_anonymous_alias(MemoryAllocationRegion *region, size_t offset, MemoryProtection protection)
{
    SectionObject *section = region->section;
    if (protection == MEMORY_PROTECTION_NONE)
        return RUNTIME_STATUS_OK;
    if (section->anonymous.needs_cleanup) {
        RuntimeStatus status = memory_platform_backing_destroy(section);
        if (status != RUNTIME_STATUS_OK)
            return status;
    }
#ifdef __SWITCH__
    if (protection != (MEMORY_PROTECTION_READ | MEMORY_PROTECTION_WRITE))
        return RUNTIME_STATUS_NOT_SUPPORTED;
#endif
    bool new_backing = !section->backing_ready;
    if (new_backing) {
        RuntimeStatus status = memory_platform_backing_create(section);
        if (status != RUNTIME_STATUS_OK)
            return status;
        section->backing_ready = true;
    }
    RuntimeStatus status = memory_platform_alias_map(region, offset, protection);
    if (status != RUNTIME_STATUS_OK && new_backing) {
        RuntimeStatus cleanup = memory_platform_backing_destroy(section);
        if (cleanup == RUNTIME_STATUS_OK)
            section->backing_ready = false;
        memory_report_cleanup(cleanup);
    }
    return status;
}

static RuntimeStatus map_alias(MemoryAllocationRegion *region, size_t offset, MemoryProtection protection)
{
    SectionObject *section = region->section;
    if (!section->file_backed)
        return map_anonymous_alias(region, offset, protection);
    RuntimeMemoryState *state = section->state;
    return state->file_operations.map(state->file_context, section->file, region->view.address,
                                      offset, region->view.size, protection, &region->alias);
}

static RuntimeStatus unmap_alias(MemoryAllocationRegion *region)
{
    SectionObject *section = region->section;
    if (!section->file_backed)
        return memory_platform_alias_unmap(region);
    RuntimeMemoryState *state = section->state;
    return state->file_operations.unmap(state->file_context, section->file, region->alias,
                                        region->view.address, region->view.size);
}

RuntimeStatus memory_section_detach(MemoryAllocationRegion *region)
{
    if (region->alias_mapped) {
        RuntimeStatus status = unmap_alias(region);
        if (status != RUNTIME_STATUS_OK)
            return status;
        region->alias_mapped = false;
    }
    RuntimeStatus status = memory_section_release_locked(region->section);
    if (status == RUNTIME_STATUS_OK)
        region->section = NULL;
    return status;
}

static RuntimeStatus map_view(GuestMemoryContext *context, SectionObject *section,
                              const MemoryPlacement *placement, size_t offset, size_t size,
                              MemoryProtection protection, MemoryView *out_view)
{
    MemoryAllocationRegion *region;
    RuntimeStatus status = memory_claim_region(context, placement, 0, size, &region);
    if (status != RUNTIME_STATUS_OK)
        return status;
    status = retain_section(section);
    if (status == RUNTIME_STATUS_OK) {
        region->section_view = true;
        region->section = section;
        status = map_alias(region, offset, protection);
    }
    if (status != RUNTIME_STATUS_OK) {
        memory_report_cleanup(memory_drop_region(region));
        return status;
    }
    region->alias_mapped = section->file_backed || protection != MEMORY_PROTECTION_NONE;
    *out_view = region->view;
    return RUNTIME_STATUS_OK;
}

RuntimeStatus memory_section_map(GuestMemoryContext *context, SectionObject *section,
                                 const MemoryPlacement *placement, size_t offset, size_t size,
                                 MemoryProtection protection, MemoryView *out_view)
{
    if (!context || !section || !placement || !out_view || context->state != section->state ||
        !memory_valid_protection(protection) || offset % MEMORY_PAGE_SIZE || offset >= section->size)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    *out_view = (MemoryView){0};
    if (protection & ~section->maximum_protection)
        return RUNTIME_STATUS_PERMISSION_DENIED;
    if (!size)
        size = section->size - offset;
    if (!memory_round_size(size, &size) || size > section->size - offset)
        return RUNTIME_STATUS_INVALID_ARGUMENT;

    memory_lock();
    RuntimeStatus status = map_view(context, section, placement, offset, size, protection, out_view);
    memory_unlock();
    return status;
}

RuntimeStatus memory_section_unmap(GuestMemoryContext *context, uint64_t address)
{
    if (!context || !address)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    memory_lock();
    MemoryAllocationRegion *region = memory_find_region(context, address);
    RuntimeStatus status = region && region->section_view && !context->exiting
        ? memory_drop_region(region) : RUNTIME_STATUS_NOT_FOUND;
    memory_unlock();
    return status;
}
