#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "logging.h"
#include "memory.h"
#include "runtime.h"
#include "translation.h"

#define CHECK(condition) do { \
    if (!(condition)) { \
        fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition); \
        exit(EXIT_FAILURE); \
    } \
} while (0)

enum {
    TEST_PAGE_SIZE = 4096,
    TEST_ENGINE_VIEW_SIZE = 2 * 1024 * 1024,
    TEST_ENTRY_POINT = 0x401000,
    TEST_WOW64_LIMIT = 0x30000000,
    TEST_ROOT_PID = 100
};

struct GuestProcess {
    uint64_t pid;
    TranslationMachine machine;
};

typedef struct BridgeFixture {
    RuntimeContext *runtime;
    GuestProcess *current_process;
    uint64_t active_context;
    uint64_t switches[4];
    unsigned int switch_count;
    unsigned int wow64_initializations;
    unsigned int entries;
    unsigned int attached_threads;
    unsigned int exceptions;
    unsigned int published_ranges;
    unsigned int removed_ranges;
    uint64_t removed_pid;
    TranslationFexEngineView teardown_view;
    int fail_wow64_initialize;
    int fail_attach;
    int fail_code_map;
    int fail_code_unmap;
    TranslationFexEngineView initializer_view;
    MemoryView protected_page;
} BridgeFixture;

static void create_process(RuntimeContext *runtime, GuestProcess *process)
{
    if (process->pid == TEST_ROOT_PID)
        return;
    GuestMemoryContext *context;
    uint64_t limit = process->machine == TRANSLATION_MACHINE_WOW64 ? TEST_WOW64_LIMIT : 0;
    CHECK(memory_context_create(runtime, process, limit, &context) == RUNTIME_STATUS_OK);
}

static const char *const process_dependencies[] = {"memory", NULL};

static const RuntimeModule processes_fixture = {
    .name = "processes",
    .dependencies = process_dependencies,
    .on_process_created = create_process
};

static TranslationGuest guest_identity(GuestProcess *process)
{
    return (TranslationGuest){process, process->pid, process->machine};
}

static RuntimeStatus identify_guest(void *data, GuestProcess *process, TranslationGuest *out_guest)
{
    (void)data;
    *out_guest = guest_identity(process);
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus current_guest(void *data, TranslationGuest *out_guest)
{
    BridgeFixture *fixture = data;
    if (!fixture->current_process)
        return RUNTIME_STATUS_NOT_FOUND;
    *out_guest = guest_identity(fixture->current_process);
    return RUNTIME_STATUS_OK;
}

static uint64_t switch_context(void *data, uint64_t context_id)
{
    BridgeFixture *fixture = data;
    CHECK(fixture->switch_count < sizeof(fixture->switches) / sizeof(fixture->switches[0]));
    fixture->switches[fixture->switch_count++] = context_id;
    uint64_t previous_context = fixture->active_context;
    fixture->active_context = context_id;
    return previous_context;
}

static RuntimeStatus initialize_wow64(void *data)
{
    BridgeFixture *fixture = data;
    CHECK(fixture->active_context == 0);
    CHECK(fixture->current_process->machine == TRANSLATION_MACHINE_WOW64);
    ++fixture->wow64_initializations;
    if (fixture->fail_wow64_initialize)
        return RUNTIME_STATUS_IO_ERROR;
    fixture->initializer_view = (TranslationFexEngineView){.size = TEST_ENGINE_VIEW_SIZE, .commit = 1, .wide = 1};
    CHECK(translation_fex_unix_table[16](&fixture->initializer_view) == 0);
    return RUNTIME_STATUS_OK;
}

static GuestMemoryContext *memory_context(RuntimeContext *runtime, GuestProcess *process)
{
    GuestMemoryContext *context;
    if (process && process->pid == TEST_ROOT_PID)
        process = NULL;
    CHECK(memory_context_get(runtime, process, &context) == RUNTIME_STATUS_OK);
    return context;
}

static RuntimeStatus enter(void *data, const TranslationGuest *guest, uintptr_t entry)
{
    BridgeFixture *fixture = data;
    CHECK(guest->process == fixture->current_process && guest->pid == guest->process->pid);
    CHECK(guest->machine == guest->process->machine);
    CHECK(entry == TEST_ENTRY_POINT);
    CHECK(fixture->active_context == memory_context_id(memory_context(fixture->runtime, guest->process)));
    CHECK(fixture->attached_threads > fixture->entries);
    ++fixture->entries;
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus attach_thread(void *data)
{
    BridgeFixture *fixture = data;
    ++fixture->attached_threads;
    return fixture->fail_attach ? RUNTIME_STATUS_OUT_OF_MEMORY : RUNTIME_STATUS_OK;
}

static RuntimeStatus handle_exception(void *data, GuestProcess *process, void *exception_context)
{
    BridgeFixture *fixture = data;
    CHECK(process == fixture->current_process);
    CHECK(exception_context == &fixture->exceptions);
    ++fixture->exceptions;
    return RUNTIME_STATUS_OK;
}

static void check_mapping_permissions(uintptr_t address, const char *expected);

static RuntimeStatus set_code_range(void *data, const TranslationGuest *guest, uintptr_t address,
                                    size_t size, uint32_t enable)
{
    BridgeFixture *fixture = data;
    CHECK(guest->machine == TRANSLATION_MACHINE_ARM64EC && guest->pid == guest->process->pid);
    CHECK(address && !(address % TEST_PAGE_SIZE) && size == TEST_PAGE_SIZE);
    CHECK((memory_context_id(memory_context(fixture->runtime, guest->process)) == 0) ==
          (guest->pid == TEST_ROOT_PID));
    if (enable) {
        if (fixture->fail_code_map)
            return RUNTIME_STATUS_OUT_OF_MEMORY;
        ++fixture->published_ranges;
    } else {
        if (fixture->fail_code_unmap)
            return RUNTIME_STATUS_IO_ERROR;
        if (fixture->teardown_view.address)
            check_mapping_permissions(fixture->teardown_view.address, "rw-");
        ++fixture->removed_ranges;
        fixture->removed_pid = guest->pid;
    }
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus protect_code(void *data, const TranslationGuest *guest, uintptr_t address, uint32_t enable)
{
    BridgeFixture *fixture = data;
    CHECK(address == fixture->protected_page.address);
    CHECK(guest->process == fixture->current_process);
    GuestMemoryContext *context = memory_context(fixture->runtime, guest->process);
    MemoryProtection protection = MEMORY_PROTECTION_READ;
    if (!enable)
        protection |= MEMORY_PROTECTION_WRITE;
    return memory_protect(context, fixture->protected_page, protection);
}

static const TranslationFexBridge bridge_operations = {
    .identify_guest = identify_guest,
    .current_guest = current_guest,
    .switch_memory_context = switch_context,
    .initialize_wow64_process = initialize_wow64,
    .enter = enter,
    .attach_thread = attach_thread,
    .handle_exception = handle_exception,
    .set_code_range = set_code_range,
    .protect_code = protect_code
};

static bool is_root_guest(void *data, const GuestProcess *process)
{
    (void)data;
    return process && process->pid == TEST_ROOT_PID;
}

static void start_runtime(BridgeFixture *fixture, bool root_only)
{
    CHECK(runtime_create(&fixture->runtime) == RUNTIME_STATUS_OK);
    CHECK(runtime_register_module(fixture->runtime, &processes_fixture) == RUNTIME_STATUS_OK);
#if defined(__ELF__)
    CHECK(runtime_discover_modules(fixture->runtime) == RUNTIME_STATUS_OK);
#else
    CHECK(runtime_register_module(fixture->runtime, &logging_module) == RUNTIME_STATUS_OK);
    CHECK(runtime_register_module(fixture->runtime, &carafe_module_memory) == RUNTIME_STATUS_OK);
    CHECK(runtime_register_module(fixture->runtime, &carafe_module_translation) == RUNTIME_STATUS_OK);
#endif
    CHECK(translation_get_jit_hot_path(fixture->runtime) == NULL);
    CHECK(runtime_initialize(fixture->runtime) == RUNTIME_STATUS_OK);
    TranslationFexBridge operations = bridge_operations;
    operations.is_root_guest = is_root_guest;
    if (root_only)
        operations.switch_memory_context = NULL;
    CHECK(translation_register_fex_bridge(fixture->runtime, &operations, fixture) == RUNTIME_STATUS_OK);
    CHECK(translation_register_fex_bridge(fixture->runtime, &operations, fixture) ==
          RUNTIME_STATUS_ALREADY_EXISTS);
}

static void select_guest(BridgeFixture *fixture, GuestProcess *process)
{
    fixture->current_process = process;
    fixture->active_context = memory_context_id(memory_context(fixture->runtime, process));
}

static void test_hot_path_and_wow64(BridgeFixture *fixture, GuestProcess *wow64, GuestProcess *arm64ec)
{
    RuntimeContext *runtime = fixture->runtime;
    const TranslationHotPath *hot_path = hot_path_get_translation(runtime_hot_path(runtime));
    CHECK(hot_path != NULL);

    select_guest(fixture, arm64ec);
    fixture->fail_attach = 1;
    CHECK(hot_path->execute(runtime, arm64ec, TEST_ENTRY_POINT) == RUNTIME_STATUS_OUT_OF_MEMORY);
    CHECK(fixture->entries == 0 && fixture->wow64_initializations == 0);
    fixture->fail_attach = 0;
    CHECK(hot_path->execute(runtime, arm64ec, TEST_ENTRY_POINT) == RUNTIME_STATUS_OK);
    CHECK(fixture->entries == 1 && fixture->wow64_initializations == 0);

    select_guest(fixture, wow64);
    uint64_t child_context = fixture->active_context;
    fixture->fail_attach = 1;
    CHECK(hot_path->execute(runtime, wow64, TEST_ENTRY_POINT) == RUNTIME_STATUS_OUT_OF_MEMORY);
    CHECK(fixture->wow64_initializations == 0 && fixture->switch_count == 0);
    fixture->fail_attach = 0;
    fixture->fail_wow64_initialize = 1;
    CHECK(hot_path->execute(runtime, wow64, TEST_ENTRY_POINT) == RUNTIME_STATUS_IO_ERROR);
    CHECK(fixture->active_context == child_context && fixture->entries == 1);
    fixture->fail_wow64_initialize = 0;
    CHECK(hot_path->execute(runtime, wow64, TEST_ENTRY_POINT) == RUNTIME_STATUS_OK);
    CHECK(hot_path->execute(runtime, wow64, TEST_ENTRY_POINT) == RUNTIME_STATUS_OK);
    CHECK(fixture->entries == 3 && fixture->wow64_initializations == 2);
    CHECK(fixture->switch_count == 4);
    CHECK(fixture->switches[0] == 0 && fixture->switches[1] == child_context);
    CHECK(fixture->switches[2] == 0 && fixture->switches[3] == child_context);
    CHECK(hot_path->handle_exception(runtime, wow64, &fixture->exceptions) == RUNTIME_STATUS_OK);
    CHECK(fixture->exceptions == 1);
}

static void test_root_bootstrap(void)
{
    BridgeFixture fixture = {0};
    start_runtime(&fixture, true);
    RuntimeContext *runtime = fixture.runtime;
    const TranslationHotPath *hot_path = hot_path_get_translation(runtime_hot_path(runtime));
    GuestProcess wow64_child = {101, TRANSLATION_MACHINE_WOW64};
    CHECK(runtime_notify_process_created(runtime, &wow64_child) == RUNTIME_STATUS_OK);
    select_guest(&fixture, &wow64_child);
    CHECK(hot_path->execute(runtime, &wow64_child, TEST_ENTRY_POINT) == RUNTIME_STATUS_NOT_SUPPORTED);
    CHECK(fixture.wow64_initializations == 0 && fixture.entries == 0);

    GuestProcess wow64_root = {TEST_ROOT_PID, TRANSLATION_MACHINE_WOW64};
    select_guest(&fixture, &wow64_root);
    CHECK(hot_path->execute(runtime, &wow64_root, TEST_ENTRY_POINT) == RUNTIME_STATUS_OK);
    CHECK(fixture.wow64_initializations == 1 && fixture.entries == 1 && fixture.switch_count == 0);

    GuestProcess arm64ec_root = {TEST_ROOT_PID, TRANSLATION_MACHINE_ARM64EC};
    select_guest(&fixture, &arm64ec_root);
    CHECK(hot_path->execute(runtime, &arm64ec_root, TEST_ENTRY_POINT) == RUNTIME_STATUS_OK);
    CHECK(fixture.wow64_initializations == 1 && fixture.entries == 2 && fixture.switch_count == 0);
    TranslationFexMemory jit = {.size = TEST_PAGE_SIZE};
    CHECK(translation_fex_unix_call(TRANSLATION_FEX_ALLOCATE, &jit) == 0);
    CHECK(fixture.published_ranges == 1 && jit.rx && jit.rw && jit.rx != jit.rw);
    CHECK(translation_fex_unix_call(TRANSLATION_FEX_RELEASE, &jit) == 0);
    CHECK(fixture.removed_ranges == 1 && fixture.removed_pid == TEST_ROOT_PID);
    CHECK(runtime_destroy(runtime) == RUNTIME_STATUS_OK);
}

static RuntimeStatus capture_stats(void *data, const char *line)
{
    unsigned int *emitted = data;
    CHECK(strstr(line, "4096 of 8192 bytes") != NULL);
    ++*emitted;
    return RUNTIME_STATUS_OK;
}

static void test_stats_and_heap(RuntimeContext *runtime)
{
    TranslationFexStatsArea stats = {.map_size = TEST_PAGE_SIZE / 2, .max_size = 2 * TEST_PAGE_SIZE};
    CHECK(translation_fex_unix_call(4, &stats) == 0);
    CHECK(stats.base && stats.base % TEST_PAGE_SIZE == 0);
    CHECK(*(const unsigned char *)(uintptr_t)stats.base == 0);
    stats.map_size = TEST_PAGE_SIZE;
    CHECK(translation_fex_unix_call(4, &stats) == 0);
    CHECK(translation_fex_unix_call(5, NULL) == 0);
    CHECK(translation_fex_unix_call(4, NULL) != 0);
    unsigned int emitted = 0;
    CHECK(logging_collect_snapshot(runtime, LOGGING_DIAGNOSTIC_FEX, capture_stats, &emitted) == RUNTIME_STATUS_OK);
    CHECK(emitted == 1);

    TranslationFexHeap heap = {.size = 32, .zero = 1};
    CHECK(translation_fex_unix_call(12, &heap) == 0);
    unsigned char *bytes = (unsigned char *)(uintptr_t)heap.pointer;
    for (size_t index = 0; index < heap.size; ++index)
        CHECK(bytes[index] == 0);
    bytes[0] = 0x42;
    heap.zero = 0;
    heap.size *= 2;
    CHECK(translation_fex_unix_call(13, &heap) == 0);
    CHECK(*(const unsigned char *)(uintptr_t)heap.pointer == 0x42);
    CHECK(translation_fex_unix_call(14, &heap) == 0 && heap.pointer == 0);
}

static void test_unix_table(BridgeFixture *fixture, GuestProcess *wow64)
{
    for (uint32_t slot = 0; slot < TRANSLATION_FEX_UNIX_CALL_COUNT; ++slot)
        CHECK(translation_fex_unix_table[slot] != NULL);
    const uint32_t unsupported[] = {0, 1, 2, 3, 6, 17, UINT32_MAX};
    for (size_t index = 0; index < sizeof(unsupported) / sizeof(unsupported[0]); ++index)
        CHECK((uint32_t)translation_fex_unix_call(unsupported[index], NULL) == UINT32_C(0xc00000bb));
    TranslationFexQuery query = {.version = 2, .size = sizeof(query)};
    const unsigned int attachments_before = fixture->attached_threads;
    CHECK((uint32_t)translation_fex_unix_call(7, &query) == UINT32_C(0xc0000059));
    query.version = 3;
    CHECK(translation_fex_unix_call(7, &query) == 0);
    CHECK(translation_fex_unix_call(11, NULL) == 0);
    CHECK(fixture->attached_threads == attachments_before + 2);

    test_stats_and_heap(fixture->runtime);
    select_guest(fixture, wow64);
    TranslationFexMemory jit = {.size = TEST_PAGE_SIZE};
    CHECK(translation_fex_unix_call(8, &jit) == 0 && jit.rx && jit.rw && jit.rx != jit.rw);
    *(unsigned char *)(uintptr_t)jit.rw = 0x6a;
    CHECK(translation_fex_unix_call(10, &jit) == 0);
    CHECK(*(const unsigned char *)(uintptr_t)jit.rx == 0x6a);
    CHECK(translation_fex_unix_call(9, &jit) == 0);
    CHECK((uint32_t)translation_fex_unix_call(10, &jit) == UINT32_C(0xc000000d));
}

static void check_mapping_permissions(uintptr_t address, const char *expected)
{
    FILE *maps = fopen("/proc/self/maps", "r");
    CHECK(maps != NULL);
    char line[256];
    int found = 0;
    while (fgets(line, sizeof(line), maps)) {
        unsigned long long first, limit;
        char permissions[5];
        if (sscanf(line, "%llx-%llx %4s", &first, &limit, permissions) == 3 &&
            address >= first && address < limit) {
            CHECK(expected && strncmp(permissions, expected, strlen(expected)) == 0);
            found = 1;
            break;
        }
    }
    CHECK(fclose(maps) == 0 && found == (expected != NULL));
}

static void test_protection(BridgeFixture *fixture, GuestProcess *process)
{
    select_guest(fixture, process);
    const MemoryAllocationRequest request = {
        .size = TEST_PAGE_SIZE,
        .protection = MEMORY_PROTECTION_READ | MEMORY_PROTECTION_WRITE
    };
    RuntimeContext *runtime = fixture->runtime;
    GuestMemoryContext *context = memory_context(runtime, process);
    CHECK(memory_allocate(context, &request, &fixture->protected_page) == RUNTIME_STATUS_OK);
    TranslationFexProtection protection = {.address = fixture->protected_page.address, .enable = 1};
    CHECK(translation_fex_unix_call(15, &protection) == 0);
    check_mapping_permissions(protection.address, "r--");

    const TranslationJitHotPath *jit = translation_get_jit_hot_path(runtime);
    TranslationGuest guest = guest_identity(process);
    CHECK(jit->protect_code(runtime, &guest, protection.address, 0) == RUNTIME_STATUS_OK);
    check_mapping_permissions(protection.address, "rw-");
    CHECK(jit->protect_code(runtime, &guest, protection.address + 1, 1) == RUNTIME_STATUS_INVALID_ARGUMENT);
    CHECK(memory_release(context, fixture->protected_page) == RUNTIME_STATUS_OK);
}

static MemoryView engine_memory(const TranslationFexEngineView *view)
{
    size_t rounded_size = ((size_t)view->size + TEST_PAGE_SIZE - 1) & ~(size_t)(TEST_PAGE_SIZE - 1);
    return (MemoryView){view->address, rounded_size};
}

static void test_engine_views(BridgeFixture *fixture, GuestProcess *wow64, GuestProcess *arm64ec)
{
    RuntimeContext *runtime = fixture->runtime;
    GuestMemoryContext *root = memory_context(runtime, NULL);
    GuestMemoryContext *wow64_context = memory_context(runtime, wow64);
    CHECK(fixture->initializer_view.address >= MEMORY_WIDE_BASE);
    CHECK(memory_release(wow64_context, engine_memory(&fixture->initializer_view)) == RUNTIME_STATUS_NOT_FOUND);

    select_guest(fixture, arm64ec);
    GuestMemoryContext *child = memory_context(runtime, arm64ec);
    TranslationFexEngineView wide = {.size = TEST_ENGINE_VIEW_SIZE - 1, .commit = 1, .wide = 1};
    CHECK(translation_fex_unix_call(16, &wide) == 0);
    CHECK(wide.address >= UINT64_C(0x100000000) && wide.size == TEST_ENGINE_VIEW_SIZE - 1);
    check_mapping_permissions(wide.address, "rw-");
    CHECK(memory_release(root, engine_memory(&wide)) == RUNTIME_STATUS_NOT_FOUND);
    uint64_t same_address = wide.address;
    CHECK(memory_release(child, engine_memory(&wide)) == RUNTIME_STATUS_OK);

    wide = (TranslationFexEngineView){.address = same_address, .size = TEST_PAGE_SIZE};
    CHECK(translation_fex_unix_call(16, &wide) == 0 && wide.address == same_address);
    check_mapping_permissions(wide.address, "---");
    CHECK(memory_release(child, engine_memory(&wide)) == RUNTIME_STATUS_OK);
    wide.wide = 2;
    CHECK((uint32_t)translation_fex_unix_call(16, &wide) == UINT32_C(0xc000000d) && wide.address == same_address);

    wide = (TranslationFexEngineView){.address = TEST_ENTRY_POINT, .size = TEST_PAGE_SIZE, .wide = 1};
    CHECK(translation_fex_unix_call(16, &wide) == 0 && wide.address == TEST_ENTRY_POINT);
    CHECK(memory_release(child, engine_memory(&wide)) == RUNTIME_STATUS_OK);
}

static void test_jit_lifetime(BridgeFixture *fixture, GuestProcess *wow64, GuestProcess *first_arm64ec,
                              GuestProcess *second_arm64ec)
{
    RuntimeContext *runtime = fixture->runtime;
    GuestMemoryContext *root = memory_context(runtime, NULL);
    const TranslationJitHotPath *jit = translation_get_jit_hot_path(runtime);
    CHECK(jit != NULL);
    TranslationGuest shared = guest_identity(wow64);
    TranslationGuest first_guest = guest_identity(first_arm64ec);
    TranslationGuest second_guest = guest_identity(second_arm64ec);
    TranslationCodeRange shared_range, first_range, second_range, found;

    fixture->fail_code_map = 1;
    CHECK(jit->allocate(runtime, &first_guest, TEST_PAGE_SIZE, &first_range) == RUNTIME_STATUS_OUT_OF_MEMORY);
    CHECK(!first_range.executable && !first_range.writable);
    fixture->fail_code_map = 0;
    CHECK(jit->allocate(runtime, &shared, TEST_PAGE_SIZE, &shared_range) == RUNTIME_STATUS_OK);
    CHECK(jit->allocate(runtime, &first_guest, TEST_PAGE_SIZE, &first_range) == RUNTIME_STATUS_OK);
    CHECK(jit->allocate(runtime, &second_guest, TEST_PAGE_SIZE, &second_range) == RUNTIME_STATUS_OK);
    CHECK(fixture->published_ranges == 2);
    check_mapping_permissions(shared_range.executable, "r-x");
    check_mapping_permissions(shared_range.writable, "rw-");
    *(unsigned char *)(shared_range.writable + 2) = 0x83;
    CHECK(jit->flush(runtime, &shared, shared_range.executable + 2, 1) == RUNTIME_STATUS_OK);
    CHECK(*(const unsigned char *)(shared_range.executable + 2) == 0x83);
    CHECK(jit->flush(runtime, &shared, shared_range.executable + 2, shared_range.size) ==
          RUNTIME_STATUS_INVALID_ARGUMENT);
    CHECK(jit->find_code_range(runtime, &first_guest, first_range.executable + 2, &found) == RUNTIME_STATUS_OK);
    CHECK(found.executable == first_range.executable && found.size == first_range.size);
    CHECK(jit->release(runtime, &second_guest, first_range.executable, first_range.size) ==
          RUNTIME_STATUS_NOT_FOUND);
    CHECK(jit->release(runtime, &first_guest, first_range.executable + 2, first_range.size) ==
          RUNTIME_STATUS_INVALID_ARGUMENT);
    fixture->fail_code_unmap = 1;
    CHECK(jit->release(runtime, &first_guest, first_range.executable, first_range.size) == RUNTIME_STATUS_IO_ERROR);
    CHECK(jit->find_code_range(runtime, &first_guest, first_range.executable, &found) == RUNTIME_STATUS_OK);
    fixture->fail_code_unmap = 0;

    CHECK(runtime_notify_process_exited(runtime, first_arm64ec) == RUNTIME_STATUS_OK);
    CHECK(fixture->removed_ranges == 1 && fixture->removed_pid == first_guest.pid);
    GuestMemoryContext *exited_context;
    CHECK(memory_context_get(runtime, first_arm64ec, &exited_context) == RUNTIME_STATUS_NOT_FOUND);
    CHECK(jit->find_code_range(runtime, &first_guest, first_range.executable, &found) == RUNTIME_STATUS_NOT_FOUND);
    CHECK(jit->find_code_range(runtime, &second_guest, second_range.executable, &found) == RUNTIME_STATUS_OK);
    CHECK(jit->find_code_range(runtime, &shared, shared_range.executable, &found) == RUNTIME_STATUS_OK);
    CHECK(jit->allocate(runtime, &first_guest, TEST_PAGE_SIZE, &found) == RUNTIME_STATUS_NOT_FOUND);

    CHECK(runtime_notify_process_exited(runtime, wow64) == RUNTIME_STATUS_OK);
    CHECK(jit->find_code_range(runtime, &shared, shared_range.executable, &found) == RUNTIME_STATUS_OK);
    CHECK(*(const unsigned char *)(shared_range.executable + 2) == 0x83);
    CHECK(memory_release(root, engine_memory(&fixture->initializer_view)) == RUNTIME_STATUS_OK);
    CHECK(jit->release(runtime, &shared, shared_range.executable, shared_range.size) == RUNTIME_STATUS_OK);
    CHECK(runtime_notify_process_exited(runtime, second_arm64ec) == RUNTIME_STATUS_OK);
    CHECK(fixture->removed_ranges == 2 && fixture->removed_pid == second_guest.pid);
    MemoryNativeHeapStats stats;
    CHECK(memory_native_heap_stats(runtime, &stats) == RUNTIME_STATUS_OK && !stats.backing_bytes);
}

static void test_arm64ec_child_pe_jit_cycles(BridgeFixture *fixture)
{
    enum { CHILD_CYCLES = 8, CHILD_RANGES = 3, FIRST_CHILD_PID = 401 };
    RuntimeContext *runtime = fixture->runtime;
    const TranslationJitHotPath *jit = translation_get_jit_hot_path(runtime);
    MemoryNativeHeapStats baseline;
    CHECK(memory_native_heap_stats(runtime, &baseline) == RUNTIME_STATUS_OK);
    for (unsigned int cycle = 0; cycle < CHILD_CYCLES; ++cycle) {
        GuestProcess child = {FIRST_CHILD_PID + cycle, TRANSLATION_MACHINE_ARM64EC};
        CHECK(runtime_notify_process_created(runtime, &child) == RUNTIME_STATUS_OK);
        select_guest(fixture, &child);
        const unsigned int published_before = fixture->published_ranges;
        const unsigned int removed_before = fixture->removed_ranges;
        fixture->teardown_view = (TranslationFexEngineView){.size = TEST_PAGE_SIZE, .commit = 1, .wide = 1};
        CHECK(translation_fex_unix_call(TRANSLATION_FEX_ALLOCATE_ENGINE_VIEW, &fixture->teardown_view) == 0);
        TranslationFexMemory code[CHILD_RANGES];
        for (size_t range = 0; range < CHILD_RANGES; ++range) {
            code[range] = (TranslationFexMemory){.size = TEST_PAGE_SIZE};
            CHECK(translation_fex_unix_call(TRANSLATION_FEX_ALLOCATE, &code[range]) == 0);
            CHECK(code[range].rx && code[range].rw && code[range].rx != code[range].rw);
            *(unsigned char *)(uintptr_t)code[range].rw = (unsigned char)(range + 1);
            CHECK(translation_fex_unix_call(TRANSLATION_FEX_FLUSH, &code[range]) == 0);
            CHECK(*(const unsigned char *)(uintptr_t)code[range].rx == range + 1);
        }
        CHECK(fixture->published_ranges == published_before + CHILD_RANGES);
        CHECK(translation_fex_unix_call(TRANSLATION_FEX_RELEASE, &code[0]) == 0);
        CHECK(fixture->removed_ranges == removed_before + 1);
        if (cycle % 2) {
            fixture->fail_code_unmap = 1;
            CHECK(translation_release_guest_jit(runtime, &child) == RUNTIME_STATUS_IO_ERROR);
            fixture->fail_code_unmap = 0;
            CHECK(fixture->removed_ranges == removed_before + 1);
            check_mapping_permissions(code[1].rx, "r-x");
            CHECK(translation_release_guest_jit(runtime, &child) == RUNTIME_STATUS_OK);
            CHECK(translation_release_guest_jit(runtime, &child) == RUNTIME_STATUS_OK);
            CHECK(fixture->removed_ranges == removed_before + CHILD_RANGES);
            for (size_t range = 0; range < CHILD_RANGES; ++range) {
                check_mapping_permissions(code[range].rx, NULL);
                check_mapping_permissions(code[range].rw, NULL);
            }
            GuestMemoryContext *context = memory_context(runtime, &child);
            CHECK(memory_release(context, engine_memory(&fixture->teardown_view)) == RUNTIME_STATUS_OK);
        }
        CHECK(runtime_notify_process_exited(runtime, &child) == RUNTIME_STATUS_OK);
        CHECK(fixture->removed_ranges == removed_before + CHILD_RANGES && fixture->removed_pid == child.pid);
        check_mapping_permissions(fixture->teardown_view.address, NULL);
        fixture->teardown_view = (TranslationFexEngineView){0};
        select_guest(fixture, NULL);

        GuestMemoryContext *context;
        CHECK(memory_context_get(runtime, &child, &context) == RUNTIME_STATUS_NOT_FOUND);
        TranslationGuest guest = guest_identity(&child);
        for (size_t range = 0; range < CHILD_RANGES; ++range) {
            TranslationCodeRange found;
            CHECK(jit->find_code_range(runtime, &guest, code[range].rx, &found) == RUNTIME_STATUS_NOT_FOUND);
            check_mapping_permissions(code[range].rx, NULL);
            check_mapping_permissions(code[range].rw, NULL);
        }
        MemoryNativeHeapStats stats;
        CHECK(memory_native_heap_stats(runtime, &stats) == RUNTIME_STATUS_OK);
        CHECK(stats.backing_bytes == baseline.backing_bytes);
    }
}

static void test_failed_exit_unregister_preserves_slot(BridgeFixture *fixture)
{
    RuntimeContext *runtime = fixture->runtime;
    GuestProcess exiting = {301, TRANSLATION_MACHINE_ARM64EC};
    GuestProcess survivor = {302, TRANSLATION_MACHINE_ARM64EC};
    CHECK(runtime_notify_process_created(runtime, &exiting) == RUNTIME_STATUS_OK);
    CHECK(runtime_notify_process_created(runtime, &survivor) == RUNTIME_STATUS_OK);
    TranslationGuest exiting_guest = guest_identity(&exiting);
    TranslationGuest survivor_guest = guest_identity(&survivor);
    const TranslationJitHotPath *jit = translation_get_jit_hot_path(runtime);
    TranslationCodeRange original, occupied, replacement, found;
    CHECK(jit->allocate(runtime, &exiting_guest, TEST_PAGE_SIZE, &original) == RUNTIME_STATUS_OK);
    CHECK(jit->allocate(runtime, &survivor_guest, TEST_PAGE_SIZE, &occupied) == RUNTIME_STATUS_OK);
    *(unsigned char *)original.writable = 0x79;

    fixture->fail_code_unmap = 1;
    CHECK(runtime_notify_process_exited(runtime, &exiting) == RUNTIME_STATUS_OK);
    fixture->fail_code_unmap = 0;
    CHECK(jit->find_code_range(runtime, &exiting_guest, original.executable, &found) == RUNTIME_STATUS_OK);
    CHECK(found.executable == original.executable && found.writable == original.writable && found.size == original.size);
    CHECK(jit->allocate(runtime, &survivor_guest, TEST_PAGE_SIZE, &replacement) == RUNTIME_STATUS_OK);
    CHECK(replacement.executable != original.executable && replacement.writable != original.writable);
    CHECK(*(unsigned char *)original.writable == 0x79);
    CHECK(runtime_notify_process_exited(runtime, &survivor) == RUNTIME_STATUS_OK);
}

enum {
    TEST_TEB_ADDRESS = 0x1000,
    TEST_CPU_ADDRESS = 0x3000,
    TEST_THREAD_ADDRESS = 0x4000,
    TEST_FRAME_ADDRESS = 0x4100,
    TEST_READ_SPACE = 0x5000
};

typedef struct ThreadFixture {
    unsigned char bytes[TEST_READ_SPACE];
    uint64_t blocked_address;
    int change_control;
} ThreadFixture;

static RuntimeStatus read_thread(void *data, uint64_t address, void *destination, size_t size)
{
    ThreadFixture *fixture = data;
    if (address >= sizeof(fixture->bytes) || size > sizeof(fixture->bytes) - address ||
        address == fixture->blocked_address)
        return RUNTIME_STATUS_NOT_FOUND;
    if (fixture->change_control && address == TEST_TEB_ADDRESS + 0x1508 && size == sizeof(uint32_t)) {
        uint32_t dirty = 4;
        memcpy(destination, &dirty, size);
    } else {
        memcpy(destination, fixture->bytes + address, size);
    }
    return RUNTIME_STATUS_OK;
}

static void put_address(ThreadFixture *fixture, uint64_t offset, uint64_t value)
{
    memcpy(fixture->bytes + offset, &value, sizeof(value));
}

static void check_saved_registers(ThreadFixture *fixture)
{
    TranslationWow64Registers registers;
    CHECK(translation_read_wow64_registers(read_thread, fixture, TEST_TEB_ADDRESS, &registers) == RUNTIME_STATUS_OK);
    CHECK(!registers.from_fex && !registers.instruction_pointer);
    CHECK(registers.stack_pointer == 0x7000 && registers.frame_pointer == 0x7100);
}

static void test_thread_offsets(void)
{
    ThreadFixture fixture = {0};
    put_address(&fixture, TEST_TEB_ADDRESS + 0x1488, TEST_CPU_ADDRESS);
    put_address(&fixture, TEST_TEB_ADDRESS + 0x1500, TEST_THREAD_ADDRESS);
    put_address(&fixture, TEST_CPU_ADDRESS + 4 + 0xc4, 0x7000);
    put_address(&fixture, TEST_CPU_ADDRESS + 4 + 0xb4, 0x7100);
    uint16_t machine = 0x014c;
    memcpy(fixture.bytes + TEST_CPU_ADDRESS + 2, &machine, sizeof(machine));
    put_address(&fixture, TEST_THREAD_ADDRESS, TEST_FRAME_ADDRESS);
    put_address(&fixture, TEST_FRAME_ADDRESS + 24, UINT64_C(0x100004010));
    put_address(&fixture, TEST_FRAME_ADDRESS + 32 + 4 * 8, 0x8000);
    put_address(&fixture, TEST_FRAME_ADDRESS + 32 + 5 * 8, 0x8100);

    TranslationWow64Registers registers;
    CHECK(translation_read_wow64_registers(read_thread, &fixture, TEST_TEB_ADDRESS, &registers) == RUNTIME_STATUS_OK);
    CHECK(registers.from_fex && registers.instruction_pointer == 0x4010);
    CHECK(registers.stack_pointer == 0x8000 && registers.frame_pointer == 0x8100);
    put_address(&fixture, TEST_TEB_ADDRESS + 0x1508, 1);
    check_saved_registers(&fixture);
    put_address(&fixture, TEST_TEB_ADDRESS + 0x1508, 4);
    check_saved_registers(&fixture);
    put_address(&fixture, TEST_TEB_ADDRESS + 0x1508, 0);
    fixture.change_control = 1;
    check_saved_registers(&fixture);
    fixture.change_control = 0;
    fixture.blocked_address = TEST_FRAME_ADDRESS;
    check_saved_registers(&fixture);
    fixture.blocked_address = 0;
    put_address(&fixture, TEST_THREAD_ADDRESS, TEST_THREAD_ADDRESS + 0x10000);
    check_saved_registers(&fixture);
    machine = 0xa641;
    memcpy(fixture.bytes + TEST_CPU_ADDRESS + 2, &machine, sizeof(machine));
    CHECK(translation_read_wow64_registers(read_thread, &fixture, TEST_TEB_ADDRESS, &registers) ==
          RUNTIME_STATUS_NOT_SUPPORTED);
}

static void test_fex_options(void)
{
    const char *value;
    CHECK(translation_resolve_fex_option("FEX_MAXINST", NULL, &value) == RUNTIME_STATUS_OK);
    CHECK(!strcmp(value, "1000"));
    CHECK(translation_resolve_fex_option("FEX_SMCCHECKS", "MTrack", &value) == RUNTIME_STATUS_OK);
    CHECK(!strcmp(value, "mtrack"));
    CHECK(translation_resolve_fex_option("FEX_MAXINST", "1001", &value) == RUNTIME_STATUS_INVALID_ARGUMENT);
    CHECK(translation_resolve_fex_option("FEX_INVALID", NULL, &value) == RUNTIME_STATUS_NOT_FOUND);
}

int main(void)
{
    BridgeFixture fixture = {0};
    start_runtime(&fixture, false);
    GuestProcess wow64 = {101, TRANSLATION_MACHINE_WOW64};
    GuestProcess first_arm64ec = {201, TRANSLATION_MACHINE_ARM64EC};
    GuestProcess second_arm64ec = {202, TRANSLATION_MACHINE_ARM64EC};
    CHECK(runtime_notify_process_created(fixture.runtime, &wow64) == RUNTIME_STATUS_OK);
    CHECK(runtime_notify_process_created(fixture.runtime, &first_arm64ec) == RUNTIME_STATUS_OK);
    CHECK(runtime_notify_process_created(fixture.runtime, &second_arm64ec) == RUNTIME_STATUS_OK);
    test_hot_path_and_wow64(&fixture, &wow64, &first_arm64ec);
    test_unix_table(&fixture, &wow64);
    test_protection(&fixture, &first_arm64ec);
    test_engine_views(&fixture, &wow64, &first_arm64ec);
    test_jit_lifetime(&fixture, &wow64, &first_arm64ec, &second_arm64ec);
    test_arm64ec_child_pe_jit_cycles(&fixture);
    test_failed_exit_unregister_preserves_slot(&fixture);
    test_thread_offsets();
    test_fex_options();
    CHECK(runtime_shutdown(fixture.runtime) == RUNTIME_STATUS_OK);
    CHECK(translation_get_jit_hot_path(fixture.runtime) == NULL);
    CHECK(runtime_initialize(fixture.runtime) == RUNTIME_STATUS_OK);
    CHECK(translation_register_fex_bridge(fixture.runtime, &bridge_operations, &fixture) == RUNTIME_STATUS_OK);
    CHECK(runtime_destroy(fixture.runtime) == RUNTIME_STATUS_OK);
    test_root_bootstrap();
    return EXIT_SUCCESS;
}
