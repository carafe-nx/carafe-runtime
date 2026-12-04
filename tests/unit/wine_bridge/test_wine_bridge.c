#include <errno.h>
#include <fcntl.h>
#include <semaphore.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "file_system.h"
#include "logging.h"
#include "named_pipes.h"
#include "synchronization.h"
#include "windowing.h"
#include "wine_bridge.h"

#if CARAFE_ENABLE_CONFIG
#include "config.h"
#endif

#define CHECK(expression) do { \
    if (!(expression)) { \
        fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #expression); \
        exit(EXIT_FAILURE); \
    } \
} while (0)
#define OK(expression) CHECK((expression) == RUNTIME_STATUS_OK)

enum {
    TEST_EXIT_CODE = 97,
    TEST_GUEST_REPETITIONS = 3
};

#define NT_SUCCESS UINT32_C(0)
#define NT_INVALID_SYSTEM_SERVICE UINT32_C(0xc000001c)
#define WAIT_SECOND UINT64_C(1000000000)

typedef struct TestGuest {
    GuestObjectHandle object;
    GuestObjectHandle thread;
    WineBridgeConnection *connection;
    GuestProcess *process;
} TestGuest;

typedef struct FexFixture {
    RuntimeContext *runtime;
    GuestProcess *active_process;
    uint64_t active_context;
    unsigned int wow64_initializations;
    unsigned int published_ranges;
    unsigned int removed_ranges;
    unsigned int entered;
    unsigned int exceptions;
} FexFixture;

static void call(WineBridgeConnection *connection, bool direct, uint32_t opcode,
                 const void *input, size_t input_size, void *output, size_t output_size)
{
    ServerRequest request = {.opcode = opcode, .data = input, .size = input_size};
    ServerReply reply = {.data = output, .capacity = output_size};
    WineBridgeNtStatus status = direct ? wine_bridge_sync_call(connection, &request, &reply) :
                                        wine_bridge_server_call(connection, &request, &reply);
    if (status != NT_SUCCESS)
        fprintf(stderr, "opcode %u returned %#x\n", opcode, status);
    CHECK(status == NT_SUCCESS && reply.size == output_size);
}

static TestGuest create_guest(RuntimeContext *runtime, uint32_t parent_id, GuestMachine machine,
                               const AsyncDeliveryOps *delivery, void *delivery_context)
{
    TestGuest guest = {0};
    const GuestProcessCreateInfo creation = {
        .image_machine = machine, .access = GUEST_PROCESS_QUERY_LIMITED_ACCESS | GUEST_PROCESS_TERMINATE_ACCESS
    };
    OK(horizon_guest_process_create(runtime, parent_id, &creation, &guest.object));
    uint32_t caller_id = parent_id ? parent_id : guest.object.id;
    const GuestThreadCreateInfo thread = {.access = GUEST_THREAD_QUERY_LIMITED_ACCESS};
    OK(processes_guest_thread_create(runtime, guest.object.id, guest.object.id, &thread, &guest.thread));
    OK(wine_bridge_connect(runtime, caller_id, guest.object.handle, guest.thread.id, &guest.connection));
    guest.process = wine_bridge_connection_process(guest.connection);
    CHECK(processes_guest_process_id(guest.process) == guest.object.id);
    OK(wine_bridge_bind_process(runtime, guest.process, delivery, delivery_context));
    OK(horizon_guest_process_arm(runtime, guest.object.id));
    return guest;
}

static void exit_child(RuntimeContext *runtime, const TestGuest *root, TestGuest *child)
{
    OK(wine_bridge_disconnect(child->connection));
    child->connection = NULL;
    OK(horizon_guest_process_begin_exit(runtime, child->object.id, 0, TEST_EXIT_CODE));
    OK(processes_guest_thread_exit(runtime, child->thread.id, TEST_EXIT_CODE));
    GuestProcessRecord record;
    OK(horizon_guest_process_query(runtime, root->object.id, child->object.handle, &record));
    CHECK(record.phase == GUEST_PROCESS_EXITED && record.exit_code == TEST_EXIT_CODE);
}

static ServerObject *create_waitable(WineBridgeConnection *connection, uint32_t opcode,
                                      const SynchronizationCreateRequest *input)
{
    SynchronizationCreateReply reply;
    call(connection, true, opcode, input, sizeof(*input), &reply, sizeof(reply));
    CHECK(reply.created && reply.object);
    return reply.object;
}

static void test_sync(RuntimeContext *runtime, const TestGuest *guest)
{
    SynchronizationThread *thread;
    OK(synchronization_thread_create(synchronization_get_domain(runtime), &thread));

    SynchronizationCreateRequest input = {.initial.event = {.manual_reset = true}};
    ServerObject *event = create_waitable(guest->connection, SYNCHRONIZATION_CREATE_EVENT, &input);
    const SynchronizationEventRequest operation = {.object = event, .operation = SYNCHRONIZATION_SET_EVENT};
    bool previous_state;
    call(guest->connection, true, SYNCHRONIZATION_EVENT_OP, &operation, sizeof(operation),
         &previous_state, sizeof(previous_state));
    CHECK(!previous_state);

    SynchronizationObjectRequest object = {.object = event};
    SynchronizationEventState event_state;
    call(guest->connection, true, SYNCHRONIZATION_QUERY_EVENT, &object, sizeof(object),
         &event_state, sizeof(event_state));
    CHECK(event_state.manual_reset && event_state.signaled);

    ServerObject *objects[] = {event};
    const SynchronizationSelectRequest select = {.thread = thread, .objects = objects, .count = 1};
    SynchronizationWaitResult wait;
    call(guest->connection, true, SYNCHRONIZATION_SELECT, &select, sizeof(select), &wait, sizeof(wait));
    CHECK(wait.reason == SYNCHRONIZATION_SIGNALED && wait.index == 0);

    input = (SynchronizationCreateRequest){.initial.mutex = {.initial_owner = thread}};
    ServerObject *mutex = create_waitable(guest->connection, SYNCHRONIZATION_CREATE_MUTEX, &input);
    const SynchronizationMutexRequest mutex_request = {.object = mutex, .thread = thread};
    SynchronizationMutexState mutex_state;
    call(guest->connection, true, SYNCHRONIZATION_QUERY_MUTEX, &mutex_request, sizeof(mutex_request),
         &mutex_state, sizeof(mutex_state));
    CHECK(mutex_state.owned_by_thread && mutex_state.recursion == 1);
    uint32_t previous_count;
    call(guest->connection, true, SYNCHRONIZATION_RELEASE_MUTEX, &mutex_request, sizeof(mutex_request),
         &previous_count, sizeof(previous_count));
    CHECK(previous_count == 1);

    input = (SynchronizationCreateRequest){.initial.semaphore = {.count = 1, .maximum = 3}};
    ServerObject *semaphore = create_waitable(guest->connection, SYNCHRONIZATION_CREATE_SEMAPHORE, &input);
    const SynchronizationSemaphoreRequest release = {.object = semaphore, .count = 2};
    call(guest->connection, true, SYNCHRONIZATION_RELEASE_SEMAPHORE, &release, sizeof(release),
         &previous_count, sizeof(previous_count));
    CHECK(previous_count == 1);
    object.object = semaphore;
    SynchronizationSemaphoreState semaphore_state;
    call(guest->connection, true, SYNCHRONIZATION_QUERY_SEMAPHORE, &object, sizeof(object),
         &semaphore_state, sizeof(semaphore_state));
    CHECK(semaphore_state.count == 3 && semaphore_state.maximum == 3);
    SynchronizationSelectRequest queued = {.thread = thread, .timeout_nanoseconds = 1};
    call(guest->connection, true, SYNCHRONIZATION_SELECT, &queued, sizeof(queued), &wait, sizeof(wait));
    CHECK(wait.reason == SYNCHRONIZATION_TIMED_OUT);

    server_object_release(semaphore);
    server_object_release(mutex);
    server_object_release(event);
    OK(synchronization_thread_exit(thread));
    OK(synchronization_thread_destroy(thread));
}

typedef struct DescriptorFixture {
    GuestProcess *process;
    ServerHandle handle;
    int original;
    int transferred;
    bool defer;
} DescriptorFixture;

static RuntimeStatus resolve_descriptor(void *context, GuestProcess *process,
                                        const WineBridgeHandleFdRequest *request,
                                        WineBridgeHandleFdReply *reply, int *out_descriptor)
{
    DescriptorFixture *fixture = context;
    CHECK(process == fixture->process && request->handle == fixture->handle);
    if (fixture->defer)
        return RUNTIME_STATUS_BUSY;
    int descriptor = dup(fixture->original);
    CHECK(descriptor >= 0);
    fixture->transferred = descriptor;
    reply->cacheable = false;
    *out_descriptor = descriptor;
    return RUNTIME_STATUS_OK;
}

static void test_descriptor_handoff(RuntimeContext *runtime, const TestGuest *guest)
{
    WineBridgeConnection *other;
    OK(wine_bridge_connect(runtime, guest->object.id, GUEST_CURRENT_PROCESS_HANDLE, 0, &other));
    CHECK(wine_bridge_connection_thread(other) != wine_bridge_connection_thread(guest->connection));
    DescriptorFixture fixture = {.process = guest->process, .handle = 37, .original = open("/dev/null", O_RDONLY)};
    CHECK(fixture.original >= 0);
    OK(wine_bridge_set_fd_resolver(guest->connection, resolve_descriptor, &fixture));
    const WineBridgeHandleFdRequest input = {.handle = fixture.handle};
    WineBridgeHandleFdReply output;
    call(guest->connection, true, WINE_BRIDGE_REQUEST_GET_HANDLE_FD, &input, sizeof(input), &output, sizeof(output));
    CHECK(!output.cacheable);
    int descriptor;
    CHECK(wine_bridge_take_fd(other, fixture.handle, &descriptor) == RUNTIME_STATUS_NOT_FOUND);
    OK(wine_bridge_take_fd(guest->connection, fixture.handle, &descriptor));
    CHECK(descriptor == fixture.transferred && fcntl(descriptor, F_GETFD) != -1);
    CHECK(close(descriptor) == 0);

    fixture.defer = true;
    const ServerRequest request = {WINE_BRIDGE_REQUEST_GET_HANDLE_FD, &input, sizeof(input)};
    ServerReply reply = {&output, sizeof(output), 0};
    CHECK(wine_bridge_sync_call(guest->connection, &request, &reply) == NT_INVALID_SYSTEM_SERVICE && !reply.size);
    OK(wine_bridge_set_fd_resolver(guest->connection, NULL, NULL));
    OK(wine_bridge_queue_fd(other, fixture.handle, fixture.original));
    OK(wine_bridge_disconnect(other));
    CHECK(fcntl(fixture.original, F_GETFD) == -1 && errno == EBADF);
}

static FileSystemReply execute_file(WineBridgeConnection *connection, FileSystemOperation operation,
                                    const FileSystemRequest *input)
{
    FileSystemReply output;
    call(connection, false, (uint32_t)operation, input, sizeof(*input), &output, sizeof(output));
    return output;
}

static ServerHandle open_file(WineBridgeConnection *connection, const char *path, uint32_t access)
{
    const FileSystemRequest request = {.arguments.open = {
        .path = path, .access = access, .share = FILE_SYSTEM_SHARE_READ, .disposition = FILE_SYSTEM_OPEN_EXISTING
    }};
    FileSystemReply result = execute_file(connection, FILE_SYSTEM_OP_OPEN, &request);
    if (result.io.status != FILE_SYSTEM_SUCCESS)
        fprintf(stderr, "open %s returned %#x\n", path, result.io.status);
    CHECK(result.io.status == FILE_SYSTEM_SUCCESS && result.value.handle);
    return result.value.handle;
}

static void close_file(WineBridgeConnection *connection, ServerHandle handle)
{
    const FileSystemRequest request = {.handle = handle};
    CHECK(execute_file(connection, FILE_SYSTEM_OP_CLOSE, &request).io.status == FILE_SYSTEM_SUCCESS);
}

static void deliver_iosb(void *context, const AsyncOperation *operation, const AsyncResult *result)
{
    (void)context;
    *(AsyncResult *)(uintptr_t)operation->registration.iosb = *result;
}

static void wake_pipe_apc(void *context, const AsyncOperation *operation)
{
    (void)operation;
    CHECK(sem_post(context) == 0);
}

static const AsyncDeliveryOps delivery = {.write_iosb = deliver_iosb, .wake_system_apc = wake_pipe_apc};

static WineBridgeNtStatus create_pipe_from_segments(WineBridgeConnection *connection,
                                                    const WineBridgeRequestHeader *header, WineBridgeBytes fixed,
                                                    const WineBridgeBytes *segments, size_t segment_count,
                                                    WineBridgeProtocolReply *reply, void *context)
{
    (void)context;
    const NamedPipeCreateRequest *base = fixed.data;
    CHECK(fixed.size == sizeof(*base) && header->opcode == NAMED_PIPE_OPCODE_CREATE);
    CHECK(segment_count == 2 && reply->capacity == 0 && reply->fixed_capacity == sizeof(NamedPipeOpenReply));
    uint16_t name[FILE_SYSTEM_NAME_CAPACITY];
    CHECK(header->request_size <= sizeof(name) && !(header->request_size % sizeof(uint16_t)));
    memcpy(name, segments[0].data, segments[0].size);
    memcpy((unsigned char *)name + segments[0].size, segments[1].data, segments[1].size);
    NamedPipeCreateRequest input = *base;
    input.name = (NamedPipeName){name, header->request_size / sizeof(uint16_t)};
    call(connection, false, header->opcode, &input, sizeof(input), reply->fixed, reply->fixed_capacity);
    return ((NamedPipeOpenReply *)reply->fixed)->status;
}

static void test_overlapped_pipe(RuntimeContext *runtime, TestGuest *server, sem_t *ready)
{
    const uint16_t first_name[] = {'B', 'r', 'i', 'd'};
    const uint16_t second_name[] = {'g', 'e', 'P', 'i', 'p', 'e'};
    const NamedPipeCreateRequest creation = {.server_access = NAMED_PIPE_READ_ACCESS, .maximum_instances = 1,
                                             .overlapped = true};
    WineBridgeRequestHeader header = {
        .opcode = NAMED_PIPE_OPCODE_CREATE, .request_size = sizeof(first_name) + sizeof(second_name)
    };
    const WineBridgeProtocolCodec codec = {.dispatch = create_pipe_from_segments};
    const WineBridgeBytes fixed = {&creation, sizeof(creation)};
    const WineBridgeBytes segments[] = {{first_name, sizeof(first_name)}, {second_name, sizeof(second_name)}};
    NamedPipeOpenReply pipe;
    const WineBridgeProtocolReply buffers = {.fixed = &pipe, .fixed_capacity = sizeof(pipe)};
    WineBridgeReplyHeader wire_reply;
    ++header.request_size;
    CHECK(wine_bridge_protocol_call(server->connection, &codec, &header, fixed, segments, 2, &buffers, &wire_reply)
          == RUNTIME_STATUS_INVALID_ARGUMENT);
    --header.request_size;
    OK(wine_bridge_protocol_call(server->connection, &codec, &header, fixed, segments, 2, &buffers, &wire_reply));
    CHECK(wire_reply.status == NT_SUCCESS && wire_reply.reply_size == 0 && pipe.handle);

    ServerHandle port;
    call(server->connection, false, ASYNC_OPCODE_CREATE_COMPLETION, NULL, 0, &port, sizeof(port));
    const IoCompletionAssociateRequest association = {.handle = pipe.handle, .port = port, .key = 201};
    call(server->connection, false, ASYNC_OPCODE_SET_COMPLETION_INFO, &association, sizeof(association), NULL, 0);
    AsyncResult iosb = {.status = ASYNC_STATUS_PENDING};
    const NamedPipeIoctlRequest listen = {
        .code = NAMED_PIPE_FSCTL_LISTEN,
        .registration = {.handle = pipe.handle, .iosb = (uintptr_t)&iosb, .apc_context = (uintptr_t)&iosb,
                         .thread_id = server->thread.id}
    };
    NamedPipeIoctlReply listener;
    call(server->connection, false, NAMED_PIPE_OPCODE_IOCTL, &listen, sizeof(listen), &listener, sizeof(listener));
    CHECK(listener.submission.result.status == ASYNC_STATUS_PENDING && listener.submission.id);

    TestGuest client = create_guest(runtime, server->object.id, GUEST_MACHINE_X64, NULL, NULL);
    ServerHandle endpoint = open_file(client.connection, "\\Device\\NamedPipe\\bridgepipe", FILE_SYSTEM_WRITE_DATA);
    const IoCompletionRemoveRequest poll = {.port = port, .timeout_nanoseconds = WAIT_SECOND};
    IoCompletionRemoveReply completed;
    call(server->connection, false, ASYNC_OPCODE_REMOVE_COMPLETION, &poll, sizeof(poll), &completed, sizeof(completed));
    CHECK(completed.wait == IO_COMPLETION_PACKET && completed.packet.key == association.key &&
          completed.packet.result.status == ASYNC_STATUS_SUCCESS && iosb.status == ASYNC_STATUS_SUCCESS);

    const char message[] = "pipe payload";
    iosb = (AsyncResult){.status = ASYNC_STATUS_PENDING};
    const AsyncRegistration read_pending = {.handle = pipe.handle, .direction = ASYNC_READ, .count = sizeof(message),
        .thread_id = server->thread.id, .iosb = (uintptr_t)&iosb, .apc_context = (uintptr_t)&iosb};
    AsyncSubmission read_submission;
    call(server->connection, false, ASYNC_OPCODE_REGISTER, &read_pending, sizeof(read_pending),
         &read_submission, sizeof(read_submission));
    CHECK(read_submission.result.status == ASYNC_STATUS_PENDING && read_submission.id);
    const FileSystemRequest write = {.handle = endpoint, .arguments.write = {.buffer = message,
                                       .size = sizeof(message), .offset = FILE_SYSTEM_USE_FILE_POSITION}};
    FileSystemReply file_reply = execute_file(client.connection, FILE_SYSTEM_OP_WRITE, &write);
    CHECK(file_reply.io.status == FILE_SYSTEM_SUCCESS && file_reply.io.information == sizeof(message));
    struct timespec deadline;
    CHECK(clock_gettime(CLOCK_REALTIME, &deadline) == 0);
    ++deadline.tv_sec;
    CHECK(sem_timedwait(ready, &deadline) == 0);
    AsyncOperation operation;
    AsyncResult read_result;
    OK(async_queue_take_ready(async_io_runtime_queue(runtime), server->object.id, server->thread.id,
                              &operation, &read_result));
    CHECK(operation.id == read_submission.id && read_result.status == ASYNC_STATUS_ALERTED);
    char received[sizeof(message)];
    size_t transferred = 0;
    OK(named_pipes_retry(runtime, server->process, &operation, received, sizeof(received), &transferred, &read_result));
    CHECK(read_result.status == ASYNC_STATUS_SUCCESS && transferred == sizeof(message) &&
          memcmp(received, message, sizeof(message)) == 0);
    call(server->connection, false, ASYNC_OPCODE_REMOVE_COMPLETION, &poll, sizeof(poll), &completed, sizeof(completed));
    CHECK(completed.wait == IO_COMPLETION_PACKET && completed.packet.result.information == sizeof(message) &&
          iosb.status == ASYNC_STATUS_SUCCESS && iosb.information == sizeof(message));

    close_file(client.connection, endpoint);
    exit_child(runtime, server, &client);
    OK(processes_handle_close(runtime, server->object.id, client.object.handle));
    OK(async_io_close_port(runtime, server->process, port));
    OK(named_pipes_close(runtime, server->process, pipe.handle));
}

static void test_file_backing(RuntimeContext *runtime, const TestGuest *guest)
{
    char path[] = "/tmp/carafe-wine-bridge-section-XXXXXX";
    int descriptor = mkstemp(path);
    CHECK(descriptor >= 0);
    const char content[] = "from the filesystem backing";
    CHECK(write(descriptor, content, sizeof(content)) == (ssize_t)sizeof(content));
    CHECK(ftruncate(descriptor, MEMORY_PAGE_SIZE) == 0 && close(descriptor) == 0);
    char nt_path[FILE_SYSTEM_PATH_CAPACITY];
    CHECK(file_system_host_to_nt(runtime, path, nt_path, sizeof(nt_path)) == FILE_SYSTEM_SUCCESS);
    ServerHandle file = open_file(guest->connection, nt_path, FILE_SYSTEM_READ_DATA);
    SectionObject *section;
    OK(memory_section_create_file(runtime, guest->process, file, MEMORY_PAGE_SIZE, MEMORY_PROTECTION_READ, &section));
    close_file(guest->connection, file);
    GuestMemoryContext *memory;
    OK(memory_context_get(runtime, NULL, &memory));
    MemoryView view;
    const MemoryPlacement placement = {0};
    OK(memory_section_map(memory, section, &placement, 0, MEMORY_PAGE_SIZE, MEMORY_PROTECTION_READ, &view));
    CHECK(memcmp((const void *)(uintptr_t)view.address, content, sizeof(content)) == 0);
    OK(memory_section_release(section));
    OK(memory_section_unmap(memory, view.address));
    CHECK(unlink(path) == 0);
}

static void test_device_routes(RuntimeContext *runtime, const TestGuest *guest)
{
    ServerHandle nsi = open_file(guest->connection, "\\Device\\Nsi", 0);
    const WineBridgeNsiQuery query = {.table = NETWORK_NSI_INTERFACES};
    const FileSystemRequest control = {.handle = nsi, .arguments.control = {
        .code = WINE_BRIDGE_NSI_QUERY, .input = &query, .input_size = sizeof(query)
    }};
    FileSystemReply interface_count = execute_file(guest->connection, FILE_SYSTEM_OP_CONTROL, &control);
    CHECK(interface_count.io.status == FILE_SYSTEM_NOT_SUPPORTED && interface_count.io.information == 0);
    close_file(guest->connection, nsi);

    ServerHandle afd = open_file(guest->connection, "\\Device\\Afd\\Endpoint", 0);
    const NetworkSocketParameters parameters = {.family = NETWORK_FAMILY_IPV4, .type = NETWORK_SOCKET_DATAGRAM};
    const FileSystemRequest attach = {.handle = afd, .arguments.control = {
        .code = WINE_BRIDGE_AFD_ATTACH_SOCKET, .input = &parameters, .input_size = sizeof(parameters)
    }};
    CHECK(execute_file(guest->connection, FILE_SYSTEM_OP_CONTROL, &attach).io.status == FILE_SYSTEM_SUCCESS);
    NetworkSocketKey key;
    OK(network_socket_lookup(networking_runtime(runtime), guest->object.id, afd, &key));
    close_file(guest->connection, afd);
    CHECK(network_socket_lookup(networking_runtime(runtime), guest->object.id, afd, &key) == RUNTIME_STATUS_NOT_FOUND);

    const WindowingSwitchPad pad = {.buttons = WINDOWING_SWITCH_A, .connected = true};
    OK(windowing_submit_pad(runtime, &pad));
    ServerHandle hid = open_file(guest->connection, "\\Device\\CarafeHid", FILE_SYSTEM_READ_DATA);
    WindowingGamepad state, expected;
    OK(windowing_get_gamepad(runtime, 0, &expected));
    const FileSystemRequest input = {.handle = hid, .arguments.read = {
        .buffer = &state, .size = sizeof(state), .offset = FILE_SYSTEM_USE_FILE_POSITION
    }};
    FileSystemReply read = execute_file(guest->connection, FILE_SYSTEM_OP_READ, &input);
    CHECK(read.io.status == FILE_SYSTEM_SUCCESS && read.io.information == sizeof(state));
    CHECK(state.connected && state.buttons == expected.buttons && state.packet == expected.packet);
    close_file(guest->connection, hid);
}

static RuntimeStatus identify_guest(void *context, GuestProcess *process, TranslationGuest *out)
{
    const FexFixture *fixture = context;
    uint32_t id = processes_guest_process_id(process);
    GuestProcessRecord record;
    RuntimeStatus status = horizon_guest_process_query(fixture->runtime, id, GUEST_CURRENT_PROCESS_HANDLE, &record);
    if (status == RUNTIME_STATUS_OK) {
        *out = (TranslationGuest){.process = process, .pid = id,
            .machine = record.execution_mode == GUEST_EXECUTION_WOW64_X86 ? TRANSLATION_MACHINE_WOW64 :
                                                                           TRANSLATION_MACHINE_ARM64EC};
    }
    return status;
}

static RuntimeStatus current_guest(void *context, TranslationGuest *out)
{
    FexFixture *fixture = context;
    return identify_guest(context, fixture->active_process, out);
}

static uint64_t switch_context(void *context, uint64_t id)
{
    FexFixture *fixture = context;
    uint64_t previous = fixture->active_context;
    fixture->active_context = id;
    return previous;
}

static RuntimeStatus initialize_wow64(void *context)
{
    FexFixture *fixture = context;
    CHECK(fixture->active_context == 0);
    ++fixture->wow64_initializations;
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus enter_fex(void *context, const TranslationGuest *guest, uintptr_t entry)
{
    FexFixture *fixture = context;
    CHECK(guest->process == fixture->active_process && entry);
    ++fixture->entered;
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus attach_fex_thread(void *context)
{
    CHECK(((FexFixture *)context)->active_process);
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus handle_exception(void *context, GuestProcess *process, void *exception)
{
    FexFixture *fixture = context;
    CHECK(process == fixture->active_process && exception == context);
    ++fixture->exceptions;
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus track_code_range(void *context, const TranslationGuest *guest,
                                      uintptr_t address, size_t size, uint32_t enable)
{
    FexFixture *fixture = context;
    CHECK(guest->machine == TRANSLATION_MACHINE_ARM64EC && address && size == MEMORY_PAGE_SIZE);
    GuestMemoryContext *memory;
    OK(memory_context_get(fixture->runtime, guest->process, &memory));
    CHECK(memory_context_id(memory) != 0);
    if (enable)
        ++fixture->published_ranges;
    else
        ++fixture->removed_ranges;
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus protect_fex_code(void *context, const TranslationGuest *guest,
                                      uintptr_t address, uint32_t enable)
{
    FexFixture *fixture = context;
    CHECK(guest->process == fixture->active_process && address);
    MemoryView view = {address, MEMORY_PAGE_SIZE};
    MemoryProtection protection = MEMORY_PROTECTION_READ | (enable ? 0 : MEMORY_PROTECTION_WRITE);
    return horizon_mprotect(fixture->runtime, guest->process, view, protection);
}

static const TranslationFexBridge fex_callbacks = {
    .identify_guest = identify_guest, .current_guest = current_guest, .switch_memory_context = switch_context,
    .initialize_wow64_process = initialize_wow64, .enter = enter_fex, .attach_thread = attach_fex_thread,
    .handle_exception = handle_exception, .set_code_range = track_code_range, .protect_code = protect_fex_code
};

static TranslationNtStatus test_dns_entry(void *arguments)
{
    ++*(unsigned int *)arguments;
    return 0;
}

const TranslationUnixEntry wine_nx_dnsapi_unix_funcs[] = {test_dns_entry};
const TranslationUnixEntry wine_nx_dnsapi_wow64_unix_funcs[] = {test_dns_entry};
const unsigned int wine_nx_dnsapi_wow64_unix_count = 1;

static WineBridgeUnixTable test_unix_tables(void)
{
    WineBridgeUnixTable arm64ec, wow64;
    OK(wine_bridge_lookup_unix_library("libarm64ecfex.dll", false, &arm64ec));
    OK(wine_bridge_lookup_unix_library("LIBWOW64FEX.DLL", false, &wow64));
    CHECK(arm64ec.entries == wow64.entries && arm64ec.count == TRANSLATION_FEX_UNIX_CALL_COUNT);
    CHECK(TRANSLATION_FEX_ALLOCATE_ENGINE_VIEW == 16);
    CHECK(wine_bridge_call_unix_library(&arm64ec, (uint32_t)arm64ec.count, NULL) == NT_INVALID_SYSTEM_SERVICE);
    const char *const libraries[] = {
        "ws2_32.dll", "crypt32.dll", "opengl32.dll", "winevulkan.dll",
        "winenxaudio.drv", "wmadmod.dll", "winedmo.dll", "winegstreamer.dll", "xinput1_1.dll",
        "xinput1_3.dll", "xinput1_4.dll", "dinput.dll", "dinput8.dll"
    };
    WineBridgeUnixTable missing;
    for (size_t index = 0; index < sizeof(libraries) / sizeof(*libraries); ++index) {
        CHECK(wine_bridge_lookup_unix_library(libraries[index], false, &missing) == RUNTIME_STATUS_NOT_SUPPORTED);
        CHECK(wine_bridge_lookup_unix_library(libraries[index], true, &missing) == RUNTIME_STATUS_NOT_SUPPORTED);
    }
    WineBridgeUnixTable dns;
    unsigned int dispatched = 0;
    OK(wine_bridge_lookup_unix_library("DNSAPI.DLL", false, &dns));
    CHECK(dns.count == 1 && wine_bridge_call_unix_library(&dns, 0, &dispatched) == NT_SUCCESS);
    OK(wine_bridge_lookup_unix_library("dnsapi.dll", true, &dns));
    CHECK(dns.count == 1 && wine_bridge_call_unix_library(&dns, 0, &dispatched) == NT_SUCCESS && dispatched == 2);
    CHECK(wine_bridge_lookup_unix_library("winebox64.dll", false, &missing) == RUNTIME_STATUS_NOT_FOUND);
    CHECK(wine_bridge_lookup_unix_library("winebox64ec.dll", false, &missing) == RUNTIME_STATUS_NOT_FOUND);
    CHECK(wine_bridge_lookup_unix_library("winebox64.dll", true, &missing) == RUNTIME_STATUS_NOT_FOUND);
    CHECK(wine_bridge_lookup_unix_library("winebox64ec.dll", true, &missing) == RUNTIME_STATUS_NOT_FOUND);
    return arm64ec;
}

static void test_repeat_guest_exit(RuntimeContext *runtime, const TestGuest *root, FexFixture *fixture)
{
    WindowingDesktopScope root_scope;
    OK(windowing_get_scope(runtime, root->process, 0, &root_scope));
    WineBridgeUnixTable table = test_unix_tables();
    TranslationCodeRange shared = {0};
    uint32_t previous_pid = 0;
    for (unsigned int attempt = 0; attempt < TEST_GUEST_REPETITIONS; ++attempt) {
        TestGuest child = create_guest(runtime, root->object.id, GUEST_MACHINE_X64, NULL, NULL);
        TestGuest wow64 = create_guest(runtime, root->object.id, GUEST_MACHINE_X86, NULL, NULL);
        CHECK(child.object.id != previous_pid);
        previous_pid = child.object.id;
        WindowingDesktopScope child_scope, wow64_scope;
        OK(windowing_get_scope(runtime, child.process, 0, &child_scope));
        OK(windowing_get_scope(runtime, wow64.process, 0, &wow64_scope));
        CHECK(child_scope.station != root_scope.station && child_scope.desktop != root_scope.desktop &&
              child_scope.desktop != wow64_scope.desktop);

        const WindowingCreateWindow window = {.thread_id = child.thread.id, .bounds = {0, 0, 640, 480}, .visible = true};
        WindowingHandle child_window;
        call(child.connection, false, WINDOWING_CREATE_WINDOW, &window, sizeof(window),
             &child_window, sizeof(child_window));
        OK(graphics_publish_gdi(runtime, (GraphicsWindow){.process = child.process, .id = child_window}));
        WindowingSurface surface;
        OK(windowing_active_surface(runtime, &surface));
        CHECK(surface.window == child_window && surface.process_id == child.object.id &&
              surface.kind == WINDOWING_SURFACE_GDI);

        fixture->active_process = child.process;
        if (!attempt) {
            TranslationFexQuery query = {.version = TRANSLATION_FEX_ABI_VERSION, .size = sizeof(query)};
            CHECK(wine_bridge_call_unix_library(&table, TRANSLATION_FEX_QUERY, &query) == NT_SUCCESS);
        }
        OK(wine_nx_fex_enter(runtime, child.process, 1));
        OK(wine_nx_fex_exception(runtime, child.process, fixture));
        const TranslationGuest child_translation = {child.process, child.object.id, TRANSLATION_MACHINE_ARM64EC};
        MemoryView page;
        const MemoryAllocationRequest allocation = {
            .size = MEMORY_PAGE_SIZE, .protection = MEMORY_PROTECTION_READ | MEMORY_PROTECTION_WRITE
        };
        OK(horizon_anon_mmap_alloc(runtime, child.process, &allocation, &page));
        *(uint32_t *)(uintptr_t)page.address = TEST_EXIT_CODE;
        OK(horizon_protect_fex_page(runtime, &child_translation, (uintptr_t)page.address, 1));
        CHECK(*(const uint32_t *)(uintptr_t)page.address == TEST_EXIT_CODE);
        TranslationFexProtection protection = {.address = page.address};
        CHECK(wine_nx_fex_protect_code(&protection) == NT_SUCCESS);
        OK(horizon_munmap(runtime, child.process, page));
        TranslationCodeRange code;
        OK(wine_nx_fex_jit_create(runtime, &child_translation, MEMORY_PAGE_SIZE, &code));
        CHECK(code.executable && code.writable && code.executable != code.writable);
        OK(wine_nx_fex_jit_flush(runtime, &child_translation, code.executable, code.size));
        TranslationFexEngineView wide = {.size = MEMORY_PAGE_SIZE, .commit = 1, .wide = 1};
        CHECK(wine_bridge_call_unix_library(&table, TRANSLATION_FEX_ALLOCATE_ENGINE_VIEW, &wide) == NT_SUCCESS);
        CHECK(wide.address >= MEMORY_WIDE_BASE);

        fixture->active_process = wow64.process;
        OK(wine_nx_fex_enter(runtime, wow64.process, 1));
        CHECK(wine_nx_fex_exception_attach() == NT_SUCCESS);
        const TranslationGuest shared_owner = {wow64.process, wow64.object.id, TRANSLATION_MACHINE_WOW64};
        if (!attempt)
            OK(wine_nx_fex_jit_create(runtime, &shared_owner, MEMORY_PAGE_SIZE, &shared));

        fixture->active_process = NULL;
        exit_child(runtime, root, &child);
        CHECK(windowing_active_surface(runtime, &surface) == RUNTIME_STATUS_NOT_FOUND);
        CHECK(windowing_get_scope(runtime, child.process, 0, &child_scope) == RUNTIME_STATUS_NOT_FOUND);
        CHECK(wine_nx_fex_jit_find(runtime, &child_translation, code.executable, &code) == RUNTIME_STATUS_NOT_FOUND);
        exit_child(runtime, root, &wow64);
        TranslationCodeRange surviving;
        OK(wine_nx_fex_jit_find(runtime, &shared_owner, shared.executable, &surviving));
        CHECK(surviving.executable == shared.executable);
        OK(processes_handle_close(runtime, root->object.id, child.object.handle));
        OK(processes_handle_close(runtime, root->object.id, wow64.object.handle));
    }
    const TranslationGuest shared_owner = {.machine = TRANSLATION_MACHINE_WOW64};
    OK(wine_nx_fex_jit_close(runtime, &shared_owner, shared.executable, shared.size));
    CHECK(fixture->wow64_initializations == 1 && fixture->published_ranges == TEST_GUEST_REPETITIONS &&
          fixture->removed_ranges == TEST_GUEST_REPETITIONS && fixture->entered == 2 * TEST_GUEST_REPETITIONS &&
          fixture->exceptions == TEST_GUEST_REPETITIONS);
}

static RuntimeStatus observe_diagnostic(void *context, const char *line)
{
    size_t *lines = context;
    CHECK(line && *line);
    ++*lines;
    return RUNTIME_STATUS_OK;
}

static void check_runtime_ports(RuntimeContext *runtime)
{
    const HotPath *hot_path = runtime_hot_path(runtime);
    CHECK(hot_path_get_graphics(hot_path) && hot_path_get_translation(hot_path) &&
          hot_path_get_memory(hot_path) && hot_path_get_synchronization(hot_path));
    CHECK(async_io_runtime_queue(runtime) && networking_runtime(runtime));
    size_t lines = 0;
    OK(logging_collect_snapshot(runtime, LOGGING_DIAGNOSTIC_BENCHMARK, observe_diagnostic, &lines));
    CHECK(lines > 0);
}


#if CARAFE_ENABLE_CONFIG
static void test_config_input(RuntimeContext *runtime)
{
    char directory[] = "/tmp/carafe-wine-bridge-config-XXXXXX";
    CHECK(mkdtemp(directory));
    int previous = open(".", O_RDONLY);
    CHECK(previous >= 0 && chdir(directory) == 0);
    FILE *config_file = fopen(CARAFE_CONFIG_FILENAME, "w");
    CHECK(config_file && fputs("{\"input\":{\"mode\":\"keyboard_mouse\"}}\n", config_file) >= 0);
    CHECK(fclose(config_file) == 0);
    OK(wine_bridge_start(runtime, 0, NULL));
    const WindowingSwitchPad pad = {.connected = true};
    OK(windowing_submit_pad(runtime, &pad));
    WindowingGamepad state;
    OK(windowing_get_gamepad(runtime, 0, &state));
    CHECK(!state.connected);
    CHECK(unlink(CARAFE_CONFIG_FILENAME) == 0);
    OK(wine_bridge_start(runtime, 0, NULL));
    OK(windowing_get_gamepad(runtime, 0, &state));
    CHECK(state.connected);
    CHECK(fchdir(previous) == 0 && close(previous) == 0 && rmdir(directory) == 0);
}
#endif

#if CARAFE_ENABLE_OVERLAY
static RuntimeStatus overlay_fixture_lookup(void *storage, OverlayLayer layer, const char *path,
                                            OverlayEntryKind *out_kind)
{
    const bool *whiteout = storage;
    if (strcmp(path, "asset.dat") != 0)
        return RUNTIME_STATUS_NOT_FOUND;
    if (layer == OVERLAY_LAYER_SAVES && *whiteout) {
        *out_kind = OVERLAY_ENTRY_WHITEOUT;
        return RUNTIME_STATUS_OK;
    }
    if (layer != OVERLAY_LAYER_SDMC)
        return RUNTIME_STATUS_NOT_FOUND;
    *out_kind = OVERLAY_ENTRY_FILE;
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus overlay_fixture_read(void *storage, OverlayLayer layer, const char *path, uint64_t offset,
                                          void *buffer, size_t capacity, size_t *out_read)
{
    (void)storage;
    (void)layer;
    (void)path;
    (void)offset;
    (void)buffer;
    (void)capacity;
    (void)out_read;
    return RUNTIME_STATUS_NOT_SUPPORTED;
}

static RuntimeStatus overlay_fixture_begin(void *storage, const char *path, OverlayEntryKind kind, void **candidate)
{
    (void)storage;
    (void)path;
    (void)kind;
    (void)candidate;
    return RUNTIME_STATUS_NOT_SUPPORTED;
}

static RuntimeStatus overlay_fixture_write(void *storage, void *candidate, uint64_t offset,
                                           const void *data, size_t size)
{
    (void)storage;
    (void)candidate;
    (void)offset;
    (void)data;
    (void)size;
    return RUNTIME_STATUS_NOT_SUPPORTED;
}

static RuntimeStatus overlay_fixture_publish(void *storage, void *candidate)
{
    (void)storage;
    (void)candidate;
    return RUNTIME_STATUS_NOT_SUPPORTED;
}

static void overlay_fixture_discard(void *storage, void *candidate)
{
    (void)storage;
    (void)candidate;
}

static RuntimeStatus overlay_fixture_flush(void *storage)
{
    (void)storage;
    return RUNTIME_STATUS_OK;
}

static void test_overlay(RuntimeContext *runtime, const TestGuest *guest)
{
    static const OverlayStorageOps storage_ops = {
        .lookup = overlay_fixture_lookup, .read = overlay_fixture_read, .begin_save = overlay_fixture_begin,
        .write_save = overlay_fixture_write, .publish_save = overlay_fixture_publish,
        .discard_save = overlay_fixture_discard, .flush_saves = overlay_fixture_flush
    };
    bool whiteout = false;
    Overlay *overlay;
    OK(overlay_create(runtime, &storage_ops, &whiteout, &overlay));
    OK(wine_bridge_mount_overlay(runtime, overlay, "/saves", "/sdmc", "/romfs"));
    char resolved[FILE_SYSTEM_PATH_CAPACITY];
    const char path[] = "\\??\\C:\\asset.dat";
    CHECK(file_system_nt_to_host(runtime, guest->process, path, false, resolved, sizeof(resolved)) ==
          FILE_SYSTEM_SUCCESS);
    CHECK(strcmp(resolved, "/sdmc/asset.dat") == 0);
    CHECK(file_system_nt_to_host(runtime, guest->process, path, true, resolved, sizeof(resolved)) ==
          FILE_SYSTEM_ACCESS_DENIED);
    whiteout = true;
    CHECK(file_system_nt_to_host(runtime, guest->process, path, false, resolved, sizeof(resolved)) ==
          FILE_SYSTEM_NAME_NOT_FOUND);
    OK(wine_bridge_unmount_overlay(runtime));
    OK(overlay_destroy(overlay));
}
#endif

#if CARAFE_ENABLE_ORCHESTRATOR
static void test_orchestrator(RuntimeContext *runtime, const TestGuest *guest)
{
    const OrchestratorThreadRegistration registration = {
        .process = guest->process, .thread_id = guest->thread.id, .native_thread = guest->thread.id,
        .role = ORCHESTRATOR_GUEST_WORKER, .allowed_core_mask = 1, .current_core_mask = 1,
        .base_priority = 32, .current_priority = 32
    };
    OK(wine_bridge_thread_created(runtime, &registration));
    OK(wine_bridge_mesa_worker_registered(runtime, registration.thread_id, ORCHESTRATOR_MESA_QUEUE));
    const GraphicsMesaQueue queue = {.queue = &registration, .name = "test", .maximum_jobs = 8, .worker_count = 1};
    OK(graphics_mesa_queue_created(runtime, &queue));
    size_t lines = 0;
    OK(logging_collect_snapshot(runtime, LOGGING_DIAGNOSTIC_BENCHMARK, observe_diagnostic, &lines));
    CHECK(lines == 2);
    OK(wine_bridge_thread_exited(runtime, registration.thread_id));
    CHECK(wine_bridge_thread_exited(runtime, registration.thread_id) == RUNTIME_STATUS_NOT_FOUND);
}
#endif

int main(void)
{
    RuntimeContext *runtime;
    OK(runtime_create(&runtime));
    OK(runtime_discover_modules(runtime));
    RuntimeStatus initialized = runtime_initialize(runtime);
    if (initialized != RUNTIME_STATUS_OK)
        fprintf(stderr, "runtime initialization: %s\n", runtime_status_to_string(initialized));
    OK(initialized);
    OK(wine_bridge_start(runtime, 0, NULL));
    CHECK(wine_bridge_server_protocol_version() == 963);
    check_runtime_ports(runtime);
    sem_t ready;
    CHECK(sem_init(&ready, 0, 0) == 0);
    TestGuest root = create_guest(runtime, 0, GUEST_MACHINE_ARM64, &delivery, &ready);
#if CARAFE_ENABLE_CONFIG
    test_config_input(runtime);
#endif
#if CARAFE_ENABLE_OVERLAY
    test_overlay(runtime, &root);
#endif
#if CARAFE_ENABLE_ORCHESTRATOR
    test_orchestrator(runtime, &root);
#endif
    FexFixture fixture = {.runtime = runtime};
    OK(wine_bridge_set_fex_callbacks(runtime, &fex_callbacks, &fixture));
    test_sync(runtime, &root);
    test_descriptor_handoff(runtime, &root);
    test_overlapped_pipe(runtime, &root, &ready);
    test_file_backing(runtime, &root);
    test_device_routes(runtime, &root);
    test_repeat_guest_exit(runtime, &root, &fixture);
    MemoryNativeHeapStats stats;
    OK(memory_native_heap_stats(runtime, &stats));
    CHECK(stats.backing_bytes == 0);
    OK(wine_bridge_disconnect(root.connection));
    OK(horizon_guest_process_begin_exit(runtime, root.object.id, 0, TEST_EXIT_CODE));
    OK(processes_guest_thread_exit(runtime, root.thread.id, TEST_EXIT_CODE));
    OK(runtime_shutdown(runtime));
    CHECK(!async_io_runtime_queue(runtime) && !networking_runtime(runtime));
    CHECK(!hot_path_get_graphics(runtime_hot_path(runtime)) && !hot_path_get_translation(runtime_hot_path(runtime)));
    OK(runtime_initialize(runtime));
    OK(wine_bridge_start(runtime, 0, NULL));
    check_runtime_ports(runtime);
    OK(runtime_destroy(runtime));
    CHECK(sem_destroy(&ready) == 0);
    return EXIT_SUCCESS;
}
