#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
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
    TEST_FILE_HANDLE = 41,
    SUBRANGE_GUEST_PID = 0x104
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

static void check_page_permissions(uint64_t address, const char *expected)
{
    FILE *maps = fopen("/proc/self/maps", "r");
    CHECK(maps);
    char *line = NULL;
    size_t capacity = 0;
    bool found = false;
    while (getline(&line, &capacity, maps) >= 0) {
        unsigned long long start;
        unsigned long long end;
        char permissions[5];
        CHECK(sscanf(line, "%llx-%llx %4s", &start, &end, permissions) == 3);
        if (start > address)
            break;
        if (address < end) {
            CHECK(expected && strncmp(permissions, expected, 3) == 0);
            found = true;
            break;
        }
    }
    CHECK(found == (expected != NULL));
    free(line);
    CHECK(fclose(maps) == 0);
}

static void check_backing_bytes(RuntimeContext *runtime, size_t expected)
{
    MemoryNativeHeapStats stats;
    CHECK(memory_native_heap_stats(runtime, &stats) == RUNTIME_STATUS_OK);
    CHECK(stats.backing_bytes == expected && stats.peak_backing_bytes >= expected);
}

static void test_subrange_protect(RuntimeContext *runtime, GuestMemoryContext *root)
{
    const size_t page = MEMORY_PAGE_SIZE;
    MemoryView allocation = allocate_view(root, 0, 5 * page, 0, READ_WRITE);
    uint64_t base = allocation.address;
    unsigned char *data = view_address(allocation);
    memset(data, 0x3e, allocation.size);
    const struct {
        size_t page_index;
        MemoryProtection protection;
        const char *permissions;
    } changes[] = {
        {0, MEMORY_PROTECTION_READ, "r--"},
        {2, MEMORY_PROTECTION_NONE, "---"},
        {4, READ_EXECUTE, "r-x"}
    };
    for (size_t index = 0; index < sizeof(changes) / sizeof(*changes); ++index) {
        uint64_t address = base + changes[index].page_index * page;
        MemoryProtection previous;
        CHECK(memory_protect_subrange(runtime, 0, address, page, changes[index].protection, &previous) ==
              RUNTIME_STATUS_OK);
        CHECK(previous == READ_WRITE);
        check_page_permissions(address, changes[index].permissions);
    }
    check_page_permissions(base + page, "rw-");
    check_page_permissions(base + 3 * page, "rw-");
    CHECK(memory_release(root, (MemoryView){base, page}) == RUNTIME_STATUS_NOT_FOUND);
    CHECK(memory_protect(root, (MemoryView){base, page}, READ_WRITE) == RUNTIME_STATUS_NOT_FOUND);

    MemoryProtection previous;
    CHECK(memory_protect_subrange(runtime, 0, base + 2 * page, 3 * page, MEMORY_PROTECTION_READ, &previous) ==
          RUNTIME_STATUS_OK);
    CHECK(previous == MEMORY_PROTECTION_NONE);
    check_page_permissions(base + page, "rw-");
    for (size_t index = 2; index < 5; ++index)
        check_page_permissions(base + index * page, "r--");
    CHECK(memory_protect(root, allocation, READ_WRITE) == RUNTIME_STATUS_OK);
    for (size_t index = 0; index < 5; ++index) {
        check_page_permissions(base + index * page, "rw-");
        CHECK(data[index * page] == 0x3e);
    }
    CHECK(memory_release(root, allocation) == RUNTIME_STATUS_OK);
    check_backing_bytes(runtime, 0);
}

static void test_subrange_commit_and_discard(RuntimeContext *runtime, GuestMemoryContext *root)
{
    const size_t page = MEMORY_PAGE_SIZE;
    GuestProcess process = {6};
    GuestProcess other_process = {7};
    GuestMemoryContext *child;
    GuestMemoryContext *duplicate;
    CHECK(memory_context_create_for_pid(runtime, &process, SUBRANGE_GUEST_PID, 0, &child) == RUNTIME_STATUS_OK);
    CHECK(memory_context_create_for_pid(runtime, &other_process, SUBRANGE_GUEST_PID, 0, &duplicate) ==
          RUNTIME_STATUS_ALREADY_EXISTS);
    MemoryView stack = allocate_view(child, 0, 5 * page, 0, MEMORY_PROTECTION_NONE);
    uint64_t base = stack.address;
    unsigned char *data = view_address(stack);
    check_backing_bytes(runtime, 0);
    CHECK(memory_commit_subrange(runtime, 0, base + page, 3 * page, READ_WRITE) == RUNTIME_STATUS_NOT_FOUND);
    CHECK(memory_commit_subrange(runtime, SUBRANGE_GUEST_PID, base + page, 3 * page, READ_WRITE) == RUNTIME_STATUS_OK);
    check_backing_bytes(runtime, 3 * page);
    check_page_permissions(base, "---");
    check_page_permissions(base + 4 * page, "---");
    for (size_t index = 1; index < 4; ++index) {
        check_page_permissions(base + index * page, "rw-");
        CHECK(data[index * page] == 0);
    }
    memset(data + page, 0x7d, 3 * page);
    CHECK(memory_commit_subrange(runtime, SUBRANGE_GUEST_PID, base + page, 2 * page, READ_WRITE) == RUNTIME_STATUS_OK);
    CHECK(data[page] == 0x7d);
    CHECK(memory_advise_subrange(runtime, SUBRANGE_GUEST_PID, base + 2 * page, page, MEMORY_ADVICE_DONTNEED) ==
          RUNTIME_STATUS_OK);
    check_page_permissions(base + 2 * page, "rw-");
    CHECK(data[page] == 0x7d && data[2 * page] == 0 && data[3 * page] == 0x7d);
    CHECK(memory_protect_subrange(runtime, SUBRANGE_GUEST_PID, base + 3 * page, page, MEMORY_PROTECTION_READ,
                                  NULL) == RUNTIME_STATUS_OK);
    CHECK(memory_advise_subrange(runtime, SUBRANGE_GUEST_PID, base + 3 * page, page, MEMORY_ADVICE_DONTNEED) ==
          RUNTIME_STATUS_OK);
    CHECK(data[3 * page] == 0);
    check_page_permissions(base + 3 * page, "r--");
    check_backing_bytes(runtime, 3 * page);
    CHECK(memory_protect(root, stack, READ_WRITE) == RUNTIME_STATUS_NOT_FOUND);
    CHECK(memory_context_destroy(runtime, &process) == RUNTIME_STATUS_OK);
    CHECK(memory_release_subrange(runtime, SUBRANGE_GUEST_PID, base, stack.size) == RUNTIME_STATUS_NOT_FOUND);
    check_page_permissions(base, NULL);
    check_page_permissions(base + 2 * page, NULL);
    check_backing_bytes(runtime, 0);
}

static void test_subrange_release(RuntimeContext *runtime, GuestMemoryContext *root)
{
    const size_t page = MEMORY_PAGE_SIZE;
    MemoryView allocation = allocate_view(root, 0, 7 * page, 0, READ_WRITE);
    uint64_t base = allocation.address;
    unsigned char *data = view_address(allocation);
    memset(data, 0xb6, allocation.size);
    CHECK(memory_protect_subrange(runtime, 0, base + 2 * page, 3 * page, MEMORY_PROTECTION_READ, NULL) ==
          RUNTIME_STATUS_OK);

    CHECK(memory_release_subrange(runtime, 0, base, page) == RUNTIME_STATUS_OK);
    CHECK(memory_release_subrange(runtime, 0, base + 6 * page, page) == RUNTIME_STATUS_OK);
    CHECK(memory_release_subrange(runtime, 0, base + 3 * page, page) == RUNTIME_STATUS_OK);
    check_backing_bytes(runtime, 4 * page);
    check_page_permissions(base, NULL);
    check_page_permissions(base + 3 * page, NULL);
    check_page_permissions(base + 6 * page, NULL);
    check_page_permissions(base + page, "rw-");
    check_page_permissions(base + 2 * page, "r--");
    check_page_permissions(base + 4 * page, "r--");
    check_page_permissions(base + 5 * page, "rw-");
    CHECK(data[page] == 0xb6 && data[2 * page] == 0xb6 && data[4 * page] == 0xb6 && data[5 * page] == 0xb6);

    CHECK(memory_release(root, allocation) == RUNTIME_STATUS_NOT_FOUND);
    CHECK(memory_release_subrange(runtime, 0, base + page, 5 * page) == RUNTIME_STATUS_NOT_FOUND);
    MemoryView reused = allocate_view(root, base + 3 * page, page, 0, READ_WRITE);
    CHECK(*(unsigned char *)view_address(reused) == 0);
    CHECK(memory_release_subrange(runtime, 0, base + page, 5 * page) == RUNTIME_STATUS_NOT_FOUND);
    CHECK(memory_release(root, (MemoryView){base + page, 2 * page}) == RUNTIME_STATUS_OK);
    CHECK(memory_release(root, (MemoryView){base + 4 * page, 2 * page}) == RUNTIME_STATUS_OK);
    CHECK(memory_release(root, reused) == RUNTIME_STATUS_OK);
    check_backing_bytes(runtime, 0);
    MemoryView recovered = allocate_view(root, base, allocation.size, 0, MEMORY_PROTECTION_NONE);
    CHECK(memory_release(root, recovered) == RUNTIME_STATUS_OK);
}

static void test_owned_span(RuntimeContext *runtime, GuestMemoryContext *root)
{
    size_t page = MEMORY_PAGE_SIZE;
    MemoryView first = allocate_view(root, 0, 3 * page, 0, READ_WRITE);
    uint64_t base = first.address;
    CHECK(memory_release_subrange(runtime, 0, base + page, 2 * page) == RUNTIME_STATUS_OK);
    (void)allocate_view(root, base + page, page, 0, READ_WRITE);
    unsigned char *data = view_address(first);
    memset(data, 0xb6, 2 * page);
    CHECK(memory_protect_owned_span(runtime, 0, first, MEMORY_PROTECTION_READ, true) == RUNTIME_STATUS_NOT_FOUND);
    CHECK(data[0] == 0xb6 && data[page] == 0xb6);
    MemoryView span = {base, 2 * page};
    CHECK(memory_protect_subrange(runtime, 0, base, 2 * page, MEMORY_PROTECTION_READ, NULL) == RUNTIME_STATUS_NOT_FOUND);
    CHECK(memory_protect_owned_span(runtime, 0, span, MEMORY_PROTECTION_READ, true) == RUNTIME_STATUS_OK);
    CHECK(data[0] == 0 && data[page] == 0);
    CHECK(memory_release_owned_span(runtime, 0, span) == RUNTIME_STATUS_OK);
    check_backing_bytes(runtime, 0);
}

static void test_invalid_subranges(RuntimeContext *runtime, GuestMemoryContext *root)
{
    const size_t page = MEMORY_PAGE_SIZE;
    MemoryView allocation = allocate_view(root, 0, 2 * page, 0, MEMORY_PROTECTION_NONE);
    uint64_t base = allocation.address;
    MemoryProtection previous = READ_EXECUTE;
    CHECK(memory_commit_subrange(runtime, 0, 0, page, READ_WRITE) == RUNTIME_STATUS_INVALID_ARGUMENT);
    CHECK(memory_commit_subrange(runtime, 0, base, 0, READ_WRITE) == RUNTIME_STATUS_INVALID_ARGUMENT);
    CHECK(memory_commit_subrange(runtime, 0, base, page, MEMORY_PROTECTION_NONE) == RUNTIME_STATUS_INVALID_ARGUMENT);
    CHECK(memory_protect_subrange(runtime, 0, base + 1, page, READ_WRITE, &previous) ==
          RUNTIME_STATUS_INVALID_ARGUMENT);
    CHECK(memory_protect_subrange(runtime, 0, base, page, READ_WRITE | MEMORY_PROTECTION_EXECUTE, &previous) ==
          RUNTIME_STATUS_INVALID_ARGUMENT);
    CHECK(memory_protect_subrange(runtime, 0, base + page, 2 * page, READ_WRITE, &previous) == RUNTIME_STATUS_NOT_FOUND);
    CHECK(previous == READ_EXECUTE);
    CHECK(memory_release_subrange(runtime, 0, base, page - 1) == RUNTIME_STATUS_INVALID_ARGUMENT);
    CHECK(memory_release_subrange(runtime, 0, UINT64_MAX - page + 1, page) == RUNTIME_STATUS_INVALID_ARGUMENT);
    CHECK(memory_advise_subrange(runtime, 0, base + allocation.size, page, MEMORY_ADVICE_DONTNEED) ==
          RUNTIME_STATUS_NOT_FOUND);
    CHECK(memory_advise_subrange(runtime, 0, base, page, UINT32_MAX) == RUNTIME_STATUS_NOT_SUPPORTED);
    check_page_permissions(base, "---");
    check_page_permissions(base + page, "---");
    CHECK(memory_release(root, allocation) == RUNTIME_STATUS_OK);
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
    CHECK(memory_release_subrange(runtime, 0, writer.address, MEMORY_PAGE_SIZE) == RUNTIME_STATUS_NOT_FOUND);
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

static void test_mapping_lifetime(RuntimeContext *runtime, GuestMemoryContext *root)
{
    static const uint16_t name[] = {'S', 'e', 'c', 't', 'i', 'o', 'n'};
    static const uint16_t lower[] = {'s', 'e', 'c', 't', 'i', 'o', 'n'};
    enum { VIEW_BASE = 0x10000000 };
    MemoryMappingCreate create = {.descriptor = -1, .flags = MEMORY_SEC_RESERVE,
                                 .size = 2 * MEMORY_PAGE_SIZE, .name = {name, sizeof(name) / sizeof(*name)}};
    MemoryMappedSection *mapping;
    CHECK(memory_mapping_create(runtime, &create, &mapping) == RUNTIME_STATUS_OK);
    MemoryMappingInfo info = memory_mapping_info(mapping);
    CHECK(info.descriptor >= 0 && info.size == create.size && info.flags == create.flags);
    unsigned char *first = mmap(NULL, info.size, PROT_READ | PROT_WRITE, MAP_SHARED, info.descriptor, 0);
    unsigned char *second = mmap(NULL, info.size, PROT_READ | PROT_WRITE, MAP_SHARED, info.descriptor, 0);
    CHECK(first != MAP_FAILED && second != MAP_FAILED);
    first[MEMORY_PAGE_SIZE] = 0x53;
    CHECK(second[MEMORY_PAGE_SIZE] == 0x53);
    CHECK(!munmap(first, info.size) && !munmap(second, info.size));

    GuestProcess process = {0};
    GuestMemoryContext *child;
    CHECK(memory_context_create(runtime, &process, NON_DEFAULT_WOW64_LIMIT, &child) == RUNTIME_STATUS_OK);
    CHECK(memory_mapping_register(child, mapping, NON_DEFAULT_WOW64_LIMIT - MEMORY_PAGE_SIZE,
                                  info.size, 0, false) == RUNTIME_STATUS_INVALID_ARGUMENT);
    CHECK(memory_mapping_register(child, mapping, VIEW_BASE, info.size, 0, false) == RUNTIME_STATUS_OK);
    CHECK(memory_mapping_register(child, mapping, VIEW_BASE + MEMORY_PAGE_SIZE, MEMORY_PAGE_SIZE, 0, false) ==
          RUNTIME_STATUS_ALREADY_EXISTS);
    CHECK(memory_mapping_register(root, mapping, VIEW_BASE, MEMORY_PAGE_SIZE, MEMORY_PAGE_SIZE, false) ==
          RUNTIME_STATUS_OK);
    CHECK(memory_mapping_commit_range(child, VIEW_BASE, MEMORY_PAGE_SIZE, MEMORY_PAGE_SIZE) == RUNTIME_STATUS_OK);
    uint64_t committed_size;
    bool committed;
    CHECK(memory_mapping_committed_range(root, VIEW_BASE, 0, &committed_size, &committed) == RUNTIME_STATUS_OK);
    CHECK(committed && committed_size == MEMORY_PAGE_SIZE);
    memory_mapping_release(mapping);
    CHECK(memory_mapping_unregister(root, VIEW_BASE) == RUNTIME_STATUS_OK);
    CHECK(fcntl(info.descriptor, F_GETFD) >= 0);

    MemoryMappingName lookup = {lower, sizeof(lower) / sizeof(*lower)};
    CHECK(memory_mapping_open(runtime, lookup, false, &mapping) == RUNTIME_STATUS_NOT_FOUND);
    CHECK(memory_mapping_open(runtime, lookup, true, &mapping) == RUNTIME_STATUS_OK);
    memory_mapping_release(mapping);
    CHECK(memory_context_destroy(runtime, &process) == RUNTIME_STATUS_OK);
    CHECK(fcntl(info.descriptor, F_GETFD) == -1);
    CHECK(memory_mapping_open(runtime, lookup, true, &mapping) == RUNTIME_STATUS_NOT_FOUND);
}

static void check_write_fault(MemoryView reader)
{
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        signal(SIGSEGV, SIG_DFL);
        *(volatile char *)view_address(reader) = '!';
        _exit(EXIT_FAILURE);
    }
    int status;
    CHECK(waitpid(child, &status, 0) == child);
    CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGSEGV);
}

static void test_fixed_file_mapping_across_reservations(RuntimeContext *runtime, GuestMemoryContext *root)
{
    const size_t page = MEMORY_PAGE_SIZE;
    const size_t span_size = 2 * page;
    int file = memfd_create("file-backed-fixed-view", MFD_CLOEXEC);
    CHECK(file >= 0);
    MemoryMappingCreate create = {.descriptor = file, .flags = MEMORY_SEC_COMMIT, .size = span_size};
    MemoryMappedSection *mapping;
    CHECK(memory_mapping_create(runtime, &create, &mapping) == RUNTIME_STATUS_OK);
    const unsigned char markers[] = {0x59, 0x61};
    CHECK(pwrite(file, &markers[0], sizeof(markers[0]), 0) == sizeof(markers[0]));
    CHECK(pwrite(file, &markers[1], sizeof(markers[1]), page) == sizeof(markers[1]));

    GuestProcess process = {0};
    GuestMemoryContext *child;
    CHECK(memory_context_create(runtime, &process, NON_DEFAULT_WOW64_LIMIT, &child) == RUNTIME_STATUS_OK);
    MemoryView span = allocate_view(root, 0, span_size, 0, MEMORY_PROTECTION_NONE);
    CHECK(memory_release(root, span) == RUNTIME_STATUS_OK);
    MemoryView first = allocate_view(root, span.address, page, 0, READ_WRITE);
    MemoryView second = allocate_view(child, span.address + page, page, 0, READ_WRITE);
    *(unsigned char *)view_address(first) = 0x72;
    *(unsigned char *)view_address(second) = 0x87;
    MemoryAllocationRequest request = {.placement.address = span.address, .size = span_size,
                                       .protection = MEMORY_PROTECTION_READ};
    MemoryView mapped;
    CHECK(memory_mapping_map_shared(root, file, 0, &request, true, &mapped) == RUNTIME_STATUS_ALREADY_EXISTS);
    CHECK(*(unsigned char *)view_address(first) == 0x72);
    CHECK(*(unsigned char *)view_address(second) == 0x87);
    CHECK(memory_release(child, second) == RUNTIME_STATUS_OK);
    second = allocate_view(root, span.address + page, page, 0, MEMORY_PROTECTION_NONE);
    CHECK(memory_mapping_map_shared(root, file, 0, &request, true, &mapped) == RUNTIME_STATUS_OK);
    CHECK(mapped.address == span.address && mapped.size == span_size);
    CHECK(*(const unsigned char *)view_address(first) == markers[0]);
    CHECK(*(const unsigned char *)view_address(second) == markers[1]);
    check_page_permissions(first.address, "r--");
    check_page_permissions(second.address, "r--");
    CHECK(memory_release_owned_span(runtime, 0, mapped) == RUNTIME_STATUS_OK);
    CHECK(memory_context_destroy(runtime, &process) == RUNTIME_STATUS_OK);
    memory_mapping_release(mapping);
    CHECK(close(file) == 0);
}

static void test_file_mapping_coherence(RuntimeContext *runtime, GuestMemoryContext *root)
{
    static const char original[] = "original data";
    static const char flushed[] = "flushed bytes";
    static const char unmapped[] = "unmapped data";
    const size_t page = MEMORY_PAGE_SIZE;
    const size_t payload_offset = page + 31;
    int file = memfd_create("file-backed-shared-views", MFD_CLOEXEC);
    CHECK(file >= 0);
    MemoryMappingCreate create = {.descriptor = file, .flags = MEMORY_SEC_COMMIT, .size = 2 * page + 1};
    MemoryMappedSection *mapping;
    CHECK(memory_mapping_create(runtime, &create, &mapping) == RUNTIME_STATUS_OK);
    CHECK(pwrite(file, original, sizeof(original), payload_offset) == (ssize_t)sizeof(original));
    int descriptor = memory_mapping_info(mapping).descriptor;
    int duplicate = dup(descriptor);
    CHECK(duplicate >= 0);

    GuestProcess process = {0};
    GuestMemoryContext *child;
    CHECK(memory_context_create(runtime, &process, NON_DEFAULT_WOW64_LIMIT, &child) == RUNTIME_STATUS_OK);
    MemoryView reservation = allocate_view(child, 0, page, 0, MEMORY_PROTECTION_NONE);
    MemoryAllocationRequest request = {.placement.address = reservation.address, .size = page,
                                       .protection = MEMORY_PROTECTION_READ};
    MemoryView reader;
    CHECK(memory_mapping_map_shared(child, duplicate, page, &request, true, &reader) == RUNTIME_STATUS_OK);
    request = (MemoryAllocationRequest){.size = 3 * page, .protection = READ_WRITE};
    MemoryView writer;
    CHECK(memory_mapping_map_shared(root, duplicate, 0, &request, false, &writer) == RUNTIME_STATUS_OK);
    request.protection = MEMORY_PROTECTION_READ;
    MemoryView second_reader;
    CHECK(memory_mapping_map_shared(root, duplicate, 0, &request, false, &second_reader) == RUNTIME_STATUS_OK);
    memory_mapping_release(mapping);
    CHECK(close(duplicate) == 0);
    CHECK(memcmp((const char *)view_address(reader) + 31, original, sizeof(original)) == 0);
    check_write_fault(reader);

    char *payload = (char *)view_address(writer) + payload_offset;
    memcpy(payload, flushed, sizeof(flushed));
    CHECK(memory_flush_owned_span(runtime, 0, (MemoryView){writer.address + page, page}) == RUNTIME_STATUS_OK);
    CHECK(memcmp((const char *)view_address(reader) + 31, flushed, sizeof(flushed)) == 0);
    CHECK(memcmp((const char *)view_address(second_reader) + payload_offset, flushed, sizeof(flushed)) == 0);
    check_page_permissions(reader.address, "r--");
    check_write_fault(reader);

    memcpy(payload, unmapped, sizeof(unmapped));
    CHECK(memory_release_owned_span(runtime, 0, writer) == RUNTIME_STATUS_OK);
    CHECK(memcmp((const char *)view_address(reader) + 31, unmapped, sizeof(unmapped)) == 0);
    CHECK(memcmp((const char *)view_address(second_reader) + payload_offset, unmapped, sizeof(unmapped)) == 0);
    check_write_fault(second_reader);
    char persisted[sizeof(unmapped)];
    CHECK(pread(file, persisted, sizeof(persisted), payload_offset) == (ssize_t)sizeof(persisted));
    CHECK(memcmp(persisted, unmapped, sizeof(persisted)) == 0);
    CHECK(lseek(file, 0, SEEK_END) == (off_t)create.size);
    CHECK(close(file) == 0);

    CHECK(memory_release(root, second_reader) == RUNTIME_STATUS_OK);
    CHECK(fcntl(descriptor, F_GETFD) >= 0);
    CHECK(memory_context_destroy(runtime, &process) == RUNTIME_STATUS_OK);
    CHECK(fcntl(descriptor, F_GETFD) == -1 && errno == EBADF);
    check_page_permissions(reader.address, NULL);
}

static void test_invalid_pe_headers(RuntimeContext *runtime)
{
    int descriptor = memfd_create("invalid-image", MFD_CLOEXEC);
    CHECK(descriptor >= 0);
    const unsigned char dos[64] = {[0] = 'M', [1] = 'Z', [60] = 0xff, [61] = 0xff};
    CHECK(write(descriptor, dos, sizeof(dos)) == (ssize_t)sizeof(dos));
    MemoryImageInfo info;
    CHECK(memory_image_read(descriptor, &info) == RUNTIME_STATUS_INVALID_ARGUMENT);
    MemoryMappingCreate create = {.descriptor = descriptor, .flags = MEMORY_SEC_IMAGE};
    MemoryMappedSection *mapping;
    CHECK(memory_mapping_create(runtime, &create, &mapping) == RUNTIME_STATUS_INVALID_ARGUMENT && !mapping);
    CHECK(lseek(descriptor, 0, SEEK_CUR) == (off_t)sizeof(dos));
    CHECK(!close(descriptor));
}

int main(void)
{
    GuestMemoryContext *root;
    RuntimeContext *runtime = start_runtime(&root);
    FileBackingFixture file = {0};
    test_contexts(runtime, root);
    test_free_ranges(root);
    test_subrange_protect(runtime, root);
    test_subrange_commit_and_discard(runtime, root);
    test_subrange_release(runtime, root);
    test_owned_span(runtime, root);
    test_invalid_subranges(runtime, root);
    test_anonymous_aliases(runtime, root);
    test_file_aliases(runtime, root, &file);
    test_mapping_lifetime(runtime, root);
    test_fixed_file_mapping_across_reservations(runtime, root);
    test_file_mapping_coherence(runtime, root);
    test_invalid_pe_headers(runtime);
    test_address_limits(runtime, root);
    test_server_and_hot_path(runtime, root);
    CHECK(runtime_shutdown(runtime) == RUNTIME_STATUS_OK);
    CHECK(runtime_initialize(runtime) == RUNTIME_STATUS_OK);
    CHECK(memory_context_get(runtime, NULL, &root) == RUNTIME_STATUS_OK);
    CHECK(runtime_destroy(runtime) == RUNTIME_STATUS_OK);
    puts("memory tests passed");
    return EXIT_SUCCESS;
}
