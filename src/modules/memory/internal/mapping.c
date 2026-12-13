#ifndef __SWITCH__
#define _GNU_SOURCE
#endif

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#ifndef __SWITCH__
#include <sys/mman.h>
#endif

#include "memory_internal.h"

enum { MAPPING_NAME_MAX_UNITS = UINT16_MAX / sizeof(uint16_t), BITS_PER_BYTE = 8 };

struct MemoryMappedSection {
    MemoryMappedSection *next;
    RuntimeMemoryState *state;
    MemoryMappingInfo info;
    MemoryMappingName name;
    size_t references;
    uint8_t *committed;
    uint8_t *version;
    void *server_view;
    MemoryMappedSection *shared_image;
#ifdef __SWITCH__
    MemorySwitchSection *shared;
#endif
    uint16_t names[];
};

struct MemoryMappedView {
    MemoryMappedView *next;
    MemoryMappedSection *mapping;
    uint64_t base;
    uint64_t size;
    uint64_t offset;
};

static bool valid_name(MemoryMappingName name)
{
    return name.units <= MAPPING_NAME_MAX_UNITS && (!name.units || name.text);
}

static uint16_t fold_name_character(uint16_t character)
{
    return character >= 'a' && character <= 'z' ? (uint16_t)(character - 'a' + 'A') : character;
}

static bool same_mapping_name(MemoryMappingName left, MemoryMappingName right, bool case_insensitive)
{
    if (!left.units || left.units != right.units)
        return false;
    if (!case_insensitive)
        return !memcmp(left.text, right.text, left.units * sizeof(*left.text));
    for (size_t index = 0; index < left.units; ++index)
        if (fold_name_character(left.text[index]) != fold_name_character(right.text[index]))
            return false;
    return true;
}

static MemoryMappedSection *find_mapping(RuntimeMemoryState *state, MemoryMappingName name, bool case_insensitive)
{
    for (MemoryMappedSection *mapping = state->mappings; name.units && mapping; mapping = mapping->next)
        if (same_mapping_name(name, mapping->name, case_insensitive))
            return mapping;
    return NULL;
}

static bool retain_mapping(MemoryMappedSection *mapping)
{
    if (mapping->references == SIZE_MAX)
        return false;
    ++mapping->references;
    return true;
}

static void release_mapping(MemoryMappedSection *mapping)
{
    if (--mapping->references)
        return;
    MemoryMappedSection **slot = &mapping->state->mappings;
    while (*slot != mapping)
        slot = &(*slot)->next;
    *slot = mapping->next;
#ifdef __SWITCH__
    memory_switch_section_destroy(mapping->state, mapping->shared);
#else
    if (mapping->server_view && munmap(mapping->server_view, (size_t)mapping->info.size))
        memory_report_cleanup(RUNTIME_STATUS_IO_ERROR);
#endif
    if (mapping->info.descriptor >= 0 && close(mapping->info.descriptor))
        memory_report_cleanup(RUNTIME_STATUS_IO_ERROR);
    if (mapping->shared_image)
        release_mapping(mapping->shared_image);
    free(mapping->committed);
    free(mapping->version);
    free(mapping);
}

RuntimeStatus memory_mapping_retain(MemoryMappedSection *mapping)
{
    if (!mapping)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    memory_lock();
    bool retained = retain_mapping(mapping);
    memory_unlock();
    return retained ? RUNTIME_STATUS_OK : RUNTIME_STATUS_LIMIT_REACHED;
}

RuntimeStatus memory_mapping_retain_shared(MemoryMappedSection *mapping, MemoryMappedSection **out_shared)
{
    if (!mapping || !out_shared)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    *out_shared = NULL;
    memory_lock();
    RuntimeStatus status = RUNTIME_STATUS_NOT_FOUND;
    if (mapping->shared_image) {
        status = retain_mapping(mapping->shared_image) ? RUNTIME_STATUS_OK : RUNTIME_STATUS_LIMIT_REACHED;
        if (status == RUNTIME_STATUS_OK)
            *out_shared = mapping->shared_image;
    }
    memory_unlock();
    return status;
}

void memory_mapping_release(MemoryMappedSection *mapping)
{
    if (mapping) {
        memory_lock();
        release_mapping(mapping);
        memory_unlock();
    }
}

static RuntimeStatus mapping_flags(const MemoryMappingCreate *request, uint32_t *out_flags)
{
    const uint32_t modifiers = MEMORY_SEC_NOCACHE | MEMORY_SEC_WRITECOMBINE | MEMORY_SEC_LARGE_PAGES;
    const uint32_t type = request->flags & ~modifiers;
    const bool file_backed = request->descriptor >= 0;
    if (type == MEMORY_SEC_IMAGE || type == (MEMORY_SEC_IMAGE | MEMORY_SEC_NOCACHE)) {
        if (!file_backed || (request->flags & (MEMORY_SEC_LARGE_PAGES | MEMORY_SEC_WRITECOMBINE)))
            return RUNTIME_STATUS_INVALID_ARGUMENT;
    } else if (type != MEMORY_SEC_COMMIT && type != MEMORY_SEC_RESERVE && type != MEMORY_SEC_FILE) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    } else if ((!file_backed && type == MEMORY_SEC_FILE) ||
               ((file_backed || type == MEMORY_SEC_RESERVE) && (request->flags & MEMORY_SEC_LARGE_PAGES))) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    if (request->flags & MEMORY_SEC_LARGE_PAGES)
        return RUNTIME_STATUS_NOT_SUPPORTED;
    *out_flags = file_backed ? MEMORY_SEC_FILE | (request->flags &
        (MEMORY_SEC_IMAGE | MEMORY_SEC_NOCACHE | MEMORY_SEC_WRITECOMBINE)) : request->flags;
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus descriptor_status(int error)
{
    if (error == ENOMEM)
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    if (error == EMFILE || error == ENFILE)
        return RUNTIME_STATUS_LIMIT_REACHED;
    if (error == EACCES || error == EPERM || error == EBADF)
        return RUNTIME_STATUS_PERMISSION_DENIED;
    return RUNTIME_STATUS_IO_ERROR;
}

static bool round_mapping_size(uint64_t size, uint64_t *rounded)
{
    if (!size || size > (uint64_t)INT64_MAX - (MEMORY_PAGE_SIZE - 1))
        return false;
    *rounded = (size + MEMORY_PAGE_SIZE - 1) & ~(MEMORY_PAGE_SIZE - 1);
    return true;
}

static int create_memory_descriptor(uint64_t size);

static MemoryMappedSection *find_shared_image_mapping(RuntimeMemoryState *state, int descriptor)
{
#ifndef __SWITCH__
    struct stat requested;
    if (fstat(descriptor, &requested) || !requested.st_ino)
        return NULL;
#endif
    for (MemoryMappedSection *candidate = state->mappings; candidate; candidate = candidate->next) {
        if (!(candidate->info.flags & MEMORY_SEC_IMAGE) || !candidate->shared_image ||
            candidate->info.descriptor < 0)
            continue;
#ifdef __SWITCH__
        if (memory_switch_same_descriptor(descriptor, candidate->info.descriptor))
            return candidate->shared_image;
#else
        struct stat existing;
        if (!fstat(candidate->info.descriptor, &existing) &&
            requested.st_dev == existing.st_dev && requested.st_ino == existing.st_ino)
            return candidate->shared_image;
#endif
    }
    return NULL;
}

static RuntimeStatus copy_shared_slice(int source, int destination, const MemoryImageSharedSlice *slice,
                                       uint8_t *buffer)
{
    if (!slice->file_size)
        return RUNTIME_STATUS_OK;
    size_t file_size = slice->file_size;
    size_t remaining = file_size;
    uint64_t read_offset = slice->file_offset;
    while (remaining) {
        ssize_t count = pread(source, buffer + file_size - remaining, remaining, (off_t)read_offset);
        if (count < 0 && errno == EINTR)
            continue;
        if (count == 0 && remaining < 0x200) {
            file_size -= remaining;
            break;
        }
        if (count <= 0)
            return RUNTIME_STATUS_IO_ERROR;
        remaining -= (size_t)count;
        read_offset += (uint64_t)count;
    }
    size_t written = 0;
    while (written < file_size) {
        ssize_t count = pwrite(destination, buffer + written, file_size - written,
                               (off_t)(slice->shared_offset + written));
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0)
            return RUNTIME_STATUS_IO_ERROR;
        written += (size_t)count;
    }
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus create_shared_image_mapping(RuntimeMemoryState *state, int source_descriptor,
                                                 const MemoryImageSharedSections *shared,
                                                 MemoryMappedSection **out_shared)
{
    *out_shared = NULL;
    if (!shared->total_size)
        return RUNTIME_STATUS_OK;
    MemoryMappedSection *existing = find_shared_image_mapping(state, source_descriptor);
    if (existing) {
        if (!retain_mapping(existing))
            return RUNTIME_STATUS_LIMIT_REACHED;
        *out_shared = existing;
        return RUNTIME_STATUS_OK;
    }
    size_t max_file_size = 0;
    for (size_t index = 0; index < shared->count; ++index)
        if (shared->slices[index].file_size > max_file_size)
            max_file_size = shared->slices[index].file_size;
    uint8_t *buffer = max_file_size ? malloc(max_file_size) : NULL;
    if (max_file_size && !buffer)
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    MemoryMappedSection *shared_mapping = calloc(1, sizeof(*shared_mapping));
    if (!shared_mapping) {
        free(buffer);
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    }
    shared_mapping->state = state;
    shared_mapping->references = 1;
    shared_mapping->info = (MemoryMappingInfo){
        .size = shared->total_size,
        .flags = MEMORY_SEC_COMMIT,
        .descriptor = create_memory_descriptor(shared->total_size),
        .descriptor_access = MEMORY_MAPPING_READ_DATA | MEMORY_MAPPING_WRITE_DATA
    };
    RuntimeStatus status = shared_mapping->info.descriptor < 0 ? descriptor_status(errno) : RUNTIME_STATUS_OK;
    for (size_t index = 0; status == RUNTIME_STATUS_OK && index < shared->count; ++index)
        status = copy_shared_slice(source_descriptor, shared_mapping->info.descriptor,
                                   &shared->slices[index], buffer);
    free(buffer);
    if (status != RUNTIME_STATUS_OK) {
        if (shared_mapping->info.descriptor >= 0 && close(shared_mapping->info.descriptor))
            memory_report_cleanup(RUNTIME_STATUS_IO_ERROR);
        free(shared_mapping);
        return status;
    }
    shared_mapping->next = state->mappings;
    state->mappings = shared_mapping;
    *out_shared = shared_mapping;
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus initialize_mapping_file(const MemoryMappingCreate *request, MemoryMappedSection *mapping)
{
    MemoryMappingInfo *info = &mapping->info;
    struct stat status;
    if (fstat(request->descriptor, &status))
        return descriptor_status(errno);
    if (!S_ISREG(status.st_mode) || status.st_size < 0)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    if (info->flags & MEMORY_SEC_IMAGE) {
        MemoryImageSharedSections shared = {0};
        RuntimeStatus result = memory_image_read_version(request->descriptor, &info->image, &mapping->version,
                                                         &info->version_size, &shared);
        if (result == RUNTIME_STATUS_OK)
            result = create_shared_image_mapping(mapping->state, request->descriptor, &shared,
                                                 &mapping->shared_image);
        free(shared.slices);
        if (result != RUNTIME_STATUS_OK)
            return result;
        info->size = info->image.map_size;
        info->version_data = mapping->version;
    } else {
        info->size = request->size ? request->size : (uint64_t)status.st_size;
        uint64_t rounded;
        if (!round_mapping_size(info->size, &rounded))
            return RUNTIME_STATUS_INVALID_ARGUMENT;
        if (info->size > (uint64_t)status.st_size && ftruncate(request->descriptor, (off_t)info->size))
            return descriptor_status(errno);
    }
    return RUNTIME_STATUS_OK;
}

static int create_memory_descriptor(uint64_t size)
{
#ifdef __SWITCH__
    return memory_switch_mapping_descriptor(size);
#else
    int descriptor = memfd_create("carafe-section", MFD_CLOEXEC);
    if (descriptor >= 0 && ftruncate(descriptor, (off_t)size)) {
        int error = errno;
        if (close(descriptor))
            memory_report_cleanup(RUNTIME_STATUS_IO_ERROR);
        errno = error;
        return -1;
    }
    return descriptor;
#endif
}

static RuntimeStatus initialize_mapping(MemoryMappedSection *mapping, const MemoryMappingCreate *request)
{
    RuntimeStatus status = mapping_flags(request, &mapping->info.flags);
    if (status != RUNTIME_STATUS_OK)
        return status;
    mapping->info.descriptor_access = request->descriptor_access;
    if (request->descriptor >= 0) {
        status = initialize_mapping_file(request, mapping);
        if (status != RUNTIME_STATUS_OK)
            return status;
#ifdef __SWITCH__
        mapping->info.descriptor = dup(request->descriptor);
#else
        mapping->info.descriptor = fcntl(request->descriptor, F_DUPFD_CLOEXEC, 0);
#endif
    } else {
        if (!round_mapping_size(request->size, &mapping->info.size))
            return RUNTIME_STATUS_INVALID_ARGUMENT;
        if (mapping->info.flags & MEMORY_SEC_RESERVE) {
            uint64_t pages = mapping->info.size / MEMORY_PAGE_SIZE;
            mapping->committed = calloc((size_t)((pages + BITS_PER_BYTE - 1) / BITS_PER_BYTE), 1);
            if (!mapping->committed)
                return RUNTIME_STATUS_OUT_OF_MEMORY;
        }
        mapping->info.descriptor = create_memory_descriptor(mapping->info.size);
    }
    return mapping->info.descriptor < 0 ? descriptor_status(errno) : RUNTIME_STATUS_OK;
}

static MemoryMappingName copy_name(uint16_t *destination, MemoryMappingName source)
{
    if (!source.units)
        return (MemoryMappingName){0};
    memcpy(destination, source.text, source.units * sizeof(*destination));
    return (MemoryMappingName){destination, source.units};
}

RuntimeStatus memory_mapping_create(RuntimeContext *runtime, const MemoryMappingCreate *request,
                                    MemoryMappedSection **out_mapping)
{
    if (!runtime || !request || !out_mapping || request->descriptor < -1 ||
        !valid_name(request->name) || !valid_name(request->file_name))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    *out_mapping = NULL;
    memory_lock();
    RuntimeMemoryState *state = memory_find_state_locked(runtime);
    RuntimeStatus status = RUNTIME_STATUS_NOT_FOUND;
    if (state) {
        MemoryMappedSection *existing = find_mapping(state, request->name, request->case_insensitive);
        if (existing) {
            status = RUNTIME_STATUS_ALREADY_EXISTS;
            if (request->open_existing) {
                if (retain_mapping(existing))
                    *out_mapping = existing;
                else
                    status = RUNTIME_STATUS_LIMIT_REACHED;
            }
        } else {
            size_t name_bytes = (request->name.units + request->file_name.units) * sizeof(uint16_t);
            MemoryMappedSection *mapping = calloc(1, sizeof(*mapping) + name_bytes);
            if (mapping)
                mapping->state = state;
            status = mapping ? initialize_mapping(mapping, request) : RUNTIME_STATUS_OUT_OF_MEMORY;
            if (status == RUNTIME_STATUS_OK) {
                mapping->name = copy_name(mapping->names, request->name);
                mapping->info.file_name = copy_name(mapping->names + request->name.units, request->file_name);
                mapping->references = 1;
                mapping->next = state->mappings;
                state->mappings = mapping;
                *out_mapping = mapping;
            } else if (mapping) {
                if (mapping->shared_image)
                    release_mapping(mapping->shared_image);
                free(mapping->committed);
                free(mapping->version);
                free(mapping);
            }
        }
    }
    memory_unlock();
    return status;
}

RuntimeStatus memory_mapping_open(RuntimeContext *runtime, MemoryMappingName name, bool case_insensitive,
                                  MemoryMappedSection **out_mapping)
{
    if (!runtime || !out_mapping || !name.units || !valid_name(name))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    *out_mapping = NULL;
    memory_lock();
    RuntimeMemoryState *state = memory_find_state_locked(runtime);
    MemoryMappedSection *mapping = state ? find_mapping(state, name, case_insensitive) : NULL;
    RuntimeStatus status = RUNTIME_STATUS_NOT_FOUND;
    if (mapping) {
        status = retain_mapping(mapping) ? RUNTIME_STATUS_OK : RUNTIME_STATUS_LIMIT_REACHED;
        if (status == RUNTIME_STATUS_OK)
            *out_mapping = mapping;
    }
    memory_unlock();
    return status;
}

MemoryMappingInfo memory_mapping_info(const MemoryMappedSection *mapping)
{
    return mapping->info;
}

RuntimeStatus memory_mapping_server_view(MemoryMappedSection *mapping, void **out_data)
{
    if (!mapping || !out_data || mapping->info.flags != MEMORY_SEC_COMMIT || mapping->info.size > SIZE_MAX)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    memory_lock();
    RuntimeStatus status = RUNTIME_STATUS_OK;
    if (!mapping->server_view) {
#ifdef __SWITCH__
        if (!mapping->shared)
            status = memory_switch_section_create(mapping->info.descriptor, mapping->info.size, &mapping->shared);
        if (status == RUNTIME_STATUS_OK)
            status = memory_switch_section_server_view(mapping->state, mapping->shared, &mapping->server_view);
#else
        void *address = mmap(NULL, (size_t)mapping->info.size, PROT_READ | PROT_WRITE,
                             MAP_SHARED, mapping->info.descriptor, 0);
        if (address == MAP_FAILED)
            status = descriptor_status(errno);
        else
            mapping->server_view = address;
#endif
    }
    if (status == RUNTIME_STATUS_OK)
        *out_data = mapping->server_view;
    memory_unlock();
    return status;
}

static bool valid_view(const GuestMemoryContext *context, const MemoryMappedSection *mapping,
                       uint64_t base, uint64_t size)
{
    uint64_t limit = context->wow64_address_limit;
    if ((mapping->info.flags & MEMORY_SEC_IMAGE) && mapping->info.image.machine == PE_MACHINE_ARM64)
        limit = 0;
    return base && size && !(base % MEMORY_PAGE_SIZE) && !(size % MEMORY_PAGE_SIZE) &&
        size <= UINT64_MAX - base && (!limit || (base < limit && size <= limit - base));
}

RuntimeStatus memory_mapping_register(GuestMemoryContext *context, MemoryMappedSection *mapping,
                                      uint64_t base, uint64_t size, uint64_t offset, bool image)
{
    uint64_t rounded;
    if (!context || !mapping || mapping->state != context->state || !valid_view(context, mapping, base, size) ||
        image != !!(mapping->info.flags & MEMORY_SEC_IMAGE) || offset % MEMORY_PAGE_SIZE ||
        !round_mapping_size(mapping->info.size, &rounded) || offset >= mapping->info.size ||
        size > rounded - offset)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    memory_lock();
    MemoryMappedView **slot = &context->mapped_views;
    RuntimeStatus status = RUNTIME_STATUS_NOT_FOUND;
    if (!context->exiting) {
        status = RUNTIME_STATUS_OK;
        while (*slot && (*slot)->base < base) {
            if ((*slot)->size > base - (*slot)->base) {
                status = RUNTIME_STATUS_ALREADY_EXISTS;
                break;
            }
            slot = &(*slot)->next;
        }
        if (status == RUNTIME_STATUS_OK && *slot && (*slot)->base < base + size)
            status = RUNTIME_STATUS_ALREADY_EXISTS;
        if (status == RUNTIME_STATUS_OK) {
            MemoryMappedView *view = malloc(sizeof(*view));
            if (!view)
                status = RUNTIME_STATUS_OUT_OF_MEMORY;
            else if (!retain_mapping(mapping)) {
                free(view);
                status = RUNTIME_STATUS_LIMIT_REACHED;
            } else {
                *view = (MemoryMappedView){*slot, mapping, base, size, offset};
                *slot = view;
            }
        }
    }
    memory_unlock();
    return status;
}

static void destroy_view(MemoryMappedView **slot)
{
    MemoryMappedView *view = *slot;
    *slot = view->next;
    release_mapping(view->mapping);
    free(view);
}

void memory_mapping_clear_locked(GuestMemoryContext *context)
{
    while (context->mapped_views)
        destroy_view(&context->mapped_views);
}

void memory_mapping_clear_views(GuestMemoryContext *context)
{
    if (context) {
        memory_lock();
        memory_mapping_clear_locked(context);
        memory_unlock();
    }
}

RuntimeStatus memory_mapping_unregister(GuestMemoryContext *context, uint64_t base)
{
    if (!context || !base)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    memory_lock();
    MemoryMappedView **slot = &context->mapped_views;
    while (*slot && (*slot)->base < base)
        slot = &(*slot)->next;
    RuntimeStatus status = RUNTIME_STATUS_NOT_FOUND;
    if (*slot && (*slot)->base == base) {
        destroy_view(slot);
        status = RUNTIME_STATUS_OK;
    }
    memory_unlock();
    return status;
}

RuntimeStatus memory_mapping_register_builtin(GuestMemoryContext *context, const MemoryImageInfo *image,
                                              MemoryMappingName file_name)
{
    if (!context || !image || !valid_name(file_name))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    MemoryMappedSection *mapping = calloc(1, sizeof(*mapping) + file_name.units * sizeof(uint16_t));
    if (!mapping)
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    mapping->state = context->state;
    mapping->references = 1;
    mapping->info = (MemoryMappingInfo){
        .size = image->map_size, .flags = MEMORY_SEC_IMAGE, .descriptor = -1,
        .image = *image, .file_name = copy_name(mapping->names, file_name)
    };
    memory_lock();
    mapping->next = context->state->mappings;
    context->state->mappings = mapping;
    memory_unlock();
    RuntimeStatus status = memory_mapping_register(context, mapping, image->base, image->map_size, 0, true);
    memory_mapping_release(mapping);
    return status;
}

bool memory_mapping_same_file(const MemoryMappedSection *first, const MemoryMappedSection *second)
{
    if (first == second)
        return true;
    struct stat left, right;
    if (first->info.descriptor >= 0 && second->info.descriptor >= 0 &&
        !fstat(first->info.descriptor, &left) && !fstat(second->info.descriptor, &right) &&
        left.st_ino && right.st_ino)
        return left.st_dev == right.st_dev && left.st_ino == right.st_ino;
    return same_mapping_name(first->info.file_name, second->info.file_name, true);
}

static MemoryMappedView *find_view(GuestMemoryContext *context, uint64_t address)
{
    for (MemoryMappedView *view = context->mapped_views; view && view->base <= address; view = view->next)
        if (address - view->base < view->size)
            return view;
    return NULL;
}

RuntimeStatus memory_mapping_lookup(GuestMemoryContext *context, uint64_t address,
                                    MemoryMappedSection **out_mapping, uint64_t *out_base, uint64_t *out_size)
{
    if (!context || !out_mapping)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    *out_mapping = NULL;
    memory_lock();
    MemoryMappedView *view = find_view(context, address);
    RuntimeStatus status = RUNTIME_STATUS_NOT_FOUND;
    if (view) {
        status = retain_mapping(view->mapping) ? RUNTIME_STATUS_OK : RUNTIME_STATUS_LIMIT_REACHED;
        if (status == RUNTIME_STATUS_OK) {
            *out_mapping = view->mapping;
            if (out_base)
                *out_base = view->base;
            if (out_size)
                *out_size = view->size;
        }
    }
    memory_unlock();
    return status;
}

RuntimeStatus memory_mapping_image_address(GuestMemoryContext *context, MemoryMappedSection *mapping,
                                           uint64_t *out_address)
{
    if (!context || !mapping || mapping->state != context->state || !out_address ||
        !(mapping->info.flags & MEMORY_SEC_IMAGE))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    memory_lock();
    *out_address = 0;
    for (MemoryMappedView *view = context->mapped_views; view; view = view->next) {
        if (view->mapping == mapping && !view->offset) {
            *out_address = view->base;
            break;
        }
    }
    memory_unlock();
    return RUNTIME_STATUS_OK;
}

static bool page_committed(const MemoryMappedSection *mapping, uint64_t page)
{
    return !mapping->committed ||
        (mapping->committed[page / BITS_PER_BYTE] & (1u << (page % BITS_PER_BYTE)));
}

RuntimeStatus memory_mapping_committed_range(GuestMemoryContext *context, uint64_t base, uint64_t offset,
                                             uint64_t *out_size, bool *out_committed)
{
    if (!context || !out_size || !out_committed || offset % MEMORY_PAGE_SIZE)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    memory_lock();
    MemoryMappedView *view = find_view(context, base);
    RuntimeStatus status = RUNTIME_STATUS_NOT_FOUND;
    if (view && view->base == base) {
        status = RUNTIME_STATUS_INVALID_ARGUMENT;
        if (offset < view->size) {
            uint64_t page = (view->offset + offset) / MEMORY_PAGE_SIZE;
            uint64_t last = (view->offset + view->size) / MEMORY_PAGE_SIZE;
            bool committed = page_committed(view->mapping, page);
            uint64_t end = page + 1;
            while (view->mapping->committed && end < last && page_committed(view->mapping, end) == committed)
                ++end;
            *out_committed = committed;
            *out_size = ((view->mapping->committed ? end : last) - page) * MEMORY_PAGE_SIZE;
            status = RUNTIME_STATUS_OK;
        }
    }
    memory_unlock();
    return status;
}

RuntimeStatus memory_mapping_commit_range(GuestMemoryContext *context, uint64_t base, uint64_t offset,
                                          uint64_t size)
{
    if (!context || !size || offset % MEMORY_PAGE_SIZE || size % MEMORY_PAGE_SIZE)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    memory_lock();
    MemoryMappedView *view = find_view(context, base);
    RuntimeStatus status = RUNTIME_STATUS_NOT_FOUND;
    if (view && view->base == base) {
        status = RUNTIME_STATUS_INVALID_ARGUMENT;
        if (offset < view->size && size <= view->size - offset) {
            uint8_t *committed = view->mapping->committed;
            uint64_t start = (view->offset + offset) / MEMORY_PAGE_SIZE;
            uint64_t end = start + size / MEMORY_PAGE_SIZE;
            for (uint64_t page = start; committed && page < end; ++page)
                committed[page / BITS_PER_BYTE] |= (uint8_t)(1u << (page % BITS_PER_BYTE));
            status = RUNTIME_STATUS_OK;
        }
    }
    memory_unlock();
    return status;
}

RuntimeStatus memory_mapping_retain_locked(MemoryMappedSection *mapping)
{
    return retain_mapping(mapping) ? RUNTIME_STATUS_OK : RUNTIME_STATUS_LIMIT_REACHED;
}

void memory_mapping_release_locked(MemoryMappedSection *mapping)
{
    release_mapping(mapping);
}

static MemoryMappedSection *find_mapping_descriptor(RuntimeMemoryState *state, int descriptor)
{
#ifndef __SWITCH__
    struct stat requested;
    if (fstat(descriptor, &requested))
        return NULL;
    MemoryMappedSection *matching_file = NULL;
#endif
    for (MemoryMappedSection *mapping = state->mappings; mapping; mapping = mapping->next) {
#ifdef __SWITCH__
        if (memory_switch_same_descriptor(descriptor, mapping->info.descriptor))
            return mapping;
#else
        if (mapping->info.descriptor == descriptor)
            return mapping;
        struct stat candidate;
        if (!matching_file && mapping->info.descriptor >= 0 && !fstat(mapping->info.descriptor, &candidate) &&
            requested.st_dev == candidate.st_dev && requested.st_ino == candidate.st_ino)
            matching_file = mapping;
#endif
    }
#ifdef __SWITCH__
    return NULL;
#else
    return matching_file;
#endif
}

static RuntimeStatus prepare_shared_view(GuestMemoryContext *context, const MemoryAllocationRequest *request,
                                         bool replace, MemoryAllocationRegion **out_region, bool *out_new)
{
    uint64_t address = request->placement.address;
    MemoryAllocationRegion *region = replace && address ? memory_find_containing_region(context, address) : NULL;
    if (!region) {
        if (!context->state->next_allocation_id)
            return RUNTIME_STATUS_LIMIT_REACHED;
        RuntimeStatus status = memory_claim_region(context, &request->placement, 0, request->size, out_region);
        if (status == RUNTIME_STATUS_OK) {
            (*out_region)->allocation_id = context->state->next_allocation_id++;
            *out_new = true;
        }
        return status;
    }
    if (!region->allocation_id || request->size > UINT64_MAX - address)
        return RUNTIME_STATUS_ALREADY_EXISTS;
    uint64_t end = address + request->size;
    MemoryAllocationRegion *last = region;
    for (;;) {
        if (last->section_view || last->shared_mapping)
            return RUNTIME_STATUS_ALREADY_EXISTS;
        if (end <= memory_region_end(last))
            break;
        if (last->next->owner != context || !last->next->allocation_id ||
            memory_region_end(last) != last->next->view.address)
            return RUNTIME_STATUS_ALREADY_EXISTS;
        last = last->next;
    }
    bool single_region = last == region;
    RuntimeStatus status = memory_split_region(region, address, &region);
    if (status != RUNTIME_STATUS_OK)
        return status;
    if (single_region)
        last = region;
    if (end < memory_region_end(last)) {
        MemoryAllocationRegion *after;
        status = memory_split_region(last, end, &after);
        if (status != RUNTIME_STATUS_OK)
            return status;
    }
    *out_region = region;
    return RUNTIME_STATUS_OK;
}

#ifdef __SWITCH__
static RuntimeStatus attach_shared_view(MemoryAllocationRegion *region, MemoryMappedSection *mapping,
                                         uint64_t offset, MemoryProtection protection)
{
    size_t size = memory_switch_section_slice(mapping->shared, offset, region->view.size);
    if (size != region->view.size) {
        MemoryAllocationRegion *after;
        RuntimeStatus status = memory_split_region(region, region->view.address + size, &after);
        if (status != RUNTIME_STATUS_OK)
            return status;
    }
    if (!retain_mapping(mapping))
        return RUNTIME_STATUS_LIMIT_REACHED;
    MemoryProtection previous = region->protection;
    RuntimeStatus status = memory_switch_suspend_private_backing(region);
    if (status == RUNTIME_STATUS_OK)
        status = memory_switch_shared_attach(region, mapping->shared, offset, protection);
    if (status == RUNTIME_STATUS_OK) {
        region->shared_mapping = mapping;
        region->protection = previous;
    } else {
        memory_report_cleanup(memory_switch_restore_private_backing(region));
        release_mapping(mapping);
    }
    return status;
}

static RuntimeStatus map_shared_view(GuestMemoryContext *context, MemoryMappedSection *mapping, int descriptor,
                                     uint64_t offset,
                                     const MemoryAllocationRequest *request, bool replace, MemoryView *out_view)
{
    (void)descriptor;
    RuntimeStatus status = RUNTIME_STATUS_OK;
    if (!mapping->shared)
        status = memory_switch_section_create(mapping->info.descriptor, mapping->info.size, &mapping->shared);
    if (status != RUNTIME_STATUS_OK)
        return status;
    MemoryAllocationRegion *first;
    bool new_view = false;
    status = prepare_shared_view(context, request, replace, &first, &new_view);
    if (status != RUNTIME_STATUS_OK)
        return status;
    uint64_t base = first->view.address;
    uint64_t end = base + request->size;
    for (MemoryAllocationRegion *region = first; region->owner && region->view.address < end; region = region->next) {
        status = attach_shared_view(region, mapping, offset + region->view.address - base, request->protection);
        if (status != RUNTIME_STATUS_OK)
            break;
    }
    if (status != RUNTIME_STATUS_OK) {
        for (MemoryAllocationRegion *region = first; region->owner && region->view.address < end;) {
            MemoryAllocationRegion *next = region->next;
            if (new_view)
                memory_report_cleanup(memory_drop_region(region));
            else if (region->shared_mapping) {
                MemoryProtection previous = region->protection;
                RuntimeStatus cleanup = memory_switch_shared_detach(region, false);
                if (cleanup == RUNTIME_STATUS_OK) {
                    release_mapping(region->shared_mapping);
                    region->shared_mapping = NULL;
                    region->protection = previous;
                    cleanup = memory_switch_restore_private_backing(region);
                } else {
                    region->protection = request->protection;
                    memory_switch_discard_private_backing(region);
                }
                memory_report_cleanup(cleanup);
            }
            region = next;
        }
        return status;
    }
    for (MemoryAllocationRegion *region = first; region->owner && region->view.address < end; region = region->next) {
        region->protection = request->protection;
        memory_switch_discard_private_backing(region);
    }
    *out_view = (MemoryView){base, request->size};
    return RUNTIME_STATUS_OK;
}
#else
static RuntimeStatus map_shared_view(GuestMemoryContext *context, MemoryMappedSection *mapping, int descriptor,
                                     uint64_t offset,
                                     const MemoryAllocationRequest *request, bool replace, MemoryView *out_view)
{
    MemoryAllocationRegion *first;
    bool new_view = false;
    RuntimeStatus status = prepare_shared_view(context, request, replace, &first, &new_view);
    if (status != RUNTIME_STATUS_OK)
        return status;
    const uint64_t base = first->view.address;
    const uint64_t end = base + request->size;
    MemoryAllocationRegion *region = first;
    for (; region->owner && region->view.address < end; region = region->next) {
        if (!retain_mapping(mapping)) {
            status = RUNTIME_STATUS_LIMIT_REACHED;
            break;
        }
        region->shared_mapping = mapping;
    }
    if (status == RUNTIME_STATUS_OK)
        status = memory_platform_map_shared(first, descriptor, offset, request->size, request->protection);
    if (status != RUNTIME_STATUS_OK) {
        for (region = first; region->owner && region->view.address < end && region->shared_mapping;
             region = region->next) {
            region->shared_mapping = NULL;
            release_mapping(mapping);
        }
        if (new_view)
            memory_report_cleanup(memory_drop_region(first));
        return status;
    }
    *out_view = (MemoryView){base, request->size};
    return RUNTIME_STATUS_OK;
}
#endif

RuntimeStatus memory_mapping_map_shared(GuestMemoryContext *context, int descriptor, uint64_t offset,
                                        const MemoryAllocationRequest *request, bool replace, MemoryView *out_view)
{
    if (!context || !request || !out_view || descriptor < 0 ||
        !request->size || request->size % MEMORY_PAGE_SIZE || offset % MEMORY_PAGE_SIZE ||
        !memory_valid_protection(request->protection) || request->placement.address % MEMORY_PAGE_SIZE)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    memory_lock();
    MemoryMappedSection *mapping = find_mapping_descriptor(context->state, descriptor);
    RuntimeStatus status = RUNTIME_STATUS_NOT_FOUND;
    if (mapping && !context->exiting &&
        (!(mapping->info.flags & MEMORY_SEC_IMAGE) || (request->protection & MEMORY_PROTECTION_WRITE))) {
        uint64_t rounded;
        if (!round_mapping_size(mapping->info.size, &rounded) || offset >= mapping->info.size ||
            request->size > rounded - offset)
            status = RUNTIME_STATUS_INVALID_ARGUMENT;
        else
            status = map_shared_view(context, mapping, descriptor, offset, request, replace, out_view);
    }
    memory_unlock();
    return status;
}
