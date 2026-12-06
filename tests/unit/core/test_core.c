#ifdef NDEBUG
#undef NDEBUG
#endif

#include <assert.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
typedef HANDLE WorkerThread;
#else
#include <pthread.h>
typedef pthread_t WorkerThread;
#endif

#include "runtime.h"

enum {
    TEST_OBJECT_TYPE = 1,
    OTHER_OBJECT_TYPE = 2,
    TEST_PROCESS_IDENTIFIER = 42,
    TEST_PAYLOAD = 123,
    TEST_HANDLE_COUNT = 40,
    EVENT_CAPACITY = 24
};

struct GuestProcess {
    unsigned identifier;
};

typedef struct ObjectEvents {
    unsigned closes;
    unsigned destroys;
} ObjectEvents;

static const char *event_log[EVENT_CAPACITY];
static size_t event_count;
static bool fail_initialization;
static bool fail_handler_registration;
static bool discovered_dependency_initialized;
static unsigned discovered_initializations;

static RuntimeContext *create_runtime(void)
{
    RuntimeContext *context;
    assert(runtime_create(&context) == RUNTIME_STATUS_OK);
    return context;
}

static void record_event(const char *event)
{
    assert(event_count < EVENT_CAPACITY);
    event_log[event_count++] = event;
}

static void assert_events(const char *const *expected)
{
    size_t index = 0;
    for (; expected[index]; ++index) {
        assert(index < event_count);
        assert(strcmp(expected[index], event_log[index]) == 0);
    }
    assert(index == event_count);
    event_count = 0;
}

#define ASSERT_EVENTS(...) assert_events((const char *const[]){__VA_ARGS__, NULL})

static RuntimeStatus echo_request(RuntimeContext *context, GuestProcess *process,
                                  const ServerRequest *request, ServerReply *reply)
{
    assert(context);
    assert(process && process->identifier == TEST_PROCESS_IDENTIFIER);
    if (reply->capacity < request->size) {
        return RUNTIME_STATUS_LIMIT_REACHED;
    }
    memcpy(reply->data, request->data, request->size);
    reply->size = request->size;
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus allocate_test_memory(RuntimeContext *context, size_t size, size_t alignment,
                                          void **out_address)
{
    static int memory;
    assert(context && size == sizeof(memory) && alignment == _Alignof(int));
    *out_address = &memory;
    return RUNTIME_STATUS_OK;
}

static int initialize_memory(RuntimeContext *context)
{
    assert(runtime_server_bus(context));
    record_event("initialize memory");
    return RUNTIME_STATUS_OK;
}

static int register_memory_handlers(ServerBus *bus, HotPath *hot_path)
{
    record_event("register memory");
    RuntimeStatus status = server_bus_register_handler(bus, SERVER_BUS_MAX_OPCODE, echo_request);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }

    return hot_path_register_memory(hot_path, &(MemoryHotPath){.allocate = allocate_test_memory});
}

static void create_process_memory(RuntimeContext *context, GuestProcess *process)
{
    assert(context && process->identifier == TEST_PROCESS_IDENTIFIER);
    record_event("process created memory");
}

static void exit_process_memory(RuntimeContext *context, GuestProcess *process)
{
    assert(context && process->identifier == TEST_PROCESS_IDENTIFIER);
    record_event("process exited memory");
}

static void shutdown_memory(RuntimeContext *context)
{
    assert(context);
    record_event("shutdown memory");
}

static int initialize_processes(RuntimeContext *context)
{
    assert(context);
    record_event("initialize processes");
    return RUNTIME_STATUS_OK;
}

static void shutdown_processes(RuntimeContext *context)
{
    assert(context);
    record_event("shutdown processes");
}

static int initialize_file_system(RuntimeContext *context)
{
    assert(context);
    record_event("initialize file system");
    return fail_initialization ? RUNTIME_STATUS_IO_ERROR : RUNTIME_STATUS_OK;
}

static int register_file_system_handlers(ServerBus *bus, HotPath *hot_path)
{
    assert(hot_path_get_memory(hot_path));
    record_event("register file system");
    if (fail_handler_registration) {
        return server_bus_register_handler(bus, SERVER_BUS_MAX_OPCODE, echo_request);
    }
    return RUNTIME_STATUS_OK;
}

static void create_process_file_system(RuntimeContext *context, GuestProcess *process)
{
    assert(context && process->identifier == TEST_PROCESS_IDENTIFIER);
    record_event("process created file system");
}

static void exit_process_file_system(RuntimeContext *context, GuestProcess *process)
{
    assert(context && process->identifier == TEST_PROCESS_IDENTIFIER);
    record_event("process exited file system");
}

static void shutdown_file_system(RuntimeContext *context)
{
    assert(context);
    record_event("shutdown file system");
}

static const RuntimeModule memory_module = {
    .name = "memory",
    .initialize = initialize_memory,
    .register_handlers = register_memory_handlers,
    .on_process_created = create_process_memory,
    .on_process_exited = exit_process_memory,
    .shutdown = shutdown_memory
};

static const RuntimeModule processes_module = {
    .name = "processes",
    .dependencies = (const char *const[]){"memory", NULL},
    .initialize = initialize_processes,
    .shutdown = shutdown_processes
};

static const RuntimeModule file_system_module = {
    .name = "file_system",
    .dependencies = (const char *const[]){"processes", "memory", NULL},
    .initialize = initialize_file_system,
    .register_handlers = register_file_system_handlers,
    .on_process_created = create_process_file_system,
    .on_process_exited = exit_process_file_system,
    .shutdown = shutdown_file_system
};

static void register_lifecycle_modules(RuntimeContext *context)
{
    assert(runtime_register_module(context, &file_system_module) == RUNTIME_STATUS_OK);
    assert(runtime_register_module(context, &processes_module) == RUNTIME_STATUS_OK);
    assert(runtime_register_module(context, &memory_module) == RUNTIME_STATUS_OK);
}

static void test_lifecycle(void)
{
    RuntimeContext *context = create_runtime();
    GuestProcess process = {TEST_PROCESS_IDENTIFIER};
    register_lifecycle_modules(context);
    assert(runtime_notify_process_created(context, &process) == RUNTIME_STATUS_BUSY);
    assert(runtime_initialize(context) == RUNTIME_STATUS_OK);
    assert(runtime_initialize(context) == RUNTIME_STATUS_BUSY);
    ASSERT_EVENTS("initialize memory", "initialize processes", "initialize file system",
                  "register memory", "register file system");

    assert(runtime_notify_process_created(context, &process) == RUNTIME_STATUS_OK);
    assert(runtime_notify_process_exited(context, &process) == RUNTIME_STATUS_OK);
    ASSERT_EVENTS("process created memory", "process created file system",
                  "process exited file system", "process exited memory");

    assert(runtime_shutdown(context) == RUNTIME_STATUS_OK);
    assert(runtime_destroy(context) == RUNTIME_STATUS_OK);
    ASSERT_EVENTS("shutdown file system", "shutdown processes", "shutdown memory");
}

static void test_missing_dependency(void)
{
    RuntimeContext *context = create_runtime();
    assert(runtime_register_module(context, &memory_module) == RUNTIME_STATUS_OK);
    assert(runtime_register_module(context, &file_system_module) == RUNTIME_STATUS_OK);
    assert(runtime_initialize(context) == RUNTIME_STATUS_MISSING_DEPENDENCY);
    assert(event_count == 0);

    assert(runtime_register_module(context, &processes_module) == RUNTIME_STATUS_OK);
    assert(runtime_initialize(context) == RUNTIME_STATUS_OK);
    assert(runtime_destroy(context) == RUNTIME_STATUS_OK);
    ASSERT_EVENTS("initialize memory", "initialize processes", "initialize file system",
                  "register memory", "register file system", "shutdown file system",
                  "shutdown processes", "shutdown memory");
}

static void test_dependency_cycle(size_t cycle_length)
{
    RuntimeContext *context = create_runtime();
    const RuntimeModule first = {
        .name = "first",
        .dependencies = (const char *const[]){"second", NULL}
    };
    const RuntimeModule second = {
        .name = "second",
        .dependencies = (const char *const[]){cycle_length == 2 ? "first" : "third", NULL}
    };
    const RuntimeModule third = {
        .name = "third",
        .dependencies = (const char *const[]){"first", NULL}
    };

    assert(runtime_register_module(context, &memory_module) == RUNTIME_STATUS_OK);
    assert(runtime_register_module(context, &first) == RUNTIME_STATUS_OK);
    assert(runtime_register_module(context, &second) == RUNTIME_STATUS_OK);
    if (cycle_length == 3) {
        assert(runtime_register_module(context, &third) == RUNTIME_STATUS_OK);
    }
    assert(runtime_initialize(context) == RUNTIME_STATUS_CYCLE_DETECTED);
    assert(runtime_destroy(context) == RUNTIME_STATUS_OK);
    assert(event_count == 0);
}

static void test_duplicate_module_name(void)
{
    RuntimeContext *context = create_runtime();
    const RuntimeModule duplicate = {.name = "memory"};
    const RuntimeModule empty_name = {.name = ""};

    assert(runtime_register_module(context, &memory_module) == RUNTIME_STATUS_OK);
    assert(runtime_register_module(context, &duplicate) == RUNTIME_STATUS_ALREADY_EXISTS);
    assert(runtime_register_module(context, &empty_name) == RUNTIME_STATUS_INVALID_ARGUMENT);
    assert(runtime_destroy(context) == RUNTIME_STATUS_OK);
}

static void test_initialize_rollback(void)
{
    RuntimeContext *context = create_runtime();
    register_lifecycle_modules(context);

    fail_initialization = true;
    assert(runtime_initialize(context) == RUNTIME_STATUS_IO_ERROR);
    fail_initialization = false;
    ASSERT_EVENTS("initialize memory", "initialize processes", "initialize file system",
                  "shutdown processes", "shutdown memory");

    assert(runtime_destroy(context) == RUNTIME_STATUS_OK);
    assert(event_count == 0);
}

static void test_registration_rollback(void)
{
    RuntimeContext *context = create_runtime();
    register_lifecycle_modules(context);

    fail_handler_registration = true;
    assert(runtime_initialize(context) == RUNTIME_STATUS_ALREADY_EXISTS);
    fail_handler_registration = false;
    ASSERT_EVENTS("initialize memory", "initialize processes", "initialize file system", "register memory",
                  "register file system", "shutdown file system", "shutdown processes", "shutdown memory");

    ServerHandler handler;
    assert(server_bus_lookup_handler(runtime_server_bus(context), SERVER_BUS_MAX_OPCODE, &handler)
           == RUNTIME_STATUS_NOT_FOUND);
    assert(!hot_path_get_memory(runtime_hot_path(context)));
    assert(runtime_initialize(context) == RUNTIME_STATUS_OK);
    assert(runtime_destroy(context) == RUNTIME_STATUS_OK);
    ASSERT_EVENTS("initialize memory", "initialize processes", "initialize file system", "register memory",
                  "register file system", "shutdown file system", "shutdown processes", "shutdown memory");
}

static void test_server_dispatch(void)
{
    RuntimeContext *context = create_runtime();
    ServerBus *bus = runtime_server_bus(context);
    GuestProcess process = {TEST_PROCESS_IDENTIFIER};
    const unsigned payload = TEST_PAYLOAD;
    unsigned response = 0;
    ServerRequest request = {.opcode = SERVER_BUS_MAX_OPCODE, .data = &payload, .size = sizeof(payload)};
    ServerReply reply = {.data = &response, .capacity = sizeof(response)};
    ServerHandler handler;

    assert(server_bus_lookup_handler(bus, request.opcode, &handler) == RUNTIME_STATUS_NOT_FOUND);
    assert(server_bus_register_handler(bus, request.opcode, echo_request) == RUNTIME_STATUS_OK);
    assert(server_bus_register_handler(bus, request.opcode, echo_request) == RUNTIME_STATUS_ALREADY_EXISTS);
    assert(server_bus_register_handler(bus, SERVER_BUS_MAX_OPCODE + 1, echo_request)
           == RUNTIME_STATUS_INVALID_ARGUMENT);
    assert(server_bus_lookup_handler(bus, request.opcode, &handler) == RUNTIME_STATUS_OK);
    assert(handler == echo_request);
    assert(server_bus_dispatch(bus, context, &process, &request, &reply) == RUNTIME_STATUS_OK);
    assert(response == payload && reply.size == sizeof(response));
    reply.capacity = 0;
    assert(server_bus_dispatch(bus, context, &process, &request, &reply) == RUNTIME_STATUS_LIMIT_REACHED);
    assert(reply.size == 0);
    request.opcode = 0;
    assert(server_bus_dispatch(bus, context, &process, &request, &reply) == RUNTIME_STATUS_NOT_FOUND);
    assert(runtime_destroy(context) == RUNTIME_STATUS_OK);
}

static void record_object_close(ServerObject *object)
{
    ObjectEvents *events = server_object_data(object);
    assert(events->destroys == 0);
    ++events->closes;
}

static void record_object_destroy(ServerObject *object)
{
    ObjectEvents *events = server_object_data(object);
    assert(events->destroys == 0);
    ++events->destroys;
}

static const ServerObjectOps object_operations = {
    .close = record_object_close,
    .destroy = record_object_destroy
};

static void test_handle_table(void)
{
    RuntimeContext *context = create_runtime();
    HandleTable *global_handles = server_bus_global_handles(runtime_server_bus(context));
    HandleTable *process_handles;
    ServerObject *object;
    ObjectEvents events = {0};
    ServerHandle original;
    ServerHandle duplicates[TEST_HANDLE_COUNT];
    ServerHandle replacement;
    ServerObject *lookup;

    assert(server_object_data(NULL) == NULL);
    assert(server_object_type(NULL) == SERVER_OBJECT_TYPE_ANY);
    assert(handle_table_create(&process_handles) == RUNTIME_STATUS_OK);
    assert(server_object_create(TEST_OBJECT_TYPE, &object_operations, &events, &object) == RUNTIME_STATUS_OK);
    assert(server_object_type(object) == TEST_OBJECT_TYPE);
    assert(handle_table_allocate(process_handles, object, &original) == RUNTIME_STATUS_OK);
    assert(handle_table_lookup(process_handles, original, OTHER_OBJECT_TYPE, &lookup)
           == RUNTIME_STATUS_NOT_FOUND);
    assert(handle_table_lookup(process_handles, original, TEST_OBJECT_TYPE, &lookup) == RUNTIME_STATUS_OK);
    assert(lookup == object);

    for (size_t index = 0; index < TEST_HANDLE_COUNT; ++index) {
        assert(handle_table_duplicate(global_handles, process_handles, original, &duplicates[index])
               == RUNTIME_STATUS_OK);
    }
    assert(handle_table_close(process_handles, original) == RUNTIME_STATUS_OK);
    assert(handle_table_close(process_handles, original) == RUNTIME_STATUS_NOT_FOUND);
    assert(handle_table_allocate(process_handles, object, &replacement) == RUNTIME_STATUS_OK);
    assert(replacement != original);
    assert(handle_table_duplicate(global_handles, process_handles, original, &original)
           == RUNTIME_STATUS_NOT_FOUND);

    server_object_release(object);
    handle_table_destroy(process_handles);
    assert(events.closes == 2 && events.destroys == 0);
    ServerObject *global_lookup;
    assert(handle_table_lookup(global_handles, duplicates[TEST_HANDLE_COUNT - 1], SERVER_OBJECT_TYPE_ANY,
                               &global_lookup) == RUNTIME_STATUS_OK);
    assert(global_lookup == lookup);
    server_object_release(global_lookup);
    assert(runtime_destroy(context) == RUNTIME_STATUS_OK);
    assert(events.closes == TEST_HANDLE_COUNT + 2 && events.destroys == 0);
    server_object_release(lookup);
    assert(events.destroys == 1);
}

enum { CONCURRENT_HANDLE_WORKERS = 4, CONCURRENT_HANDLE_ITERATIONS = 3000 };

typedef struct ConcurrentHandles {
    HandleTable *table;
    atomic_uint_fast64_t current_handle;
    atomic_uint closed_objects;
    atomic_uint destroyed_objects;
} ConcurrentHandles;

static void check_handle_callback_reentry(ConcurrentHandles *handles)
{
    ServerObject *found;
    RuntimeStatus status = handle_table_lookup(handles->table, atomic_load(&handles->current_handle),
                                               TEST_OBJECT_TYPE, &found);
    assert(status == RUNTIME_STATUS_NOT_FOUND || status == RUNTIME_STATUS_OK);
    if (status == RUNTIME_STATUS_OK) {
        assert(server_object_data(found) == handles);
        server_object_release(found);
    }
}

static void count_closed_object(ServerObject *object)
{
    ConcurrentHandles *handles = server_object_data(object);
    check_handle_callback_reentry(handles);
    atomic_fetch_add(&handles->closed_objects, 1);
}

static void count_destroyed_object(ServerObject *object)
{
    ConcurrentHandles *handles = server_object_data(object);
    check_handle_callback_reentry(handles);
    atomic_fetch_add(&handles->destroyed_objects, 1);
}

static const ServerObjectOps concurrent_operations = {
    .close = count_closed_object,
    .destroy = count_destroyed_object
};

static void exercise_concurrent_handles(ConcurrentHandles *handles)
{
    for (unsigned iteration = 0; iteration < CONCURRENT_HANDLE_ITERATIONS; ++iteration) {
        ServerObject *object;
        ServerHandle handle;
        assert(server_object_create(TEST_OBJECT_TYPE, &concurrent_operations, handles, &object) == RUNTIME_STATUS_OK);
        assert(handle_table_allocate(handles->table, object, &handle) == RUNTIME_STATUS_OK);
        server_object_release(object);
        atomic_store(&handles->current_handle, handle);
        ServerHandle duplicate;
        RuntimeStatus status = handle_table_duplicate(handles->table, handles->table,
                                                      atomic_load(&handles->current_handle), &duplicate);
        assert(status == RUNTIME_STATUS_OK || status == RUNTIME_STATUS_NOT_FOUND);
        if (status == RUNTIME_STATUS_OK) {
            assert(handle_table_close(handles->table, duplicate) == RUNTIME_STATUS_OK);
        }
        assert(handle_table_close(handles->table, handle) == RUNTIME_STATUS_OK);
        assert(handle_table_lookup(handles->table, handle, TEST_OBJECT_TYPE, &object) == RUNTIME_STATUS_NOT_FOUND);
    }
}

#ifdef _WIN32
static DWORD WINAPI run_handle_worker(LPVOID data)
{
    exercise_concurrent_handles(data);
    return 0;
}
#else
static void *run_handle_worker(void *data)
{
    exercise_concurrent_handles(data);
    return NULL;
}
#endif

static void test_concurrent_handles(void)
{
    ConcurrentHandles handles = {0};
    WorkerThread workers[CONCURRENT_HANDLE_WORKERS];
    assert(handle_table_create(&handles.table) == RUNTIME_STATUS_OK);
    for (unsigned worker = 0; worker < CONCURRENT_HANDLE_WORKERS; ++worker) {
#ifdef _WIN32
        workers[worker] = CreateThread(NULL, 0, run_handle_worker, &handles, 0, NULL);
        assert(workers[worker] != NULL);
#else
        assert(pthread_create(&workers[worker], NULL, run_handle_worker, &handles) == 0);
#endif
    }
    for (unsigned worker = 0; worker < CONCURRENT_HANDLE_WORKERS; ++worker) {
#ifdef _WIN32
        assert(WaitForSingleObject(workers[worker], INFINITE) == WAIT_OBJECT_0);
        assert(CloseHandle(workers[worker]));
#else
        assert(pthread_join(workers[worker], NULL) == 0);
#endif
    }
    for (unsigned index = 0; index < 2; ++index) {
        ServerObject *object;
        ServerHandle handle;
        assert(server_object_create(TEST_OBJECT_TYPE, &concurrent_operations, &handles, &object) == RUNTIME_STATUS_OK);
        assert(handle_table_allocate(handles.table, object, &handle) == RUNTIME_STATUS_OK);
        atomic_store(&handles.current_handle, handle);
        server_object_release(object);
        if (index == 0)
            handle_table_close_all(handles.table);
    }
    handle_table_destroy(handles.table);
    assert(atomic_load(&handles.destroyed_objects) == CONCURRENT_HANDLE_WORKERS * CONCURRENT_HANDLE_ITERATIONS + 2);
    assert(atomic_load(&handles.closed_objects) >= atomic_load(&handles.destroyed_objects));
}

static void test_hot_path(void)
{
    RuntimeContext *context = create_runtime();
    HotPath *hot_path = runtime_hot_path(context);
    MemoryHotPath memory = {.allocate = allocate_test_memory};
    assert(!hot_path_get_graphics(hot_path));
    assert(!hot_path_get_translation(hot_path));
    assert(!hot_path_get_memory(hot_path));
    assert(!hot_path_get_synchronization(hot_path));
    assert(hot_path_register_memory(hot_path, &(MemoryHotPath){0}) == RUNTIME_STATUS_INVALID_ARGUMENT);
    assert(hot_path_register_memory(hot_path, &memory) == RUNTIME_STATUS_OK);
    assert(hot_path_register_memory(hot_path, &memory) == RUNTIME_STATUS_ALREADY_EXISTS);

    memory.allocate = NULL;
    const MemoryHotPath *registered_memory = hot_path_get_memory(hot_path);
    assert(registered_memory && registered_memory->allocate == allocate_test_memory);
    void *address = NULL;
    assert(hot_path->memory.allocate(context, sizeof(int), _Alignof(int), &address) == RUNTIME_STATUS_OK);
    assert(address);

    hot_path_initialize(hot_path);
    assert(!hot_path_get_memory(hot_path));
    assert(runtime_destroy(context) == RUNTIME_STATUS_OK);
}

static int initialize_discovered_module(RuntimeContext *context)
{
    assert(context && discovered_dependency_initialized);
    ++discovered_initializations;
    return RUNTIME_STATUS_OK;
}

static int initialize_discovered_dependency(RuntimeContext *context)
{
    assert(context);
    discovered_dependency_initialized = true;
    return RUNTIME_STATUS_OK;
}

static const RuntimeModule discovered_dependency = {
    .name = "discovered_dependency",
    .initialize = initialize_discovered_dependency
};

static const RuntimeModule auto_registered_module = {
    .name = "discovered",
    .dependencies = (const char *const[]){"discovered_dependency", NULL},
    .initialize = initialize_discovered_module
};

CARAFE_REGISTER_MODULE(auto_registered_module);
CARAFE_REGISTER_MODULE(discovered_dependency);

static void test_module_discovery(void)
{
    RuntimeContext *context = create_runtime();
    const RuntimeModule dependent = {
        .name = "dependent",
        .dependencies = (const char *const[]){"discovered", NULL}
    };

    assert(runtime_register_module(context, &dependent) == RUNTIME_STATUS_OK);
    assert(runtime_discover_modules(context) == RUNTIME_STATUS_OK);
    assert(runtime_discover_modules(context) == RUNTIME_STATUS_OK);
#ifdef CARAFE_TEST_ELF_DISCOVERY
    assert(runtime_register_module(context, &auto_registered_module) == RUNTIME_STATUS_ALREADY_EXISTS);
    assert(runtime_register_module(context, &discovered_dependency) == RUNTIME_STATUS_ALREADY_EXISTS);
#else
    RuntimeStatus status = runtime_register_module(context, &auto_registered_module);
    assert(status == RUNTIME_STATUS_OK || status == RUNTIME_STATUS_ALREADY_EXISTS);
    status = runtime_register_module(context, &discovered_dependency);
    assert(status == RUNTIME_STATUS_OK || status == RUNTIME_STATUS_ALREADY_EXISTS);
#endif
    assert(runtime_initialize(context) == RUNTIME_STATUS_OK);
    assert(discovered_initializations == 1);
    assert(runtime_destroy(context) == RUNTIME_STATUS_OK);
}

int main(void)
{
    test_lifecycle();
    test_missing_dependency();
    test_dependency_cycle(2);
    test_dependency_cycle(3);
    test_duplicate_module_name();
    test_initialize_rollback();
    test_registration_rollback();
    test_server_dispatch();
    test_handle_table();
    test_concurrent_handles();
    test_hot_path();
    test_module_discovery();
    puts("All core tests passed");
    return 0;
}
