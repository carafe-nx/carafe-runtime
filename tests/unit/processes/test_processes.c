#define _POSIX_C_SOURCE 200809L
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#include "logging.h"
#include "memory.h"
#include "processes.h"
#include "runtime.h"
#include "synchronization.h"

#define CHECK(condition) do { if (!(condition)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition); \
                                                exit(EXIT_FAILURE); } } while (0)
#define OK(expression) CHECK((expression) == RUNTIME_STATUS_OK)

enum {
    TEST_OBJECT_TYPE = 1,
    TEST_ACCESS = 1,
    PROCESS_ACCESS = GUEST_PROCESS_QUERY_ACCESS | GUEST_PROCESS_TERMINATE_ACCESS |
                     GUEST_PROCESS_CREATE_THREAD_ACCESS | GUEST_PROCESS_DUPLICATE_ACCESS | GUEST_SYNCHRONIZE_ACCESS,
    THREAD_ACCESS = GUEST_THREAD_QUERY_ACCESS | GUEST_THREAD_TERMINATE_ACCESS |
                    GUEST_THREAD_SUSPEND_RESUME_ACCESS | GUEST_SYNCHRONIZE_ACCESS
};

typedef struct Fixture {
    RuntimeContext *runtime;
    GuestObjectHandle root;
    GuestObjectHandle root_thread;
    GuestProcess *root_identity;
    ServerObject *root_reference;
    SynchronizationThread *observer;
} Fixture;

typedef struct LifecycleLog {
    uint32_t ids[16];
    bool created[16];
    size_t count;
} LifecycleLog;

static LifecycleLog lifecycle;

static void record_event(GuestProcess *process, bool created)
{
    CHECK(lifecycle.count < sizeof(lifecycle.ids) / sizeof(lifecycle.ids[0]));
    lifecycle.ids[lifecycle.count] = processes_guest_process_id(process);
    lifecycle.created[lifecycle.count++] = created;
}

static void on_process_created(RuntimeContext *runtime, GuestProcess *process)
{
    (void)runtime;
    record_event(process, true);
}

static void on_process_exited(RuntimeContext *runtime, GuestProcess *process)
{
    (void)runtime;
    record_event(process, false);
}

static const char *const observer_dependencies[] = {"processes", NULL};

static const RuntimeModule observer_module = {
    .name = "process_test_observer",
    .dependencies = observer_dependencies,
    .on_process_created = on_process_created,
    .on_process_exited = on_process_exited
};

static RuntimeStatus dispatch(const Fixture *fixture, GuestProcess *caller, uint32_t opcode, const void *input,
                              size_t input_size, void *output, size_t output_size)
{
    ServerRequest request = {.opcode = opcode, .data = input, .size = input_size};
    ServerReply reply = {.data = output, .capacity = output_size};
    RuntimeStatus status = server_bus_dispatch(runtime_server_bus(fixture->runtime), fixture->runtime,
                                               caller, &request, &reply);
    CHECK(reply.size == (status == RUNTIME_STATUS_OK ? output_size : 0));
    return status;
}

static GuestProcessCreateInfo process_info(GuestMachine machine)
{
    return (GuestProcessCreateInfo){
        .environment = {.native_peb = 0x10000, .wow64_peb = 0x20000, .environment = 0x30000},
        .image_machine = machine,
        .access = PROCESS_ACCESS
    };
}

static Fixture start_runtime(void)
{
    Fixture fixture = {0};
    OK(runtime_create(&fixture.runtime));
    OK(runtime_register_module(fixture.runtime, &observer_module));
    OK(runtime_register_module(fixture.runtime, &carafe_module_processes));
    OK(runtime_register_module(fixture.runtime, &carafe_module_memory));
    OK(runtime_register_module(fixture.runtime, &synchronization_module));
    OK(runtime_register_module(fixture.runtime, &logging_module));
    OK(runtime_initialize(fixture.runtime));
    GuestProcessCreateInfo root_info = process_info(GUEST_MACHINE_X64);
    OK(dispatch(&fixture, NULL, PROCESSES_CREATE_PROCESS, &root_info, sizeof(root_info),
                 &fixture.root, sizeof(fixture.root)));
    OK(processes_guest_process_reference(fixture.runtime, fixture.root.id, fixture.root.handle,
                                          &fixture.root_identity, &fixture.root_reference));
    GuestThreadCreateInfo root_thread_info = {.access = THREAD_ACCESS};
    OK(processes_guest_thread_create(fixture.runtime, fixture.root.id, fixture.root.id,
                                      &root_thread_info, &fixture.root_thread));
    OK(processes_guest_thread_synchronization(fixture.runtime, fixture.root_thread.id, &fixture.observer));
    const GuestClientId root_client = {fixture.root.id, fixture.root_thread.id};
    const GuestProcessEnvironment root_environment = {.native_peb = 0x100000000};
    const GuestThreadEnvironment root_thread = {.native_teb = 0x100010000};
    OK(processes_guest_publish_bootstrap(fixture.runtime, root_client, &root_environment, &root_thread, 0x140001000));
    OK(processes_guest_process_arm(fixture.runtime, fixture.root.id));
    return fixture;
}

static void stop_runtime(Fixture *fixture)
{
    OK(processes_guest_thread_exit(fixture->runtime, fixture->root_thread.id, 0));
    server_object_release(fixture->root_reference);
    OK(runtime_destroy(fixture->runtime));
}

static GuestObjectHandle create_child(const Fixture *fixture, GuestMachine machine)
{
    GuestProcessCreateInfo info = process_info(machine);
    GuestObjectHandle child;
    OK(dispatch(fixture, fixture->root_identity, PROCESSES_CREATE_PROCESS, &info, sizeof(info),
                 &child, sizeof(child)));
    return child;
}

static GuestProcessRecord query_process(const Fixture *fixture, ServerHandle handle)
{
    GuestProcessRecord record;
    OK(dispatch(fixture, fixture->root_identity, PROCESSES_QUERY_PROCESS, &handle, sizeof(handle),
                 &record, sizeof(record)));
    return record;
}

static GuestThreadRecord query_thread(const Fixture *fixture, ServerHandle handle)
{
    GuestThreadHandleRequest request = {.handle = handle};
    GuestThreadRecord record;
    OK(dispatch(fixture, fixture->root_identity, PROCESSES_QUERY_THREAD, &request, sizeof(request),
                 &record, sizeof(record)));
    return record;
}

static ServerObject *get_handle(const Fixture *fixture, uint32_t process_id, ServerHandle handle, uint32_t access)
{
    ServerObject *object;
    OK(processes_handle_lookup(fixture->runtime, process_id, handle, access, &object));
    return object;
}

static SynchronizationWaitReason wait_now(const Fixture *fixture, ServerObject *object)
{
    SynchronizationSelectRequest request = {.thread = fixture->observer, .objects = &object, .count = 1};
    SynchronizationWaitResult result;
    OK(synchronization_select(&request, &result));
    return result.reason;
}

static void test_active_teb(const Fixture *fixture)
{
    CHECK(processes_guest_memory_pid(fixture->root_identity) == 0);
    CHECK(processes_guest_execution_mode(fixture->root_identity) == GUEST_EXECUTION_ARM64EC_X64);
    CHECK(processes_guest_memory_pid(NULL) == 0);
    GuestClientId active = {.process_id = fixture->root.id + 4, .thread_id = fixture->root_thread.id};
    CHECK(processes_current_process_id(&active, fixture->root.id) == active.process_id);
    CHECK(processes_current_process_id(NULL, fixture->root.id) == fixture->root.id);
    active.process_id = 0;
    CHECK(processes_current_process_id(&active, fixture->root.id) == fixture->root.id);

    GuestThreadHandleRequest request = {
        .handle = GUEST_CURRENT_THREAD_HANDLE,
        .calling_thread_id = fixture->root_thread.id
    };
    GuestThreadRecord record;
    OK(dispatch(fixture, fixture->root_identity, PROCESSES_QUERY_THREAD, &request, sizeof(request),
                 &record, sizeof(record)));
    CHECK(record.client_id.thread_id == fixture->root_thread.id);
    CHECK(record.environment.native_teb == 0x100010000 && record.entry_point == 0x140001000);
}

static void test_pe_execution_mode(void)
{
    const struct {
        GuestMachine machine;
        uint16_t optional_magic;
        GuestExecutionMode mode;
    } supported[] = {
        {GUEST_MACHINE_X86, GUEST_PE32_MAGIC, GUEST_EXECUTION_WOW64_X86},
        {GUEST_MACHINE_X64, GUEST_PE32_PLUS_MAGIC, GUEST_EXECUTION_ARM64EC_X64},
        {GUEST_MACHINE_ARM64EC, GUEST_PE32_PLUS_MAGIC, GUEST_EXECUTION_ARM64EC_X64},
        {GUEST_MACHINE_ARM64, GUEST_PE32_PLUS_MAGIC, GUEST_EXECUTION_NATIVE_ARM64}
    };
    for (size_t index = 0; index < sizeof(supported) / sizeof(supported[0]); ++index) {
        GuestExecutionMode mode;
        OK(processes_guest_pe_execution_mode(supported[index].machine, supported[index].optional_magic, &mode));
        CHECK(mode == supported[index].mode);
        const uint16_t wrong_magic = supported[index].optional_magic == GUEST_PE32_MAGIC ?
            GUEST_PE32_PLUS_MAGIC : GUEST_PE32_MAGIC;
        CHECK(processes_guest_pe_execution_mode(supported[index].machine, wrong_magic, &mode) ==
              RUNTIME_STATUS_NOT_SUPPORTED);
        CHECK(mode == supported[index].mode);
    }
    GuestExecutionMode mode;
    CHECK(processes_guest_pe_execution_mode(0, GUEST_PE32_MAGIC, &mode) == RUNTIME_STATUS_NOT_SUPPORTED);
}

static void test_child_bootstrap(const Fixture *fixture, GuestMachine machine)
{
    const bool wow64 = machine == GUEST_MACHINE_X86;
    GuestObjectHandle child = create_child(fixture, machine);
    RuntimeContext *runtime = fixture->runtime;
    GuestThreadCreateInfo creation = {.access = THREAD_ACCESS};
    GuestObjectHandle thread;
    OK(processes_guest_thread_create(runtime, fixture->root.id, child.id, &creation, &thread));
    const GuestClientId client = {child.id, thread.id};
    GuestProcessEnvironment process_environment = {.native_peb = 0x100000000, .process_parameters = 0x180000};
    GuestThreadEnvironment thread_environment = {.native_teb = 0x100010000, .tls_slots = 0x100014000};
    const uint64_t entry = wow64 ? 0x00401000 : 0x140001000;

    GuestProcessRecord before = query_process(fixture, child.handle);
    CHECK(before.phase == GUEST_PROCESS_CREATED && before.memory_context_id != 0 && before.live_threads == 1);
    CHECK(processes_guest_publish_bootstrap(runtime, (GuestClientId){fixture->root.id, thread.id},
                                           &process_environment, &thread_environment, entry) == RUNTIME_STATUS_NOT_FOUND);
    if (wow64) {
        CHECK(processes_guest_publish_bootstrap(runtime, client, &process_environment, &thread_environment, entry) ==
              RUNTIME_STATUS_INVALID_ARGUMENT);
        process_environment.wow64_peb = 0x10000;
        thread_environment.wow64_teb = 0x20000;
        thread_environment.wow64_cpu_reserved = 0x100020000;
        CHECK(processes_guest_publish_bootstrap(runtime, client, &process_environment, &thread_environment,
                                               before.wow64_address_limit) == RUNTIME_STATUS_INVALID_ARGUMENT);
    } else {
        thread_environment.wow64_teb = 0x20000;
        CHECK(processes_guest_publish_bootstrap(runtime, client, &process_environment, &thread_environment, entry) ==
              RUNTIME_STATUS_INVALID_ARGUMENT);
        thread_environment.wow64_teb = 0;
    }
    CHECK(query_thread(fixture, thread.handle).entry_point == 0);

    OK(processes_guest_publish_bootstrap(runtime, client, &process_environment, &thread_environment, entry));
    OK(processes_guest_process_arm(runtime, child.id));
    uint32_t exit_code;
    OK(processes_guest_thread_wait_until_runnable(runtime, thread.id, &exit_code));
    GuestProcessRecord armed = query_process(fixture, child.handle);
    CHECK(armed.phase == GUEST_PROCESS_ARMED && armed.memory_context_id == before.memory_context_id);
    CHECK(armed.environment.native_peb == process_environment.native_peb);
    CHECK(armed.environment.wow64_peb == process_environment.wow64_peb);
    GuestThreadRecord initial = query_thread(fixture, thread.handle);
    CHECK(initial.entry_point == entry && initial.environment.native_teb == thread_environment.native_teb);
    CHECK(initial.environment.wow64_cpu_reserved == thread_environment.wow64_cpu_reserved);
    CHECK(processes_guest_publish_bootstrap(runtime, client, &process_environment, &thread_environment, entry) ==
          RUNTIME_STATUS_PERMISSION_DENIED);

    OK(processes_guest_thread_exit(runtime, thread.id, 0));
    CHECK(query_process(fixture, child.handle).phase == GUEST_PROCESS_EXITED);
    CHECK(query_process(fixture, child.handle).memory_context_id == 0);
    OK(processes_handle_close(runtime, fixture->root.id, thread.handle));
    OK(processes_handle_close(runtime, fixture->root.id, child.handle));
}

typedef struct ObjectCounts {
    size_t closed;
    size_t destroyed;
} ObjectCounts;

static void count_close(ServerObject *object)
{
    ObjectCounts *counts = server_object_data(object);
    ++counts->closed;
}

static void count_destroy(ServerObject *object)
{
    ObjectCounts *counts = server_object_data(object);
    ++counts->destroyed;
}

static const ServerObjectOps counted_object_operations = {.close = count_close, .destroy = count_destroy};

static void test_inheritance_and_rollback(const Fixture *fixture)
{
    GuestObjectHandle child = create_child(fixture, GUEST_MACHINE_X86);
    GuestProcessRecord record = query_process(fixture, child.handle);
    CHECK(record.phase == GUEST_PROCESS_CREATED && record.parent_process_id == fixture->root.id);
    CHECK(record.process_id == child.id && record.memory_context_id != 0 && record.exit_code == GUEST_STILL_ACTIVE);

    GuestSystemInfo system;
    OK(dispatch(fixture, fixture->root_identity, PROCESSES_QUERY_SYSTEM, &child.handle, sizeof(child.handle),
                 &system, sizeof(system)));
    CHECK(system.image_machine == GUEST_MACHINE_X86 && system.native_machine == GUEST_MACHINE_ARM64);
    CHECK(system.execution_mode == GUEST_EXECUTION_WOW64_X86 && system.guest_pointer_bits == 32);
    CHECK(system.wow64_address_limit == MEMORY_WIDE_BASE);
    GuestProcessEnvironment environment;
    OK(dispatch(fixture, fixture->root_identity, PROCESSES_QUERY_ENVIRONMENT, &child.handle, sizeof(child.handle),
                 &environment, sizeof(environment)));
    CHECK(environment.wow64_peb == process_info(GUEST_MACHINE_X86).environment.wow64_peb);

    ObjectCounts marked = {0};
    ObjectCounts standard = {0};
    ServerObject *marked_object;
    ServerObject *standard_object;
    OK(server_object_create(TEST_OBJECT_TYPE, &counted_object_operations, &marked, &marked_object));
    OK(server_object_create(TEST_OBJECT_TYPE, &counted_object_operations, &standard, &standard_object));
    ServerHandle marked_handle;
    ServerHandle standard_handle;
    OK(processes_handle_allocate(fixture->runtime, fixture->root.id, marked_object, TEST_ACCESS, true, &marked_handle));
    OK(processes_handle_allocate(fixture->runtime, fixture->root.id, standard_object,
                                  TEST_ACCESS, false, &standard_handle));

    ServerHandle explicit_handles[] = {marked_handle, UINT64_C(0x10000)};
    GuestInheritedHandles inherit = {
        .process_flags = GUEST_PROCESS_INHERIT_HANDLES,
        .handles = explicit_handles,
        .handle_count = sizeof(explicit_handles) / sizeof(explicit_handles[0])
    };
    CHECK(processes_guest_process_inherit_handles(fixture->runtime, fixture->root.id, child.id, &inherit) ==
          RUNTIME_STATUS_NOT_FOUND);
    ServerObject *lookup;
    CHECK(processes_handle_lookup(fixture->runtime, child.id, marked_handle, TEST_ACCESS, &lookup) ==
          RUNTIME_STATUS_NOT_FOUND);
    CHECK(marked.closed == 1 && marked.destroyed == 0);

    inherit.handles = NULL;
    inherit.handle_count = 0;
    inherit.standard_handles = &standard_handle;
    inherit.standard_handle_count = 1;
    OK(processes_guest_process_inherit_handles(fixture->runtime, fixture->root.id, child.id, &inherit));
    lookup = get_handle(fixture, child.id, marked_handle, TEST_ACCESS);
    CHECK(lookup == marked_object);
    server_object_release(lookup);
    lookup = get_handle(fixture, child.id, standard_handle, TEST_ACCESS);
    CHECK(lookup == standard_object);
    server_object_release(lookup);

    GuestProcess *identity;
    ServerObject *process_reference;
    OK(processes_guest_process_reference(fixture->runtime, fixture->root.id, child.handle,
                                          &identity, &process_reference));
    GuestMemoryContext *memory;
    OK(memory_context_get(fixture->runtime, identity, &memory));
    CHECK(memory_context_id(memory) == record.memory_context_id);
    CHECK(processes_guest_memory_pid(identity) == child.id);
    MemoryAllocationRequest allocation = {
        .size = 2 * MEMORY_PAGE_SIZE,
        .protection = MEMORY_PROTECTION_NONE
    };
    MemoryView view;
    OK(memory_allocate(memory, &allocation, &view));
    uint64_t committed_page = view.address + MEMORY_PAGE_SIZE;
    CHECK(memory_commit_subrange(fixture->runtime, 0, committed_page, MEMORY_PAGE_SIZE,
                                 MEMORY_PROTECTION_READ) == RUNTIME_STATUS_NOT_FOUND);
    OK(memory_commit_subrange(fixture->runtime, child.id, committed_page, MEMORY_PAGE_SIZE,
                              MEMORY_PROTECTION_READ | MEMORY_PROTECTION_WRITE));
    volatile int *value = (volatile int *)(uintptr_t)committed_page;
    *value = 42;
    OK(memory_protect_subrange(fixture->runtime, child.id, committed_page, MEMORY_PAGE_SIZE,
                               MEMORY_PROTECTION_READ, NULL));
    CHECK(*value == 42);
    OK(memory_release_subrange(fixture->runtime, child.id, view.address, MEMORY_PAGE_SIZE));
    CHECK(wait_now(fixture, process_reference) == SYNCHRONIZATION_TIMED_OUT);
    const uint32_t failure_code = UINT32_C(0xc0000001);
    OK(processes_guest_process_destroy_failed(fixture->runtime, child.id, failure_code));
    CHECK(wait_now(fixture, process_reference) == SYNCHRONIZATION_SIGNALED);
    CHECK(memory_context_get(fixture->runtime, identity, &memory) == RUNTIME_STATUS_NOT_FOUND);
    CHECK(memory_release_subrange(fixture->runtime, child.id, committed_page, MEMORY_PAGE_SIZE) ==
          RUNTIME_STATUS_NOT_FOUND);
    record = query_process(fixture, child.handle);
    CHECK(record.phase == GUEST_PROCESS_EXITED && record.exit_code == failure_code && record.memory_context_id == 0);
    bool exiting;
    uint32_t exit_code;
    OK(processes_guest_process_is_exiting(fixture->runtime, child.id, &exiting, &exit_code));
    CHECK(exiting && exit_code == failure_code);
    CHECK(marked.closed == 2 && standard.closed == 1);
    lookup = get_handle(fixture, fixture->root.id, standard_handle, TEST_ACCESS);
    CHECK(lookup == standard_object);
    server_object_release(lookup);
    server_object_release(process_reference);
    OK(processes_handle_close(fixture->runtime, fixture->root.id, child.handle));
    OK(processes_handle_close(fixture->runtime, fixture->root.id, marked_handle));
    OK(processes_handle_close(fixture->runtime, fixture->root.id, standard_handle));
    server_object_release(marked_object);
    server_object_release(standard_object);
    CHECK(marked.closed == 3 && marked.destroyed == 1 && standard.closed == 2 && standard.destroyed == 1);
}

typedef struct ThreadGate {
    RuntimeContext *runtime;
    uint32_t thread_id;
    uint32_t exit_code;
    RuntimeStatus status;
} ThreadGate;

static void *wait_at_gate(void *argument)
{
    ThreadGate *gate = argument;
    gate->status = processes_guest_thread_wait_until_runnable(gate->runtime, gate->thread_id, &gate->exit_code);
    return NULL;
}

static void count_checkpoint(void *argument)
{
    unsigned int *count = argument;
    ++*count;
}

typedef struct CleanupCheck {
    const Fixture *fixture;
    ServerHandle process;
    ServerObject *waitable;
    unsigned int count;
} CleanupCheck;

typedef struct BlockingWait {
    SynchronizationSelectRequest request;
    SynchronizationWaitResult result;
    RuntimeStatus status;
} BlockingWait;

static void *wait_for_exit(void *argument)
{
    BlockingWait *wait = argument;
    wait->status = synchronization_select(&wait->request, &wait->result);
    return NULL;
}

static void check_cleanup_order(void *argument)
{
    CleanupCheck *cleanup = argument;
    CHECK(query_process(cleanup->fixture, cleanup->process).phase == GUEST_PROCESS_EXITING);
    CHECK(wait_now(cleanup->fixture, cleanup->waitable) == SYNCHRONIZATION_TIMED_OUT);
    ++cleanup->count;
}

static GuestObjectHandle create_thread(const Fixture *fixture, GuestObjectHandle child, bool suspended,
                                       unsigned int *checkpoints)
{
    GuestThreadCreateRequest request = {
        .process = child.handle,
        .info = {
            .environment = {.native_teb = 0x40000, .wow64_teb = 0x50000, .tls_slots = 0x60000},
            .entry_point = 0x70000,
            .access = THREAD_ACCESS,
            .suspended = suspended,
            .request_checkpoint = count_checkpoint,
            .checkpoint_context = checkpoints
        }
    };
    GuestObjectHandle thread;
    OK(dispatch(fixture, fixture->root_identity, PROCESSES_CREATE_THREAD, &request, sizeof(request),
                 &thread, sizeof(thread)));
    return thread;
}

typedef struct AddressWait {
    SynchronizationThread *thread;
    const uint32_t *address;
    SynchronizationWaitResult result;
} AddressWait;

static void *run_address_wait(void *argument)
{
    AddressWait *wait = argument;
    const uint32_t expected = 0;
    OK(synchronization_address_wait(wait->thread, wait->address, &expected, sizeof(expected),
                                    SYNCHRONIZATION_INFINITE, &wait->result));
    return NULL;
}

static void wait_until_enrolled(SynchronizationThread *thread)
{
    enum { ENROLLMENT_ATTEMPTS = 1000, ENROLLMENT_PAUSE_NANOSECONDS = 1000000 };
    const SynchronizationSelectRequest probe = {.thread = thread};
    const struct timespec pause = {.tv_nsec = ENROLLMENT_PAUSE_NANOSECONDS};
    for (unsigned int attempt = 0; attempt < ENROLLMENT_ATTEMPTS; ++attempt) {
        SynchronizationWaitResult result;
        RuntimeStatus status = synchronization_select(&probe, &result);
        if (status == RUNTIME_STATUS_BUSY)
            return;
        CHECK(status == RUNTIME_STATUS_OK && result.reason == SYNCHRONIZATION_TIMED_OUT);
        CHECK(nanosleep(&pause, NULL) == 0);
    }
    CHECK(false);
}

static pthread_t start_address_wait(AddressWait *wait)
{
    pthread_t host;
    CHECK(pthread_create(&host, NULL, run_address_wait, wait) == 0);
    wait_until_enrolled(wait->thread);
    return host;
}

static void test_thread_exit_during_address_wait(const Fixture *fixture)
{
    const uint32_t address = 0;
    const uint32_t exit_code = 71;
    const GuestThreadCreateInfo creation = {.access = THREAD_ACCESS};
    GuestObjectHandle thread;
    OK(processes_guest_thread_create(fixture->runtime, fixture->root.id, fixture->root.id, &creation, &thread));
    AddressWait exiting = {.address = &address};
    OK(processes_guest_thread_synchronization(fixture->runtime, thread.id, &exiting.thread));
    pthread_t exiting_host = start_address_wait(&exiting);

    CHECK(processes_guest_thread_exit(fixture->runtime, thread.id, exit_code) == RUNTIME_STATUS_BUSY);
    SynchronizationDomain *domain = synchronization_get_domain(fixture->runtime);
    uint32_t woken;
    OK(synchronization_address_wake(domain, &address, UINT32_MAX, &woken));
    CHECK(woken == 0);
    CHECK(pthread_join(exiting_host, NULL) == 0);
    CHECK(exiting.result.reason == SYNCHRONIZATION_THREAD_EXITED);
    OK(processes_guest_thread_exit(fixture->runtime, thread.id, exit_code));
    CHECK(query_thread(fixture, thread.handle).exit_code == exit_code);
    OK(processes_handle_close(fixture->runtime, fixture->root.id, thread.handle));

    AddressWait survivor = {.thread = fixture->observer, .address = &address};
    pthread_t survivor_host = start_address_wait(&survivor);
    OK(synchronization_address_wake(domain, &address, 1, &woken));
    CHECK(woken == 1);
    CHECK(pthread_join(survivor_host, NULL) == 0);
    CHECK(survivor.result.reason == SYNCHRONIZATION_SIGNALED);
    OK(synchronization_address_wake(domain, &address, UINT32_MAX, &woken));
    CHECK(woken == 0);
}

enum { INITIAL_EIP = 0x401000, UPDATED_EIP = 0x402000, INITIAL_ESP = 0x220000, STOPPED_EXIT_CODE = 93 };

typedef struct StoppedRegisters {
    uint32_t instruction_pointer;
    uint32_t stack_pointer;
} StoppedRegisters;

typedef struct DelayContextTest {
    const Fixture *fixture;
    GuestObjectHandle target;
    SynchronizationThread *thread;
    atomic_bool allow_checkpoint;
    atomic_bool inspector_entered;
    atomic_bool inspector_returned;
    StoppedRegisters resumed;
    RuntimeStatus inspection_status;
    bool terminate;
} DelayContextTest;

static void wait_for_test_flag(const atomic_bool *flag)
{
    const struct timespec pause = {.tv_nsec = 1000000};
    for (unsigned attempt = 0; attempt < 1000 && !atomic_load(flag); ++attempt)
        CHECK(nanosleep(&pause, NULL) == 0);
    CHECK(atomic_load(flag));
}

static void *run_delay_checkpoint(void *context)
{
    DelayContextTest *test = context;
    SynchronizationSelectRequest delay = {.thread = test->thread, .timeout_nanoseconds = SYNCHRONIZATION_INFINITE,
                                          .alertable = test->terminate};
    SynchronizationWaitResult result;
    OK(synchronization_select(&delay, &result));
    CHECK(result.reason == SYNCHRONIZATION_THREAD_STOPPED);
    wait_for_test_flag(&test->allow_checkpoint);
    StoppedRegisters registers = {INITIAL_EIP, INITIAL_ESP};
    uint32_t code;
    RuntimeStatus status = processes_guest_thread_wait_with_context(test->fixture->runtime, test->target.id,
                                                                     &registers, NULL, &code);
    CHECK(status == (test->terminate ? RUNTIME_STATUS_PERMISSION_DENIED : RUNTIME_STATUS_OK));
    CHECK(code == (test->terminate ? STOPPED_EXIT_CODE : GUEST_STILL_ACTIVE));
    test->resumed = registers;
    OK(processes_guest_thread_exit(test->fixture->runtime, test->target.id, code));
    return NULL;
}

static RuntimeStatus read_stopped_registers(const GuestThreadEnvironment *environment, void *frame, void *output)
{
    CHECK(environment->wow64_cpu_reserved != 0 && frame);
    *(StoppedRegisters *)output = *(const StoppedRegisters *)frame;
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus write_stopped_eip(const GuestThreadEnvironment *environment, void *frame, void *input)
{
    CHECK(environment->wow64_cpu_reserved != 0 && frame);
    ((StoppedRegisters *)frame)->instruction_pointer = *(const uint32_t *)input;
    return RUNTIME_STATUS_OK;
}

static void *inspect_delayed_thread(void *context)
{
    DelayContextTest *test = context;
    const Fixture *fixture = test->fixture;
    StoppedRegisters registers;
    bool self;
    atomic_store(&test->inspector_entered, true);
    RuntimeStatus status = processes_guest_thread_access_context(fixture->runtime, fixture->root.id, test->target.handle,
        fixture->root_thread.id, false, read_stopped_registers, &registers, &self);
    CHECK(!self && status == test->inspection_status);
    if (status == RUNTIME_STATUS_OK)
        CHECK(registers.instruction_pointer == INITIAL_EIP && registers.stack_pointer == INITIAL_ESP);
    atomic_store(&test->inspector_returned, true);
    return NULL;
}

static void test_delay_and_stopped_context(const Fixture *fixture, bool terminate)
{
    const GuestThreadCreateInfo creation = {
        .access = THREAD_ACCESS | GUEST_THREAD_GET_CONTEXT_ACCESS | GUEST_THREAD_SET_CONTEXT_ACCESS,
        .environment = {.wow64_cpu_reserved = 0x50000}
    };
    RuntimeContext *runtime = fixture->runtime;
    DelayContextTest test = {.fixture = fixture, .terminate = terminate};
    OK(processes_guest_thread_create(runtime, fixture->root.id, fixture->root.id, &creation, &test.target));
    OK(processes_guest_thread_synchronization(runtime, test.target.id, &test.thread));
    pthread_t target;
    CHECK(pthread_create(&target, NULL, run_delay_checkpoint, &test) == 0);
    wait_until_enrolled(test.thread);

    uint32_t previous;
    OK(processes_guest_thread_suspend(runtime, test.target.id, &previous));
    CHECK(previous == 0);
    pthread_t inspector;
    CHECK(pthread_create(&inspector, NULL, inspect_delayed_thread, &test) == 0);
    wait_for_test_flag(&test.inspector_entered);
    CHECK(!atomic_load(&test.inspector_returned));
    atomic_store(&test.allow_checkpoint, true);
    CHECK(pthread_join(inspector, NULL) == 0);
    bool self;
    uint32_t instruction_pointer = UPDATED_EIP;
    ServerHandle read_only;
    OK(processes_guest_thread_open(runtime, fixture->root.id, test.target.id, GUEST_THREAD_GET_CONTEXT_ACCESS,
                                   &read_only));
    CHECK(processes_guest_thread_access_context(runtime, fixture->root.id, read_only, fixture->root_thread.id,
        true, write_stopped_eip, &instruction_pointer, &self) == RUNTIME_STATUS_PERMISSION_DENIED);
    OK(processes_guest_thread_access_context(runtime, fixture->root.id, test.target.handle, fixture->root_thread.id,
        true, write_stopped_eip, &instruction_pointer, &self));
    CHECK(!self);
    if (terminate) {
        OK(processes_guest_thread_request_termination(runtime, fixture->root.id, test.target.handle,
            fixture->root_thread.id, STOPPED_EXIT_CODE, &self));
        CHECK(!self);
    } else {
        OK(processes_guest_thread_resume(runtime, test.target.id, &previous));
        CHECK(previous == 1);
    }
    CHECK(pthread_join(target, NULL) == 0);
    CHECK(test.resumed.instruction_pointer == UPDATED_EIP && test.resumed.stack_pointer == INITIAL_ESP);
    GuestThreadRecord thread = query_thread(fixture, test.target.handle);
    CHECK(thread.exited && (!terminate || thread.exit_code == STOPPED_EXIT_CODE));
    OK(processes_handle_close(runtime, fixture->root.id, read_only));
    OK(processes_handle_close(runtime, fixture->root.id, test.target.handle));
}

static void *run_terminable_delay(void *context)
{
    DelayContextTest *test = context;
    SynchronizationSelectRequest delay = {.thread = test->thread, .timeout_nanoseconds = SYNCHRONIZATION_INFINITE};
    SynchronizationWaitResult result;
    OK(synchronization_select(&delay, &result));
    CHECK(result.reason == SYNCHRONIZATION_THREAD_EXITED);
    uint32_t code;
    CHECK(processes_guest_thread_wait_until_runnable(test->fixture->runtime, test->target.id, &code) ==
          RUNTIME_STATUS_PERMISSION_DENIED && code == STOPPED_EXIT_CODE);
    OK(processes_guest_thread_exit(test->fixture->runtime, test->target.id, code));
    return NULL;
}

static void test_terminate_delayed_thread(const Fixture *fixture)
{
    const GuestThreadCreateInfo creation = {.access = THREAD_ACCESS};
    DelayContextTest test = {.fixture = fixture};
    RuntimeContext *runtime = fixture->runtime;
    OK(processes_guest_thread_create(runtime, fixture->root.id, fixture->root.id, &creation, &test.target));
    OK(processes_guest_thread_synchronization(runtime, test.target.id, &test.thread));
    pthread_t target;
    CHECK(pthread_create(&target, NULL, run_terminable_delay, &test) == 0);
    wait_until_enrolled(test.thread);
    bool self;
    OK(processes_guest_thread_request_termination(runtime, fixture->root.id, test.target.handle,
        fixture->root_thread.id, STOPPED_EXIT_CODE, &self));
    CHECK(!self && pthread_join(target, NULL) == 0);
    GuestThreadRecord thread = query_thread(fixture, test.target.handle);
    CHECK(thread.exited && thread.exit_code == STOPPED_EXIT_CODE);
    OK(processes_handle_close(runtime, fixture->root.id, test.target.handle));
}

static void test_cancel_context_request(const Fixture *fixture)
{
    const GuestThreadCreateInfo creation = {.access = GUEST_THREAD_GET_CONTEXT_ACCESS, .suspended = true};
    DelayContextTest test = {.fixture = fixture, .inspection_status = RUNTIME_STATUS_BUSY};
    RuntimeContext *runtime = fixture->runtime;
    OK(processes_guest_thread_create(runtime, fixture->root.id, fixture->root.id, &creation, &test.target));
    pthread_t inspector;
    CHECK(pthread_create(&inspector, NULL, inspect_delayed_thread, &test) == 0);
    wait_for_test_flag(&test.inspector_entered);
    CHECK(!atomic_load(&test.inspector_returned));
    uint32_t previous;
    OK(processes_guest_thread_resume(runtime, test.target.id, &previous));
    CHECK(previous == 1 && pthread_join(inspector, NULL) == 0);
    OK(processes_guest_thread_exit(runtime, test.target.id, 0));
    OK(processes_handle_close(runtime, fixture->root.id, test.target.handle));
}

static void test_threads_and_process_exit(const Fixture *fixture)
{
    GuestObjectHandle child = create_child(fixture, GUEST_MACHINE_X64);
    unsigned int checkpoints = 0;
    GuestObjectHandle main_thread = create_thread(fixture, child, true, &checkpoints);
    GuestObjectHandle worker = create_thread(fixture, child, true, &checkpoints);
    OK(processes_guest_process_arm(fixture->runtime, child.id));
    CHECK(query_process(fixture, child.handle).phase == GUEST_PROCESS_ARMED);
    GuestThreadRecord thread = query_thread(fixture, main_thread.handle);
    CHECK(thread.suspend_count == 1 && thread.environment.native_teb == 0x40000);
    CHECK(thread.client_id.thread_id == main_thread.id && thread.client_id.process_id == child.id);

    pthread_t host;
    ThreadGate gate = {.runtime = fixture->runtime, .thread_id = main_thread.id};
    CHECK(pthread_create(&host, NULL, wait_at_gate, &gate) == 0);
    GuestThreadHandleRequest request = {.handle = main_thread.handle};
    uint32_t previous;
    OK(dispatch(fixture, fixture->root_identity, PROCESSES_SUSPEND_THREAD, &request,
                 sizeof(request), &previous, sizeof(previous)));
    CHECK(previous == 1);
    OK(processes_guest_thread_resume(fixture->runtime, main_thread.id, &previous));
    CHECK(previous == 2);
    OK(dispatch(fixture, fixture->root_identity, PROCESSES_RESUME_THREAD, &request,
                 sizeof(request), &previous, sizeof(previous)));
    CHECK(previous == 1 && pthread_join(host, NULL) == 0);
    CHECK(gate.status == RUNTIME_STATUS_OK && gate.exit_code == GUEST_STILL_ACTIVE);

    ServerObject *thread_waitable = get_handle(fixture, fixture->root.id, worker.handle, GUEST_SYNCHRONIZE_ACCESS);
    ServerObject *process_waitable = get_handle(fixture, fixture->root.id, child.handle, GUEST_SYNCHRONIZE_ACCESS);
    CHECK(wait_now(fixture, process_waitable) == SYNCHRONIZATION_TIMED_OUT);
    const uint32_t worker_code = 41;
    const uint32_t process_code = 42;
    OK(processes_guest_process_terminate_others(fixture->runtime, child.id, main_thread.id, worker_code));
    OK(processes_guest_process_terminate_others(fixture->runtime, child.id, main_thread.id, worker_code + 10));
    CHECK(checkpoints == 1);
    CHECK(!query_thread(fixture, main_thread.handle).termination_requested);
    CHECK(query_thread(fixture, worker.handle).termination_requested);
    CHECK(wait_now(fixture, thread_waitable) == SYNCHRONIZATION_TIMED_OUT);
    uint32_t requested_code;
    CHECK(processes_guest_thread_wait_until_runnable(fixture->runtime, worker.id, &requested_code) ==
          RUNTIME_STATUS_PERMISSION_DENIED);
    CHECK(requested_code == worker_code);
    OK(processes_guest_thread_exit(fixture->runtime, worker.id, 0));
    CHECK(wait_now(fixture, thread_waitable) == SYNCHRONIZATION_SIGNALED);
    CHECK(query_thread(fixture, worker.handle).exit_code == worker_code);
    ServerHandle exited_worker;
    OK(processes_guest_thread_open(fixture->runtime, fixture->root.id, worker.id,
                                    GUEST_THREAD_QUERY_LIMITED_ACCESS, &exited_worker));
    CHECK(query_thread(fixture, exited_worker).exited);
    OK(processes_handle_close(fixture->runtime, fixture->root.id, exited_worker));
    CHECK(wait_now(fixture, process_waitable) == SYNCHRONIZATION_TIMED_OUT);

    CleanupCheck cleanup = {.fixture = fixture, .process = child.handle, .waitable = process_waitable};
    SynchronizationThread *exit_observer;
    OK(synchronization_thread_create(synchronization_get_domain(fixture->runtime), &exit_observer));
    BlockingWait wait = {.request = {
        .thread = exit_observer,
        .objects = &process_waitable,
        .count = 1,
        .timeout_nanoseconds = SYNCHRONIZATION_INFINITE
    }};
    CHECK(pthread_create(&host, NULL, wait_for_exit, &wait) == 0);
    OK(processes_guest_process_queue_exited_thread(fixture->runtime, child.id, check_cleanup_order, &cleanup));
    OK(processes_guest_process_begin_exit(fixture->runtime, child.id, main_thread.id, process_code));
    bool exiting;
    OK(processes_guest_process_is_exiting(fixture->runtime, child.id, &exiting, &requested_code));
    CHECK(exiting && requested_code == process_code);
    OK(processes_guest_thread_exit(fixture->runtime, main_thread.id, 0));
    CHECK(pthread_join(host, NULL) == 0);
    CHECK(wait.status == RUNTIME_STATUS_OK && wait.result.reason == SYNCHRONIZATION_SIGNALED);
    OK(synchronization_thread_destroy(exit_observer));
    CHECK(cleanup.count == 1 && wait_now(fixture, process_waitable) == SYNCHRONIZATION_SIGNALED);
    CHECK(wait_now(fixture, process_waitable) == SYNCHRONIZATION_SIGNALED);
    GuestProcessRecord process = query_process(fixture, child.handle);
    CHECK(process.phase == GUEST_PROCESS_EXITED && process.live_threads == 0 && process.exit_code == process_code);
    server_object_release(thread_waitable);
    server_object_release(process_waitable);
    OK(processes_handle_close(fixture->runtime, fixture->root.id, worker.handle));
    OK(processes_handle_close(fixture->runtime, fixture->root.id, main_thread.handle));
    OK(processes_handle_close(fixture->runtime, fixture->root.id, child.handle));
}

static void test_duplicate_open_and_terminate(const Fixture *fixture)
{
    GuestObjectHandle child = create_child(fixture, GUEST_MACHINE_ARM64EC);
    GuestOpenRequest open = {.id = child.id, .access = GUEST_PROCESS_QUERY_LIMITED_ACCESS};
    ServerHandle child_query;
    OK(dispatch(fixture, fixture->root_identity, PROCESSES_OPEN_PROCESS, &open, sizeof(open),
                 &child_query, sizeof(child_query)));
    GuestTerminateRequest terminate = {.handle = child_query, .exit_code = 73};
    CHECK(dispatch(fixture, fixture->root_identity, PROCESSES_TERMINATE_PROCESS,
                   &terminate, sizeof(terminate), NULL, 0) == RUNTIME_STATUS_PERMISSION_DENIED);

    unsigned int checkpoints = 0;
    GuestObjectHandle thread = create_thread(fixture, child, false, &checkpoints);
    open = (GuestOpenRequest){.id = thread.id, .access = GUEST_THREAD_QUERY_LIMITED_ACCESS};
    ServerHandle thread_query;
    OK(dispatch(fixture, fixture->root_identity, PROCESSES_OPEN_THREAD, &open, sizeof(open),
                 &thread_query, sizeof(thread_query)));
    CHECK(query_thread(fixture, thread_query).client_id.thread_id == thread.id);
    OK(processes_guest_process_arm(fixture->runtime, child.id));

    GuestHandleDuplicate duplicate = {
        .source_process = GUEST_CURRENT_PROCESS_HANDLE,
        .destination_process = child.handle,
        .source_handle = thread_query,
        .options = GUEST_DUPLICATE_SAME_ACCESS | GUEST_DUPLICATE_CLOSE_SOURCE
    };
    ServerHandle child_thread_handle;
    OK(dispatch(fixture, fixture->root_identity, PROCESSES_DUPLICATE_HANDLE, &duplicate, sizeof(duplicate),
                 &child_thread_handle, sizeof(child_thread_handle)));
    GuestThreadRecord thread_record;
    OK(processes_guest_thread_query(fixture->runtime, child.id, child_thread_handle, &thread_record));
    CHECK(thread_record.client_id.thread_id == thread.id);
    CHECK(processes_guest_thread_query(fixture->runtime, fixture->root.id, thread_query, &thread_record) ==
          RUNTIME_STATUS_NOT_FOUND);

    terminate.handle = thread.handle;
    OK(dispatch(fixture, fixture->root_identity, PROCESSES_TERMINATE_THREAD, &terminate, sizeof(terminate), NULL, 0));
    CHECK(checkpoints == 1);
    terminate.handle = child.handle;
    OK(dispatch(fixture, fixture->root_identity, PROCESSES_TERMINATE_PROCESS, &terminate, sizeof(terminate), NULL, 0));
    OK(processes_guest_thread_exit(fixture->runtime, thread.id, 0));
    CHECK(query_process(fixture, child_query).exit_code == terminate.exit_code);
    CHECK(query_thread(fixture, thread.handle).exit_code == terminate.exit_code);
    OK(processes_handle_close(fixture->runtime, fixture->root.id, thread.handle));
    OK(processes_handle_close(fixture->runtime, fixture->root.id, child.handle));
    OK(processes_handle_close(fixture->runtime, fixture->root.id, child_query));
}

static void test_last_thread_exits_before_arm(const Fixture *fixture)
{
    GuestObjectHandle child = create_child(fixture, GUEST_MACHINE_X64);
    unsigned int checkpoints = 0;
    GuestObjectHandle thread = create_thread(fixture, child, false, &checkpoints);
    ServerObject *waitable = get_handle(fixture, fixture->root.id, child.handle, GUEST_SYNCHRONIZE_ACCESS);
    const uint32_t exit_code = 17;
    OK(processes_guest_thread_exit(fixture->runtime, thread.id, exit_code));
    CHECK(wait_now(fixture, waitable) == SYNCHRONIZATION_TIMED_OUT);
    OK(processes_guest_process_arm(fixture->runtime, child.id));
    CHECK(wait_now(fixture, waitable) == SYNCHRONIZATION_SIGNALED);
    CHECK(query_process(fixture, child.handle).exit_code == exit_code);

    ServerHandle open_handle;
    OK(processes_guest_process_open(fixture->runtime, fixture->root.id, child.id,
                                     GUEST_PROCESS_QUERY_LIMITED_ACCESS, &open_handle));
    CHECK(query_process(fixture, open_handle).phase == GUEST_PROCESS_EXITED);
    OK(processes_handle_close(fixture->runtime, fixture->root.id, thread.handle));
    OK(processes_handle_close(fixture->runtime, fixture->root.id, open_handle));
    OK(processes_handle_close(fixture->runtime, fixture->root.id, child.handle));
    server_object_release(waitable);
}

static void test_next_thread(const Fixture *fixture)
{
    RuntimeContext *runtime = fixture->runtime;
    const uint32_t process_id = fixture->root.id;
    const GuestThreadCreateInfo creation = {.access = THREAD_ACCESS};
    GuestObjectHandle second, third;
    uint32_t next;
    OK(processes_guest_thread_create(runtime, process_id, process_id, &creation, &second));
    OK(processes_guest_thread_create(runtime, process_id, process_id, &creation, &third));
    OK(processes_get_next_thread(runtime, process_id, 0, &next));
    CHECK(next == fixture->root_thread.id);
    OK(processes_get_next_thread(runtime, process_id, next, &next));
    CHECK(next == second.id);
    OK(processes_guest_thread_exit(runtime, second.id, 0));
    OK(processes_get_next_thread(runtime, process_id, second.id, &next));
    CHECK(next == third.id);
    CHECK(processes_get_next_thread(runtime, process_id, next, &next) == RUNTIME_STATUS_NOT_FOUND);
    CHECK(!next);
    OK(processes_guest_thread_exit(runtime, third.id, 0));
    OK(processes_handle_close(runtime, process_id, second.handle));
    OK(processes_handle_close(runtime, process_id, third.handle));
}

static void test_wine_thread_start_and_exit(const Fixture *fixture)
{
    RuntimeContext *runtime = fixture->runtime;
    uint32_t process_id = fixture->root.id;
    const GuestThreadCreateInfo creation = {.access = THREAD_ACCESS | GUEST_THREAD_SET_ACCESS, .suspended = true};
    GuestObjectHandle thread;
    OK(processes_guest_thread_create(runtime, process_id, process_id, &creation, &thread));
    const GuestClientId client = {.process_id = process_id, .thread_id = thread.id};
    const GuestClientId wrong_client = {.process_id = thread.id, .thread_id = thread.id};
    CHECK(processes_guest_thread_initialize(runtime, wrong_client, 0x12340000, 0x45670000) ==
          RUNTIME_STATUS_NOT_FOUND);
    CHECK(processes_guest_thread_initialize(runtime, client, 0, 0x45670000) == RUNTIME_STATUS_INVALID_ARGUMENT);
    OK(processes_guest_thread_initialize(runtime, client, 0x12340000, 0x45670000));
    CHECK(processes_guest_thread_initialize(runtime, client, 0x11110000, 0) == RUNTIME_STATUS_ALREADY_EXISTS);
    GuestThreadRecord record = query_thread(fixture, thread.handle);
    CHECK(record.environment.native_teb == 0x12340000 && record.entry_point == 0x45670000);
    CHECK(!record.last_thread && record.suspend_count == 1 && record.exit_code == GUEST_STILL_ACTIVE);

    GuestThreadUpdate update = {
        .mask = GUEST_THREAD_UPDATE_PRIORITY | GUEST_THREAD_UPDATE_BASE_PRIORITY | GUEST_THREAD_UPDATE_AFFINITY,
        .priority = -1, .base_priority = 2, .affinity = 4
    };
    OK(processes_guest_thread_update(runtime, process_id, GUEST_CURRENT_THREAD_HANDLE, thread.id, &update));
    record = query_thread(fixture, thread.handle);
    CHECK(record.priority == -1 && record.base_priority == 2 && record.affinity == 4);
    update.affinity = 0;
    CHECK(processes_guest_thread_update(runtime, process_id, thread.handle, thread.id, &update) ==
          RUNTIME_STATUS_INVALID_ARGUMENT);

    uint32_t previous;
    OK(processes_guest_thread_resume(runtime, thread.id, &previous));
    CHECK(previous == 1);
    uint32_t exit_code;
    OK(processes_guest_thread_wait_until_runnable(runtime, thread.id, &exit_code));
    CHECK(exit_code == GUEST_STILL_ACTIVE);
    bool self;
    OK(processes_guest_thread_request_termination(runtime, process_id, GUEST_CURRENT_THREAD_HANDLE, thread.id, 21,
                                                   &self));
    CHECK(self);
    ServerObject *waitable = get_handle(fixture, process_id, thread.handle, GUEST_SYNCHRONIZE_ACCESS);
    CHECK(wait_now(fixture, waitable) == SYNCHRONIZATION_TIMED_OUT);
    CHECK(query_thread(fixture, thread.handle).exit_code == GUEST_STILL_ACTIVE);
    OK(processes_guest_thread_exit(runtime, thread.id, 0));
    CHECK(wait_now(fixture, waitable) == SYNCHRONIZATION_SIGNALED);
    record = query_thread(fixture, thread.handle);
    CHECK(record.exited && record.exit_code == 21 && record.last_thread);
    OK(processes_handle_close(runtime, process_id, thread.handle));
    server_object_release(waitable);
}

int main(void)
{
    test_pe_execution_mode();
    Fixture fixture = start_runtime();
    test_active_teb(&fixture);
    test_next_thread(&fixture);
    test_wine_thread_start_and_exit(&fixture);
    test_inheritance_and_rollback(&fixture);
    test_thread_exit_during_address_wait(&fixture);
    test_delay_and_stopped_context(&fixture, false);
    test_delay_and_stopped_context(&fixture, true);
    test_terminate_delayed_thread(&fixture);
    test_cancel_context_request(&fixture);
    test_threads_and_process_exit(&fixture);
    test_duplicate_open_and_terminate(&fixture);
    test_last_thread_exits_before_arm(&fixture);
    test_child_bootstrap(&fixture, GUEST_MACHINE_X86);
    test_child_bootstrap(&fixture, GUEST_MACHINE_X64);
    test_child_bootstrap(&fixture, GUEST_MACHINE_ARM64EC);
    stop_runtime(&fixture);
    CHECK(lifecycle.count == 16);
    CHECK(lifecycle.ids[0] == fixture.root.id && lifecycle.created[0]);
    CHECK(lifecycle.ids[15] == fixture.root.id && !lifecycle.created[15]);
    for (size_t index = 1; index < 15; index += 2) {
        CHECK(lifecycle.created[index] && !lifecycle.created[index + 1]);
        CHECK(lifecycle.ids[index] == lifecycle.ids[index + 1] && lifecycle.ids[index] != fixture.root.id);
    }
    return EXIT_SUCCESS;
}
