#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "memory.h"
#include "runtime.h"

#define CHECK(condition) do { \
    if (!(condition)) { \
        fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition); \
        exit(EXIT_FAILURE); \
    } \
} while (0)

enum {
    READ_WRITE = MEMORY_PROTECTION_READ | MEMORY_PROTECTION_WRITE,
    READ_EXECUTE = MEMORY_PROTECTION_READ | MEMORY_PROTECTION_EXECUTE,
    NON_DEFAULT_WOW64_LIMIT = 0x30000000,
    TEST_FILE_HANDLE = 41
};

struct GuestProcess {
    unsigned int identity;
};

typedef struct FileBackingFixture {
    int file;
    int reference;
    unsigned int acquires;
    unsigned int releases;
    unsigned int map_calls;
    unsigned int live_aliases;
    bool fail_acquire;
    bool fail_map;
    bool fail_unmap;
} FileBackingFixture;

static const RuntimeModule logging_module = {.name = "logging"};

static void *view_address(MemoryView view)
{
    return (void *)(uintptr_t)view.address;
}

static MemoryView allocate_view(GuestMemoryContext *context, uint64_t address, size_t size,
                                uint64_t alignment, MemoryProtection protection)
{
    MemoryAllocationRequest request = {.placement = {.address = address, .alignment = alignment},
                                       .size = size, .protection = protection};
    MemoryView view;
    CHECK(memory_allocate(context, &request, &view) == RUNTIME_STATUS_OK);
    return view;
}

static RuntimeContext *start_runtime(GuestMemoryContext **out_root)
{
    RuntimeContext *runtime;
    CHECK(runtime_create(&runtime) == RUNTIME_STATUS_OK);
    CHECK(runtime_register_module(runtime, &logging_module) == RUNTIME_STATUS_OK);
#if defined(__ELF__)
    CHECK(runtime_discover_modules(runtime) == RUNTIME_STATUS_OK);
#else
    CHECK(runtime_register_module(runtime, &carafe_module_memory) == RUNTIME_STATUS_OK);
#endif
    CHECK(runtime_initialize(runtime) == RUNTIME_STATUS_OK);
    CHECK(memory_context_get(runtime, NULL, out_root) == RUNTIME_STATUS_OK);
    CHECK(memory_context_id(*out_root) == 0);
    return runtime;
}

static void test_contexts(RuntimeContext *runtime, GuestMemoryContext *root)
{
    GuestProcess first_process = {1};
    GuestProcess second_process = {2};
    GuestMemoryContext *first;
    GuestMemoryContext *second;
    GuestMemoryContext *found;
    CHECK(memory_context_get(runtime, &first_process, &found) == RUNTIME_STATUS_NOT_FOUND);
    CHECK(memory_context_create(runtime, &first_process, NON_DEFAULT_WOW64_LIMIT, &first) == RUNTIME_STATUS_OK);
    CHECK(memory_context_create(runtime, &second_process, 0, &second) == RUNTIME_STATUS_OK);
    CHECK(memory_context_create(runtime, &first_process, 0, &found) == RUNTIME_STATUS_ALREADY_EXISTS);
    const uint64_t first_context_id = memory_context_id(first);
    CHECK(first_context_id && first_context_id != memory_context_id(second));

    MemoryView child_view = allocate_view(first, 0, MEMORY_PAGE_SIZE, 0, READ_WRITE);
    MemoryView root_view = allocate_view(root, 0, MEMORY_PAGE_SIZE, 0, READ_WRITE);
    CHECK(child_view.address != root_view.address);
    memset(view_address(child_view), 0x5a, child_view.size);
    memset(view_address(root_view), 0xa5, root_view.size);
    CHECK(memory_release(second, child_view) == RUNTIME_STATUS_NOT_FOUND);
    CHECK(memory_protect(root, child_view, MEMORY_PROTECTION_NONE) == RUNTIME_STATUS_NOT_FOUND);

    CHECK(runtime_notify_process_exited(runtime, &first_process) == RUNTIME_STATUS_OK);
    CHECK(memory_context_get(runtime, &first_process, &found) == RUNTIME_STATUS_NOT_FOUND);
    CHECK(*(unsigned char *)view_address(root_view) == 0xa5);
    MemoryView recycled = allocate_view(second, child_view.address, child_view.size, 0, READ_WRITE);
    CHECK(*(unsigned char *)view_address(recycled) == 0);
    CHECK(memory_release(second, recycled) == RUNTIME_STATUS_OK);
    CHECK(memory_release(root, root_view) == RUNTIME_STATUS_OK);
    CHECK(memory_context_destroy(runtime, &second_process) == RUNTIME_STATUS_OK);
    CHECK(memory_context_create(runtime, &first_process, 0, &first) == RUNTIME_STATUS_OK);
    CHECK(memory_context_id(first) > first_context_id);
    CHECK(memory_context_destroy(runtime, &first_process) == RUNTIME_STATUS_OK);
}

static void test_free_ranges(GuestMemoryContext *root)
{
    const size_t page = MEMORY_PAGE_SIZE;
    const uint64_t exact_base = NON_DEFAULT_WOW64_LIMIT;
    MemoryView aligned = allocate_view(root, 0, MEMORY_LARGE_ALIGNMENT, MEMORY_LARGE_ALIGNMENT, MEMORY_PROTECTION_NONE);
    CHECK(aligned.address % MEMORY_LARGE_ALIGNMENT == 0);
    CHECK(memory_release(root, aligned) == RUNTIME_STATUS_OK);

    MemoryView middle = allocate_view(root, exact_base + page, page, 0, MEMORY_PROTECTION_NONE);
    MemoryView lower = allocate_view(root, exact_base, page, 0, MEMORY_PROTECTION_NONE);
    MemoryView upper = allocate_view(root, exact_base + 2 * page, page, 0, MEMORY_PROTECTION_NONE);
    CHECK(memory_release(root, middle) == RUNTIME_STATUS_OK);
    MemoryAllocationRequest request = {.size = 2 * page, .placement = {.address = exact_base}};
    MemoryView result;
    CHECK(memory_allocate(root, &request, &result) == RUNTIME_STATUS_ALREADY_EXISTS);
    CHECK(memory_release(root, lower) == RUNTIME_STATUS_OK);
    CHECK(memory_release(root, upper) == RUNTIME_STATUS_OK);
    MemoryView coalesced = allocate_view(root, exact_base, 3 * page, 0, MEMORY_PROTECTION_NONE);
    CHECK(coalesced.address == exact_base && coalesced.size == 3 * page);
    CHECK(memory_release(root, coalesced) == RUNTIME_STATUS_OK);

    MemoryView first = allocate_view(root, 0, page, 0, MEMORY_PROTECTION_NONE);
    const size_t external_size = 64 * MEMORY_LARGE_ALIGNMENT;
    MemoryView occupied = allocate_view(root, first.address + page, external_size, 0, MEMORY_PROTECTION_NONE);
    CHECK(memory_release(root, occupied) == RUNTIME_STATUS_OK);
    unsigned char *external = mmap(view_address(occupied), occupied.size, PROT_READ | PROT_WRITE,
                                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    CHECK(external == view_address(occupied));
    external[0] = 0x9b;
    external[occupied.size - 1] = 0x3c;
    MemoryView skipped = allocate_view(root, 0, page, 0, MEMORY_PROTECTION_NONE);
    CHECK(skipped.address >= occupied.address + occupied.size);
    CHECK(memory_release(root, skipped) == RUNTIME_STATUS_OK);

    request = (MemoryAllocationRequest){.size = page, .placement = {.address = occupied.address}};
    CHECK(memory_allocate(root, &request, &result) == RUNTIME_STATUS_ALREADY_EXISTS);
    request.placement = (MemoryPlacement){.address_limit = occupied.address + occupied.size,
                                          .flags = MEMORY_PLACEMENT_TOP_DOWN};
    CHECK(memory_allocate(root, &request, &result) == RUNTIME_STATUS_OUT_OF_MEMORY);
    CHECK(memory_release(root, first) == RUNTIME_STATUS_OK);
    CHECK(memory_allocate(root, &request, &result) == RUNTIME_STATUS_OK);
    CHECK(result.address == first.address);
    CHECK(memory_release(root, result) == RUNTIME_STATUS_OK);
    CHECK(external[0] == 0x9b && external[occupied.size - 1] == 0x3c);
    CHECK(munmap(external, occupied.size) == 0);
}

static void test_anonymous_aliases(RuntimeContext *runtime, GuestMemoryContext *root)
{
    GuestProcess process = {3};
    GuestMemoryContext *child;
    CHECK(memory_context_create(runtime, &process, 0, &child) == RUNTIME_STATUS_OK);
    SectionObject *section;
    CHECK(memory_section_create(runtime, 2 * MEMORY_PAGE_SIZE, READ_WRITE, &section) == RUNTIME_STATUS_OK);
    const MemoryPlacement placement = {0};
    MemoryView writer;
    MemoryView reader;
    CHECK(memory_section_map(root, section, &placement, 0, 0, READ_WRITE, &writer) == RUNTIME_STATUS_OK);
    CHECK(memory_section_map(child, section, &placement, MEMORY_PAGE_SIZE, 0,
                             MEMORY_PROTECTION_READ, &reader) == RUNTIME_STATUS_OK);
    CHECK(memory_section_retain(section) == RUNTIME_STATUS_OK);
    CHECK(memory_section_release(section) == RUNTIME_STATUS_OK);
    CHECK(memory_section_release(section) == RUNTIME_STATUS_OK);
    CHECK(reader.address != writer.address && reader.size == MEMORY_PAGE_SIZE);
    unsigned char *data = view_address(writer);
    const unsigned char *alias = view_address(reader);
    CHECK(!alias[0]);
    data[MEMORY_PAGE_SIZE] = 0x3c;
    CHECK(alias[0] == 0x3c);
    CHECK(memory_section_unmap(root, reader.address) == RUNTIME_STATUS_NOT_FOUND);
    CHECK(memory_release(root, writer) == RUNTIME_STATUS_NOT_FOUND);
    CHECK(memory_section_unmap(root, writer.address) == RUNTIME_STATUS_OK);
    CHECK(alias[0] == 0x3c);
    MemoryNativeHeapStats stats;
    CHECK(memory_native_heap_stats(runtime, &stats) == RUNTIME_STATUS_OK);
    CHECK(stats.backing_bytes == 2 * MEMORY_PAGE_SIZE);
    CHECK(runtime_notify_process_exited(runtime, &process) == RUNTIME_STATUS_OK);
    CHECK(memory_native_heap_stats(runtime, &stats) == RUNTIME_STATUS_OK);
    CHECK(stats.backing_bytes == 0 && stats.peak_backing_bytes >= 2 * MEMORY_PAGE_SIZE);
}

static RuntimeStatus acquire_backing(void *context, GuestProcess *process, ServerHandle file,
                                     size_t size, MemoryProtection maximum_protection, void **out_backing)
{
    FileBackingFixture *fixture = context;
    CHECK(process && file == TEST_FILE_HANDLE && size == MEMORY_PAGE_SIZE && maximum_protection == READ_WRITE);
    ++fixture->acquires;
    if (fixture->fail_acquire)
        return RUNTIME_STATUS_IO_ERROR;
    fixture->reference = dup(fixture->file);
    CHECK(fixture->reference >= 0);
    *out_backing = fixture;
    return RUNTIME_STATUS_OK;
}

static void release_backing(void *context, void *backing)
{
    FileBackingFixture *fixture = context;
    CHECK(backing == fixture && !fixture->live_aliases);
    CHECK(close(fixture->reference) == 0);
    ++fixture->releases;
}

static RuntimeStatus map_backing(void *context, void *backing, uint64_t address, size_t offset,
                                 size_t size, MemoryProtection protection, void **out_alias)
{
    FileBackingFixture *fixture = context;
    CHECK(backing == fixture && offset == 0 && size == MEMORY_PAGE_SIZE);
    ++fixture->map_calls;
    if (fixture->fail_map)
        return RUNTIME_STATUS_IO_ERROR;
    int permissions = PROT_READ;
    if (protection & MEMORY_PROTECTION_WRITE)
        permissions |= PROT_WRITE;
    void *target = (void *)(uintptr_t)address;
    CHECK(mmap(target, size, permissions, MAP_SHARED | MAP_FIXED, fixture->reference, (off_t)offset) == target);
    *out_alias = target;
    ++fixture->live_aliases;
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus unmap_backing(void *context, void *backing, void *alias, uint64_t address, size_t size)
{
    FileBackingFixture *fixture = context;
    CHECK(backing == fixture && alias == (void *)(uintptr_t)address && fixture->live_aliases);
    if (fixture->fail_unmap)
        return RUNTIME_STATUS_IO_ERROR;
    CHECK(mmap(alias, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == alias);
    --fixture->live_aliases;
    return RUNTIME_STATUS_OK;
}

static void test_file_aliases(RuntimeContext *runtime, GuestMemoryContext *root, FileBackingFixture *fixture)
{
    static const MemorySectionBackingOps operations = {
        .acquire = acquire_backing, .release = release_backing, .map = map_backing, .unmap = unmap_backing
    };
    GuestProcess process = {4};
    GuestMemoryContext *child;
    CHECK(memory_context_create(runtime, &process, 0, &child) == RUNTIME_STATUS_OK);
    CHECK(memory_register_section_backing(runtime, &operations, fixture) == RUNTIME_STATUS_OK);
    CHECK(memory_register_section_backing(runtime, &operations, fixture) == RUNTIME_STATUS_ALREADY_EXISTS);

    FILE *file = tmpfile();
    CHECK(file);
    fixture->file = fileno(file);
    CHECK(ftruncate(fixture->file, MEMORY_PAGE_SIZE) == 0);
    const unsigned char sample = 0x36;
    CHECK(pwrite(fixture->file, &sample, sizeof(sample), 0) == sizeof(sample));

    SectionObject *section;
    fixture->fail_acquire = true;
    CHECK(memory_section_create_file(runtime, &process, TEST_FILE_HANDLE, MEMORY_PAGE_SIZE,
                                     READ_WRITE, &section) == RUNTIME_STATUS_IO_ERROR);
    CHECK(!section && !fixture->releases);
    fixture->fail_acquire = false;
    CHECK(memory_section_create_file(runtime, &process, TEST_FILE_HANDLE, MEMORY_PAGE_SIZE,
                                     READ_WRITE, &section) == RUNTIME_STATUS_OK);
    CHECK(fclose(file) == 0);

    MemoryPlacement placement = {.address = NON_DEFAULT_WOW64_LIMIT};
    MemoryView failed;
    CHECK(memory_section_map(root, section, &placement, 0, 0, READ_EXECUTE, &failed) ==
          RUNTIME_STATUS_PERMISSION_DENIED);
    CHECK(!fixture->map_calls);
    fixture->fail_map = true;
    CHECK(memory_section_map(root, section, &placement, 0, 0, READ_WRITE, &failed) == RUNTIME_STATUS_IO_ERROR);
    CHECK(!failed.address && !fixture->releases && !fixture->live_aliases);
    MemoryView reused = allocate_view(root, placement.address, MEMORY_PAGE_SIZE, 0, MEMORY_PROTECTION_NONE);
    CHECK(memory_release(root, reused) == RUNTIME_STATUS_OK);

    fixture->fail_map = false;
    MemoryView writer;
    MemoryView reader;
    CHECK(memory_section_map(root, section, &placement, 0, 0, READ_WRITE, &writer) == RUNTIME_STATUS_OK);
    placement.address = 0;
    CHECK(memory_section_map(child, section, &placement, 0, 0, MEMORY_PROTECTION_READ, &reader) == RUNTIME_STATUS_OK);
    CHECK(*(const unsigned char *)view_address(reader) == sample);
    *(unsigned char *)view_address(writer) = 0xcb;
    CHECK(*(const unsigned char *)view_address(reader) == 0xcb);
    CHECK(memory_section_release(section) == RUNTIME_STATUS_OK);
    CHECK(memory_section_unmap(root, writer.address) == RUNTIME_STATUS_OK);
    CHECK(fixture->live_aliases == 1 && !fixture->releases);

    fixture->fail_unmap = true;
    CHECK(memory_section_unmap(child, reader.address) == RUNTIME_STATUS_IO_ERROR);
    CHECK(*(const unsigned char *)view_address(reader) == 0xcb);
    CHECK(fixture->live_aliases == 1 && !fixture->releases);
    CHECK(memory_context_destroy(runtime, &process) == RUNTIME_STATUS_IO_ERROR);
    CHECK(memory_context_get(runtime, &process, &child) == RUNTIME_STATUS_NOT_FOUND);
    fixture->fail_unmap = false;
    CHECK(memory_context_destroy(runtime, &process) == RUNTIME_STATUS_OK);
    CHECK(fixture->acquires == 2 && fixture->releases == 1 && !fixture->live_aliases);
    reused = allocate_view(root, reader.address, reader.size, 0, MEMORY_PROTECTION_NONE);
    CHECK(memory_release(root, reused) == RUNTIME_STATUS_OK);
}

static void test_address_limits(RuntimeContext *runtime, GuestMemoryContext *root)
{
    GuestProcess process = {5};
    GuestMemoryContext *child;
    CHECK(memory_context_create(runtime, &process, NON_DEFAULT_WOW64_LIMIT, &child) == RUNTIME_STATUS_OK);
    SectionObject *section;
    CHECK(memory_section_create(runtime, 2 * MEMORY_PAGE_SIZE, MEMORY_PROTECTION_READ, &section) ==
          RUNTIME_STATUS_OK);
    MemoryPlacement placement = {.address = NON_DEFAULT_WOW64_LIMIT - MEMORY_PAGE_SIZE,
                                 .flags = MEMORY_PLACEMENT_WOW64};
    MemoryView view;
    CHECK(memory_section_map(child, section, &placement, 0, 0, MEMORY_PROTECTION_READ, &view) ==
          RUNTIME_STATUS_LIMIT_REACHED);
    placement.address = 0;
    placement.flags |= MEMORY_PLACEMENT_TOP_DOWN;
    CHECK(memory_section_map(child, section, &placement, 0, 0, MEMORY_PROTECTION_READ, &view) ==
          RUNTIME_STATUS_OK);
    CHECK(view.address + view.size <= NON_DEFAULT_WOW64_LIMIT);
    CHECK(memory_section_unmap(child, view.address) == RUNTIME_STATUS_OK);
    CHECK(memory_section_map(root, section, &placement, 0, 0, MEMORY_PROTECTION_READ, &view) ==
          RUNTIME_STATUS_OK);
    CHECK(view.address + view.size <= MEMORY_WIDE_BASE && view.address >= NON_DEFAULT_WOW64_LIMIT);
    CHECK(memory_section_unmap(root, view.address) == RUNTIME_STATUS_OK);
    CHECK(memory_section_release(section) == RUNTIME_STATUS_OK);

    placement = (MemoryPlacement){0};
    CHECK(memory_allocate_engine_view(root, &placement, MEMORY_PAGE_SIZE, MEMORY_ENGINE_WIDE, &view) ==
          RUNTIME_STATUS_OK);
    CHECK(view.address >= MEMORY_WIDE_BASE);
    CHECK(memory_protect(root, view, READ_WRITE) == RUNTIME_STATUS_OK);
    *(unsigned char *)view_address(view) = 0xd5;
    CHECK(memory_release(child, view) == RUNTIME_STATUS_NOT_FOUND);
    CHECK(memory_context_destroy(runtime, &process) == RUNTIME_STATUS_OK);
    CHECK(*(unsigned char *)view_address(view) == 0xd5);
    CHECK(memory_release(root, view) == RUNTIME_STATUS_OK);

    placement.address = NON_DEFAULT_WOW64_LIMIT;
    CHECK(memory_allocate_engine_view(root, &placement, MEMORY_PAGE_SIZE,
                                      MEMORY_ENGINE_WIDE | MEMORY_ENGINE_COMMIT, &view) == RUNTIME_STATUS_OK);
    CHECK(view.address == placement.address);
    *(unsigned char *)view_address(view) = 0x6b;
    CHECK(memory_release(root, view) == RUNTIME_STATUS_OK);
}

static RuntimeStatus dispatch(RuntimeContext *runtime, uint32_t opcode, const void *input, size_t input_size,
                              void *output, size_t output_size)
{
    ServerRequest request = {.opcode = opcode, .data = input, .size = input_size};
    ServerReply reply = {.data = output, .capacity = output_size};
    RuntimeStatus status = server_bus_dispatch(runtime_server_bus(runtime), runtime, NULL, &request, &reply);
    CHECK(reply.size == (status == RUNTIME_STATUS_OK ? output_size : 0));
    return status;
}

static void test_server_and_hot_path(RuntimeContext *runtime, GuestMemoryContext *root)
{
    MemoryServerSectionCreate create = {.size = MEMORY_PAGE_SIZE, .maximum_protection = READ_WRITE};
    ServerHandle handle;
    CHECK(dispatch(runtime, MEMORY_SERVER_CREATE_SECTION, &create, sizeof(create), NULL, 0) ==
          RUNTIME_STATUS_INVALID_ARGUMENT);
    CHECK(dispatch(runtime, MEMORY_SERVER_CREATE_SECTION, &create, sizeof(create), &handle, sizeof(handle)) ==
          RUNTIME_STATUS_OK);
    MemoryServerSectionInfo info;
    CHECK(dispatch(runtime, MEMORY_SERVER_SECTION_INFO, &handle, sizeof(handle), &info, sizeof(info)) ==
          RUNTIME_STATUS_OK);
    CHECK(info.size == create.size && info.maximum_protection == READ_WRITE);
    MemoryServerMapView map = {.section = handle, .protection = READ_WRITE};
    MemoryView section_view;
    CHECK(dispatch(runtime, MEMORY_SERVER_MAP_VIEW, &map, sizeof(map), &section_view, sizeof(section_view)) ==
          RUNTIME_STATUS_OK);
    CHECK(handle_table_close(memory_context_handles(root), handle) == RUNTIME_STATUS_OK);
    CHECK(dispatch(runtime, MEMORY_SERVER_UNMAP_VIEW, &section_view.address, sizeof(section_view.address),
                   NULL, 0) == RUNTIME_STATUS_OK);

    MemoryAllocationRequest allocate = {.size = MEMORY_PAGE_SIZE};
    MemoryView allocation;
    CHECK(dispatch(runtime, MEMORY_SERVER_ALLOCATE, &allocate, sizeof(allocate), &allocation, sizeof(allocation)) ==
          RUNTIME_STATUS_OK);
    MemoryServerProtect protect = {.view = allocation, .protection = READ_WRITE};
    CHECK(dispatch(runtime, MEMORY_SERVER_PROTECT, &protect, sizeof(protect), NULL, 0) == RUNTIME_STATUS_OK);
    *(unsigned char *)view_address(allocation) = 0xcd;
    CHECK(dispatch(runtime, MEMORY_SERVER_RELEASE, &allocation, sizeof(allocation), NULL, 0) == RUNTIME_STATUS_OK);

    server_bus_clear_handlers(runtime_server_bus(runtime));
    const MemoryHotPath *memory = hot_path_get_memory(runtime_hot_path(runtime));
    CHECK(memory && memory->allocate && memory->release);
    void *code;
    CHECK(memory->allocate(runtime, MEMORY_PAGE_SIZE, MEMORY_LARGE_ALIGNMENT, &code) == RUNTIME_STATUS_OK);
    CHECK((uintptr_t)code >= MEMORY_WIDE_BASE && (uintptr_t)code % MEMORY_LARGE_ALIGNMENT == 0);
    MemoryView code_view = {(uintptr_t)code, MEMORY_PAGE_SIZE};
    CHECK(memory_protect(root, code_view, READ_WRITE | MEMORY_PROTECTION_EXECUTE) ==
          RUNTIME_STATUS_INVALID_ARGUMENT);
#if defined(__aarch64__)
    const uint32_t instructions[] = {UINT32_C(0x52800540), UINT32_C(0xd65f03c0)};
#elif defined(__x86_64__)
    const unsigned char instructions[] = {0xb8, 42, 0, 0, 0, 0xc3};
#endif
#if defined(__aarch64__) || defined(__x86_64__)
    memcpy(code, instructions, sizeof(instructions));
    CHECK(memory_protect(root, code_view, READ_EXECUTE) == RUNTIME_STATUS_OK);
    int (*execute)(void);
    CHECK(sizeof(execute) == sizeof(code));
    memcpy(&execute, &code, sizeof(execute));
    CHECK(execute() == 42);
#endif
    CHECK(memory->release(runtime, code, MEMORY_PAGE_SIZE) == RUNTIME_STATUS_OK);
}

int main(void)
{
    GuestMemoryContext *root;
    RuntimeContext *runtime = start_runtime(&root);
    FileBackingFixture file = {0};
    test_contexts(runtime, root);
    test_free_ranges(root);
    test_anonymous_aliases(runtime, root);
    test_file_aliases(runtime, root, &file);
    test_address_limits(runtime, root);
    test_server_and_hot_path(runtime, root);
    CHECK(runtime_shutdown(runtime) == RUNTIME_STATUS_OK);
    CHECK(runtime_initialize(runtime) == RUNTIME_STATUS_OK);
    CHECK(memory_context_get(runtime, NULL, &root) == RUNTIME_STATUS_OK);
    CHECK(runtime_destroy(runtime) == RUNTIME_STATUS_OK);
    puts("memory tests passed");
    return EXIT_SUCCESS;
}
