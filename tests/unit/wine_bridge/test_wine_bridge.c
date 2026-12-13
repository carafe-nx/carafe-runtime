#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <semaphore.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "file_system.h"
#include "logging.h"
#include "memory.h"
#include "named_pipes.h"
#include "registry.h"
#include "synchronization.h"
#include "windowing.h"
#include "wine_bridge.h"
#include "address_wait_exit.h"
#include "hid_wire.h"
#include "native_file_lookup.h"
#include "protocol_963_layout.h"
#include "protocol_963_ports.h"
#include "protocol_objects_internal.h"
#include "settings_chord.h"
#include "test_bridge_net_win_parity.h"
#include "../../../src/modules/file_system/internal/file_system_internal.h"
#include "../../../src/modules/file_system/internal/game_pak.h"
#include "../../../src/modules/file_system/internal/romfs_index.h"

#if CARAFE_ENABLE_CONFIG
#include "config.h"
#include "frontend_settings.h"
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
    OK(wine_bridge_guest_process_create(runtime, parent_id, &creation, &guest.object));
    uint32_t caller_id = parent_id ? parent_id : guest.object.id;
    ServerObject *reference;
    OK(processes_guest_process_reference(runtime, caller_id, guest.object.handle, &guest.process, &reference));
    OK(wine_bridge_bind_process(runtime, guest.process, delivery, delivery_context));
    server_object_release(reference);
    const GuestThreadCreateInfo thread = {.access = GUEST_THREAD_QUERY_LIMITED_ACCESS};
    OK(processes_guest_thread_create(runtime, guest.object.id, guest.object.id, &thread, &guest.thread));
    OK(wine_bridge_connect(runtime, caller_id, guest.object.handle, guest.thread.id, &guest.connection));
    guest.process = wine_bridge_connection_process(guest.connection);
    CHECK(processes_guest_process_id(guest.process) == guest.object.id);
    OK(wine_bridge_guest_process_arm(runtime, guest.object.id));
    return guest;
}

static void test_process_bind_rollback(RuntimeContext *runtime, const TestGuest *parent)
{
    const GuestProcessCreateInfo creation = {
        .image_machine = GUEST_MACHINE_ARM64, .access = GUEST_PROCESS_QUERY_LIMITED_ACCESS
    };
    GuestObjectHandle child;
    OK(wine_bridge_guest_process_create(runtime, parent->object.id, &creation, &child));
    GuestProcess *process;
    ServerObject *reference;
    OK(processes_guest_process_reference(runtime, parent->object.id, child.handle, &process, &reference));
    OK(named_pipes_bind_process(runtime, process, child.id));
    CHECK(wine_bridge_bind_process(runtime, process, NULL, NULL) == RUNTIME_STATUS_ALREADY_EXISTS);
    GuestProcessRecord record;
    OK(wine_bridge_guest_process_query(runtime, parent->object.id, child.handle, &record));
    CHECK(record.phase == GUEST_PROCESS_EXITED);
    CHECK(wine_bridge_bind_process(runtime, process, NULL, NULL) == RUNTIME_STATUS_NOT_FOUND);
    server_object_release(reference);
    OK(processes_handle_close(runtime, parent->object.id, child.handle));
}

static void exit_child(RuntimeContext *runtime, const TestGuest *root, TestGuest *child)
{
    OK(wine_bridge_disconnect(child->connection));
    child->connection = NULL;
    OK(wine_bridge_guest_process_begin_exit(runtime, child->object.id, 0, TEST_EXIT_CODE));
    OK(processes_guest_thread_exit(runtime, child->thread.id, TEST_EXIT_CODE));
    GuestProcessRecord record;
    OK(wine_bridge_guest_process_query(runtime, root->object.id, child->object.handle, &record));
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

static void reset_pipe_event(void *context, const AsyncOperation *operation)
{
    (void)context;
    (void)operation;
}

static const AsyncDeliveryOps delivery = {
    .write_iosb = deliver_iosb, .wake_system_apc = wake_pipe_apc,
    .reset_event = reset_pipe_event, .signal_event = wake_pipe_apc
};

static void wait_for_async_notification(sem_t *ready)
{
    struct timespec deadline;
    CHECK(clock_gettime(CLOCK_REALTIME, &deadline) == 0);
    ++deadline.tv_sec;
    CHECK(sem_timedwait(ready, &deadline) == 0);
}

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
    wait_for_async_notification(ready);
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

static void test_direct_guest_mapping(RuntimeContext *runtime, const TestGuest *root, const TestGuest *child)
{
    const MemoryAllocationRequest request = {
        .placement = {.address_limit = MEMORY_WIDE_BASE, .flags = MEMORY_PLACEMENT_WOW64},
        .size = 2 * MEMORY_PAGE_SIZE,
        .protection = MEMORY_PROTECTION_READ | MEMORY_PROTECTION_WRITE
    };
    MemoryView root_view, child_view;
    OK(wine_bridge_mmap(runtime, root->process, &request, &root_view));
    OK(wine_bridge_mmap(runtime, child->process, &request, &child_view));
    CHECK(root_view.address + root_view.size <= MEMORY_WIDE_BASE);
    CHECK(child_view.address + child_view.size <= MEMORY_WIDE_BASE);
    CHECK(wine_bridge_munmap(runtime, child->process, root_view) == RUNTIME_STATUS_NOT_FOUND);
    CHECK(wine_bridge_munmap(runtime, root->process, child_view) == RUNTIME_STATUS_NOT_FOUND);
    OK(wine_bridge_mprotect(runtime, root->process, root_view, MEMORY_PROTECTION_READ));
    OK(wine_bridge_munmap(runtime, root->process, root_view));
    OK(wine_bridge_munmap(runtime, child->process, child_view));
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
    uint8_t report[15];
    const FileSystemRequest input = {.handle = hid, .arguments.read = {
        .buffer = report, .size = sizeof(report), .offset = FILE_SYSTEM_USE_FILE_POSITION
    }};
    FileSystemReply read = execute_file(guest->connection, FILE_SYSTEM_OP_READ, &input);
    CHECK(read.io.status == FILE_SYSTEM_SUCCESS && read.io.information == sizeof(report));
    CHECK(report[0] == 0 && report[11] == 2);
    CHECK(execute_file(guest->connection, FILE_SYSTEM_OP_READ, &input).io.status == FILE_SYSTEM_PENDING);
    close_file(guest->connection, hid);
}

static RuntimeStatus identify_guest(void *context, GuestProcess *process, TranslationGuest *out)
{
    const FexFixture *fixture = context;
    uint32_t id = processes_guest_process_id(process);
    GuestProcessRecord record;
    RuntimeStatus status = wine_bridge_guest_process_query(fixture->runtime, id, GUEST_CURRENT_PROCESS_HANDLE, &record);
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
    return wine_bridge_mprotect(fixture->runtime, guest->process, view, protection);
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
        CHECK(child_scope.station == root_scope.station && child_scope.desktop == root_scope.desktop);
        CHECK(wow64_scope.station == root_scope.station && wow64_scope.desktop == root_scope.desktop);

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
        OK(wine_bridge_fex_enter(runtime, child.process, 1));
        OK(wine_bridge_fex_exception(runtime, child.process, fixture));
        const TranslationGuest child_translation = {child.process, child.object.id, TRANSLATION_MACHINE_ARM64EC};
        MemoryView page;
        const MemoryAllocationRequest allocation = {
            .size = MEMORY_PAGE_SIZE, .protection = MEMORY_PROTECTION_READ | MEMORY_PROTECTION_WRITE
        };
        OK(wine_bridge_anon_mmap_alloc(runtime, child.process, &allocation, &page));
        *(uint32_t *)(uintptr_t)page.address = TEST_EXIT_CODE;
        OK(wine_bridge_protect_fex_page(runtime, &child_translation, (uintptr_t)page.address, 1));
        CHECK(*(const uint32_t *)(uintptr_t)page.address == TEST_EXIT_CODE);
        TranslationFexProtection protection = {.address = page.address};
        CHECK(wine_bridge_fex_protect_code(&protection) == NT_SUCCESS);
        OK(wine_bridge_munmap(runtime, child.process, page));
        TranslationCodeRange code;
        OK(wine_bridge_fex_jit_create(runtime, &child_translation, MEMORY_PAGE_SIZE, &code));
        CHECK(code.executable && code.writable && code.executable != code.writable);
        OK(wine_bridge_fex_jit_flush(runtime, &child_translation, code.executable, code.size));
        TranslationFexEngineView wide = {.size = MEMORY_PAGE_SIZE, .commit = 1, .wide = 1};
        CHECK(wine_bridge_call_unix_library(&table, TRANSLATION_FEX_ALLOCATE_ENGINE_VIEW, &wide) == NT_SUCCESS);
        CHECK(wide.address >= MEMORY_WIDE_BASE);

        fixture->active_process = wow64.process;
        OK(wine_bridge_fex_enter(runtime, wow64.process, 1));
        CHECK(wine_bridge_fex_exception_attach() == NT_SUCCESS);
        const TranslationGuest shared_owner = {wow64.process, wow64.object.id, TRANSLATION_MACHINE_WOW64};
        if (!attempt)
            OK(wine_bridge_fex_jit_create(runtime, &shared_owner, MEMORY_PAGE_SIZE, &shared));

        fixture->active_process = NULL;
        exit_child(runtime, root, &child);
        CHECK(windowing_active_surface(runtime, &surface) == RUNTIME_STATUS_NOT_FOUND);
        CHECK(windowing_get_scope(runtime, child.process, 0, &child_scope) == RUNTIME_STATUS_NOT_FOUND);
        CHECK(wine_bridge_fex_jit_find(runtime, &child_translation, code.executable, &code) == RUNTIME_STATUS_NOT_FOUND);
        exit_child(runtime, root, &wow64);
        TranslationCodeRange surviving;
        OK(wine_bridge_fex_jit_find(runtime, &shared_owner, shared.executable, &surviving));
        CHECK(surviving.executable == shared.executable);
        OK(processes_handle_close(runtime, root->object.id, child.object.handle));
        OK(processes_handle_close(runtime, root->object.id, wow64.object.handle));
    }
    const TranslationGuest shared_owner = {.machine = TRANSLATION_MACHINE_WOW64};
    OK(wine_bridge_fex_jit_close(runtime, &shared_owner, shared.executable, shared.size));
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

enum {
    PROTOCOL_OPEN_PROCESS = 27,
    PROTOCOL_OPEN_THREAD = 28,
    PROTOCOL_PROCESS_INFO = 9,
    PROTOCOL_THREAD_INFO = 14,
    PROTOCOL_CLOSE = 21,
    PROTOCOL_SELECT = 29,
    PROTOCOL_CREATE_EVENT = 30,
    PROTOCOL_EVENT_OP = 31,
    PROTOCOL_QUERY_EVENT = 32,
    PROTOCOL_OPEN_EVENT = 33,
    PROTOCOL_CREATE_MUTEX = 36,
    PROTOCOL_RELEASE_MUTEX = 37,
    PROTOCOL_QUERY_MUTEX = 39,
    PROTOCOL_CREATE_SEMAPHORE = 40,
    PROTOCOL_RELEASE_SEMAPHORE = 41,
    PROTOCOL_QUERY_SEMAPHORE = 42,
    PROTOCOL_CREATE_FILE = 44,
    PROTOCOL_OPEN_FILE = 45,
    PROTOCOL_GET_UNIX_NAME = 47,
    PROTOCOL_GET_FD = 48,
    PROTOCOL_CREATE_MAPPING = 63,
    PROTOCOL_OPEN_MAPPING = 64,
    PROTOCOL_GET_MAPPING_INFO = 65,
    PROTOCOL_GET_IMAGE_MAP_ADDRESS = 66,
    PROTOCOL_MAP_VIEW = 67,
    PROTOCOL_MAP_IMAGE_VIEW = 68,
    PROTOCOL_UNMAP_VIEW = 71,
    PROTOCOL_GET_MAPPING_RANGE = 72,
    PROTOCOL_COMMIT_MAPPING_RANGE = 73,
    PROTOCOL_GET_MAPPING_FILENAME = 75,
    PROTOCOL_CREATE_KEY = 86,
    PROTOCOL_ENUM_KEY = 90,
    PROTOCOL_OPEN_KEY = 87,
    PROTOCOL_OPEN_TOKEN = 221,
    PROTOCOL_GET_TOKEN_SID = 229,
    PROTOCOL_SET_VALUE = 91,
    PROTOCOL_ENUM_VALUE = 93,
    PROTOCOL_QUERY_VALUE = 92,
    PROTOCOL_CREATE_TIMER = 100,
    PROTOCOL_SET_TIMER = 102,
    PROTOCOL_CANCEL_TIMER = 103,
    PROTOCOL_GET_TIMER = 104,
    PROTOCOL_ADD_ATOM = 107,
    PROTOCOL_DELETE_ATOM = 108,
    PROTOCOL_FIND_ATOM = 109,
    PROTOCOL_GET_ATOM_INFO = 110,
    PROTOCOL_ADD_USER_ATOM = 111,
    PROTOCOL_GET_USER_ATOM_NAME = 112,
    PROTOCOL_SEND_MESSAGE = 119,
    PROTOCOL_GET_MESSAGE = 122,
    PROTOCOL_REGISTER_ASYNC = 132,
    PROTOCOL_CANCEL_ASYNC = 133,
    PROTOCOL_READ = 136,
    PROTOCOL_WRITE = 137,
    PROTOCOL_IOCTL = 138,
    PROTOCOL_SET_FILE_DISPOSITION = 273,
    PROTOCOL_SET_FILE_NAME = 274,
    PROTOCOL_CREATE_PIPE = 140,
    PROTOCOL_CREATE_WINDOW = 142,
    PROTOCOL_DESTROY_WINDOW = 143,
    PROTOCOL_WINDOW_LIST = 152,
    PROTOCOL_WINDOWS_AT_POINT = 154,
    PROTOCOL_WINDOW_TREE = 155,
    PROTOCOL_POSITION_WINDOW = 156,
    PROTOCOL_GET_VISIBLE_REGION = 161,
    PROTOCOL_CREATE_STATION = 171,
    PROTOCOL_SET_MONITORS = 174,
    PROTOCOL_SET_STATION = 176,
    PROTOCOL_CREATE_DESKTOP = 178,
    PROTOCOL_GET_DESKTOP = 183,
    PROTOCOL_SET_DESKTOP = 184,
    PROTOCOL_SET_FOREGROUND_WINDOW = 193,
    PROTOCOL_SET_FOCUS_WINDOW = 194,
    PROTOCOL_SET_ACTIVE_WINDOW = 195,
    PROTOCOL_SET_CAPTURE_WINDOW = 196,
    PROTOCOL_SET_CARET_WINDOW = 197,
    PROTOCOL_SET_CARET_INFO = 198,
    PROTOCOL_OPEN_CLIPBOARD = 208,
    PROTOCOL_CLOSE_CLIPBOARD = 209,
    PROTOCOL_EMPTY_CLIPBOARD = 210,
    PROTOCOL_SET_CLIPBOARD = 211,
    PROTOCOL_GET_CLIPBOARD = 212,
    PROTOCOL_CREATE_OBJECT_DIRECTORY = 240,
    PROTOCOL_OPEN_OBJECT_DIRECTORY = 241,
    PROTOCOL_ALLOCATE_LUID = 250,
    PROTOCOL_LIST_PROCESSES = 76,
    PROTOCOL_SET_HANDLE_INFO = 22,
    PROTOCOL_GET_NEXT_THREAD = 295,
    PROTOCOL_CREATE_PORT = 264,
    PROTOCOL_ADD_PACKET = 266,
    PROTOCOL_REMOVE_PACKET = 267,
    PROTOCOL_GET_THREAD_PACKET = 268,
    PROTOCOL_ASSOCIATE_PORT = 270,
    PROTOCOL_GET_LAYERED_ATTRIBUTES = 276,
    PROTOCOL_SET_LAYERED_ATTRIBUTES = 277,
    PROTOCOL_DIRECTORY = 308,
    PROTOCOL_UNSUPPORTED = 309,
    PROTOCOL_REPLY_CANARY = 0x12345678,
    PROTOCOL_MAX_EVENT_ACCESS = 0x1f0003
};

#define NT_NOT_IMPLEMENTED UINT32_C(0xc0000002)
#define NT_INFO_LENGTH_MISMATCH UINT32_C(0xc0000004)
#define NT_INVALID_HANDLE UINT32_C(0xc0000008)
#define NT_INVALID_PARAMETER UINT32_C(0xc000000d)
#define NT_ACCESS_DENIED UINT32_C(0xc0000022)
#define NT_NAME_COLLISION UINT32_C(0xc0000035)
#define NT_NOT_SUPPORTED UINT32_C(0xc00000bb)
#define NT_INVALID_WINDOW_HANDLE UINT32_C(0xc0010578)
#define NT_BUFFER_TOO_SMALL UINT32_C(0xc0000023)
#define NT_NOT_FOUND UINT32_C(0xc0000225)
#define NT_KERNEL_APC UINT32_C(0x00000100)
#define NT_TIMEOUT UINT32_C(0x00000102)

static WineBridgeReplyHeader raw_request(WineBridgeConnection *connection, uint32_t opcode, WineBridgeBytes fixed,
                                         const WineBridgeBytes *segments, size_t count, WineBridgeProtocolReply reply)
{
    WineBridgeRequestHeader header = {.opcode = opcode, .reply_size = (uint32_t)reply.capacity};
    for (size_t index = 0; index < count; ++index)
        header.request_size += (uint32_t)segments[index].size;
    WineBridgeReplyHeader result;
    OK(wine_bridge_protocol_call(connection, NULL, &header, fixed, segments, count, &reply, &result));
    return result;
}

void expect_raw(WineBridgeConnection *connection, uint32_t opcode,
                       const uint32_t *fixed, size_t words, const WineBridgeBytes *segments, size_t count,
                       uint32_t *output, size_t output_words, void *data, size_t capacity,
                       WineBridgeNtStatus expected, size_t expected_data)
{
    WineBridgeProtocolReply output_buffers = {.fixed = output, .fixed_capacity = output_words * sizeof(uint32_t),
                                             .data = data, .capacity = capacity};
    WineBridgeReplyHeader result = raw_request(connection, opcode, (WineBridgeBytes){fixed, words * sizeof(uint32_t)},
                                               segments, count, output_buffers);
    if (result.status != expected || result.reply_size != expected_data)
        fprintf(stderr, "wire opcode %u returned %#x, %u bytes (expected %#x, %zu bytes)\n",
                opcode, result.status, result.reply_size, expected, expected_data);
    CHECK(result.status == expected && result.reply_size == expected_data);
}

#define RAW(connection, opcode, input, output) \
    expect_raw(connection, opcode, input, sizeof(input) / sizeof(uint32_t), NULL, 0, \
               output, sizeof(output) / sizeof(uint32_t), NULL, 0, NT_SUCCESS, 0)

static void test_wire_list_processes(RuntimeContext *runtime, const TestGuest *guest)
{
    const uint32_t padding[] = {0};
    uint32_t totals[4] = {0};
    expect_raw(guest->connection, PROTOCOL_LIST_PROCESSES, padding, 1, NULL, 0, totals, 4,
               NULL, 0, NT_INFO_LENGTH_MISMATCH, 0);
    CHECK(totals[0] == 80 && totals[1] == 1 && totals[2] == 1 && totals[3] == 0);
    uint8_t entries[80];
    expect_raw(guest->connection, PROTOCOL_LIST_PROCESSES, padding, 1, NULL, 0, totals, 4,
               entries, sizeof(entries), NT_SUCCESS, sizeof(entries));
    uint32_t process_id, thread_id;
    memcpy(&process_id, entries + 20, sizeof(process_id));
    memcpy(&thread_id, entries + 48, sizeof(thread_id));
    CHECK(process_id == guest->object.id && thread_id == guest->thread.id);

    uint16_t name[] = {'C', ':', '\\', 0x03a9, '.', 'e', 'x', 'e', '2'};
    const GuestProcessCreateInfo creation = {
        .image_machine = GUEST_MACHINE_ARM64, .access = GUEST_PROCESS_QUERY_LIMITED_ACCESS,
        .image_name = name, .image_name_bytes = sizeof(name)
    };
    GuestObjectHandle child, user_thread, system_thread;
    OK(wine_bridge_guest_process_create(runtime, guest->object.id, &creation, &child));
    name[3] = 'a';
    const GuestThreadCreateInfo user = {.environment.native_teb = 0x1234, .entry_point = 0x4567};
    const GuestThreadCreateInfo system = {.is_system = true};
    OK(processes_guest_thread_create(runtime, child.id, child.id, &user, &user_thread));
    OK(processes_guest_thread_create(runtime, child.id, child.id, &system, &system_thread));
    OK(wine_bridge_guest_process_arm(runtime, child.id));
    enum { CHILD_NAME_START = 40, CHILD_THREAD_START = 64, ROOT_PROCESS_START = 104, CENSUS_SIZE = 184 };
    uint8_t census[CENSUS_SIZE] = {0};
    expect_raw(guest->connection, PROTOCOL_LIST_PROCESSES, padding, 1, NULL, 0, totals, 4,
               census, sizeof(census) - 1, NT_INFO_LENGTH_MISMATCH, 0);
    CHECK(totals[0] == CENSUS_SIZE && totals[1] == 2 && totals[2] == 2 && totals[3] == sizeof(name));
    memset(census, 0xff, sizeof(census));
    expect_raw(guest->connection, PROTOCOL_LIST_PROCESSES, padding, 1, NULL, 0, totals, 4,
               census, sizeof(census), NT_SUCCESS, sizeof(census));
    WireProcessInfo child_info, root_info;
    WireThreadInfo thread;
    memcpy(&child_info, census, sizeof(child_info));
    memcpy(&thread, census + CHILD_THREAD_START, sizeof(thread));
    memcpy(&root_info, census + ROOT_PROCESS_START, sizeof(root_info));
    CHECK(child_info.pid == child.id && child_info.parent_pid == guest->object.id);
    CHECK(child_info.name_len == sizeof(name) && child_info.thread_count == 1 && child_info.handle_count == 2);
    CHECK(child_info.start_time > 0 && thread.start_time > 0);
    CHECK(thread.tid == user_thread.id && thread.teb == user.environment.native_teb &&
          thread.entry_point == user.entry_point);
    name[3] = 0x03a9;
    CHECK(!memcmp(census + CHILD_NAME_START, name, sizeof(name)));
    for (size_t index = CHILD_NAME_START + sizeof(name); index < CHILD_THREAD_START; ++index)
        CHECK(!census[index]);
    CHECK(root_info.pid == guest->object.id && root_info.parent_pid == 0 && root_info.name_len == 0);

    OK(processes_guest_thread_exit(runtime, system_thread.id, 0));
    OK(processes_guest_thread_exit(runtime, user_thread.id, 0));
    OK(processes_handle_close(runtime, guest->object.id, child.handle));
    expect_raw(guest->connection, PROTOCOL_LIST_PROCESSES, padding, 1, NULL, 0, totals, 4,
               entries, sizeof(entries), NT_SUCCESS, sizeof(entries));
    CHECK(totals[1] == 1 && totals[2] == 1 && totals[3] == 0);
}

static uint64_t allocate_wire_luid(WineBridgeConnection *connection)
{
    const uint32_t padding[] = {0};
    uint32_t parts[2];
    RAW(connection, PROTOCOL_ALLOCATE_LUID, padding, parts);
    return (uint64_t)parts[1] << 32 | parts[0];
}

static void test_wire_atoms(WineBridgeConnection *first, WineBridgeConnection *second)
{
    const uint16_t name[] = u"SharedAtom", folded[] = u"sharedatom", other[] = u"UserAtom";
    const WineBridgeBytes original = {name, sizeof(name) - sizeof(*name)};
    const WineBridgeBytes same = {folded, sizeof(folded) - sizeof(*folded)};
    const WineBridgeBytes user = {other, sizeof(other) - sizeof(*other)};
    const uint32_t padding[] = {0};
    uint32_t atom[2], found[2], information[4], user_atom[2];
    uint16_t copied[sizeof(name) / sizeof(*name)];
    expect_raw(first, PROTOCOL_ADD_ATOM, padding, 1, &original, 1, atom, 2, NULL, 0, NT_SUCCESS, 0);
    expect_raw(second, PROTOCOL_ADD_ATOM, padding, 1, &same, 1, found, 2, NULL, 0, NT_SUCCESS, 0);
    CHECK(atom[0] == found[0]);
    expect_raw(second, PROTOCOL_FIND_ATOM, padding, 1, &same, 1, found, 2, NULL, 0, NT_SUCCESS, 0);
    CHECK(atom[0] == found[0]);
    expect_raw(first, PROTOCOL_GET_ATOM_INFO, atom, 1, NULL, 0, information, 4,
               copied, sizeof(copied), NT_SUCCESS, original.size);
    CHECK(information[0] == 2 && information[2] == original.size && !memcmp(copied, name, original.size));
    expect_raw(second, PROTOCOL_ADD_USER_ATOM, padding, 1, &user, 1, user_atom, 2, NULL, 0, NT_SUCCESS, 0);
    expect_raw(first, PROTOCOL_GET_USER_ATOM_NAME, user_atom, 1, NULL, 0, information, 2,
               copied, sizeof(copied), NT_SUCCESS, user.size);
    CHECK(information[0] == user.size && !memcmp(copied, other, user.size));
    expect_raw(first, PROTOCOL_DELETE_ATOM, atom, 1, NULL, 0, NULL, 0, NULL, 0, NT_SUCCESS, 0);
    expect_raw(second, PROTOCOL_DELETE_ATOM, atom, 1, NULL, 0, NULL, 0, NULL, 0, NT_SUCCESS, 0);
    expect_raw(first, PROTOCOL_GET_ATOM_INFO, atom, 1, NULL, 0, information, 4,
               copied, sizeof(copied), NT_INVALID_HANDLE, 0);
}

void raw_close(WineBridgeConnection *connection, uint32_t handle)
{
    expect_raw(connection, PROTOCOL_CLOSE, &handle, 1, NULL, 0, NULL, 0, NULL, 0, NT_SUCCESS, 0);
}

static uint32_t duplicate_same_object(WineBridgeConnection *connection, uint32_t source)
{
    const uint32_t request[] = {WIRE_CURRENT_PROCESS, source, WIRE_CURRENT_PROCESS, 0, 0, GUEST_DUPLICATE_SAME_ACCESS, 0};
    uint32_t duplicate[2];
    RAW(connection, WIRE_DUPLICATE_HANDLE, request, duplicate);
    CHECK(duplicate[0] && duplicate[0] != source);
    const uint32_t compare[] = {source, duplicate[0], 0};
    expect_raw(connection, WIRE_COMPARE_OBJECTS, compare, 3, NULL, 0, NULL, 0, NULL, 0, NT_SUCCESS, 0);
    return duplicate[0];
}

WineBridgeBytes make_attributes(void *buffer, size_t capacity, uint32_t root, uint32_t flags,
                                       const char *name)
{
    size_t units = strlen(name);
    uint32_t fixed[] = {root, flags, 0, (uint32_t)(units * sizeof(uint16_t))};
    size_t size = (sizeof(fixed) + fixed[3] + 3u) & ~(size_t)3u;
    CHECK(size <= capacity);
    memset(buffer, 0, size);
    memcpy(buffer, fixed, sizeof(fixed));
    for (size_t index = 0; index < units; ++index) {
        uint16_t code = (uint8_t)name[index];
        memcpy((uint8_t *)buffer + sizeof(fixed) + index * sizeof(code), &code, sizeof(code));
    }
    return (WineBridgeBytes){buffer, size};
}

static WineBridgeBytes path_data(const char *text, uint16_t *buffer, size_t capacity)
{
    size_t length = strlen(text);
    CHECK(length <= capacity);
    for (size_t index = 0; index < length; ++index)
        buffer[index] = (uint8_t)text[index];
    return (WineBridgeBytes){buffer, length * sizeof(*buffer)};
}

static uint32_t open_object_directory(WineBridgeConnection *connection, uint32_t root, const char *path,
                                      WineBridgeNtStatus expected)
{
    const uint32_t input[] = {1, 0x40, root};
    uint32_t output[2];
    uint16_t name[64];
    WineBridgeBytes data = path_data(path, name, 64);
    expect_raw(connection, PROTOCOL_OPEN_OBJECT_DIRECTORY, input, 3, &data, 1, output, 2, NULL, 0, expected, 0);
    CHECK((output[0] != 0) == (expected == NT_SUCCESS));
    return output[0];
}

static uint32_t create_object_directory(WineBridgeConnection *connection, uint32_t root, uint32_t flags,
                                        const char *path, WineBridgeNtStatus expected)
{
    const uint32_t input[] = {0xf000f};
    uint32_t output[2];
    uint8_t attributes[160];
    WineBridgeBytes data = make_attributes(attributes, sizeof(attributes), root, flags, path);
    expect_raw(connection, PROTOCOL_CREATE_OBJECT_DIRECTORY, input, 1, &data, 1, output, 2, NULL, 0, expected, 0);
    CHECK((output[0] != 0) == (expected == NT_SUCCESS || expected == UINT32_C(0x40000000)));
    return output[0];
}

static void test_wire_object_directories(RuntimeContext *runtime, const TestGuest *guest)
{
    WineBridgeConnection *connection = guest->connection;
    const WineBridgeNtStatus name_not_found = UINT32_C(0xc0000034);
    const WineBridgeNtStatus path_not_found = UINT32_C(0xc000003a);
    const WineBridgeNtStatus name_collision = UINT32_C(0xc0000035);
    uint32_t named = open_object_directory(connection, 0, "\\basenamedobjects", NT_SUCCESS);
    uint32_t known = open_object_directory(connection, 0, "\\KnownDlls", NT_SUCCESS);
    uint32_t devices = open_object_directory(connection, 0, "\\??", NT_SUCCESS);
    const uint32_t all_drives[] = {devices, 0, UINT32_MAX};
    uint32_t listing[2];
    unsigned char entries[72];
    expect_raw(connection, 242, all_drives, 3, NULL, 0, listing, 2, entries, sizeof(entries), NT_SUCCESS, 72);
    const uint32_t lengths[] = {4, 24};
    CHECK(listing[0] == 56 && listing[1] == 2 && !memcmp(entries, lengths, sizeof(lengths)));
    CHECK(!memcmp(entries + sizeof(lengths), u"C:SymbolicLink", 28));
    CHECK(!memcmp(entries + 36 + sizeof(lengths), u"Z:SymbolicLink", 28));
    expect_raw(connection, 242, all_drives, 3, NULL, 0, listing, 2, entries, 36, UINT32_C(0x00000105), 36);
    CHECK(listing[0] == 56 && listing[1] == 1);
    const uint32_t last_drive[] = {devices, 1, 1}, after_drives[] = {devices, 2, 1};
    expect_raw(connection, 242, last_drive, 3, NULL, 0, listing, 2, entries, 36, NT_SUCCESS, 36);
    CHECK(listing[0] == 28 && listing[1] == 1 && !memcmp(entries + sizeof(lengths), u"Z:", 4));
    expect_raw(connection, 242, after_drives, 3, NULL, 0, listing, 2, NULL, 0, UINT32_C(0x8000001a), 0);
    CHECK(!listing[0] && !listing[1]);
    raw_close(connection, devices);
    uint32_t flags[] = {known, WIRE_HANDLE_PROTECT_FROM_CLOSE, WIRE_HANDLE_PROTECT_FROM_CLOSE};
    uint32_t old_flags[2];
    RAW(connection, PROTOCOL_SET_HANDLE_INFO, flags, old_flags);
    CHECK(old_flags[0] == 0);
    expect_raw(connection, PROTOCOL_CLOSE, &known, 1, NULL, 0, NULL, 0, NULL, 0, WIRE_STATUS_HANDLE_NOT_CLOSABLE, 0);
    flags[1] = 0;
    RAW(connection, PROTOCOL_SET_HANDLE_INFO, flags, old_flags);
    CHECK(old_flags[0] == WIRE_HANDLE_PROTECT_FROM_CLOSE);
    open_object_directory(connection, known, "missing", name_not_found);
    create_object_directory(connection, known, 0, "missing\\nested", path_not_found);
    uint32_t parent = create_object_directory(connection, named, 0, "Wire Directory", NT_SUCCESS);
    create_object_directory(connection, named, 0x40, "wire directory", name_collision);
    uint32_t reopened = create_object_directory(connection, named, 0xc0, "wire directory", UINT32_C(0x40000000));
    raw_close(connection, reopened);
    uint32_t nested = create_object_directory(connection, parent, 0, "Nested", NT_SUCCESS);
    CHECK((uint16_t)nested == (uint16_t)reopened && nested != reopened);
    raw_close(connection, parent);
    TestGuest child = create_guest(runtime, guest->object.id, GUEST_MACHINE_X64, NULL, NULL);
    flags[1] = flags[2] = WIRE_HANDLE_INHERIT;
    RAW(connection, PROTOCOL_SET_HANDLE_INFO, flags, old_flags);
    OK(wine_bridge_protocol_inherit_handles(guest->process, child.process, &known, 0));
    expect_raw(child.connection, PROTOCOL_CLOSE, &known, 1, NULL, 0, NULL, 0, NULL, 0, NT_INVALID_HANDLE, 0);
    OK(wine_bridge_protocol_inherit_handles(guest->process, child.process, NULL, 0));
    raw_close(child.connection, known);
    expect_raw(child.connection, PROTOCOL_CLOSE, &nested, 1, NULL, 0, NULL, 0, NULL, 0, NT_INVALID_HANDLE, 0);
    uint32_t inherited[] = {reopened, nested, nested, UINT32_MAX};
    OK(wine_bridge_protocol_inherit_handles(guest->process, child.process, inherited, 4));
    uint32_t other = open_object_directory(child.connection, 0, "\\BaseNamedObjects\\Wire Directory\\Nested",
                                          NT_SUCCESS);
    raw_close(child.connection, other);
    raw_close(connection, nested);
    uint32_t persistent = open_object_directory(child.connection, 0, "\\BaseNamedObjects\\Wire Directory",
                                               NT_SUCCESS);
    raw_close(child.connection, nested);
    raw_close(child.connection, persistent);
    open_object_directory(connection, named, "Wire Directory", name_not_found);
    raw_close(connection, named);
    open_object_directory(connection, named, "missing", NT_INVALID_HANDLE);
    raw_close(connection, known);
    exit_child(runtime, guest, &child);
    OK(processes_handle_close(runtime, guest->object.id, child.object.handle));
}

static void test_wire_next_thread(const TestGuest *guest)
{
    WineBridgeConnection *connection = guest->connection;
    uint32_t request[] = {WIRE_CURRENT_PROCESS, 0, GUEST_THREAD_QUERY_LIMITED_ACCESS, 0, 0};
    uint32_t thread[2];
    RAW(connection, PROTOCOL_GET_NEXT_THREAD, request, thread);
    CHECK(thread[0]);
    uint32_t first = thread[0];
    request[1] = first;
    expect_raw(connection, PROTOCOL_GET_NEXT_THREAD, request, 5, NULL, 0, thread, 2, NULL, 0,
               WIRE_STATUS_NO_MORE_ENTRIES, 0);
    CHECK(!thread[0]);
    raw_close(connection, first);
}

enum {
    THREAD_NEW = 2,
    THREAD_INIT = 6,
    THREAD_TERMINATE = 8,
    THREAD_INFO = 14,
    THREAD_SET_INFO = 16,
    THREAD_SUSPEND = 17,
    THREAD_RESUME = 18,
    THREAD_CREATE_SUSPENDED = 1,
    THREAD_TERMINATED = 2,
    THREAD_LAST = 4,
    THREAD_EXIT_CODE = 81
};

typedef struct WineThreadFixture {
    const TestGuest *guest;
    uint32_t thread_id;
    int request_writer;
    int reply_pipe[2];
    int wait_pipe[2];
    sem_t attached;
    sem_t started;
    sem_t checkpoint;
    sem_t terminating;
    sem_t finish;
} WineThreadFixture;

static void check_request_reader(int writer, bool open)
{
    struct pollfd descriptor = {.fd = writer, .events = POLLOUT};
    CHECK(poll(&descriptor, 1, 0) == 1);
    CHECK(((descriptor.revents & POLLERR) == 0) == open);
}

static void stage_wire_thread(const TestGuest *guest, unsigned int flags, int request_pipe[2],
                              uint32_t thread[2])
{
    CHECK(pipe(request_pipe) == 0);
    const uint32_t request[] = {WIRE_CURRENT_PROCESS, GUEST_THREAD_ALL_ACCESS, flags,
                                (uint32_t)request_pipe[0], 0};
    expect_raw(guest->connection, THREAD_NEW, request, 5, NULL, 0, thread, 2, NULL, 0, NT_INVALID_HANDLE, 0);
    CHECK(!thread[0] && !thread[1]);
    OK(wine_bridge_server_send_fd(guest->connection, request_pipe[0]));
    expect_raw(guest->connection, THREAD_NEW, request, 5, NULL, 0, thread, 2, NULL, 0, NT_SUCCESS, 0);
    CHECK(thread[0] && thread[1] && thread[0] != guest->thread.id && close(request_pipe[0]) == 0);
    check_request_reader(request_pipe[1], true);
}

static void wait_for_semaphore(sem_t *semaphore)
{
    int result;
    do {
        result = sem_wait(semaphore);
    } while (result == -1 && errno == EINTR);
    CHECK(result == 0);
}

static void check_semaphore_blocked(sem_t *semaphore)
{
    struct timespec deadline;
    CHECK(clock_gettime(CLOCK_REALTIME, &deadline) == 0);
    deadline.tv_nsec += 100000000;
    if (deadline.tv_nsec >= (long)WAIT_SECOND) {
        deadline.tv_nsec -= (long)WAIT_SECOND;
        ++deadline.tv_sec;
    }
    int result;
    do {
        result = sem_timedwait(semaphore, &deadline);
    } while (result == -1 && errno == EINTR);
    CHECK(result == -1 && errno == ETIMEDOUT);
}

static void *run_wire_thread(void *argument)
{
    WineThreadFixture *thread = argument;
    WineBridgeConnection *connection;
    OK(wine_bridge_attach_thread(thread->thread_id, &connection));
    CHECK(connection == wine_bridge_current_connection());
    CHECK(wine_bridge_connection_process(connection) == thread->guest->process);
    CHECK(wine_bridge_connection_thread(connection) == thread->thread_id);
    const uint32_t init[] = {77, (uint32_t)thread->reply_pipe[1], (uint32_t)thread->wait_pipe[1],
                             0x12345000, 1, 0x401000, 2};
    uint32_t reply[2];
    OK(wine_bridge_server_send_fd(connection, thread->wait_pipe[1]));
    expect_raw(connection, THREAD_INIT, init, 7, NULL, 0, reply, 2, NULL, 0, NT_INVALID_HANDLE, 0);
    OK(wine_bridge_server_send_fd(connection, thread->reply_pipe[1]));
    CHECK(sem_post(&thread->attached) == 0);
    RAW(connection, THREAD_INIT, init, reply);
    CHECK(reply[0] == 0);
    expect_raw(connection, THREAD_INIT, init, 7, NULL, 0, reply, 2, NULL, 0,
               NT_NAME_COLLISION, 0);
    CHECK(close(thread->reply_pipe[1]) == 0 && close(thread->wait_pipe[1]) == 0);
    CHECK(sem_post(&thread->started) == 0);
    wait_for_semaphore(&thread->checkpoint);
    const uint32_t select[] = {2, 0, 0, 0, 0, 0, 0};
    const uint32_t apc_result[10] = {0};
    const WireThreadContext context = {.machine = GUEST_MACHINE_ARM64, .flags = 3,
                                       .control = {0x401000}, .integer = {0x1234}};
    const WineBridgeBytes segments[] = {{apc_result, sizeof(apc_result)}, {&context, sizeof(context)}};
    struct { uint64_t apc[8]; WireThreadContext context; } stopped_reply;
    expect_raw(connection, PROTOCOL_SELECT, select, 7, segments, 2, reply, 2, &stopped_reply,
               sizeof(stopped_reply), NT_SUCCESS, sizeof(stopped_reply));
    CHECK(reply[1] == 1);
    CHECK(stopped_reply.context.flags == 3 && stopped_reply.context.control[0] == 0x403000 &&
          stopped_reply.context.integer[0] == 0x1234);
    const uint32_t terminate[] = {WIRE_CURRENT_THREAD, THREAD_EXIT_CODE, 0};
    RAW(connection, THREAD_TERMINATE, terminate, reply);
    CHECK(reply[0] == 1);
    CHECK(sem_post(&thread->terminating) == 0);
    wait_for_semaphore(&thread->finish);
    CHECK(close(thread->request_writer) == 0);
    OK(wine_bridge_finish_thread(connection, 0));
    CHECK(!wine_bridge_current_connection());
    return NULL;
}

static void wait_wire_thread(const TestGuest *guest, uint32_t handle, WineBridgeNtStatus expected)
{
    const uint32_t wait[] = {2, 0, 0, 0, 0, 8, 0};
    const uint32_t apc_result[10] = {0};
    const uint32_t selection[] = {1, handle};
    const WineBridgeBytes segments[] = {{apc_result, sizeof(apc_result)}, {selection, sizeof(selection)}};
    uint32_t reply[2];
    expect_raw(guest->connection, PROTOCOL_SELECT, wait, 7, segments, 2, reply, 2, NULL, 0, expected, 0);
}

static void check_thread_times(WineBridgeConnection *connection, uint32_t thread, bool exited)
{
    uint32_t reply[6];
    expect_raw(connection, WIRE_GET_THREAD_TIMES, &thread, 1, NULL, 0, reply, 6, NULL, 0, NT_SUCCESS, 0);
    int64_t times[2];
    memcpy(times, reply, sizeof(times));
    CHECK(times[0] > 0 && (exited ? times[1] >= times[0] : times[1] == 0));
    CHECK(reply[4] == UINT32_MAX && reply[5] == UINT32_MAX);
}

static void test_wire_user_apc(WineBridgeConnection *connection)
{
    const uint32_t allocate[] = {0};
    uint32_t reserve[2], reply[2];
    RAW(connection, WIRE_ALLOCATE_RESERVE_OBJECT, allocate, reserve);
    const uint32_t request[] = {WIRE_CURRENT_THREAD, reserve[0], 0};
    RAW(connection, WIRE_QUEUE_APC, request, reply);
    CHECK(!reply[0] && reply[1]);
    uint64_t call[8] = {1, 0x12345678, 42};
    const WineBridgeBytes data = {call, sizeof(call)};
    expect_raw(connection, WIRE_QUEUE_APC, request, 3, &data, 1, reply, 2, NULL, 0, NT_SUCCESS, 0);
    uint32_t wait[] = {2, 0, 0, 0, 0, 0, 0};
    const uint32_t previous[10] = {0};
    const WineBridgeBytes selection = {previous, sizeof(previous)};
    uint64_t received[8];
    expect_raw(connection, PROTOCOL_SELECT, wait, 7, &selection, 1, reply, 2, received, sizeof(received),
               NT_TIMEOUT, 0);
    wait[0] |= 1;
    expect_raw(connection, PROTOCOL_SELECT, wait, 7, &selection, 1, reply, 2, received, sizeof(received),
               UINT32_C(0xc0), sizeof(call));
    CHECK(!memcmp(call, received, sizeof(call)) && !reply[0]);
    expect_raw(connection, PROTOCOL_SELECT, wait, 7, &selection, 1, reply, 2, received, sizeof(received),
               NT_TIMEOUT, 0);
    raw_close(connection, reserve[0]);
}

static void expect_pipe_reader(int reader, bool writer_open)
{
    CHECK(fcntl(reader, F_SETFL, O_NONBLOCK) == 0);
    char byte;
    ssize_t result = read(reader, &byte, sizeof(byte));
    CHECK(writer_open ? result == -1 && errno == EAGAIN : result == 0);
}

static void check_stopped_wire_context(WineBridgeConnection *connection, uint32_t handle)
{
    enum { GET_THREAD_CONTEXT = 105, SET_THREAD_CONTEXT = 106, CONTEXT_CONTROL = 1 };
    uint32_t reply[2];
    const uint32_t get[] = {handle, 0, CONTEXT_CONTROL, 0, GUEST_MACHINE_ARM64};
    WireThreadContext context;
    expect_raw(connection, GET_THREAD_CONTEXT, get, 5, NULL, 0, reply, 2,
               &context, sizeof(context) - 1, NT_BUFFER_TOO_SMALL, 0);
    expect_raw(connection, GET_THREAD_CONTEXT, get, 5, NULL, 0, reply, 2,
               &context, sizeof(context), NT_SUCCESS, sizeof(context));
    CHECK(!reply[0] && context.machine == GUEST_MACHINE_ARM64 && context.flags == CONTEXT_CONTROL &&
          context.control[0] == 0x401000 && !context.integer[0]);

    const uint32_t set[] = {handle, 0, 0};
    expect_raw(connection, SET_THREAD_CONTEXT, set, 3, NULL, 0, reply, 2, NULL, 0, NT_INVALID_PARAMETER, 0);
    context.control[0] = 0x403000;
    context.integer[0] = 0x9876;
    const WineBridgeBytes update = {&context, sizeof(context)};
    expect_raw(connection, SET_THREAD_CONTEXT, set, 3, &update, 1, reply, 2, NULL, 0, NT_SUCCESS, 0);
    CHECK(!reply[0]);
    expect_raw(connection, GET_THREAD_CONTEXT, get, 5, NULL, 0, reply, 2,
               &context, sizeof(context), NT_SUCCESS, sizeof(context));
    CHECK(context.control[0] == 0x403000 && !context.integer[0]);
}

static void test_wire_thread_lifecycle(const TestGuest *guest)
{
    WineBridgeConnection *parent = guest->connection;
    int request_pipe[2];
    uint32_t thread[2];
    stage_wire_thread(guest, THREAD_CREATE_SUSPENDED, request_pipe, thread);
    WineThreadFixture worker = {.guest = guest, .thread_id = thread[0], .request_writer = request_pipe[1]};
    CHECK(pipe(worker.reply_pipe) == 0 && pipe(worker.wait_pipe) == 0);
    CHECK(sem_init(&worker.attached, 0, 0) == 0 && sem_init(&worker.started, 0, 0) == 0 &&
          sem_init(&worker.checkpoint, 0, 0) == 0 && sem_init(&worker.terminating, 0, 0) == 0 &&
          sem_init(&worker.finish, 0, 0) == 0);
    pthread_t host;
    CHECK(pthread_create(&host, NULL, run_wire_thread, &worker) == 0);
    wait_for_semaphore(&worker.attached);
    const uint32_t thread_handle[] = {thread[1]};
    uint32_t counter[2];
    RAW(parent, THREAD_SUSPEND, thread_handle, counter);
    CHECK(counter[0] == 1);
    RAW(parent, THREAD_RESUME, thread_handle, counter);
    CHECK(counter[0] == 2);
    check_semaphore_blocked(&worker.started);
    wait_wire_thread(guest, thread[1], NT_TIMEOUT);
    RAW(parent, THREAD_RESUME, thread_handle, counter);
    CHECK(counter[0] == 1);
    wait_for_semaphore(&worker.started);
    RAW(parent, THREAD_SUSPEND, thread_handle, counter);
    CHECK(counter[0] == 0 && sem_post(&worker.checkpoint) == 0);
    check_stopped_wire_context(parent, thread[1]);
    check_semaphore_blocked(&worker.terminating);
    RAW(parent, THREAD_RESUME, thread_handle, counter);
    CHECK(counter[0] == 1);
    wait_for_semaphore(&worker.terminating);
    expect_pipe_reader(worker.reply_pipe[0], true);
    expect_pipe_reader(worker.wait_pipe[0], true);

    const uint32_t query[] = {thread[1], GUEST_THREAD_QUERY_ACCESS, 0};
    uint32_t info[14];
    RAW(parent, THREAD_INFO, query, info);
    CHECK(info[0] == guest->object.id && info[1] == thread[0] && info[2] == 0x12345000 && info[3] == 1);
    CHECK(info[4] == 0x401000 && info[5] == 2 && info[6] && info[8] == GUEST_STILL_ACTIVE && !info[11]);
    uint32_t update[] = {thread[1], 6, 2, 0x80000002, 0, 0x403000, 3, 0, 0, 0x17, 0};
    expect_raw(parent, THREAD_SET_INFO, update, 11, NULL, 0, NULL, 0, NULL, 0, NT_SUCCESS, 0);
    update[3] = 0x80000000;
    expect_raw(parent, THREAD_SET_INFO, update, 11, NULL, 0, NULL, 0, NULL, 0, NT_INVALID_PARAMETER, 0);
    RAW(parent, THREAD_INFO, query, info);
    CHECK(info[4] == 0x403000 && info[5] == 3 && info[6] == 2 && info[9] == 6 && info[10] == 2);
    const uint32_t remote[] = {thread[1], 9, 0};
    expect_raw(parent, THREAD_TERMINATE, remote, 3, NULL, 0, counter, 2, NULL, 0,
               NT_NOT_SUPPORTED, 0);
    CHECK(!counter[0]);
    wait_wire_thread(guest, thread[1], NT_TIMEOUT);
    CHECK(sem_post(&worker.finish) == 0 && pthread_join(host, NULL) == 0);
    expect_pipe_reader(worker.reply_pipe[0], false);
    expect_pipe_reader(worker.wait_pipe[0], false);
    CHECK(close(worker.reply_pipe[0]) == 0 && close(worker.wait_pipe[0]) == 0);
    wait_wire_thread(guest, thread[1], NT_SUCCESS);
    check_thread_times(parent, thread[1], true);
    RAW(parent, THREAD_INFO, query, info);
    CHECK(!info[2] && !info[3] && info[8] == THREAD_EXIT_CODE && info[12] == (THREAD_TERMINATED | THREAD_LAST));
    RAW(parent, THREAD_TERMINATE, remote, counter);
    CHECK(!counter[0]);
    raw_close(parent, thread[1]);
    CHECK(sem_destroy(&worker.attached) == 0 && sem_destroy(&worker.started) == 0 &&
          sem_destroy(&worker.checkpoint) == 0 && sem_destroy(&worker.terminating) == 0 &&
          sem_destroy(&worker.finish) == 0);
}

static void test_wire_thread_teardown(RuntimeContext *runtime, const TestGuest *root)
{
    TestGuest child = create_guest(runtime, root->object.id, GUEST_MACHINE_X64, NULL, NULL);
    int cancelled_pipe[2], pending_pipe[2];
    uint32_t cancelled[2], pending[2];
    stage_wire_thread(&child, 0, cancelled_pipe, cancelled);
    stage_wire_thread(&child, THREAD_CREATE_SUSPENDED, pending_pipe, pending);
    OK(wine_bridge_bind_current_connection(root->connection));
    CHECK(wine_bridge_cancel_thread(cancelled[0], THREAD_EXIT_CODE) == RUNTIME_STATUS_NOT_FOUND);
    OK(wine_bridge_bind_current_connection(child.connection));
    OK(wine_bridge_cancel_thread(cancelled[0], THREAD_EXIT_CODE));
    wait_wire_thread(&child, cancelled[1], NT_SUCCESS);
    check_request_reader(cancelled_pipe[1], false);
    check_request_reader(pending_pipe[1], true);
    CHECK(close(cancelled_pipe[1]) == 0);
    OK(processes_guest_thread_exit(runtime, pending[0], THREAD_EXIT_CODE));
    exit_child(runtime, root, &child);
    check_request_reader(pending_pipe[1], false);
    CHECK(close(pending_pipe[1]) == 0);
    WineBridgeConnection *connection;
    CHECK(wine_bridge_attach_thread(pending[0], &connection) == RUNTIME_STATUS_NOT_FOUND && !connection);
    OK(processes_handle_close(runtime, root->object.id, child.object.handle));
}

static void test_wire_sync(const TestGuest *guest)
{
    WineBridgeConnection *connection = guest->connection;
    uint8_t attributes[64];
    WineBridgeBytes name = make_attributes(attributes, sizeof(attributes), 0, 0, "wire-event");
    WineBridgeBytes scattered[] = {{attributes, 13}, {attributes + 13, name.size - 13}};
    const uint32_t create_event[] = {PROTOCOL_MAX_EVENT_ACCESS, 1, 0};
    uint32_t event[] = {0, 0, PROTOCOL_REPLY_CANARY};
    expect_raw(connection, PROTOCOL_CREATE_EVENT, create_event, 3, scattered, 2,
               event, 3, NULL, 0, NT_SUCCESS, 0);
    CHECK(event[0] && event[1] == 0 && event[2] == PROTOCOL_REPLY_CANARY);

    const uint32_t open_event[] = {PROTOCOL_MAX_EVENT_ACCESS, 0, 0};
    WineBridgeBytes event_name = {attributes + 16, 20};
    uint32_t alias[2];
    expect_raw(connection, PROTOCOL_OPEN_EVENT, open_event, 3, &event_name, 1,
               alias, 2, NULL, 0, NT_SUCCESS, 0);
    CHECK(alias[0] && alias[0] != event[0]);

    const uint32_t event_op[] = {event[0], SYNCHRONIZATION_SET_EVENT, 0};
    uint32_t previous[2];
    RAW(connection, PROTOCOL_EVENT_OP, event_op, previous);
    CHECK(!previous[0]);
    const uint32_t query[] = {alias[0]};
    uint32_t event_state[2];
    RAW(connection, PROTOCOL_QUERY_EVENT, query, event_state);
    CHECK(event_state[0] == 1 && event_state[1] == 1);

    const uint32_t wait[] = {2, 0, 0, 0, 0, 8, 0};
    uint32_t apc_result[10] = {0};
    const uint32_t wait_data[] = {1, event[0]};
    WineBridgeBytes wait_segments[] = {{apc_result, sizeof(apc_result)}, {wait_data, sizeof(wait_data)}};
    uint32_t wait_result[2];
    expect_raw(connection, PROTOCOL_SELECT, wait, 7, wait_segments, 2, wait_result, 2, NULL, 0, NT_SUCCESS, 0);
    CHECK(wait_result[0] == 0 && wait_result[1] == 1);

    enum { SELECT_SIGNAL_AND_WAIT = 3, SYNCHRONIZE_ACCESS = 0x00100000 };
    const uint32_t restricted_open[] = {SYNCHRONIZE_ACCESS, 0, 0};
    uint32_t restricted_event[2];
    expect_raw(connection, PROTOCOL_OPEN_EVENT, restricted_open, 3, &event_name, 1,
               restricted_event, 2, NULL, 0, NT_SUCCESS, 0);
    const uint32_t signal_data[] = {SELECT_SIGNAL_AND_WAIT, event[0], restricted_event[0]};
    const uint32_t signal_and_wait[] = {2, 0, 1, 0, 0, sizeof(signal_data), 0};
    const WineBridgeBytes signal_segments[] = {{apc_result, sizeof(apc_result)}, {signal_data, sizeof(signal_data)}};
    expect_raw(connection, PROTOCOL_SELECT, signal_and_wait, 7, signal_segments, 2,
               wait_result, 2, NULL, 0, NT_ACCESS_DENIED, 0);
    CHECK(wait_result[0] == 0 && wait_result[1] == 1);
    raw_close(connection, restricted_event[0]);
    expect_raw(connection, PROTOCOL_SELECT, signal_and_wait, 7, signal_segments, 2,
               wait_result, 2, NULL, 0, NT_INVALID_HANDLE, 0);
    CHECK(wait_result[0] == 0 && wait_result[1] == 1);

    const uint32_t mutex_create[] = {PROTOCOL_MAX_EVENT_ACCESS, 1, 0};
    uint32_t mutex[2];
    RAW(connection, PROTOCOL_CREATE_MUTEX, mutex_create, mutex);
    const uint32_t mutex_query[] = {mutex[0]};
    uint32_t mutex_state[4];
    RAW(connection, PROTOCOL_QUERY_MUTEX, mutex_query, mutex_state);
    CHECK(mutex_state[0] == 1 && mutex_state[1] == 1 && mutex_state[2] == 0);
    RAW(connection, PROTOCOL_RELEASE_MUTEX, mutex_query, previous);
    CHECK(previous[0] == 1);

    const uint32_t semaphore_create[] = {PROTOCOL_MAX_EVENT_ACCESS, 1, 4};
    uint32_t semaphore[2];
    RAW(connection, PROTOCOL_CREATE_SEMAPHORE, semaphore_create, semaphore);
    const uint32_t semaphore_release[] = {semaphore[0], 2, 0};
    RAW(connection, PROTOCOL_RELEASE_SEMAPHORE, semaphore_release, previous);
    CHECK(previous[0] == 1);
    const uint32_t semaphore_query[] = {semaphore[0]};
    uint32_t semaphore_state[2];
    RAW(connection, PROTOCOL_QUERY_SEMAPHORE, semaphore_query, semaphore_state);
    CHECK(semaphore_state[0] == 3 && semaphore_state[1] == 4);

    const uint32_t timer_create[] = {PROTOCOL_MAX_EVENT_ACCESS, 1, 0};
    uint32_t timer[2];
    RAW(connection, PROTOCOL_CREATE_TIMER, timer_create, timer);
    const uint32_t timer_set[] = {timer[0], (uint32_t)-600000000, UINT32_MAX, 0, 0, 0, 0, 0, 0};
    RAW(connection, PROTOCOL_SET_TIMER, timer_set, previous);
    CHECK(previous[0] == 0);
    const uint32_t timer_query[] = {timer[0]};
    uint32_t timer_state[4];
    RAW(connection, PROTOCOL_GET_TIMER, timer_query, timer_state);
    CHECK(timer_state[1] & UINT32_C(0x80000000));
    RAW(connection, PROTOCOL_CANCEL_TIMER, timer_query, previous);

    raw_close(connection, timer[0]);
    raw_close(connection, semaphore[0]);
    raw_close(connection, mutex[0]);
    raw_close(connection, alias[0]);
    raw_close(connection, event[0]);

    expect_raw(connection, PROTOCOL_CREATE_EVENT, create_event, 2, NULL, 0, event, 2,
               NULL, 0, NT_INVALID_PARAMETER, 0);
    expect_raw(connection, PROTOCOL_CREATE_EVENT, create_event, 3, NULL, 0, event, 1,
               NULL, 0, NT_BUFFER_TOO_SMALL, 0);
    expect_raw(connection, PROTOCOL_CREATE_EVENT, create_event, 3, scattered, 1, event, 2,
               NULL, 0, NT_INVALID_PARAMETER, 0);
    const uint32_t truncated[] = {0, 0, UINT32_MAX, UINT32_MAX};
    const WineBridgeBytes truncated_attributes = {truncated, sizeof(truncated)};
    expect_raw(connection, PROTOCOL_CREATE_EVENT, create_event, 3, &truncated_attributes, 1, event, 2,
               NULL, 0, NT_INVALID_PARAMETER, 0);
    expect_raw(connection, PROTOCOL_QUERY_EVENT, query, 1, NULL, 0, event_state, 2, NULL, 0, NT_INVALID_HANDLE, 0);
    expect_raw(connection, PROTOCOL_UNSUPPORTED, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NT_NOT_IMPLEMENTED, 0);
    WineBridgeRequestHeader header = {.opcode = PROTOCOL_EVENT_OP, .request_size = 1};
    WineBridgeProtocolReply buffers = {.fixed = previous, .fixed_capacity = sizeof(previous)};
    WineBridgeReplyHeader result;
    CHECK(wine_bridge_protocol_call(connection, NULL, &header, (WineBridgeBytes){event_op, sizeof(event_op)},
                                   NULL, 0, &buffers, &result) == RUNTIME_STATUS_INVALID_ARGUMENT);
}

static void test_wire_processes(RuntimeContext *runtime, const TestGuest *guest)
{
    WineBridgeConnection *connection = guest->connection;
    const uint32_t open_process[] = {guest->object.id, GUEST_PROCESS_QUERY_LIMITED_ACCESS, 0};
    uint32_t process[2];
    RAW(connection, PROTOCOL_OPEN_PROCESS, open_process, process);
    const uint32_t process_query[] = {process[0]};
    uint32_t process_info[14];
    RAW(connection, PROTOCOL_PROCESS_INFO, process_query, process_info);
    CHECK(process_info[0] == guest->object.id);
    CHECK((process_info[13] >> 16) == GUEST_MACHINE_ARM64);
    enum { PROTOCOL_GET_PROCESS_DEBUG_INFO = 10 };
    const uint32_t port_not_set = UINT32_C(0xc0000353);
    uint32_t debug_info[2];
    expect_raw(connection, PROTOCOL_GET_PROCESS_DEBUG_INFO, process_query, 1, NULL, 0,
               debug_info, 2, NULL, 0, port_not_set, 0);
    CHECK(debug_info[0] == 0 && debug_info[1] == 1);

    const uint32_t open_thread[] = {guest->thread.id, GUEST_THREAD_QUERY_LIMITED_ACCESS, 0};
    uint32_t thread[2];
    RAW(connection, PROTOCOL_OPEN_THREAD, open_thread, thread);
    const uint32_t thread_query[] = {thread[0], GUEST_THREAD_QUERY_LIMITED_ACCESS, 0};
    uint32_t thread_info[14];
    RAW(connection, PROTOCOL_THREAD_INFO, thread_query, thread_info);
    CHECK(thread_info[0] == guest->object.id && thread_info[1] == guest->thread.id);
    enum { PROTOCOL_GET_OBJECT_INFO = 246 };
    const uint32_t current_thread[] = {UINT32_MAX - 1};
    check_thread_times(connection, current_thread[0], false);
    test_wire_user_apc(connection);
    const uint32_t opened_thread[] = {thread[0]};
    uint32_t object_info[4];
    RAW(connection, PROTOCOL_GET_OBJECT_INFO, current_thread, object_info);
    CHECK(object_info[0] == GUEST_THREAD_ALL_ACCESS && object_info[1] >= object_info[2] && object_info[2]);
    RAW(connection, PROTOCOL_GET_OBJECT_INFO, opened_thread, object_info);
    CHECK(object_info[0] == GUEST_THREAD_QUERY_LIMITED_ACCESS && object_info[1] >= object_info[2]);
    enum { PROTOCOL_DUPLICATE_HANDLE = 23 };
    const uint32_t duplicate_thread[] = {UINT32_MAX, current_thread[0], UINT32_MAX,
                                          GUEST_THREAD_QUERY_LIMITED_ACCESS, 0, 0, 0};
    uint32_t duplicated[2];
    RAW(connection, PROTOCOL_DUPLICATE_HANDLE, duplicate_thread, duplicated);
    uint32_t duplicate_query[] = {duplicated[0]};
    RAW(connection, PROTOCOL_GET_OBJECT_INFO, duplicate_query, object_info);
    CHECK(object_info[0] == GUEST_THREAD_QUERY_LIMITED_ACCESS && object_info[2] >= 2);
    enum { PROTOCOL_COMPARE_OBJECTS = 25 };
    const uint32_t equal_objects[] = {current_thread[0], duplicated[0], 0};
    const uint32_t different_objects[] = {current_thread[0], UINT32_MAX, 0};
    expect_raw(connection, PROTOCOL_COMPARE_OBJECTS, equal_objects, 3, NULL, 0, NULL, 0,
               NULL, 0, NT_SUCCESS, 0);
    expect_raw(connection, PROTOCOL_COMPARE_OBJECTS, different_objects, 3, NULL, 0, NULL, 0,
               NULL, 0, UINT32_C(0xc00001ac), 0);
    raw_close(connection, duplicated[0]);

    WineBridgeConnection *other;
    OK(wine_bridge_connect(runtime, guest->object.id, GUEST_CURRENT_PROCESS_HANDLE, 0, &other));
    RAW(other, PROTOCOL_PROCESS_INFO, process_query, process_info);
    CHECK(process_info[0] == guest->object.id);
    raw_close(other, process[0]);
    OK(wine_bridge_disconnect(other));

    TestGuest child = create_guest(runtime, guest->object.id, GUEST_MACHINE_X64, NULL, NULL);
    expect_raw(child.connection, PROTOCOL_THREAD_INFO, thread_query, 3, NULL, 0, thread_info, 14,
               NULL, 0, NT_INVALID_HANDLE, 0);
    CHECK(wine_bridge_connect(runtime, guest->object.id, child.object.handle, guest->thread.id, &other) ==
          RUNTIME_STATUS_NOT_FOUND);
    exit_child(runtime, guest, &child);
    OK(processes_handle_close(runtime, guest->object.id, child.object.handle));
    raw_close(connection, thread[0]);
}

static RuntimeStatus resolve_wire_fd(void *context, GuestProcess *process,
                                     const WineBridgeHandleFdRequest *request, WineBridgeHandleFdReply *reply,
                                     int *out_descriptor)
{
    DescriptorFixture *fixture = context;
    CHECK(process == fixture->process && request->handle && request->access == FILE_SYSTEM_READ_DATA);
    if (fixture->defer)
        return RUNTIME_STATUS_BUSY;
    int descriptor = dup(fixture->original);
    CHECK(descriptor >= 0);
    fixture->transferred = descriptor;
    *reply = (WineBridgeHandleFdReply){
        .type = WINE_BRIDGE_FD_FILE, .cacheable = true, .access = FILE_SYSTEM_READ_DATA,
        .options = FILE_SYSTEM_OPEN_NON_DIRECTORY
    };
    *out_descriptor = descriptor;
    return RUNTIME_STATUS_OK;
}

static void wire_async_fields(uint32_t *fields, uint32_t handle, AsyncResult *iosb, uint64_t context)
{
    fields[0] = handle;
    fields[1] = 0;
    uint64_t iosb_address = (uintptr_t)iosb;
    memcpy(fields + 2, &iosb_address, sizeof(iosb_address));
    memcpy(fields + 8, &context, sizeof(context));
}

uint32_t raw_open_file(WineBridgeConnection *connection, const char *path, uint32_t access, uint32_t options)
{
    uint16_t encoded[FILE_SYSTEM_NAME_CAPACITY * 2];
    WineBridgeBytes name = path_data(path, encoded, sizeof(encoded) / sizeof(*encoded));
    const uint32_t open[] = {access, 0, 0, FILE_SYSTEM_SHARE_READ | FILE_SYSTEM_SHARE_WRITE, options, 0, 0};
    uint32_t output[2];
    expect_raw(connection, PROTOCOL_OPEN_FILE, open, 7, &name, 1, output, 2, NULL, 0, NT_SUCCESS, 0);
    CHECK(output[0] && output[1] == 0);
    return output[0];
}

void raw_afd_ioctl(WineBridgeConnection *connection, uint32_t socket, uint32_t code,
                          const void *input, size_t input_size, void *output, size_t output_size, size_t reply_size)
{
    uint32_t ioctl[11] = {code, socket};
    uint32_t fixed[2];
    WineBridgeBytes data = {input, input_size};
    expect_raw(connection, PROTOCOL_IOCTL, ioctl, 11, input_size ? &data : NULL, input_size != 0, fixed, 2,
               output, output_size, NT_SUCCESS, reply_size);
}

static uint32_t raw_afd_stream(WineBridgeConnection *connection)
{
    enum { AFD_CREATE_SOCKET = 0x00120320, AFD_OVERLAPPED = 1 };
    uint32_t socket = raw_open_file(connection, "\\Device\\Afd\\Endpoint", 0, 0);
    const uint32_t parameters[] = {NETWORK_FAMILY_IPV4, NETWORK_SOCKET_STREAM, 0, AFD_OVERLAPPED};
    raw_close(connection, duplicate_same_object(connection, socket));
    raw_afd_ioctl(connection, socket, AFD_CREATE_SOCKET, parameters, sizeof(parameters), NULL, 0, 0);
    return socket;
}

static uint32_t take_wire_async_apc(WineBridgeConnection *connection, uint64_t user, uint64_t iosb,
                                    uint32_t status, uint32_t information);
static uint32_t wait_for_wire_async_apc(WineBridgeConnection *connection, uint64_t user, uint64_t iosb,
                                        uint32_t status, uint32_t information, bool wait);
static void finish_wire_async_apc(WineBridgeConnection *connection, uint32_t cookie, uint32_t information);

static void test_wire_afd_tcp(RuntimeContext *runtime, WineBridgeConnection *connection, sem_t *ready)
{
    enum {
        AFD_BIND = 0x00012003, AFD_LISTEN = 0x0001200b, AFD_GETSOCKNAME = 0x0001202f,
        AFD_POLL = 0x00012024, AFD_ACCEPT = 0x00120324, AFD_ACCEPT_INTO = 0x00120328,
        AFD_CONNECT = 0x0012032c, AFD_GETPEERNAME = 0x00120360, ACCEPT_ADDRESS_CAPACITY = 32
    };
    uint32_t listener = raw_afd_stream(connection);
    uint32_t client = raw_afd_stream(connection);
    uint32_t target = raw_afd_stream(connection);
    const uint8_t binding[sizeof(uint32_t) + NETWORK_IPV4_SOCKADDR_SIZE] = {
        0, 0, 0, 0, NETWORK_FAMILY_IPV4, 0, 0, 0, 127, 0, 0, 1
    };
    raw_afd_ioctl(connection, listener, AFD_BIND, binding, sizeof(binding), NULL, 0, 0);
    const uint32_t backlog[] = {0, 2, 0};
    raw_afd_ioctl(connection, listener, AFD_LISTEN, backlog, sizeof(backlog), NULL, 0, 0);
    uint8_t address[NETWORK_IPV4_SOCKADDR_SIZE];
    raw_afd_ioctl(connection, listener, AFD_GETSOCKNAME, NULL, 0, address, sizeof(address), sizeof(address));
    CHECK(address[0] == NETWORK_FAMILY_IPV4 && (address[2] || address[3]));

    uint32_t poll64[8] = {0, 0, 1, 0, listener, 0, NETWORK_AFD_ACCEPT};
    uint32_t result64[8];
    raw_afd_ioctl(connection, listener, AFD_POLL, poll64, sizeof(poll64), result64, sizeof(result64),
                  sizeof(result64) / 2);
    CHECK(result64[2] == 0);
    struct {
        uint32_t address_size, synchronous;
        uint8_t address[NETWORK_IPV4_SOCKADDR_SIZE];
    } connect = {sizeof(address), 1, {0}};
    memcpy(connect.address, address, sizeof(address));
    raw_afd_ioctl(connection, client, AFD_CONNECT, &connect, sizeof(connect), NULL, 0, 0);
    raw_afd_ioctl(connection, listener, AFD_POLL, poll64, sizeof(poll64), result64, sizeof(result64), sizeof(result64));
    CHECK(result64[2] == 1 && result64[4] == listener && result64[6] == NETWORK_AFD_ACCEPT && !result64[7]);
    const uint32_t poll32[] = {0, 0, 1, 0, listener, NETWORK_AFD_ACCEPT, 0};
    uint32_t result32[sizeof(poll32) / sizeof(*poll32)];
    raw_afd_ioctl(connection, listener, AFD_POLL, poll32, sizeof(poll32), result32, sizeof(result32), sizeof(result32));
    CHECK(result32[2] == 1 && result32[4] == listener && result32[5] == NETWORK_AFD_ACCEPT && !result32[6]);

    uint32_t accepted;
    raw_afd_ioctl(connection, listener, AFD_ACCEPT, NULL, 0, &accepted, sizeof(accepted), sizeof(accepted));
    CHECK(accepted != listener && accepted != client && accepted != target);
    uint8_t peer[NETWORK_IPV4_SOCKADDR_SIZE];
    raw_afd_ioctl(connection, accepted, AFD_GETPEERNAME, NULL, 0, peer, sizeof(peer), sizeof(peer));
    CHECK(peer[0] == NETWORK_FAMILY_IPV4 && peer[4] == 127);
    uint32_t second_client = raw_afd_stream(connection);
    const uint32_t accept_into[] = {target, 0, ACCEPT_ADDRESS_CAPACITY};
    uint8_t addresses[2 * ACCEPT_ADDRESS_CAPACITY];
    enum { ACCEPT_USER = 99, AFD_GET_ASYNC_RESULT = 134, READINESS_ATTEMPTS = 100, READINESS_INTERVAL_NS = 10000000 };
    uint32_t ioctl[11] = {AFD_ACCEPT_INTO, listener, 0, 0, 0, ACCEPT_USER};
    uint32_t fixed[2];
    const WineBridgeBytes accept_request = {accept_into, sizeof(accept_into)};
    expect_raw(connection, PROTOCOL_IOCTL, ioctl, 11, &accept_request, 1, fixed, 2, addresses, sizeof(addresses),
               ASYNC_STATUS_PENDING, 0);
    AsyncQueue *queue = async_io_runtime_queue(runtime);
    CHECK(!async_io_any_ready(queue));
    raw_afd_ioctl(connection, second_client, AFD_CONNECT, &connect, sizeof(connect), NULL, 0, 0);
    const struct timespec interval = {.tv_nsec = READINESS_INTERVAL_NS};
    for (unsigned attempt = 0; attempt < READINESS_ATTEMPTS && !async_io_any_ready(queue); ++attempt)
        nanosleep(&interval, NULL);
    CHECK(async_io_any_ready(queue));
    wait_for_async_notification(ready);
    uint32_t pending = wait_for_wire_async_apc(connection, ACCEPT_USER, 0, ASYNC_STATUS_ALERTED, 0, true);
    const uint32_t user[] = {0, ACCEPT_USER, 0};
    expect_raw(connection, AFD_GET_ASYNC_RESULT, user, 3, NULL, 0, NULL, 0, addresses, sizeof(addresses),
               NT_SUCCESS, sizeof(addresses));
    finish_wire_async_apc(connection, pending, 0);
    CHECK(addresses[0] == NETWORK_IPV4_SOCKADDR_SIZE && addresses[ACCEPT_ADDRESS_CAPACITY] == NETWORK_IPV4_SOCKADDR_SIZE);
    raw_afd_ioctl(connection, target, AFD_GETPEERNAME, NULL, 0, peer, sizeof(peer), sizeof(peer));
    CHECK(peer[0] == NETWORK_FAMILY_IPV4 && peer[4] == 127);
    enum { CONNECT_USER = 100, CONNECT_DATA_SIZE = 4 };
    uint32_t third_client = raw_afd_stream(connection);
    uint8_t connect_data[sizeof(connect) + CONNECT_DATA_SIZE];
    connect.synchronous = 0;
    memcpy(connect_data, &connect, sizeof(connect));
    memcpy(connect_data + sizeof(connect), "test", CONNECT_DATA_SIZE);
    const WineBridgeBytes connect_request = {connect_data, sizeof(connect_data)};
    ioctl[0] = AFD_CONNECT;
    ioctl[1] = third_client;
    ioctl[5] = CONNECT_USER;
    expect_raw(connection, PROTOCOL_IOCTL, ioctl, 11, &connect_request, 1, fixed, 2, NULL, 0, ASYNC_STATUS_PENDING, 0);
    for (unsigned attempt = 0; attempt < READINESS_ATTEMPTS && !async_io_any_ready(queue); ++attempt)
        nanosleep(&interval, NULL);
    CHECK(async_io_any_ready(queue));
    wait_for_async_notification(ready);
    pending = wait_for_wire_async_apc(connection, CONNECT_USER, 0, ASYNC_STATUS_ALERTED, CONNECT_DATA_SIZE, true);
    const uint32_t connect_user[] = {0, CONNECT_USER, 0};
    expect_raw(connection, AFD_GET_ASYNC_RESULT, connect_user, 3, NULL, 0, NULL, 0, NULL, 0, NT_SUCCESS, 0);
    finish_wire_async_apc(connection, pending, CONNECT_DATA_SIZE);
    enum { DIRECT_READ_USER = 101 };
    AsyncResult direct_iosb = {.status = ASYNC_STATUS_PENDING};
    uint32_t receive[13] = {0}, direct_reply[4];
    wire_async_fields(receive + 1, accepted, &direct_iosb, 0);
    receive[5] = DIRECT_READ_USER;
    expect_raw(connection, WIRE_RECV_SOCKET, receive, 13, NULL, 0, direct_reply, 4, NULL, 0, ASYNC_STATUS_ALERTED, 0);
    const uint32_t direct[] = {direct_reply[0], 0, 0, ASYNC_STATUS_PENDING, 0};
    expect_raw(connection, WIRE_SET_ASYNC_DIRECT_RESULT, direct, 5, NULL, 0, direct_reply, 2, NULL, 0, 0, 0);
    test_socket_shutdown(connection, client, accepted);
    wait_for_async_notification(ready);
    pending = wait_for_wire_async_apc(connection, DIRECT_READ_USER, (uintptr_t)&direct_iosb, ASYNC_STATUS_ALERTED, 0, true);
    finish_wire_async_apc(connection, pending, 0);
    CHECK(direct_iosb.status == NT_SUCCESS);
    raw_close(connection, third_client);
    raw_close(connection, target);
    raw_close(connection, second_client);
    raw_close(connection, accepted);
    raw_close(connection, client);
    raw_close(connection, listener);
}

static void test_udp_descriptor(WineBridgeConnection *connection, uint32_t socket_handle)
{
    enum { AFD_READABLE_BYTES = 0x0012034c, AFD_GET_REUSE_ADDRESS = 0x001203a4, AFD_SET_REUSE_ADDRESS = 0x001203a8 };
    const uint32_t reuse_address = 1;
    uint32_t returned_option = 0;
    raw_afd_ioctl(connection, socket_handle, AFD_SET_REUSE_ADDRESS, &reuse_address, sizeof(reuse_address), NULL, 0, 0);
    raw_afd_ioctl(connection, socket_handle, AFD_GET_REUSE_ADDRESS, NULL, 0, &returned_option,
                   sizeof(returned_option), sizeof(returned_option));
    CHECK(returned_option == reuse_address);
    const uint32_t request[] = {socket_handle};
    uint32_t metadata[4];
    RAW(connection, PROTOCOL_GET_FD, request, metadata);
    CHECK(metadata[0] == WINE_BRIDGE_FD_SOCKET && !metadata[1]);
    uint32_t transferred_handle;
    int descriptor;
    OK(wine_bridge_server_receive_fd(connection, &transferred_handle, &descriptor));
    CHECK(transferred_handle == socket_handle);
    int enabled = 0;
    socklen_t option_size = sizeof(enabled);
    CHECK(getsockopt(descriptor, SOL_SOCKET, SO_REUSEADDR, &enabled, &option_size) == 0 && enabled);
    CHECK(setsockopt(descriptor, SOL_SOCKET, SO_BROADCAST, &enabled, sizeof(enabled)) == 0);
    CHECK(close(descriptor) == 0);

    RAW(connection, PROTOCOL_GET_FD, request, metadata);
    OK(wine_bridge_server_receive_fd(connection, &transferred_handle, &descriptor));
    CHECK(transferred_handle == socket_handle);
    option_size = sizeof(enabled);
    enabled = 0;
    CHECK(getsockopt(descriptor, SOL_SOCKET, SO_BROADCAST, &enabled, &option_size) == 0 && enabled);
    struct sockaddr_in local = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    CHECK(bind(descriptor, (struct sockaddr *)&local, sizeof(local)) == 0);
    socklen_t local_size = sizeof(local);
    CHECK(getsockname(descriptor, (struct sockaddr *)&local, &local_size) == 0);
    char received;
    CHECK(recvfrom(descriptor, &received, sizeof(received), 0, NULL, NULL) == -1 && errno == EWOULDBLOCK);
    uint32_t available = UINT32_MAX;
    raw_afd_ioctl(connection, socket_handle, AFD_READABLE_BYTES, NULL, 0, &available, sizeof(available),
                   sizeof(available));
    CHECK(available == 0);
    const char payload = 'A';
    CHECK(sendto(descriptor, &payload, sizeof(payload), 0, (struct sockaddr *)&local, local_size) == sizeof(payload));
    raw_afd_ioctl(connection, socket_handle, AFD_READABLE_BYTES, NULL, 0, &available, sizeof(available),
                   sizeof(available));
    CHECK(available == sizeof(payload));
    CHECK(recvfrom(descriptor, &received, sizeof(received), 0, NULL, NULL) == sizeof(received) && received == payload);
    CHECK(close(descriptor) == 0);
}

static void test_wire_network_devices(RuntimeContext *runtime, const TestGuest *guest, sem_t *ready)
{
    enum {
        AFD_CREATE_SOCKET = 0x00120320, AFD_GET_EVENTS = 0x0001208b,
        NSI_ENUMERATE = 0x00121000, NSI_MODULE_SIZE = 24, NSI_GUID = 1, NSI_INDEX_LUID_TABLE = 2
    };
    WineBridgeConnection *connection = guest->connection;
    test_network_parity(connection);
    test_wire_afd_tcp(runtime, connection, ready);
    uint32_t afd = raw_open_file(connection, "\\Device\\Afd\\Endpoint", 0, 0);
    uint32_t ioctl[11] = {AFD_CREATE_SOCKET, afd};
    const uint32_t create[] = {NETWORK_FAMILY_IPV4, NETWORK_SOCKET_DATAGRAM, 0, 0};
    const WineBridgeBytes short_create = {create, sizeof(create) - sizeof(*create)};
    const WineBridgeBytes socket = {create, sizeof(create)};
    uint32_t reply[2];
    expect_raw(connection, PROTOCOL_IOCTL, ioctl, 11, &short_create, 1, reply, 2, NULL, 0,
               NT_INVALID_PARAMETER, 0);
    expect_raw(connection, PROTOCOL_IOCTL, ioctl, 11, &socket, 1, reply, 2, NULL, 0, NT_SUCCESS, 0);
    CHECK(reply[0] == 0 && reply[1] == 0);
    test_udp_descriptor(connection, afd);

    ioctl[0] = AFD_GET_EVENTS;
    uint32_t events[1 + NETWORK_AFD_STATUS_COUNT];
    expect_raw(connection, PROTOCOL_IOCTL, ioctl, 11, NULL, 0, reply, 2, events, sizeof(events) - sizeof(*events),
               NT_BUFFER_TOO_SMALL, 0);
    expect_raw(connection, PROTOCOL_IOCTL, ioctl, 11, NULL, 0, reply, 2, events, sizeof(events),
               NT_SUCCESS, sizeof(events));
    raw_close(connection, afd);

    uint32_t nsi = raw_open_file(connection, "\\Device\\Nsi", 0, 0);
    ioctl[0] = NSI_ENUMERATE;
    ioctl[1] = nsi;
    const uint32_t enumerate[14] = {
        NSI_MODULE_SIZE, NSI_GUID, UINT32_C(0xeb004a11), UINT32_C(0x11d49b1a),
        UINT32_C(0x50002391), UINT32_C(0xbc597704), 0, 0, NSI_INDEX_LUID_TABLE
    };
    const WineBridgeBytes request = {enumerate, sizeof(enumerate)};
    expect_raw(connection, PROTOCOL_IOCTL, ioctl, 11, &request, 1, reply, 2, NULL, 0, NT_BUFFER_TOO_SMALL, 0);
    size_t expected_count;
    RuntimeStatus status = network_nsi_query(networking_runtime(runtime), NETWORK_NSI_INTERFACES,
                                             NETWORK_FAMILY_UNSPECIFIED, 0, NULL, 0, &expected_count);
    CHECK(status == RUNTIME_STATUS_OK || status == RUNTIME_STATUS_NOT_SUPPORTED);
    uint32_t count;
    expect_raw(connection, PROTOCOL_IOCTL, ioctl, 11, &request, 1, reply, 2, &count, sizeof(count),
               status == RUNTIME_STATUS_OK ? NT_SUCCESS : NT_NOT_IMPLEMENTED,
               status == RUNTIME_STATUS_OK ? sizeof(count) : 0);
    if (status == RUNTIME_STATUS_OK)
        CHECK(count == expected_count);
    raw_close(connection, nsi);
}

static uint32_t wait_for_wire_async_apc(WineBridgeConnection *connection, uint64_t user, uint64_t iosb,
                                        uint32_t status, uint32_t information, bool wait)
{
    uint32_t select[] = {2, 0, 0, 0, 0, 0, 0};
    if (wait) {
        enum { TICKS_PER_SECOND = 10000000, NS_PER_TICK = 100 };
        struct timespec now;
        CHECK(clock_gettime(CLOCK_MONOTONIC, &now) == 0);
        uint64_t deadline = UINT64_C(0) - ((uint64_t)(now.tv_sec + 1) * TICKS_PER_SECOND +
                                          (uint64_t)now.tv_nsec / NS_PER_TICK);
        select[3] = (uint32_t)deadline;
        select[4] = (uint32_t)(deadline >> 32);
    }
    const uint32_t previous[10] = {0};
    const WineBridgeBytes data = {previous, sizeof(previous)};
    uint32_t output[2];
    uint32_t callback[16];
    expect_raw(connection, PROTOCOL_SELECT, select, 7, &data, 1, output, 2, callback, sizeof(callback),
               NT_KERNEL_APC, sizeof(callback));
    uint64_t callback_user;
    uint64_t callback_iosb;
    memcpy(&callback_user, callback + 2, sizeof(callback_user));
    memcpy(&callback_iosb, callback + 4, sizeof(callback_iosb));
    CHECK(output[0] && output[1] == 1 && callback[0] == 2 && callback[1] == status &&
          callback_user == user && callback_iosb == iosb && callback[6] == information);
    return output[0];
}

static uint32_t take_wire_async_apc(WineBridgeConnection *connection, uint64_t user, uint64_t iosb,
                                    uint32_t status, uint32_t information)
{
    return wait_for_wire_async_apc(connection, user, iosb, status, information, false);
}

static void finish_wire_async_apc(WineBridgeConnection *connection, uint32_t cookie, uint32_t information);

static void test_wire_hid(RuntimeContext *runtime, const TestGuest *guest, sem_t *ready)
{
    WineBridgeConnection *connection = guest->connection;
    WindowingSwitchPad pad = {.connected = true, .buttons = WINDOWING_SWITCH_B};
    OK(windowing_submit_pad(runtime, &pad));
    uint32_t hid = raw_open_file(connection, "\\??\\" WINE_HID_LEGACY_LINK, FILE_SYSTEM_READ_DATA, 0);
    uint32_t xbox = raw_open_file(connection, "\\??\\" WINE_HID_XBOX_LINK, FILE_SYSTEM_READ_DATA, 0);
    uint32_t fd_metadata[4];
    expect_raw(connection, PROTOCOL_GET_FD, &hid, 1, NULL, 0, fd_metadata, 4, NULL, 0, WIRE_STATUS_BAD_DEVICE_TYPE, 0);
    uint32_t ioctl[11] = {WINE_HID_IOCTL_GET_COLLECTION_INFORMATION};
    wire_async_fields(ioctl + 1, hid, NULL, 0);
    uint32_t response[2], info[3];
    expect_raw(connection, PROTOCOL_IOCTL, ioctl, 11, NULL, 0, response, 2, info, sizeof(info), NT_SUCCESS, sizeof(info));
    CHECK(info[1] >> 16 == 0x045e && (info[2] & 0xffff) == 0x028e);
    uint8_t preparsed[1600];
    CHECK(info[0] < sizeof(preparsed));
    ioctl[0] = WINE_HID_IOCTL_GET_COLLECTION_DESCRIPTOR;
    expect_raw(connection, PROTOCOL_IOCTL, ioctl, 11, NULL, 0, response, 2, preparsed, sizeof(preparsed), NT_SUCCESS, info[0]);
    CHECK(!memcmp(preparsed, "HidP KDR\5\0\1\0", 12) && preparsed[22] == 15);
    ioctl[0] = WINE_HID_IOCTL_GET_DEVICE_DESCRIPTOR;
    uint8_t descriptor[9];
    expect_raw(connection, PROTOCOL_IOCTL, ioctl, 11, NULL, 0, response, 2, descriptor, sizeof(descriptor),
               NT_SUCCESS, sizeof(descriptor));
    CHECK(descriptor[0] == sizeof(descriptor) && descriptor[1] == 0x21 && descriptor[6] == 0x22);
    ioctl[0] = WINE_HID_IOCTL_GET_REPORT_DESCRIPTOR;
    uint8_t report_descriptor[128];
    expect_raw(connection, PROTOCOL_IOCTL, ioctl, 11, NULL, 0, response, 2, report_descriptor, sizeof(report_descriptor),
               NT_SUCCESS, descriptor[7]);
    CHECK(report_descriptor[0] == 5 && report_descriptor[1] == 1 && report_descriptor[descriptor[7] - 1] == 0xc0);
    ioctl[0] = WINE_HID_IOCTL_GET_RAWINPUT_HANDLE;
    uint32_t raw_handle;
    expect_raw(connection, PROTOCOL_IOCTL, ioctl, 11, NULL, 0, response, 2, &raw_handle, sizeof(raw_handle),
               NT_SUCCESS, sizeof(raw_handle));
    CHECK(raw_handle == wine_hid_rawinput_handle);
    ioctl[0] = WINE_HID_IOCTL_GET_INPUT_REPORT;
    wire_async_fields(ioctl + 1, xbox, NULL, 0);
    uint8_t report[17];
    expect_raw(connection, PROTOCOL_IOCTL, ioctl, 11, NULL, 0, response, 2, report, sizeof(report), NT_SUCCESS, 17);
    CHECK(report[0] == 1 && report[14] == 1);
    ioctl[0] = WINE_HID_IOCTL_GET_FEATURE;
    expect_raw(connection, PROTOCOL_IOCTL, ioctl, 11, NULL, 0, response, 2, report, sizeof(report),
               NT_INVALID_PARAMETER, 0);

    uint32_t read[13] = {0};
    AsyncResult iosb = {0};
    wire_async_fields(read + 1, hid, &iosb, 0);
    expect_raw(connection, PROTOCOL_READ, read, 13, NULL, 0, response, 2, report, 15, NT_SUCCESS, 15);
    CHECK(report[0] == 0 && report[11] == 1);
    enum { USER_READ = 0x4648 };
    read[5] = USER_READ;
    expect_raw(connection, PROTOCOL_READ, read, 13, NULL, 0, response, 2, report, 15, ASYNC_STATUS_PENDING, 0);
    pad.buttons = WINDOWING_SWITCH_A;
    OK(windowing_submit_pad(runtime, &pad));
    wait_for_async_notification(ready);
    uint32_t apc = take_wire_async_apc(connection, USER_READ, (uintptr_t)&iosb, ASYNC_STATUS_ALERTED, 0);
    const uint32_t result[] = {0, USER_READ, 0};
    expect_raw(connection, WIRE_GET_ASYNC_RESULT, result, 3, NULL, 0, NULL, 0, report, 15, NT_SUCCESS, 15);
    CHECK(report[11] == 2);
    finish_wire_async_apc(connection, apc, 15);
    raw_close(connection, xbox);
    raw_close(connection, hid);

    RegistryStore *store;
    OK(registry_store_create(NULL, &store));
    OK(wine_hid_register_interfaces(store));
    static const char interface_path[] = "\\Registry\\Machine\\System\\CurrentControlSet\\Control\\DeviceClasses\\"
        WINE_HID_LEGACY_CLASS "\\##?#" WINE_HID_LEGACY_LINK "\\#";
    RegistryKeyInfo key;
    OK(registry_open_key(store, REGISTRY_ABSOLUTE_PATH,
        (RegistryName){interface_path, sizeof(interface_path) - 1, REGISTRY_UTF8}, 0, &key));
    CHECK(key.flags & REGISTRY_KEY_VOLATILE);
    RegistryValueBuffer value = {0};
    CHECK(registry_query_value(store, key.key, (RegistryName){"SymbolicLink", sizeof("SymbolicLink") - 1, REGISTRY_UTF8},
                               &value) == RUNTIME_STATUS_LIMIT_REACHED);
    CHECK(value.type == REGISTRY_REG_SZ && value.size == sizeof(u"\\\\?\\" WINE_HID_LEGACY_LINK));
    registry_store_release(store);
}

static uint32_t create_wire_mapping(WineBridgeConnection *connection, uint32_t file, uint32_t access,
                                    uint32_t flags, uint32_t size, const WineBridgeBytes *name)
{
    uint32_t request[] = {access, flags, file ? FILE_SYSTEM_READ_DATA : 0, size, 0, file, 0};
    uint32_t reply[2];
    expect_raw(connection, PROTOCOL_CREATE_MAPPING, request, 7, name, name ? 1 : 0, reply, 2,
               NULL, 0, NT_SUCCESS, 0);
    CHECK(reply[0] && !reply[1]);
    return reply[0];
}

static void map_wire_view(WineBridgeConnection *connection, uint32_t handle, uint32_t base, uint32_t size)
{
    uint32_t request[] = {handle, 4, 0, base, 0, size, 0, 0, 0};
    expect_raw(connection, PROTOCOL_MAP_VIEW, request, 9, NULL, 0, NULL, 0, NULL, 0, NT_SUCCESS, 0);
}

static void unmap_wire_view(WineBridgeConnection *connection, uint32_t base)
{
    uint32_t request[] = {0, base, 0};
    expect_raw(connection, PROTOCOL_UNMAP_VIEW, request, 3, NULL, 0, NULL, 0, NULL, 0, NT_SUCCESS, 0);
}

static int take_mapping_fd(WineBridgeConnection *connection, uint32_t mapping)
{
    uint32_t cookie;
    int descriptor;
    OK(wine_bridge_server_receive_fd(connection, &cookie, &descriptor));
    CHECK(cookie == mapping);
    return descriptor;
}

static void test_wire_anonymous_mapping(const TestGuest *guest)
{
    enum { MAP_ACCESS = 7, VIEW_BASE = 0x30030000, VIEW_SIZE = 0x2000, PAGE_SIZE = 0x1000 };
    WineBridgeConnection *connection = guest->connection;
    uint8_t attributes[64];
    WineBridgeBytes name = make_attributes(attributes, sizeof(attributes), 0, 0, "TestSection");
    uint32_t mapping = create_wire_mapping(connection, 0, MAP_ACCESS, MEMORY_SEC_RESERVE, PAGE_SIZE + 1, &name);
    uint16_t name_buffer[32];
    WineBridgeBytes open_name = path_data("testsection", name_buffer, 32);
    uint32_t open[] = {MAP_ACCESS, 0x40, 0};
    uint32_t opened[2];
    expect_raw(connection, PROTOCOL_OPEN_MAPPING, open, 3, &open_name, 1, opened, 2, NULL, 0, NT_SUCCESS, 0);
    CHECK(opened[0] && opened[0] != mapping);

    uint32_t info[] = {mapping, 4, 0};
    uint32_t reply[8];
    RAW(connection, PROTOCOL_GET_MAPPING_INFO, info, reply);
    CHECK(reply[0] == VIEW_SIZE && !reply[1] && reply[2] == MEMORY_SEC_RESERVE && !reply[6]);
    const uint32_t get_fd[] = {mapping};
    uint32_t metadata[4];
    RAW(connection, PROTOCOL_GET_FD, get_fd, metadata);
    CHECK(metadata[0] == WINE_BRIDGE_FD_FILE && !metadata[1] &&
          metadata[2] == (FILE_SYSTEM_READ_DATA | FILE_SYSTEM_WRITE_DATA));
    int descriptor = take_mapping_fd(connection, mapping);
    unsigned char byte = 0x6a;
    CHECK(pwrite(descriptor, &byte, 1, PAGE_SIZE) == 1);
    CHECK(!close(descriptor));

    info[0] = opened[0];
    RAW(connection, PROTOCOL_GET_MAPPING_INFO, info, reply);
    descriptor = take_mapping_fd(connection, opened[0]);
    byte = 0;
    CHECK(pread(descriptor, &byte, 1, PAGE_SIZE) == 1 && byte == 0x6a);
    CHECK(!close(descriptor));
    map_wire_view(connection, mapping, VIEW_BASE, VIEW_SIZE);
    raw_close(connection, mapping);
    raw_close(connection, opened[0]);

    uint32_t range[] = {0, VIEW_BASE, 0, 0, 0, PAGE_SIZE, 0};
    uint32_t range_reply[4];
    expect_raw(connection, PROTOCOL_GET_MAPPING_RANGE, range, 5, NULL, 0, range_reply, 4, NULL, 0, NT_SUCCESS, 0);
    CHECK(range_reply[0] == VIEW_SIZE && !range_reply[2]);
    expect_raw(connection, PROTOCOL_COMMIT_MAPPING_RANGE, range, 7, NULL, 0, NULL, 0, NULL, 0, NT_SUCCESS, 0);
    expect_raw(connection, PROTOCOL_GET_MAPPING_RANGE, range, 5, NULL, 0, range_reply, 4, NULL, 0, NT_SUCCESS, 0);
    CHECK(range_reply[0] == PAGE_SIZE && range_reply[2] == 1);
    unmap_wire_view(connection, VIEW_BASE);
    expect_raw(connection, PROTOCOL_OPEN_MAPPING, open, 3, &open_name, 1, opened, 2, NULL, 0,
               UINT32_C(0xc0000034), 0);
}

static void test_wire_wow64_mapping(RuntimeContext *runtime, const TestGuest *parent)
{
    TestGuest child = create_guest(runtime, parent->object.id, GUEST_MACHINE_X86, NULL, NULL);
    uint8_t attributes[64];
    WineBridgeBytes name = make_attributes(attributes, sizeof(attributes), 0, 0, "Wow64Section");
    uint32_t mapping = create_wire_mapping(child.connection, 0, 5, MEMORY_SEC_COMMIT, 0x2000, &name);
    uint32_t out_of_bounds[] = {mapping, 4, 0, 0xfffff000, 0, 0x2000, 0, 0, 0};
    expect_raw(child.connection, PROTOCOL_MAP_VIEW, out_of_bounds, 9, NULL, 0, NULL, 0, NULL, 0,
               NT_INVALID_PARAMETER, 0);
    map_wire_view(child.connection, mapping, 0xffffe000, 0x2000);
    exit_child(runtime, parent, &child);
    OK(processes_handle_close(runtime, parent->object.id, child.object.handle));

    uint16_t name_buffer[32];
    WineBridgeBytes open_name = path_data("Wow64Section", name_buffer, 32);
    uint32_t open[] = {1, 0, 0};
    uint32_t reply[2];
    expect_raw(parent->connection, PROTOCOL_OPEN_MAPPING, open, 3, &open_name, 1, reply, 2, NULL, 0,
               UINT32_C(0xc0000034), 0);
}

static void write_pe_value(uint8_t *target, uint64_t value, size_t width)
{
    for (size_t byte = 0; byte < width; ++byte)
        target[byte] = (uint8_t)(value >> (byte * 8));
}

static void write_mapping_pe(int descriptor, GuestMachine machine)
{
    const bool pe32 = machine == GUEST_MACHINE_X86;
    uint8_t file[0x400] = {0};
    uint8_t *nt = file + 0x80;
    uint8_t *optional = nt + 24;
    uint16_t optional_size = pe32 ? 224 : 240;
    write_pe_value(file, 0x5a4d, 2);
    write_pe_value(file + 60, 0x80, 4);
    write_pe_value(nt, 0x4550, 4);
    write_pe_value(nt + 4, machine, 2);
    write_pe_value(nt + 6, 1, 2);
    write_pe_value(nt + 20, optional_size, 2);
    write_pe_value(nt + 22, 0x2022, 2);
    write_pe_value(optional, pe32 ? 0x10b : 0x20b, 2);
    write_pe_value(optional + 4, 0x200, 4);
    write_pe_value(optional + 16, 0x1030, 4);
    write_pe_value(optional + (pe32 ? 28 : 24), pe32 ? 0x400000 : UINT64_C(0x140000000), pe32 ? 4 : 8);
    write_pe_value(optional + 32, 0x1000, 4);
    write_pe_value(optional + 40, 6, 2);
    write_pe_value(optional + 42, 3, 2);
    write_pe_value(optional + 48, 5, 2);
    write_pe_value(optional + 50, 2, 2);
    write_pe_value(optional + 56, 0x1f00, 4);
    write_pe_value(optional + 60, 0x200, 4);
    write_pe_value(optional + 64, 0xbeef, 4);
    write_pe_value(optional + 68, 3, 2);
    write_pe_value(optional + 70, 0x140, 2);
    write_pe_value(optional + 72, pe32 ? 0x234000 : UINT64_C(0x100234000), pe32 ? 4 : 8);
    write_pe_value(optional + (pe32 ? 76 : 80), pe32 ? 0x12000 : UINT64_C(0x100012000), pe32 ? 4 : 8);
    write_pe_value(optional + optional_size + 12, 0x1000, 4);
    write_pe_value(optional + optional_size + 16, 0x200, 4);
    write_pe_value(optional + optional_size + 20, 0x200, 4);
    write_pe_value(optional + optional_size + 36, 0x60000020, 4);
    if (pe32) {
        write_pe_value(optional + 92, 3, 4);
        write_pe_value(optional + 112, 0x1000, 4);
        write_pe_value(optional + 116, 0x100, 4);
        uint8_t *resources = file + 0x200;
        const uint32_t ids[] = {16, 1, 0x0409};
        for (size_t level = 0; level < 3; ++level) {
            uint8_t *directory = resources + level * 24;
            write_pe_value(directory + 14, 1, 2);
            write_pe_value(directory + 16, ids[level], 4);
            write_pe_value(directory + 20, (level + 1) * 24 | (level < 2 ? UINT32_C(0x80000000) : 0), 4);
        }
        write_pe_value(resources + 72, 0x1080, 4);
        write_pe_value(resources + 76, 5, 4);
        memcpy(resources + 128, "abcde", 5);
    }
    CHECK(write(descriptor, file, sizeof(file)) == (ssize_t)sizeof(file));
}

static void write_shared_pe32(int descriptor)
{
    uint8_t file[0x600] = {0};
    file[0] = 'M';
    file[1] = 'Z';
    write_pe_value(file + 60, 0x80, 4);
    write_pe_value(file + 0x80, 0x4550, 4);
    write_pe_value(file + 0x84, 0x014c, 2);
    write_pe_value(file + 0x86, 2, 2);
    uint16_t optional_size = 96 + 16 * 8;
    write_pe_value(file + 0x94, optional_size, 2);
    write_pe_value(file + 0x96, 0x0102, 2);
    uint8_t *optional = file + 0x98;
    write_pe_value(optional, 0x010b, 2);
    write_pe_value(optional + 16, 0x1000, 4);
    write_pe_value(optional + 28, 0x400000, 4);
    write_pe_value(optional + 32, 0x1000, 4);
    write_pe_value(optional + 56, 0x3000, 4);
    write_pe_value(optional + 60, 0x200, 4);
    write_pe_value(optional + 68, 3, 2);
    write_pe_value(optional + 92, 16, 4);
    uint8_t *text = optional + optional_size;
    memcpy(text, ".text\0\0\0", 8);
    write_pe_value(text + 8, 0x200, 4);
    write_pe_value(text + 12, 0x1000, 4);
    write_pe_value(text + 16, 0x200, 4);
    write_pe_value(text + 20, 0x200, 4);
    write_pe_value(text + 36, 0x60000020, 4);
    uint8_t *mydata = text + 40;
    memcpy(mydata, ".mydata\0", 8);
    write_pe_value(mydata + 8, 0x100, 4);
    write_pe_value(mydata + 12, 0x2000, 4);
    write_pe_value(mydata + 16, 0x200, 4);
    write_pe_value(mydata + 20, 0x400, 4);
    write_pe_value(mydata + 36, 0xd0000040, 4);
    memcpy(file + 0x400, "GAMEMAKER-SHARED", 16);
    CHECK(write(descriptor, file, sizeof(file)) == (ssize_t)sizeof(file));
}

static void test_shared_pe_sections(RuntimeContext *runtime, const TestGuest *guest)
{
    WineBridgeConnection *connection = guest->connection;
    char host_path[] = "/tmp/carafe-shared-pe-XXXXXX";
    int descriptor = mkstemp(host_path);
    CHECK(descriptor >= 0);
    write_shared_pe32(descriptor);
    CHECK(!close(descriptor));
    char nt_path[FILE_SYSTEM_PATH_CAPACITY];
    CHECK(file_system_host_to_nt(runtime, host_path, nt_path, sizeof(nt_path)) == FILE_SYSTEM_SUCCESS);
    uint32_t file = raw_open_file(connection, nt_path, FILE_SYSTEM_READ_DATA, FILE_SYSTEM_OPEN_NON_DIRECTORY);
    uint32_t mapping = create_wire_mapping(connection, file, 5, MEMORY_SEC_IMAGE, 0, NULL);
    raw_close(connection, file);
    CHECK(unlink(host_path) == 0);

    uint32_t query_only[] = {mapping, 1, 0};
    uint32_t reply[8];
    uint8_t data[512];
    expect_raw(connection, PROTOCOL_GET_MAPPING_INFO, query_only, 3, NULL, 0, reply, 8, data, sizeof(data),
               NT_SUCCESS, 96 + (uint32_t)(strlen(nt_path) * sizeof(uint16_t)));
    CHECK(!reply[3]);

    uint32_t info[] = {mapping, 4, 0};
    expect_raw(connection, PROTOCOL_GET_MAPPING_INFO, info, 3, NULL, 0, reply, 8, data, sizeof(data),
               NT_SUCCESS, 96 + (uint32_t)(strlen(nt_path) * sizeof(uint16_t)));
    uint32_t shared_file = reply[3];
    CHECK(shared_file != 0);
    int image_fd = take_mapping_fd(connection, mapping);
    CHECK(!close(image_fd));

    uint32_t fd_request[] = {shared_file};
    uint32_t fd_reply[4];
    RAW(connection, WINE_BRIDGE_REQUEST_GET_HANDLE_FD, fd_request, fd_reply);
    CHECK(fd_reply[0] == 1 && fd_reply[2] == (FILE_SYSTEM_READ_DATA | FILE_SYSTEM_WRITE_DATA));
    int shared_fd = -1;
    CHECK(wine_bridge_take_fd(connection, shared_file, &shared_fd) == RUNTIME_STATUS_OK && shared_fd >= 0);
    char shared_bytes[16];
    CHECK(pread(shared_fd, shared_bytes, sizeof(shared_bytes), 0) == (ssize_t)sizeof(shared_bytes));
    CHECK(!memcmp(shared_bytes, "GAMEMAKER-SHARED", sizeof(shared_bytes)));
    CHECK(!close(shared_fd));

    raw_close(connection, shared_file);
    raw_close(connection, mapping);
}

static void test_wire_file_mapping(RuntimeContext *runtime, const TestGuest *guest, uint32_t flags,
                                   GuestMachine machine)
{
    bool image = (flags & MEMORY_SEC_IMAGE) != 0;
    bool pe32 = machine == GUEST_MACHINE_X86;
    WineBridgeConnection *connection = guest->connection;
    char host_path[] = "/tmp/carafe-wire-section-XXXXXX";
    int descriptor = mkstemp(host_path);
    CHECK(descriptor >= 0);
    if (image)
        write_mapping_pe(descriptor, machine);
    else
        CHECK(write(descriptor, "data", 4) == 4);
    CHECK(!close(descriptor));
    char nt_path[FILE_SYSTEM_PATH_CAPACITY];
    CHECK(file_system_host_to_nt(runtime, host_path, nt_path, sizeof(nt_path)) == FILE_SYSTEM_SUCCESS);
    uint32_t file = raw_open_file(connection, nt_path, FILE_SYSTEM_READ_DATA, FILE_SYSTEM_OPEN_NON_DIRECTORY);
    if (!image) {
        uint32_t invalid[] = {5, MEMORY_SEC_IMAGE, FILE_SYSTEM_READ_DATA, 0, 0, file, 0};
        uint32_t invalid_reply[2];
        expect_raw(connection, PROTOCOL_CREATE_MAPPING, invalid, 7, NULL, 0, invalid_reply, 2, NULL, 0,
                   UINT32_C(0xc000007b), 0);
    }
    uint32_t mapping = create_wire_mapping(connection, file, 5, flags, 0, NULL);
    raw_close(connection, file);
    CHECK(unlink(host_path) == 0);

    uint32_t info[] = {mapping, 4, 0};
    uint32_t reply[8];
    uint8_t data[512];
    uint16_t filename[128];
    WineBridgeBytes expected_name = path_data(nt_path, filename, 128);
    size_t version_size = image && pe32 ? 8 : 0;
    size_t expected_data = image ? 96 + version_size + expected_name.size : 0;
    expect_raw(connection, PROTOCOL_GET_MAPPING_INFO, info, 3, NULL, 0, reply, 8, data, sizeof(data),
               NT_SUCCESS, expected_data);
    CHECK(reply[0] == (image ? 0x2000u : 4u) && !reply[1]);
    CHECK(reply[2] == (MEMORY_SEC_FILE | (image ? MEMORY_SEC_IMAGE : 0)));
    CHECK(!reply[3] && reply[4] == (image ? expected_name.size : 0) &&
          reply[5] == version_size && reply[6] == expected_data);
    descriptor = take_mapping_fd(connection, mapping);
    char magic[4];
    CHECK(pread(descriptor, magic, sizeof(magic), 0) == (ssize_t)sizeof(magic));
    CHECK(!memcmp(magic, image ? "MZ\0\0" : "data", sizeof(magic)));
    CHECK(!close(descriptor));

    uint32_t base = 0x400000;
    if (image) {
        uint32_t expected[] = {
            pe32 ? 0x400000 : 0x40000000, pe32 ? 0 : 1, 0, 0,
            0x234000, pe32 ? 0 : 1, 0x12000, pe32 ? 0 : 1,
            0x1030, 0x2000, 0x1000, 0, 3, 0x00050002, 0x00030006, 0x01402022,
            0x04010000u | machine, 0, 0x200, 0x1000, 0x400, 0xbeef, 0, 0
        };
        CHECK(!memcmp(data, expected, sizeof(expected)));
        CHECK(!memcmp(data + sizeof(expected) + version_size, expected_name.data, expected_name.size));
        if (version_size) {
            CHECK(!memcmp(data + sizeof(expected), "abcde\0\0", version_size));
            expect_raw(connection, PROTOCOL_GET_MAPPING_INFO, info, 3, NULL, 0, reply, 8, data,
                       sizeof(expected) + version_size - 1, NT_SUCCESS, sizeof(expected));
            CHECK(!reply[4] && !reply[5] && reply[6] == expected_data);
            expect_raw(connection, PROTOCOL_GET_MAPPING_INFO, info, 3, NULL, 0, reply, 8, data,
                       sizeof(expected) + version_size, NT_SUCCESS, sizeof(expected) + version_size);
            CHECK(!reply[4] && reply[5] == version_size && reply[6] == expected_data);
            CHECK(!memcmp(data + sizeof(expected), "abcde\0\0", version_size));
        }
        uint32_t request[] = {mapping, pe32 ? base : 0x40000000, pe32 ? 0 : 1,
                              0x2000, 0, 0, 0, 0x1030, machine};
        if (pe32 && processes_guest_execution_mode(guest->process) == GUEST_EXECUTION_WOW64_X86) {
            request[2] = 1;
            expect_raw(connection, PROTOCOL_MAP_IMAGE_VIEW, request, 9, NULL, 0, NULL, 0, NULL, 0,
                       NT_INVALID_PARAMETER, 0);
            request[8] = GUEST_MACHINE_ARM64;
            expect_raw(connection, PROTOCOL_MAP_IMAGE_VIEW, request, 9, NULL, 0, NULL, 0, NULL, 0,
                       NT_INVALID_PARAMETER, 0);
            request[8] = machine;
            request[2] = 0;
        }
        expect_raw(connection, PROTOCOL_MAP_IMAGE_VIEW, request, 9, NULL, 0, NULL, 0, NULL, 0, NT_SUCCESS, 0);
        uint32_t address[2];
        const uint32_t section[] = {mapping};
        RAW(connection, PROTOCOL_GET_IMAGE_MAP_ADDRESS, section, address);
        CHECK(address[0] == request[1] && address[1] == request[2]);
    } else {
        map_wire_view(connection, mapping, base, 0x1000);
    }

    uint32_t view[] = {UINT32_MAX, image && !pe32 ? 0x40000000 : base, image && !pe32 ? 1 : 0};
    raw_close(connection, mapping);
    uint32_t filename_reply[2];
    expect_raw(connection, PROTOCOL_GET_MAPPING_FILENAME, view, 3, NULL, 0, filename_reply, 2, data, 2,
               UINT32_C(0x80000005), 0);
    CHECK(filename_reply[0] == expected_name.size);
    expect_raw(connection, PROTOCOL_GET_MAPPING_FILENAME, view, 3, NULL, 0, filename_reply, 2, data, sizeof(data),
               NT_SUCCESS, expected_name.size);
    CHECK(filename_reply[0] == expected_name.size && !memcmp(data, expected_name.data, expected_name.size));
    view[0] = 0;
    expect_raw(connection, PROTOCOL_UNMAP_VIEW, view, 3, NULL, 0, NULL, 0, NULL, 0, NT_SUCCESS, 0);
}

static void check_wire_read_only(MemoryView reader)
{
    int probe[2];
    CHECK(pipe(probe) == 0);
    CHECK(write(probe[1], "!", 1) == 1);
    CHECK(read(probe[0], (void *)(uintptr_t)reader.address, 1) == -1 && errno == EFAULT);
    CHECK(close(probe[0]) == 0 && close(probe[1]) == 0);
}

static void test_wire_file_mapping_coherence(RuntimeContext *runtime, const TestGuest *guest)
{
    enum { SECTION_QUERY = 1, SECTION_MAP_WRITE = 2, SECTION_MAP_READ = 4,
           SECTION_SIZE = 2 * MEMORY_PAGE_SIZE };
    static const char flushed[] = "file-backed section";
    static const char unmapped[] = "changed before unmap";
    WineBridgeConnection *connection = guest->connection;
    char host_path[] = "/tmp/carafe-wire-shared-XXXXXX";
    int file = mkstemp(host_path);
    CHECK(file >= 0);
    char nt_path[FILE_SYSTEM_PATH_CAPACITY];
    CHECK(file_system_host_to_nt(runtime, host_path, nt_path, sizeof(nt_path)) == FILE_SYSTEM_SUCCESS);
    const uint32_t access = FILE_SYSTEM_READ_DATA | FILE_SYSTEM_WRITE_DATA;
    uint32_t file_handle = raw_open_file(connection, nt_path, access, FILE_SYSTEM_OPEN_NON_DIRECTORY);
    uint32_t create[] = {SECTION_QUERY | SECTION_MAP_READ | SECTION_MAP_WRITE, MEMORY_SEC_COMMIT,
                         access, SECTION_SIZE, 0, file_handle, 0};
    uint32_t section[2];
    RAW(connection, PROTOCOL_CREATE_MAPPING, create, section);
    CHECK(section[0] && !section[1]);
    raw_close(connection, duplicate_same_object(connection, section[0]));
    raw_close(connection, file_handle);

    uint32_t info[] = {section[0], SECTION_MAP_WRITE, 0};
    uint32_t reply[8];
    RAW(connection, PROTOCOL_GET_MAPPING_INFO, info, reply);
    CHECK(reply[0] == SECTION_SIZE && reply[2] == MEMORY_SEC_FILE);
    int descriptor = take_mapping_fd(connection, section[0]);
    const uint32_t guest_pid = processes_guest_memory_pid(guest->process);
    GuestMemoryContext *context;
    OK(memory_context_get(runtime, guest_pid ? guest->process : NULL, &context));
    MemoryAllocationRequest request = {.size = SECTION_SIZE, .protection = MEMORY_PROTECTION_READ |
                                                                           MEMORY_PROTECTION_WRITE};
    MemoryView writer, reader;
    OK(memory_mapping_map_shared(context, descriptor, 0, &request, false, &writer));
    const uint32_t register_writer[] = {section[0], SECTION_MAP_WRITE, 0, (uint32_t)writer.address,
                                        (uint32_t)(writer.address >> 32), SECTION_SIZE, 0, 0, 0};
    expect_raw(connection, PROTOCOL_MAP_VIEW, register_writer, 9, NULL, 0, NULL, 0, NULL, 0, NT_SUCCESS, 0);
    info[1] = SECTION_MAP_READ;
    RAW(connection, PROTOCOL_GET_MAPPING_INFO, info, reply);
    int reader_descriptor = take_mapping_fd(connection, section[0]);
    request.protection = MEMORY_PROTECTION_READ;
    OK(memory_mapping_map_shared(context, reader_descriptor, 0, &request, false, &reader));
    const uint32_t register_reader[] = {section[0], SECTION_MAP_READ, 0, (uint32_t)reader.address,
                                        (uint32_t)(reader.address >> 32), SECTION_SIZE, 0, 0, 0};
    expect_raw(connection, PROTOCOL_MAP_VIEW, register_reader, 9, NULL, 0, NULL, 0, NULL, 0, NT_SUCCESS, 0);
    CHECK(close(descriptor) == 0 && close(reader_descriptor) == 0);
    raw_close(connection, section[0]);
    CHECK(unlink(host_path) == 0);

    char *writer_bytes = (void *)(uintptr_t)writer.address;
    const char *reader_bytes = (const void *)(uintptr_t)reader.address;
    memcpy(writer_bytes, flushed, sizeof(flushed));
    OK(memory_flush_owned_span(runtime, guest_pid, (MemoryView){writer.address, MEMORY_PAGE_SIZE}));
    CHECK(memcmp(reader_bytes, flushed, sizeof(flushed)) == 0);
    check_wire_read_only(reader);

    memcpy(writer_bytes, unmapped, sizeof(unmapped));
    const uint32_t unmap_writer[] = {0, (uint32_t)writer.address, (uint32_t)(writer.address >> 32)};
    expect_raw(connection, PROTOCOL_UNMAP_VIEW, unmap_writer, 3, NULL, 0, NULL, 0, NULL, 0, NT_SUCCESS, 0);
    OK(memory_release_owned_span(runtime, guest_pid, writer));
    CHECK(memcmp(reader_bytes, unmapped, sizeof(unmapped)) == 0);
    check_wire_read_only(reader);

    const uint32_t unmap_reader[] = {0, (uint32_t)reader.address, (uint32_t)(reader.address >> 32)};
    expect_raw(connection, PROTOCOL_UNMAP_VIEW, unmap_reader, 3, NULL, 0, NULL, 0, NULL, 0, NT_SUCCESS, 0);
    OK(memory_release_owned_span(runtime, guest_pid, reader));
    char persisted[sizeof(unmapped)];
    CHECK(pread(file, persisted, sizeof(persisted), 0) == (ssize_t)sizeof(persisted));
    CHECK(memcmp(persisted, unmapped, sizeof(persisted)) == 0 && close(file) == 0);
}

static void finish_wire_async_apc(WineBridgeConnection *connection, uint32_t cookie, uint32_t information)
{
    const uint32_t select[] = {2, 0, 0, 0, 0, 0, cookie};
    const uint32_t previous[10] = {2, NT_SUCCESS, information};
    const WineBridgeBytes data = {previous, sizeof(previous)};
    uint32_t output[2];
    expect_raw(connection, PROTOCOL_SELECT, select, 7, &data, 1, output, 2,
               NULL, 0, NT_TIMEOUT, 0);
    CHECK(output[0] == 0 && output[1] == 1);
}

static void test_wire_file_and_fd(RuntimeContext *runtime, const TestGuest *guest)
{
    WineBridgeConnection *connection = guest->connection;
    char directory[] = "/tmp/carafe-wire-XXXXXX";
    CHECK(mkdtemp(directory));
    char host_path[128];
    CHECK(snprintf(host_path, sizeof(host_path), "%s/asset.dat", directory) > 0);
    int descriptor = open(host_path, O_CREAT | O_EXCL | O_RDWR, 0600);
    CHECK(descriptor >= 0);
    const char payload[] = "wire file";
    CHECK(write(descriptor, payload, sizeof(payload)) == (ssize_t)sizeof(payload));

    const uint32_t create[] = {FILE_SYSTEM_READ_DATA, FILE_SYSTEM_SHARE_READ, FILE_SYSTEM_OPEN_EXISTING,
                               FILE_SYSTEM_OPEN_NON_DIRECTORY, 0};
    const uint32_t empty_attributes[4] = {0};
    const WineBridgeBytes create_data[] = {{empty_attributes, sizeof(empty_attributes)}, {host_path, strlen(host_path)}};
    uint32_t file[2];
    expect_raw(connection, PROTOCOL_CREATE_FILE, create, 5, create_data, 2, file, 2, NULL, 0, NT_SUCCESS, 0);
    CHECK(file[0]);

    uint32_t read[13] = {0};
    AsyncResult iosb = {0};
    wire_async_fields(read + 1, file[0], &iosb, 0);
    char received[sizeof(payload)] = {0};
    uint32_t read_result[2];
    expect_raw(connection, PROTOCOL_READ, read, 13, NULL, 0, read_result, 2, received, sizeof(received),
               NT_SUCCESS, sizeof(payload));
    CHECK(iosb.status == NT_SUCCESS && iosb.information == sizeof(payload) && !memcmp(received, payload, sizeof(payload)));

    DescriptorFixture fallback = {.process = guest->process, .original = descriptor};
    DescriptorFixture fast = fallback;
    OK(wine_bridge_set_fd_resolver(connection, resolve_wire_fd, &fast));
    WineBridgeConnection *other;
    OK(wine_bridge_connect(runtime, guest->object.id, GUEST_CURRENT_PROCESS_HANDLE, 0, &other));
    const uint32_t request_fd[] = {file[0]};
    uint32_t fd_metadata[4];
    RAW(connection, PROTOCOL_GET_FD, request_fd, fd_metadata);
    CHECK(fd_metadata[0] == WINE_BRIDGE_FD_FILE && fd_metadata[1] == 1 &&
          fd_metadata[2] == FILE_SYSTEM_READ_DATA && fd_metadata[3] == FILE_SYSTEM_OPEN_NON_DIRECTORY);
    uint32_t cookie;
    int transferred;
    CHECK(wine_bridge_server_receive_fd(other, &cookie, &transferred) == RUNTIME_STATUS_NOT_FOUND);
    OK(wine_bridge_server_receive_fd(connection, &cookie, &transferred));
    CHECK(cookie == file[0] && transferred == fast.transferred);
    CHECK(close(transferred) == 0);

    fast.defer = true;
    OK(wine_bridge_set_queued_fd_resolver(connection, resolve_wire_fd, &fallback));
    RAW(connection, PROTOCOL_GET_FD, request_fd, fd_metadata);
    OK(wine_bridge_server_receive_fd(connection, &cookie, &transferred));
    CHECK(cookie == file[0] && transferred == fallback.transferred);
    CHECK(close(transferred) == 0);
    OK(wine_bridge_set_fd_resolver(connection, NULL, NULL));
    OK(wine_bridge_set_queued_fd_resolver(connection, NULL, NULL));
    RAW(connection, PROTOCOL_GET_FD, request_fd, fd_metadata);
    OK(wine_bridge_server_receive_fd(connection, &cookie, &transferred));
    CHECK(cookie == file[0] && fd_metadata[0] == WINE_BRIDGE_FD_FILE &&
          fd_metadata[2] == FILE_SYSTEM_READ_DATA);
    CHECK(pread(transferred, received, sizeof(received), 0) == (ssize_t)sizeof(received));
    CHECK(!memcmp(received, payload, sizeof(payload)) && !close(transferred));

    OK(wine_bridge_server_send_fd(connection, descriptor));
    OK(wine_bridge_server_send_fd(connection, descriptor));
    CHECK(wine_bridge_server_take_client_fd(other, &transferred) == RUNTIME_STATUS_NOT_FOUND);
    OK(wine_bridge_server_take_client_fd(connection, &transferred));
    CHECK(transferred != descriptor && close(transferred) == 0);
    OK(wine_bridge_server_take_client_fd(connection, &transferred));
    CHECK(transferred != descriptor && close(transferred) == 0);
    OK(wine_bridge_server_queue_fd(other, descriptor, 11));
    OK(wine_bridge_server_queue_fd(other, descriptor, 12));
    OK(wine_bridge_server_receive_fd(other, &cookie, &transferred));
    CHECK(cookie == 11 && close(transferred) == 0);
    OK(wine_bridge_server_receive_fd(other, &cookie, &transferred));
    CHECK(cookie == 12 && close(transferred) == 0);
    OK(wine_bridge_disconnect(other));
    raw_close(connection, file[0]);

    char nt_path[FILE_SYSTEM_PATH_CAPACITY];
    CHECK(file_system_host_to_nt(runtime, directory, nt_path, sizeof(nt_path)) == FILE_SYSTEM_SUCCESS);
    uint32_t folder = raw_open_file(connection, nt_path, FILE_SYSTEM_READ_DATA, FILE_SYSTEM_OPEN_DIRECTORY);
    const uint32_t open_relative[] = {FILE_SYSTEM_READ_DATA, 0, folder, FILE_SYSTEM_SHARE_READ,
                                     FILE_SYSTEM_OPEN_NON_DIRECTORY, 0, 0};
    uint16_t relative_name[16];
    WineBridgeBytes relative_data = path_data("asset.dat", relative_name, 16);
    expect_raw(connection, PROTOCOL_OPEN_FILE, open_relative, 7, &relative_data, 1, file, 2, NULL, 0, NT_SUCCESS, 0);
    raw_close(connection, file[0]);
    uint8_t relative_attributes[64];
    relative_data = make_attributes(relative_attributes, sizeof(relative_attributes), folder, 0, "asset.dat");
    const uint32_t security_descriptor[] = {0x01000080, 0, 0, 0, 0};
    memmove(relative_attributes + sizeof(empty_attributes) + sizeof(security_descriptor),
            relative_attributes + sizeof(empty_attributes), relative_data.size - sizeof(empty_attributes));
    memcpy(relative_attributes + sizeof(empty_attributes), security_descriptor, sizeof(security_descriptor));
    uint32_t descriptor_size = sizeof(security_descriptor);
    memcpy(relative_attributes + 2 * sizeof(uint32_t), &descriptor_size, sizeof(descriptor_size));
    relative_data.size += descriptor_size;
    expect_raw(connection, PROTOCOL_CREATE_FILE, create, 5, &relative_data, 1, file, 2, NULL, 0, NT_SUCCESS, 0);
    raw_close(connection, file[0]);
    descriptor_size = (uint32_t)relative_data.size;
    memcpy(relative_attributes + 2 * sizeof(uint32_t), &descriptor_size, sizeof(descriptor_size));
    expect_raw(connection, PROTOCOL_CREATE_FILE, create, 5, &relative_data, 1, file, 2, NULL, 0,
               NT_INVALID_PARAMETER, 0);
    uint32_t unix_name_reply[2];
    char host_directory[FILE_SYSTEM_PATH_CAPACITY];
    expect_raw(connection, PROTOCOL_GET_FD, &folder, 1, NULL, 0, fd_metadata, 4, NULL, 0,
               UINT32_C(0xc00000cb), 0);
    expect_raw(connection, PROTOCOL_GET_UNIX_NAME, &folder, 1, NULL, 0, unix_name_reply, 2, NULL, 0,
               UINT32_C(0x80000005), 0);
    CHECK(unix_name_reply[0] == strlen(directory));
    expect_raw(connection, PROTOCOL_GET_UNIX_NAME, &folder, 1, NULL, 0, unix_name_reply, 2, host_directory,
               sizeof(host_directory), NT_SUCCESS, strlen(directory));
    CHECK(!memcmp(host_directory, directory, unix_name_reply[0]));
    const uint16_t mask[] = {'a', '*'};
    const WineBridgeBytes mask_data = {mask, sizeof(mask)};
    const uint32_t directory_request[] = {folder, 1, 0};
    uint32_t directory_reply[2];
    uint8_t entry[64] = {0};
    expect_raw(connection, PROTOCOL_DIRECTORY, directory_request, 3, &mask_data, 1, directory_reply, 2,
               entry, 1, NT_INFO_LENGTH_MISMATCH, 0);
    CHECK(directory_reply[0] == 18);
    const uint32_t directory_resume[] = {folder, 0, 0};
    expect_raw(connection, PROTOCOL_DIRECTORY, directory_resume, 3, &mask_data, 1, directory_reply, 2,
               entry, sizeof(entry), NT_SUCCESS, 24);
    const uint16_t filename[] = {'a', 's', 's', 'e', 't', '.', 'd', 'a', 't'};
    uint32_t name_size;
    memcpy(&name_size, entry, sizeof(name_size));
    CHECK(name_size == sizeof(filename) && !memcmp(entry + sizeof(name_size), filename, sizeof(filename)));
    expect_raw(connection, PROTOCOL_DIRECTORY, directory_request, 3, NULL, 0, directory_reply, 2,
               entry, sizeof(entry), NT_SUCCESS, 24);
    memcpy(&name_size, entry, sizeof(name_size));
    CHECK(name_size == sizeof(filename) && !memcmp(entry + sizeof(name_size), filename, sizeof(filename)));
    char source_path[FILE_SYSTEM_PATH_CAPACITY], renamed_host[128];
    CHECK(file_system_host_to_nt(runtime, host_path, source_path, sizeof(source_path)) == FILE_SYSTEM_SUCCESS);
    CHECK(snprintf(renamed_host, sizeof(renamed_host), "%s/renamed.dat", directory) > 0);
    uint32_t original = raw_open_file(connection, source_path, FILE_SYSTEM_DELETE_ACCESS | FILE_SYSTEM_WRITE_DATA,
                                      FILE_SYSTEM_OPEN_NON_DIRECTORY);
    uint32_t source = duplicate_same_object(connection, original);
    uint32_t range[] = {original, 0, 0, 5, 0, 0, 0}, lock_reply[2];
    RAW(connection, WIRE_LOCK_FILE, range, lock_reply);
    CHECK(!lock_reply[0] && !lock_reply[1]);
    raw_close(connection, original);
    range[0] = source;
    expect_raw(connection, WIRE_LOCK_FILE, range, 7, NULL, 0, lock_reply, 2, NULL, 0, FILE_SYSTEM_FILE_LOCK_CONFLICT, 0);
    range[6] = 1;
    expect_raw(connection, WIRE_LOCK_FILE, range, 7, NULL, 0, lock_reply, 2, NULL, 0, ASYNC_STATUS_PENDING, 0);
    expect_raw(connection, WIRE_UNLOCK_FILE, range, 5, NULL, 0, NULL, 0, NULL, 0, NT_SUCCESS, 0);
    expect_raw(connection, WIRE_UNLOCK_FILE, range, 5, NULL, 0, NULL, 0, NULL, 0, FILE_SYSTEM_RANGE_NOT_LOCKED, 0);
    const uint32_t eof[] = {source, 3, 0};
    expect_raw(connection, WIRE_SET_FD_EOF_INFO, eof, 3, NULL, 0, NULL, 0, NULL, 0, NT_SUCCESS, 0);
    CHECK(lseek(descriptor, 0, SEEK_END) == 3);
    uint16_t rename_buffer[FILE_SYSTEM_NAME_CAPACITY * 2];
    const WineBridgeBytes rename_data[] = {
        path_data("renamed.dat", rename_buffer, sizeof(rename_buffer) / sizeof(*rename_buffer)),
        {"renamed.dat", sizeof("renamed.dat") - 1}
    };
    const uint32_t rename[] = {source, folder, (uint32_t)rename_data[0].size, 0, 0};
    expect_raw(connection, PROTOCOL_SET_FILE_NAME, rename, 5, rename_data, 2, NULL, 0, NULL, 0, NT_SUCCESS, 0);
    CHECK(access(host_path, F_OK) == -1 && errno == ENOENT && access(renamed_host, F_OK) == 0);
    raw_close(connection, source);
    raw_close(connection, folder);
    CHECK(file_system_host_to_nt(runtime, renamed_host, source_path, sizeof(source_path)) == FILE_SYSTEM_SUCCESS);
    original = raw_open_file(connection, source_path, FILE_SYSTEM_DELETE_ACCESS,
                             FILE_SYSTEM_OPEN_NON_DIRECTORY | FILE_SYSTEM_OPEN_DELETE_ON_CLOSE);
    source = duplicate_same_object(connection, original);
    enum { DISPOSITION_POSIX = 2, DISPOSITION_ON_CLOSE = 8 };
    const uint32_t cancel_delete[] = {original, DISPOSITION_ON_CLOSE | DISPOSITION_POSIX, 0};
    expect_raw(connection, PROTOCOL_SET_FILE_DISPOSITION, cancel_delete, 3, NULL, 0, NULL, 0, NULL, 0, NT_SUCCESS, 0);
    raw_close(connection, original);
    const uint32_t keep_file[] = {source, DISPOSITION_POSIX, 0};
    expect_raw(connection, PROTOCOL_SET_FILE_DISPOSITION, keep_file, 3, NULL, 0, NULL, 0, NULL, 0, NT_SUCCESS, 0);
    raw_close(connection, source);
    CHECK(access(renamed_host, F_OK) == 0);
    folder = raw_open_file(connection, nt_path, FILE_SYSTEM_DELETE_ACCESS, FILE_SYSTEM_OPEN_DIRECTORY);
    enum { DISPOSITION_DELETE = 1 };
    const uint32_t disposition[] = {folder, DISPOSITION_DELETE, 0};
    expect_raw(connection, PROTOCOL_SET_FILE_DISPOSITION, disposition, 3, NULL, 0, NULL, 0, NULL, 0,
               FILE_SYSTEM_DIRECTORY_NOT_EMPTY, 0);
    CHECK(close(descriptor) == 0 && unlink(renamed_host) == 0);
    expect_raw(connection, PROTOCOL_SET_FILE_DISPOSITION, disposition, 3, NULL, 0, NULL, 0, NULL, 0, NT_SUCCESS, 0);
    CHECK(access(directory, F_OK) == 0);
    raw_close(connection, folder);
    CHECK(access(directory, F_OK) == -1 && errno == ENOENT);
}

typedef struct PipeWriterDelivery {
    sem_t ready;
    sem_t complete;
} PipeWriterDelivery;

static void deliver_pipe_writer_iosb(void *context, const AsyncOperation *operation, const AsyncResult *result)
{
    PipeWriterDelivery *writer = context;
    deliver_iosb(NULL, operation, result);
    CHECK(sem_post(&writer->complete) == 0);
}

static void wake_pipe_writer(void *context, const AsyncOperation *operation)
{
    PipeWriterDelivery *writer = context;
    wake_pipe_apc(&writer->ready, operation);
}

static void test_wire_pipe(RuntimeContext *runtime, const TestGuest *server, sem_t *ready)
{
    enum { WIRE_PIPE_CAPACITY = 16 };
    WineBridgeConnection *connection = server->connection;
    const char name[] = "\\Device\\NamedPipe\\protocol963";
    uint8_t attributes[128];
    uint32_t directory = open_object_directory(connection, 0, "\\Device\\NamedPipe", NT_SUCCESS);
    uint32_t directory_fd[4];
    expect_raw(connection, PROTOCOL_GET_FD, &directory, 1, NULL, 0, directory_fd, 4, NULL, 0,
               WIRE_STATUS_OBJECT_TYPE_MISMATCH, 0);
    WineBridgeBytes pipe_name = make_attributes(attributes, sizeof(attributes), directory, 0, "protocol963");
    const uint32_t create[] = {FILE_SYSTEM_READ_DATA, 0, FILE_SYSTEM_SHARE_WRITE, FILE_SYSTEM_OPEN_OR_CREATE,
                               1, 0, WIRE_PIPE_CAPACITY, 0, 0, 0, 0};
    uint32_t pipe[2];
    expect_raw(connection, PROTOCOL_CREATE_PIPE, create, 11, &pipe_name, 1, pipe, 2, NULL, 0, NT_SUCCESS, 0);
    raw_close(connection, duplicate_same_object(connection, pipe[0]));
    raw_close(connection, directory);
    CHECK(pipe[0] && pipe[1] == 1);
    const uint32_t pipe_fd_request[] = {pipe[0]};
    const uint32_t bad_device_type = UINT32_C(0xc00000cb);
    uint32_t pipe_fd_reply[4];
    expect_raw(connection, WINE_BRIDGE_REQUEST_GET_HANDLE_FD, pipe_fd_request, 1, NULL, 0,
               pipe_fd_reply, 4, NULL, 0, bad_device_type, 0);
    const uint32_t cancel[] = {pipe[0], 0, 0, 1, 0};
    uint32_t cancel_result[2];
    expect_raw(connection, PROTOCOL_CANCEL_ASYNC, cancel, 5, NULL, 0, cancel_result, 2,
               NULL, 0, NT_NOT_FOUND, 0);
    const uint32_t create_port[] = {3, 0, 0};
    uint32_t port[2];
    RAW(connection, PROTOCOL_CREATE_PORT, create_port, port);
    const uint32_t associate[] = {pipe[0], 0x12345678, 0x87654321, port[0], 0};
    expect_raw(connection, PROTOCOL_ASSOCIATE_PORT, associate, 5, NULL, 0, NULL, 0, NULL, 0, NT_SUCCESS, 0);

    uint32_t listen[11] = {NAMED_PIPE_FSCTL_LISTEN};
    AsyncResult iosb = {.status = ASYNC_STATUS_PENDING};
    wire_async_fields(listen + 1, pipe[0], &iosb, 0x1020);
    const uint32_t create_event[] = {PROTOCOL_MAX_EVENT_ACCESS, 1, 0};
    uint32_t event[2];
    RAW(connection, PROTOCOL_CREATE_EVENT, create_event, event);
    listen[2] = event[0];
    uint32_t output[2];
    expect_raw(connection, PROTOCOL_IOCTL, listen, 11, NULL, 0, output, 2, NULL, 0, ASYNC_STATUS_PENDING, 0);
    CHECK(iosb.status == ASYNC_STATUS_PENDING);
    PipeWriterDelivery writer;
    CHECK(sem_init(&writer.ready, 0, 0) == 0 && sem_init(&writer.complete, 0, 0) == 0);
    const AsyncDeliveryOps writer_delivery = {
        .write_iosb = deliver_pipe_writer_iosb, .wake_system_apc = wake_pipe_writer
    };
    TestGuest client = create_guest(runtime, server->object.id, GUEST_MACHINE_X64, &writer_delivery, &writer);
    uint32_t endpoint = raw_open_file(client.connection, name, FILE_SYSTEM_WRITE_DATA, 0);
    wait_for_async_notification(ready);
    const uint32_t dequeue[] = {port[0], 0, 0};
    uint32_t packet[8];
    RAW(connection, PROTOCOL_REMOVE_PACKET, dequeue, packet);
    CHECK(packet[0] == associate[1] && packet[1] == associate[2] && packet[2] == 0x1020 &&
          packet[6] == NT_SUCCESS && iosb.status == NT_SUCCESS);

    const char payload[] = "wire pipe";
    uint32_t operation[13] = {1};
    wire_async_fields(operation + 1, pipe[0], &iosb, 0x3040);
    const uint32_t callback_user = 0x4560;
    operation[5] = callback_user;
    operation[11] = sizeof(payload);
    expect_raw(connection, PROTOCOL_REGISTER_ASYNC, operation, 13, NULL, 0, NULL, 0,
               NULL, 0, ASYNC_STATUS_PENDING, 0);
    uint32_t write[13] = {0};
    wire_async_fields(write + 1, endpoint, NULL, 0);
    uint32_t write_reply[4];
    WineBridgeBytes data = {payload, sizeof(payload)};
    expect_raw(client.connection, PROTOCOL_WRITE, write, 13, &data, 1, write_reply, 4,
               NULL, 0, NT_SUCCESS, 0);
    CHECK(write_reply[2] == sizeof(payload));

    uint32_t peek[11] = {NAMED_PIPE_FSCTL_PEEK};
    wire_async_fields(peek + 1, pipe[0], NULL, 0);
    uint8_t peek_data[16 + sizeof(payload)] = {0};
    expect_raw(connection, PROTOCOL_IOCTL, peek, 11, NULL, 0, output, 2, peek_data, sizeof(peek_data),
               NT_SUCCESS, sizeof(peek_data));
    uint32_t peek_state[4];
    memcpy(peek_state, peek_data, sizeof(peek_state));
    CHECK(peek_state[0] == NAMED_PIPE_CONNECTED && peek_state[1] == sizeof(payload) &&
          !memcmp(peek_data + sizeof(peek_state), payload, sizeof(payload)));

    wait_for_async_notification(ready);
    uint32_t apc = take_wire_async_apc(connection, callback_user, (uintptr_t)&iosb, ASYNC_STATUS_ALERTED, 0);
    char received[sizeof(payload)];
    uint32_t read[13] = {0};
    wire_async_fields(read + 1, pipe[0], NULL, 0);
    enum { PROTOCOL_GET_ASYNC_RESULT = 134 };
    const uint32_t result_request[] = {0, callback_user, 0};
    expect_raw(connection, PROTOCOL_GET_ASYNC_RESULT, result_request, 3, NULL, 0, NULL, 0, received, sizeof(received),
               NT_SUCCESS, sizeof(received));
    CHECK(!memcmp(received, payload, sizeof(payload)));
    finish_wire_async_apc(connection, apc, sizeof(received));
    RAW(connection, PROTOCOL_REMOVE_PACKET, dequeue, packet);
    CHECK(packet[2] == 0x3040 && packet[4] == sizeof(payload) && packet[6] == NT_SUCCESS &&
          iosb.information == sizeof(payload));
    iosb = (AsyncResult){.status = ASYNC_STATUS_PENDING};
    expect_raw(connection, PROTOCOL_REGISTER_ASYNC, operation, 13, NULL, 0, NULL, 0,
               NULL, 0, ASYNC_STATUS_PENDING, 0);
    uint32_t cancel_queued[5] = {pipe[0], 0, 0, 1, 0};
    uint64_t iosb_address = (uintptr_t)&iosb;
    memcpy(cancel_queued + 1, &iosb_address, sizeof(iosb_address));
    RAW(connection, PROTOCOL_CANCEL_ASYNC, cancel_queued, cancel_result);
    RAW(connection, PROTOCOL_REMOVE_PACKET, dequeue, packet);
    CHECK(packet[6] == ASYNC_STATUS_CANCELLED && iosb.status == ASYNC_STATUS_CANCELLED);

    char larger[] = "abcdefghijklmnopqrstuvwxyz";
    const WineBridgeBytes larger_data = {larger, sizeof(larger)};
    AsyncResult write_iosb = {.status = ASYNC_STATUS_PENDING};
    wire_async_fields(write + 1, endpoint, &write_iosb, 0);
    write[5] = callback_user;
    expect_raw(client.connection, PROTOCOL_WRITE, write, 13, &larger_data, 1, write_reply, 4,
               NULL, 0, ASYNC_STATUS_PENDING, 0);
    CHECK(write_reply[2] == WIRE_PIPE_CAPACITY && write_iosb.status == ASYNC_STATUS_PENDING);
    char complete[sizeof(larger)] = {0};
    expect_raw(connection, PROTOCOL_READ, read, 13, NULL, 0, output, 2, complete, WIRE_PIPE_CAPACITY,
               NT_SUCCESS, WIRE_PIPE_CAPACITY);
    memset(larger, 0, sizeof(larger));
    wait_for_async_notification(&writer.ready);
    apc = take_wire_async_apc(client.connection, callback_user, 0, NT_SUCCESS, sizeof(larger));
    finish_wire_async_apc(client.connection, apc, sizeof(larger));
    wait_for_async_notification(&writer.complete);
    CHECK(write_iosb.status == NT_SUCCESS && write_iosb.information == sizeof(larger));
    expect_raw(connection, PROTOCOL_READ, read, 13, NULL, 0, output, 2, complete + WIRE_PIPE_CAPACITY,
               sizeof(complete) - WIRE_PIPE_CAPACITY, NT_SUCCESS, sizeof(complete) - WIRE_PIPE_CAPACITY);
    CHECK(!strcmp(complete, "abcdefghijklmnopqrstuvwxyz"));

    TestGuest recipient = create_guest(runtime, client.object.id, GUEST_MACHINE_X64, NULL, NULL);
    uint32_t inherited_cookies[] = {endpoint, endpoint};
    OK(wine_bridge_protocol_inherit_handles(client.process, recipient.process, inherited_cookies, 2));
    raw_close(client.connection, endpoint);
    memset(write, 0, sizeof(write));
    wire_async_fields(write + 1, endpoint, NULL, 0);
    expect_raw(recipient.connection, PROTOCOL_WRITE, write, 13, &data, 1, write_reply, 4,
               NULL, 0, NT_SUCCESS, 0);
    CHECK(write_reply[2] == sizeof(payload));
    expect_raw(connection, PROTOCOL_READ, read, 13, NULL, 0, output, 2, received, sizeof(received),
               NT_SUCCESS, sizeof(received));
    CHECK(!memcmp(received, payload, sizeof(payload)));
    raw_close(recipient.connection, endpoint);
    exit_child(runtime, &client, &recipient);
    OK(processes_handle_close(runtime, client.object.id, recipient.object.handle));

    exit_child(runtime, server, &client);
    CHECK(sem_destroy(&writer.complete) == 0 && sem_destroy(&writer.ready) == 0);
    OK(processes_handle_close(runtime, server->object.id, client.object.handle));
    raw_close(connection, pipe[0]);
    raw_close(connection, port[0]);
    raw_close(connection, event[0]);
}

static void test_wire_registry(RuntimeContext *runtime, const TestGuest *guest)
{
    RegistryStore *store;
    OK(registry_store_create(NULL, &store));
    OK(registry_bind_guest(runtime, guest->process, store));
    registry_store_release(store);

    WineBridgeConnection *connection = guest->connection;
    uint32_t sid_reply[2];
    uint8_t sid[28];
    const uint8_t expected_sid[] = {
        1, 5, 0, 0, 0, 0, 0, 5,
        21, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xe8, 0x03, 0, 0
    };
    const uint32_t process_token[] = {UINT32_C(0xfffffffc), 1, 0};
    const uint32_t effective_token[] = {UINT32_C(0xfffffffa), 1, 0};
    const uint32_t invalid_token[] = {UINT32_C(0xfffffffb), 1, 0};
    expect_raw(connection, PROTOCOL_GET_TOKEN_SID, process_token, 3, NULL, 0, sid_reply, 2, NULL, 0,
               NT_BUFFER_TOO_SMALL, 0);
    CHECK(sid_reply[0] == sizeof(sid));
    expect_raw(connection, PROTOCOL_GET_TOKEN_SID, effective_token, 3, NULL, 0, sid_reply, 2, sid, sizeof(sid),
               NT_SUCCESS, sizeof(sid));
    CHECK(sid_reply[0] == sizeof(sid) && !memcmp(sid, expected_sid, sizeof(sid)));
    expect_raw(connection, PROTOCOL_GET_TOKEN_SID, invalid_token, 3, NULL, 0, sid_reply, 2, sid, sizeof(sid),
               NT_INVALID_HANDLE, 0);

    const uint32_t open_process_token[] = {UINT32_C(0xffffffff), 8, 0, 0, 0};
    uint32_t open_token_reply[2];
    expect_raw(connection, PROTOCOL_OPEN_TOKEN, open_process_token, 5, NULL, 0, open_token_reply, 2, NULL, 0,
               NT_SUCCESS, 0);
    CHECK(open_token_reply[0] != 0);
    const uint32_t opened_token_sid[] = {open_token_reply[0], 1, 0};
    expect_raw(connection, PROTOCOL_GET_TOKEN_SID, opened_token_sid, 3, NULL, 0, sid_reply, 2, sid, sizeof(sid),
               NT_SUCCESS, sizeof(sid));
    CHECK(sid_reply[0] == sizeof(sid) && !memcmp(sid, expected_sid, sizeof(sid)));
    raw_close(connection, open_token_reply[0]);
    expect_raw(connection, PROTOCOL_GET_TOKEN_SID, opened_token_sid, 3, NULL, 0, sid_reply, 2, sid, sizeof(sid),
               NT_INVALID_HANDLE, 0);
    const uint32_t open_thread_token[] = {UINT32_C(0xfffffffe), 8, 0, 1, 0};
    expect_raw(connection, PROTOCOL_OPEN_TOKEN, open_thread_token, 5, NULL, 0, open_token_reply, 2, NULL, 0,
               UINT32_C(0xc000007c), 0);
    const uint32_t open_bad_token[] = {0x12345678, 8, 0, 0, 0};
    expect_raw(connection, PROTOCOL_OPEN_TOKEN, open_bad_token, 5, NULL, 0, open_token_reply, 2, NULL, 0,
               NT_INVALID_HANDLE, 0);

    uint8_t attributes[128];
    WineBridgeBytes key_name = make_attributes(attributes, sizeof(attributes), 0, 0, "\\Registry\\Machine\\Wire");
    const uint32_t create[] = {3, REGISTRY_KEY_VOLATILE, 0};
    uint32_t key[2];
    expect_raw(connection, PROTOCOL_CREATE_KEY, create, 3, &key_name, 1, key, 2, NULL, 0, NT_SUCCESS, 0);
    uint32_t duplicate_key = duplicate_same_object(connection, key[0]);
    raw_close(connection, key[0]);
    key[0] = duplicate_key;
    const uint16_t name[] = {'D', 'a', 't', 'a'};
    const uint32_t value = UINT32_C(0x87654321);
    WineBridgeBytes set_data[] = {{name, sizeof(name)}, {&value, sizeof(value)}};
    const uint32_t set[] = {key[0], REGISTRY_REG_DWORD, sizeof(name)};
    expect_raw(connection, PROTOCOL_SET_VALUE, set, 3, set_data, 2, NULL, 0, NULL, 0, NT_SUCCESS, 0);
    const uint32_t query[] = {key[0]};
    uint32_t reply[2];
    uint32_t result;
    expect_raw(connection, PROTOCOL_QUERY_VALUE, query, 1, set_data, 1, reply, 2, &result, sizeof(result),
               NT_SUCCESS, sizeof(result));
    CHECK(reply[0] == REGISTRY_REG_DWORD && reply[1] == sizeof(value) && result == value);
    uint8_t partial;
    expect_raw(connection, PROTOCOL_QUERY_VALUE, query, 1, set_data, 1, reply, 2, &partial, 1, NT_SUCCESS, 1);
    CHECK(reply[1] == sizeof(value) && partial == (value & 0xff));

    uint8_t relative_attributes[128];
    WineBridgeBytes child_name = make_attributes(relative_attributes, sizeof(relative_attributes), key[0], 0, "Child");
    uint32_t child[2];
    expect_raw(connection, PROTOCOL_CREATE_KEY, create, 3, &child_name, 1, child, 2, NULL, 0,
               NT_ACCESS_DENIED, 0);

    enum { MAXIMUM_ALLOWED = 0x02000000 };
    const uint32_t open_root[] = {0, MAXIMUM_ALLOWED, 0};
    uint16_t root_text[64];
    WineBridgeBytes root_name = path_data("\\Registry\\Machine\\Wire", root_text,
                                         sizeof(root_text) / sizeof(*root_text));
    uint32_t root[2];
    expect_raw(connection, PROTOCOL_OPEN_KEY, open_root, 3, &root_name, 1, root, 2, NULL, 0, NT_SUCCESS, 0);
    test_registry_parity(connection, root[0]);
    child_name = make_attributes(relative_attributes, sizeof(relative_attributes), root[0], 0, "Child");
    expect_raw(connection, PROTOCOL_CREATE_KEY, create, 3, &child_name, 1, child, 2, NULL, 0, NT_SUCCESS, 0);

    enum { KEY_BASIC = 0, KEY_FULL = 2, KEY_NAME = 3, VALUE_FULL = 1 };
    const uint32_t query_key[] = {root[0], UINT32_MAX, KEY_BASIC};
    uint32_t key_info[10];
    expect_raw(connection, PROTOCOL_ENUM_KEY, query_key, 3, NULL, 0, key_info, 10, NULL, 0, NT_SUCCESS, 0);
    CHECK(key_info[0] == 1 && key_info[3] == 1 && key_info[7] != 0 && key_info[8] == 8);

    const uint32_t enum_child[] = {root[0], 0, KEY_BASIC};
    const uint16_t expected_child[] = {'C', 'h', 'i', 'l', 'd'};
    uint16_t child_text[5];
    expect_raw(connection, PROTOCOL_ENUM_KEY, enum_child, 3, NULL, 0, key_info, 10, child_text,
               sizeof(child_text), NT_SUCCESS, sizeof(child_text));
    CHECK(key_info[8] == sizeof(child_text) && key_info[9] == sizeof(child_text));
    CHECK(!memcmp(child_text, expected_child, sizeof(child_text)));

    const uint32_t denied_child[] = {key[0], 0, KEY_BASIC};
    expect_raw(connection, PROTOCOL_ENUM_KEY, denied_child, 3, NULL, 0, key_info, 10, NULL, 0,
               NT_ACCESS_DENIED, 0);
    const uint32_t missing_child[] = {root[0], 1, KEY_BASIC};
    expect_raw(connection, PROTOCOL_ENUM_KEY, missing_child, 3, NULL, 0, key_info, 10, NULL, 0,
               WIRE_STATUS_NO_MORE_ENTRIES, 0);

    const uint32_t full_key[] = {root[0], UINT32_MAX, KEY_FULL};
    expect_raw(connection, PROTOCOL_ENUM_KEY, full_key, 3, NULL, 0, key_info, 10, NULL, 0, NT_SUCCESS, 0);
    CHECK(key_info[1] == sizeof(child_text) && key_info[4] == sizeof(name) && key_info[5] == sizeof(value));

    const uint32_t query_name[] = {root[0], UINT32_MAX, KEY_NAME};
    uint16_t absolute_name[64];
    expect_raw(connection, PROTOCOL_ENUM_KEY, query_name, 3, NULL, 0, key_info, 10, absolute_name,
               sizeof(absolute_name), NT_SUCCESS, root_name.size);
    CHECK(key_info[8] == root_name.size && key_info[9] == root_name.size);
    CHECK(!memcmp(absolute_name, root_name.data, root_name.size));

    const uint32_t enum_value[] = {root[0], 0, VALUE_FULL};
    uint32_t value_info[4];
    uint8_t value_data[sizeof(name) + sizeof(value)];
    expect_raw(connection, PROTOCOL_ENUM_VALUE, enum_value, 3, NULL, 0, value_info, 4, value_data,
               sizeof(value_data), NT_SUCCESS, sizeof(value_data));
    CHECK(value_info[0] == REGISTRY_REG_DWORD && value_info[1] == sizeof(value_data) && value_info[2] == sizeof(name));
    CHECK(!memcmp(value_data, name, sizeof(name)) && !memcmp(value_data + sizeof(name), &value, sizeof(value)));
    expect_raw(connection, PROTOCOL_ENUM_VALUE, enum_value, 3, NULL, 0, value_info, 4, value_data, 3,
               NT_SUCCESS, 3);
    CHECK(value_info[1] == sizeof(value_data) && value_info[2] == 3 && !memcmp(value_data, name, 3));

    raw_close(connection, child[0]);
    raw_close(connection, root[0]);
    raw_close(connection, key[0]);
}

static void test_wire_synchronous_pipe(const TestGuest *guest, sem_t *ready)
{
    enum { SYNCHRONOUS_NONALERT = 0x20, GET_ASYNC_RESULT = 134, SELECT_WAIT = 1 };
    const char name[] = "\\Device\\NamedPipe\\synchronous-read";
    WineBridgeConnection *connection = guest->connection;
    uint8_t attributes[128];
    WineBridgeBytes pipe_name = make_attributes(attributes, sizeof(attributes), 0, 0, name);
    const uint32_t create[] = {FILE_SYSTEM_READ_DATA, SYNCHRONOUS_NONALERT, FILE_SYSTEM_SHARE_WRITE,
                               FILE_SYSTEM_OPEN_OR_CREATE, 1, 0, 16, 0, 0, 0, 0};
    uint32_t pipe[2];
    expect_raw(connection, PROTOCOL_CREATE_PIPE, create, 11, &pipe_name, 1, pipe, 2, NULL, 0, NT_SUCCESS, 0);
    uint32_t writer = raw_open_file(connection, name, FILE_SYSTEM_WRITE_DATA, SYNCHRONOUS_NONALERT);
    const char payload[] = "framed plan";
    uint32_t read[13] = {0};
    AsyncResult iosb = {.status = ASYNC_STATUS_PENDING};
    wire_async_fields(read + 1, pipe[0], &iosb, 0);
    const uint32_t callback_user = 0x4560;
    read[5] = callback_user;
    char received[sizeof(payload)];
    uint32_t result[2];
    expect_raw(connection, PROTOCOL_READ, read, 13, NULL, 0, result, 2, received, sizeof(received),
               ASYNC_STATUS_PENDING, 0);
    CHECK(result[0] && result[1] == SYNCHRONOUS_NONALERT);
    const uint32_t wait_cookie = result[0];

    uint32_t write[13] = {0};
    wire_async_fields(write + 1, writer, NULL, 0);
    const WineBridgeBytes data = {payload, sizeof(payload)};
    uint32_t write_reply[4];
    expect_raw(connection, PROTOCOL_WRITE, write, 13, &data, 1, write_reply, 4, NULL, 0, NT_SUCCESS, 0);
    wait_for_async_notification(ready);
    uint32_t apc = take_wire_async_apc(connection, callback_user, (uintptr_t)&iosb, ASYNC_STATUS_ALERTED, 0);
    const uint32_t get_result[] = {0, callback_user, 0};
    expect_raw(connection, GET_ASYNC_RESULT, get_result, 3, NULL, 0, NULL, 0, received, sizeof(received),
               NT_SUCCESS, sizeof(received));
    CHECK(!memcmp(received, payload, sizeof(payload)));
    uint32_t select[] = {2, 0, 0, 0, 0, 8, apc};
    const int64_t completion_timeout_ticks = -INT64_C(10000000);
    memcpy(select + 3, &completion_timeout_ticks, sizeof(completion_timeout_ticks));
    const uint32_t previous[10] = {2, NT_SUCCESS, sizeof(received)};
    const uint32_t wait[] = {SELECT_WAIT, wait_cookie};
    const WineBridgeBytes select_data[] = {{previous, sizeof(previous)}, {wait, sizeof(wait)}};
    expect_raw(connection, PROTOCOL_SELECT, select, 7, select_data, 2, result, 2, NULL, 0, NT_SUCCESS, 0);
    CHECK(iosb.status == NT_SUCCESS && iosb.information == sizeof(received));
    expect_raw(connection, PROTOCOL_CLOSE, &wait_cookie, 1, NULL, 0, NULL, 0, NULL, 0, NT_INVALID_HANDLE, 0);
    raw_close(connection, writer);
    raw_close(connection, pipe[0]);
}

static void test_wire_completion_wait(RuntimeContext *runtime, const TestGuest *guest)
{
    WineBridgeConnection *connection = guest->connection;
    uint8_t attributes[96];
    WineBridgeBytes named = make_attributes(attributes, sizeof(attributes), 0, 0, "TestCompletionPort");
    const uint32_t create_named[] = {WIRE_SYNCHRONIZE | 3, 0, 0};
    uint32_t created[2], opened[2], removed_named[8];
    expect_raw(connection, WIRE_CREATE_COMPLETION, create_named, 3, &named, 1, created, 2, NULL, 0, NT_SUCCESS, 0);
    uint16_t name[32];
    WineBridgeBytes open_name = path_data("testcompletionport", name, 32);
    const uint32_t open_named[] = {WIRE_SYNCHRONIZE | 3, WIRE_OBJ_CASE_INSENSITIVE, 0};
    expect_raw(connection, WIRE_OPEN_COMPLETION, open_named, 3, &open_name, 1, opened, 2, NULL, 0, NT_SUCCESS, 0);
    raw_close(connection, duplicate_same_object(connection, opened[0]));
    const uint32_t equal[] = {created[0], opened[0], 0};
    expect_raw(connection, WIRE_COMPARE_OBJECTS, equal, 3, NULL, 0, NULL, 0, NULL, 0, NT_SUCCESS, 0);
    wait_wire_thread(guest, opened[0], NT_TIMEOUT);
    const uint32_t post_named[] = {created[0], 13, 0, 47, 0, 29, 0, 0, NT_SUCCESS};
    expect_raw(connection, WIRE_ADD_COMPLETION, post_named, 9, NULL, 0, NULL, 0, NULL, 0, NT_SUCCESS, 0);
    raw_close(connection, created[0]);
    wait_wire_thread(guest, opened[0], NT_SUCCESS);
    wait_wire_thread(guest, opened[0], NT_SUCCESS);
    const uint32_t remove_named[] = {opened[0], 0, 0};
    RAW(connection, WIRE_REMOVE_COMPLETION, remove_named, removed_named);
    CHECK(removed_named[0] == post_named[1]);
    wait_wire_thread(guest, opened[0], NT_TIMEOUT);
    raw_close(connection, opened[0]);
    expect_raw(connection, WIRE_OPEN_COMPLETION, open_named, 3, &open_name, 1, opened, 2, NULL, 0,
               WIRE_STATUS_OBJECT_NAME_NOT_FOUND, 0);
    const uint32_t create[] = {3, 0, 0};
    uint32_t port[2];
    RAW(connection, PROTOCOL_CREATE_PORT, create, port);
    const uint32_t dequeue[] = {port[0], 0, 0};
    uint32_t removed[8];
    expect_raw(connection, PROTOCOL_REMOVE_PACKET, dequeue, 3, NULL, 0, removed, 8, NULL, 0, ASYNC_STATUS_PENDING, 0);
    uint32_t wait_handle = removed[7];
    CHECK(wait_handle);
    expect_raw(connection, PROTOCOL_REMOVE_PACKET, dequeue, 3, NULL, 0, removed, 8, NULL, 0, ASYNC_STATUS_PENDING, 0);
    CHECK(removed[7] == wait_handle);

    uint32_t apc[10] = {0};
    const uint32_t select[] = {2, 0, 0, 0, 0, 8, 0};
    const uint32_t select_wait[] = {1, wait_handle};
    const WineBridgeBytes data[] = {{apc, sizeof(apc)}, {select_wait, sizeof(select_wait)}};
    uint32_t result[2];
    expect_raw(connection, PROTOCOL_SELECT, select, 7, data, 2, result, 2, NULL, 0, NT_TIMEOUT, 0);
    const uint32_t packet[] = {port[0], 13, 0, 47, 0, 29, 0, 0, ASYNC_STATUS_CANCELLED};
    expect_raw(connection, PROTOCOL_ADD_PACKET, packet, 9, NULL, 0, NULL, 0, NULL, 0, NT_SUCCESS, 0);
    expect_raw(connection, PROTOCOL_SELECT, select, 7, data, 2, result, 2, NULL, 0, NT_SUCCESS, 0);
    uint32_t consume[] = {0};
    RAW(connection, PROTOCOL_GET_THREAD_PACKET, consume, removed);
    CHECK(removed[0] == packet[1] && removed[2] == packet[3] && removed[4] == packet[5] && removed[6] == packet[8]);
    expect_raw(connection, PROTOCOL_GET_THREAD_PACKET, consume, 1, NULL, 0, removed, 8, NULL, 0, NT_INVALID_HANDLE, 0);
    raw_close(connection, wait_handle);

    WineBridgeConnection *transient;
    OK(wine_bridge_connect(runtime, guest->object.id, GUEST_CURRENT_PROCESS_HANDLE, guest->thread.id, &transient));
    CHECK(wine_bridge_take_bootstrap_descriptor(transient) == -1);
    int bootstrap = dup(STDERR_FILENO);
    CHECK(bootstrap >= 0);
    OK(wine_bridge_set_bootstrap_descriptor(transient, bootstrap));
    CHECK(wine_bridge_take_bootstrap_descriptor(transient) == bootstrap);
    CHECK(wine_bridge_take_bootstrap_descriptor(transient) == -1);
    OK(wine_bridge_set_bootstrap_descriptor(transient, bootstrap));
    expect_raw(transient, PROTOCOL_REMOVE_PACKET, dequeue, 3, NULL, 0, removed, 8, NULL, 0, ASYNC_STATUS_PENDING, 0);
    expect_raw(connection, PROTOCOL_ADD_PACKET, packet, 9, NULL, 0, NULL, 0, NULL, 0, NT_SUCCESS, 0);
    OK(wine_bridge_disconnect(transient));
    CHECK(fcntl(bootstrap, F_GETFD) == -1 && errno == EBADF);
    RAW(connection, PROTOCOL_REMOVE_PACKET, dequeue, removed);
    CHECK(removed[0] == packet[1] && removed[2] == packet[3] && removed[4] == packet[5] && removed[6] == packet[8]);

    expect_raw(connection, PROTOCOL_REMOVE_PACKET, dequeue, 3, NULL, 0, removed, 8, NULL, 0, ASYNC_STATUS_PENDING, 0);
    uint32_t closing_wait[] = {1, removed[7]};
    const WineBridgeBytes closing_data[] = {{apc, sizeof(apc)}, {closing_wait, sizeof(closing_wait)}};
    raw_close(connection, port[0]);
    expect_raw(connection, PROTOCOL_SELECT, select, 7, closing_data, 2, result, 2, NULL, 0, NT_SUCCESS, 0);
    expect_raw(connection, PROTOCOL_GET_THREAD_PACKET, consume, 1, NULL, 0, removed, 8, NULL, 0, NT_INVALID_HANDLE, 0);
    raw_close(connection, closing_wait[1]);
}

static void wait_for_timer_queue(WineBridgeConnection *connection, uint32_t queue_handle, uint32_t event)
{
    enum { SELECT_WAIT = 1 };
    const uint32_t previous_apc[10] = {0};
    uint32_t wait[] = {SELECT_WAIT, queue_handle, queue_handle};
    if (event)
        wait[1] = event;
    uint32_t size = (event ? 3 : 2) * sizeof(*wait);
    uint32_t select[] = {0, 0, 0, 0, 0, size, 0};
    const int64_t timeout = WIRE_INFINITE;
    memcpy(select + 3, &timeout, sizeof(timeout));
    const WineBridgeBytes data[] = {{previous_apc, sizeof(previous_apc)}, {wait, size}};
    uint32_t reply[2];
    expect_raw(connection, PROTOCOL_SELECT, select, 7, data, 2, reply, 2, NULL, 0, event ? 1 : NT_SUCCESS, 0);
}

static void test_wire_window_timers(WineBridgeConnection *connection, uint32_t window)
{
    enum { REMOVE = 1, QUEUE_SHIFT = 16, TIMER_RATE_MS = 15 };
    const uint32_t unused[] = {0};
    const uint32_t mask[] = {WINDOWING_QUEUE_TIMER, WINDOWING_QUEUE_TIMER, 0};
    const uint32_t create_event[] = {PROTOCOL_MAX_EVENT_ACCESS, 1, 0};
    uint32_t queue[2], event[2], bits[2];
    RAW(connection, WIRE_GET_MSG_QUEUE_HANDLE, unused, queue);
    RAW(connection, WIRE_SET_QUEUE_MASK, mask, bits);
    RAW(connection, PROTOCOL_CREATE_EVENT, create_event, event);
    uint32_t get[] = {REMOVE | (WINDOWING_QUEUE_TIMER << QUEUE_SHIFT), 0,
                      WINDOWING_WM_TIMER, WINDOWING_WM_TIMER, 0, 0, 0, 0, 0};
    uint32_t message[12];
    uint32_t set_window[] = {window, WINDOWING_WM_TIMER, TIMER_RATE_MS, 0x76543210, 0x12345678,
                             0x89abcdef, 0xfedcba98};
    uint32_t timer_id[2];
    RAW(connection, WIRE_SET_WIN_TIMER, set_window, timer_id);
    CHECK(!memcmp(timer_id, set_window + 3, sizeof(timer_id)));
    wait_for_timer_queue(connection, queue[0], 0);
    RAW(connection, WIRE_GET_MESSAGE, get, message);
    CHECK(message[0] == window && message[1] == WINDOWING_WM_TIMER);
    CHECK(!memcmp(message + 2, set_window + 3, 4 * sizeof(uint32_t)));

    set_window[1] = WINDOWING_WM_SYSTIMER;
    RAW(connection, WIRE_SET_WIN_TIMER, set_window, timer_id);
    uint32_t kill_window[] = {window, timer_id[0], timer_id[1], WINDOWING_WM_TIMER, 0};
    expect_raw(connection, WIRE_KILL_WIN_TIMER, kill_window, 5, NULL, 0, NULL, 0, NULL, 0, NT_SUCCESS, 0);
    expect_raw(connection, WIRE_KILL_WIN_TIMER, kill_window, 5, NULL, 0, NULL, 0, NULL, 0, NT_INVALID_PARAMETER, 0);
    wait_for_timer_queue(connection, queue[0], event[0]);
    expect_raw(connection, WIRE_GET_MESSAGE, get, 9, NULL, 0, message, 12, NULL, 0, ASYNC_STATUS_PENDING, 0);
    get[2] = get[3] = WINDOWING_WM_SYSTIMER;
    RAW(connection, WIRE_GET_MESSAGE, get, message);
    CHECK(message[0] == window && message[1] == WINDOWING_WM_SYSTIMER);
    CHECK(!memcmp(message + 2, set_window + 3, 4 * sizeof(uint32_t)));
    kill_window[3] = WINDOWING_WM_SYSTIMER;
    expect_raw(connection, WIRE_KILL_WIN_TIMER, kill_window, 5, NULL, 0, NULL, 0, NULL, 0, NT_SUCCESS, 0);

    const uint32_t set_thread[] = {0, WINDOWING_WM_TIMER, TIMER_RATE_MS, 0, 0, 0, 0};
    RAW(connection, WIRE_SET_QUEUE_MASK, mask, bits);
    RAW(connection, WIRE_SET_WIN_TIMER, set_thread, timer_id);
    CHECK(timer_id[0] != 0 && timer_id[1] == 0);
    wait_for_timer_queue(connection, queue[0], event[0]);
    get[2] = get[3] = WINDOWING_WM_TIMER;
    RAW(connection, WIRE_GET_MESSAGE, get, message);
    CHECK(!message[0] && message[1] == WINDOWING_WM_TIMER && !memcmp(message + 2, timer_id, sizeof(timer_id)));
    const uint32_t kill_thread[] = {0, timer_id[0], timer_id[1], WINDOWING_WM_TIMER, 0};
    expect_raw(connection, WIRE_KILL_WIN_TIMER, kill_thread, 5, NULL, 0, NULL, 0, NULL, 0, NT_SUCCESS, 0);
    expect_raw(connection, WIRE_GET_MESSAGE, get, 9, NULL, 0, message, 12, NULL, 0, ASYNC_STATUS_PENDING, 0);
    raw_close(connection, event[0]);
    raw_close(connection, queue[0]);
}

static void test_wire_send_message(RuntimeContext *runtime, const TestGuest *parent, const TestGuest *receiver,
                                   uint32_t desktop, uint32_t window)
{
    enum { SEND_MESSAGE = 119, GET_MESSAGE = 122, REPLY_MESSAGE = 123, GET_MESSAGE_REPLY = 125,
           MSG_OTHER_PROCESS = 5, WM_COPYDATA = 0x004a };
    GuestObjectHandle sender_thread;
    const GuestThreadCreateInfo thread = {.access = GUEST_THREAD_QUERY_LIMITED_ACCESS};
    OK(processes_guest_thread_create(runtime, receiver->object.id, receiver->object.id, &thread, &sender_thread));
    WineBridgeConnection *sender;
    OK(wine_bridge_connect(runtime, parent->object.id, receiver->object.handle, sender_thread.id, &sender));
    uint32_t scope[4];
    expect_raw(sender, PROTOCOL_SET_DESKTOP, &desktop, 1, NULL, 0, scope, 4, NULL, 0, NT_SUCCESS, 0);
    uint32_t send[] = {receiver->thread.id, MSG_OTHER_PROCESS, 0, window, WM_COPYDATA,
                      0x01234567, 0x87654321, 0x76543210, 0xfedcba98, UINT32_MAX, INT32_MAX};
    const char request_data[] = "marshaled WM_COPYDATA from a different thread";
    const WineBridgeBytes body = {request_data, sizeof(request_data)};
    expect_raw(sender, SEND_MESSAGE, send, 11, &body, 1, NULL, 0, NULL, 0, NT_SUCCESS, 0);

    enum { GET_REMOVE = 1, GET_QUEUE_SHIFT = 16 };
    const uint32_t get[] = {GET_REMOVE | (WINDOWING_QUEUE_SENT << GET_QUEUE_SHIFT), 0, 0, 0, 0, 0, 0, 0, 0};
    uint32_t message[12];
    char copy[sizeof(request_data)];
    expect_raw(receiver->connection, GET_MESSAGE, get, 9, NULL, 0, message, 12, copy, sizeof(copy) - 1,
               UINT32_C(0x80000005), 0);
    CHECK(message[10] == sizeof(request_data));
    expect_raw(receiver->connection, GET_MESSAGE, get, 9, NULL, 0, message, 12, copy, sizeof(copy),
               NT_SUCCESS, sizeof(copy));
    CHECK(message[0] == window && message[1] == WM_COPYDATA && message[6] == MSG_OTHER_PROCESS &&
          !memcmp(message + 2, send + 5, 4 * sizeof(uint32_t)) && !memcmp(copy, request_data, sizeof(copy)));

    const uint32_t reply[] = {0, 0x11223344, 0x55667788};
    const char reply_data[] = "reply bytes";
    const WineBridgeBytes payload = {reply_data, sizeof(reply_data)};
    expect_raw(receiver->connection, REPLY_MESSAGE, reply, 3, &payload, 1, NULL, 0, NULL, 0, NT_SUCCESS, 0);
    const uint32_t cancel = 1;
    uint32_t result[2];
    char returned[sizeof(reply_data)];
    expect_raw(sender, GET_MESSAGE_REPLY, &cancel, 1, NULL, 0, result, 2, returned, sizeof(returned),
               NT_SUCCESS, sizeof(returned));
    CHECK(!memcmp(result, reply + 1, sizeof(result)) && !memcmp(returned, reply_data, sizeof(returned)));
    const uint32_t remove[] = {1, 0, 0};
    expect_raw(receiver->connection, REPLY_MESSAGE, remove, 3, NULL, 0, NULL, 0, NULL, 0, NT_SUCCESS, 0);

    send[9] = 0;
    send[10] = 0;
    expect_raw(sender, SEND_MESSAGE, send, 11, &body, 1, NULL, 0, NULL, 0, NT_SUCCESS, 0);
    expect_raw(sender, GET_MESSAGE_REPLY, &cancel, 1, NULL, 0, result, 2, NULL, 0, UINT32_C(0x102), 0);
    expect_raw(receiver->connection, GET_MESSAGE, get, 9, NULL, 0, message, 12, copy, sizeof(copy),
               ASYNC_STATUS_PENDING, 0);
    enum { MSG_NOTIFY = 2, MSG_CALLBACK = 3, MSG_CALLBACK_RESULT = 4, MSG_POSTED = 6 };
    send[1] = MSG_NOTIFY;
    expect_raw(sender, SEND_MESSAGE, send, 11, &body, 1, NULL, 0, NULL, 0, NT_SUCCESS, 0);
    expect_raw(receiver->connection, GET_MESSAGE, get, 9, NULL, 0, message, 12, copy, sizeof(copy),
               NT_SUCCESS, sizeof(copy));
    CHECK(message[6] == MSG_NOTIFY && !memcmp(copy, request_data, sizeof(copy)));
    expect_raw(sender, GET_MESSAGE_REPLY, &cancel, 1, NULL, 0, result, 2, NULL, 0, NT_INVALID_HANDLE, 0);
    send[1] = MSG_CALLBACK;
    const uint64_t callback[3] = {UINT64_C(0x1234567887654321), 17, 0};
    const WineBridgeBytes callback_data = {callback, sizeof(callback)};
    expect_raw(sender, SEND_MESSAGE, send, 11, &callback_data, 1, NULL, 0, NULL, 0, NT_SUCCESS, 0);
    expect_raw(receiver->connection, GET_MESSAGE, get, 9, NULL, 0, message, 12, NULL, 0, NT_SUCCESS, 0);
    CHECK(message[6] == MSG_CALLBACK);
    const uint32_t callback_reply[] = {1, 21, 0};
    expect_raw(receiver->connection, REPLY_MESSAGE, callback_reply, 3, NULL, 0, NULL, 0, NULL, 0, NT_SUCCESS, 0);
    uint64_t returned_callback[3];
    expect_raw(sender, GET_MESSAGE, get, 9, NULL, 0, message, 12, returned_callback, sizeof(returned_callback),
               NT_SUCCESS, sizeof(returned_callback));
    CHECK(message[6] == MSG_CALLBACK_RESULT && message[0] == window && message[1] == WM_COPYDATA);
    CHECK(returned_callback[0] == callback[0] && returned_callback[1] == callback[1] && returned_callback[2] == 21);
    send[1] = MSG_POSTED;
    expect_raw(sender, SEND_MESSAGE, send, 11, &body, 1, NULL, 0, NULL, 0, NT_SUCCESS, 0);
    const uint32_t get_posted[] = {GET_REMOVE | (WINDOWING_QUEUE_POSTED << GET_QUEUE_SHIFT), window,
        WM_COPYDATA, WM_COPYDATA, 0, 0, 0, 0, 0};
    expect_raw(receiver->connection, GET_MESSAGE, get_posted, 9, NULL, 0, message, 12, NULL, 0, NT_SUCCESS, 0);
    CHECK(message[6] == MSG_POSTED && message[1] == WM_COPYDATA);
    OK(wine_bridge_disconnect(sender));
    OK(processes_guest_thread_exit(runtime, sender_thread.id, 0));
}

static int32_t wire_queue_hook_count(const unsigned char *session_bytes, uint64_t queue_offset, int32_t id)
{
    enum { SHARED_OBJECT_PAYLOAD = 16, QUEUE_HOOK_COUNTS = 28, FIRST_HOOK_ID = -1 };
    int32_t count;
    memcpy(&count, session_bytes + queue_offset + SHARED_OBJECT_PAYLOAD + QUEUE_HOOK_COUNTS +
           (size_t)(id - FIRST_HOOK_ID) * sizeof(count), sizeof(count));
    return count;
}

static void test_wire_window_hooks(const TestGuest *guest, const unsigned char *session_bytes, size_t session_size)
{
    enum { GET_MSG_QUEUE = 114, SET_HOOK = 199, REMOVE_HOOK, START_HOOK_CHAIN, FINISH_HOOK_CHAIN, GET_HOOK_INFO };
    enum { CBT = 5, SHARED_QUEUE_BYTES = 112 };
    WineBridgeConnection *connection = guest->connection;
    const uint16_t module[] = {'u', 'i', '.', 'd', 'l', 'l'};
    WineBridgeBytes module_name = {module, sizeof(module)};
    const uint32_t local[] = {CBT, guest->object.id, guest->thread.id, 0, 0, 0x1234, 0, 0, 1};
    const uint32_t global[] = {CBT, guest->object.id, 0, 0, 0, 0x5678, 0, 0, 0};
    uint32_t local_hook[2], global_hook[2], first[6], next[8];
    expect_raw(connection, SET_HOOK, local, 9, &module_name, 1, local_hook, 2, NULL, 0, NT_SUCCESS, 0);
    uint32_t queue_reply[4];
    const uint32_t queue_request[] = {0};
    RAW(connection, GET_MSG_QUEUE, queue_request, queue_reply);
    WindowingDesktopLocator locator;
    memcpy(&locator, queue_reply, sizeof(locator));
    CHECK(locator.id && locator.offset <= session_size && session_size - locator.offset >= SHARED_QUEUE_BYTES);
    CHECK(wire_queue_hook_count(session_bytes, locator.offset, CBT) == 1);
    RAW(connection, SET_HOOK, global, global_hook);
    CHECK(local_hook[0] && global_hook[0] && local_hook[0] != global_hook[0]);
    CHECK(wire_queue_hook_count(session_bytes, locator.offset, CBT) == 2);
    const uint32_t start[] = {CBT, 0, 0, 0, 0};
    uint16_t module_reply[sizeof(module) / sizeof(*module)];
    expect_raw(connection, START_HOOK_CHAIN, start, 5, NULL, 0, first, 6, module_reply, sizeof(module_reply),
               NT_SUCCESS, sizeof(module_reply));
    CHECK(first[0] == local_hook[0] && !first[1] && !first[2] && first[3] == 1 && first[4] == 0x1234);
    CHECK(!memcmp(module, module_reply, sizeof(module)));
    const uint32_t remove[] = {local_hook[0], 0, 0, CBT, 0};
    expect_raw(connection, REMOVE_HOOK, remove, 5, NULL, 0, NULL, 0, NULL, 0, NT_SUCCESS, 0);
    CHECK(wire_queue_hook_count(session_bytes, locator.offset, CBT) == 1);
    const uint32_t successor[] = {local_hook[0], 1, 0, 0, 0, 0, 0};
    RAW(connection, GET_HOOK_INFO, successor, next);
    CHECK(next[0] == global_hook[0] && next[1] == CBT && next[4] == 0x5678 && !next[6]);
    expect_raw(connection, FINISH_HOOK_CHAIN, start, 1, NULL, 0, NULL, 0, NULL, 0, NT_SUCCESS, 0);
    expect_raw(connection, GET_HOOK_INFO, successor, 7, NULL, 0, next, 8, NULL, 0, NT_INVALID_HANDLE, 0);
    const uint32_t remove_global[] = {global_hook[0], 0, 0, CBT, 0};
    expect_raw(connection, REMOVE_HOOK, remove_global, 5, NULL, 0, NULL, 0, NULL, 0, NT_SUCCESS, 0);
    CHECK(wire_queue_hook_count(session_bytes, locator.offset, CBT) == 0);
    RAW(connection, START_HOOK_CHAIN, start, first);
    CHECK(!first[0] && !first[4]);
}

static void check_key_serials(const uint8_t *session, uint64_t desktop_offset, uint64_t input_offset)
{
    enum { PAYLOAD_OFFSET = 16, DESKTOP_KEY_SERIAL = 296, INPUT_KEY_SERIAL = 312 };
    uint64_t desktop_serial, input_serial;
    memcpy(&desktop_serial, session + desktop_offset + PAYLOAD_OFFSET + DESKTOP_KEY_SERIAL, sizeof(desktop_serial));
    memcpy(&input_serial, session + input_offset + PAYLOAD_OFFSET + INPUT_KEY_SERIAL, sizeof(input_serial));
    CHECK(desktop_serial && desktop_serial == input_serial);
}

static void test_wire_window_fnid(WineBridgeConnection *connection, const uint8_t *shared_window, uint32_t window)
{
    enum { CONTROL_ATOM = 42, CONTROL_FNID = 0x8002, FUNCTION_OFFSET = 20, PRIVATE_SIZE_OFFSET = 40 };
    const uint32_t create_control[] = {CONTROL_ATOM, CONTROL_FNID, 0, 0, 0, 0, 0};
    const WindowingClassInfo control = {.window_extra = sizeof(uint32_t)};
    const WineBridgeBytes control_data = {&control, sizeof(control)};
    uint32_t class_reply[6];
    expect_raw(connection, WIRE_CREATE_CLASS, create_control, 7, &control_data, 1, class_reply, 6,
               NULL, 0, NT_SUCCESS, 0);
    uint32_t request[] = {window, CONTROL_ATOM, 0};
    expect_raw(connection, WIRE_SET_WINDOW_FNID, request, 3, NULL, 0, NULL, 0, NULL, 0, NT_SUCCESS, 0);
    uint32_t function_id, private_size;
    memcpy(&function_id, shared_window + FUNCTION_OFFSET, sizeof(function_id));
    memcpy(&private_size, shared_window + PRIVATE_SIZE_OFFSET, sizeof(private_size));
    CHECK(function_id == CONTROL_FNID && private_size == sizeof(uint32_t));
    request[1] = 41;
    expect_raw(connection, WIRE_SET_WINDOW_FNID, request, 3, NULL, 0, NULL, 0, NULL, 0, NT_INVALID_PARAMETER, 0);
    request[1] = 0;
    expect_raw(connection, WIRE_SET_WINDOW_FNID, request, 3, NULL, 0, NULL, 0, NULL, 0, NT_INVALID_HANDLE, 0);
}

static void test_wire_key_state(WineBridgeConnection *connection)
{
    enum { VK_LBUTTON = 1, KEY_DOWN = 0x80, KEY_PRESSED_SINCE = 0x40 };
    const uint32_t sync_key[] = {0, VK_LBUTTON, 0}, async_key[] = {1, VK_LBUTTON, 0};
    uint32_t key_reply[2];
    RAW(connection, WIRE_GET_KEY_STATE, sync_key, key_reply);
    CHECK(key_reply[0] & KEY_DOWN);
    RAW(connection, WIRE_GET_KEY_STATE, async_key, key_reply);
    CHECK((key_reply[0] & (KEY_DOWN | KEY_PRESSED_SINCE)) == (KEY_DOWN | KEY_PRESSED_SINCE));
    RAW(connection, WIRE_GET_KEY_STATE, async_key, key_reply);
    CHECK((key_reply[0] & (KEY_DOWN | KEY_PRESSED_SINCE)) == KEY_DOWN);

    uint8_t keys[] = {0, 0};
    const WineBridgeBytes data = {keys, sizeof(keys)};
    expect_raw(connection, WIRE_SET_KEY_STATE, sync_key, 1, &data, 1, NULL, 0, NULL, 0, NT_SUCCESS, 0);
    RAW(connection, WIRE_GET_KEY_STATE, sync_key, key_reply);
    CHECK(!key_reply[0]);
    RAW(connection, WIRE_GET_KEY_STATE, async_key, key_reply);
    CHECK(key_reply[0] & KEY_DOWN);
    keys[VK_LBUTTON] = KEY_PRESSED_SINCE;
    expect_raw(connection, WIRE_SET_KEY_STATE, async_key, 1, &data, 1, NULL, 0, NULL, 0, NT_SUCCESS, 0);
    RAW(connection, WIRE_GET_KEY_STATE, async_key, key_reply);
    CHECK(key_reply[0] == KEY_PRESSED_SINCE);
    RAW(connection, WIRE_GET_KEY_STATE, async_key, key_reply);
    CHECK(!key_reply[0]);
}

static void test_wire_raw_mouse_keyboard(WineBridgeConnection *connection, uint32_t window)
{
    enum { MOUSE_USAGE = 0x00010002, KEYBOARD_USAGE = 0x00010006, NO_LEGACY = 0x30,
           MOUSE_REPORT_SIZE = 24, KEYBOARD_REPORT_SIZE = 16, RAW_HEADER_SIZE = 24 };
    const WireRawInputRegistration registrations[] = {
        {.usage = MOUSE_USAGE, .flags = NO_LEGACY, .target = window},
        {.usage = KEYBOARD_USAGE, .flags = NO_LEGACY, .target = window}
    };
    const uint32_t registration[] = {0};
    const WineBridgeBytes data = {registrations, sizeof(registrations)};
    expect_raw(connection, WIRE_UPDATE_RAWINPUT_DEVICES, registration, 1, &data, 1, NULL, 0, NULL, 0, NT_SUCCESS, 0);

    const uint32_t down[] = {0, 0, 81, 93, 0, 0x8003, 0, 0, 0, 0, 0, 0, 0};
    uint32_t position[6];
    RAW(connection, WIRE_SEND_HARDWARE_MESSAGE, down, position);
    CHECK(position[1] == position[3] && position[2] == position[4]);
    const uint32_t get_raw[] = {1, window, WINDOWING_WM_INPUT, WINDOWING_WM_INPUT, 0, 0, 0, 0, 0};
    uint32_t message[12];
    struct {
        WireHardwareMessageData hardware;
        uint32_t report[MOUSE_REPORT_SIZE / sizeof(uint32_t)];
    } mouse;
    expect_raw(connection, WIRE_GET_MESSAGE, get_raw, 9, NULL, 0, message, 12, &mouse,
               sizeof(mouse), NT_SUCCESS, sizeof(mouse));
    CHECK(message[0] == window && message[1] == WINDOWING_WM_INPUT && message[6] == 7);
    CHECK(mouse.hardware.raw_input[0] == 0 && mouse.hardware.raw_input[1] == 1 &&
          mouse.hardware.raw_input[3] == MOUSE_USAGE);
    CHECK(mouse.report[1] == 1 && !mouse.report[3] && !mouse.report[4]);

    const uint32_t drag[] = {0, 0, 88, 88, 0, 0x8001, 0, 0, 0, 1, 0, 0, 0};
    const int32_t raw_point[] = {7, -5};
    const WineBridgeBytes raw_motion = {raw_point, sizeof(raw_point)};
    expect_raw(connection, WIRE_SEND_HARDWARE_MESSAGE, drag, 13, &raw_motion, 1, position, 6, NULL, 0, NT_SUCCESS, 0);
    const uint32_t get_buffer[] = {RAW_HEADER_SIZE, 1, 0};
    uint32_t buffer_reply[4], buffered[(RAW_HEADER_SIZE + MOUSE_REPORT_SIZE) / sizeof(uint32_t)];
    expect_raw(connection, WIRE_GET_RAWINPUT_BUFFER, get_buffer, 3, NULL, 0, buffer_reply, 4,
               buffered, sizeof(buffered), NT_SUCCESS, sizeof(buffered));
    CHECK(buffer_reply[2] == 1 && buffered[0] == 0 && buffered[1] == sizeof(buffered));
    CHECK(buffered[9] == 7 && (int32_t)buffered[10] == -5);

    const uint32_t key[] = {0, 1, 0x001e0041, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    RAW(connection, WIRE_SEND_HARDWARE_MESSAGE, key, position);
    struct {
        WireHardwareMessageData hardware;
        uint32_t report[KEYBOARD_REPORT_SIZE / sizeof(uint32_t)];
    } keyboard;
    expect_raw(connection, WIRE_GET_MESSAGE, get_raw, 9, NULL, 0, message, 12, &keyboard,
               sizeof(keyboard), NT_SUCCESS, sizeof(keyboard));
    CHECK(message[0] == window && message[1] == WINDOWING_WM_INPUT);
    CHECK(keyboard.hardware.raw_input[0] == 1 && keyboard.hardware.raw_input[1] == 2 &&
          keyboard.hardware.raw_input[3] == KEYBOARD_USAGE);
    CHECK(keyboard.report[0] == 0x1e && keyboard.report[1] == 0x00410000 && keyboard.report[2] == WINDOWING_WM_KEYDOWN);
    const uint32_t get_input[] = {1, window, WINDOWING_WM_INPUT, WINDOWING_WM_MOUSEHWHEEL, 0, 0, 0, 0, 0};
    expect_raw(connection, WIRE_GET_MESSAGE, get_input, 9, NULL, 0, message, 12, NULL, 0, WIRE_STATUS_PENDING, 0);

    const WireRawInputRegistration touch_mouse = {.usage = MOUSE_USAGE, .target = window};
    const WineBridgeBytes touch_registration = {&touch_mouse, sizeof(touch_mouse)};
    expect_raw(connection, WIRE_UPDATE_RAWINPUT_DEVICES, registration, 1, &touch_registration, 1,
               NULL, 0, NULL, 0, NT_SUCCESS, 0);
    const uint32_t up[] = {window, 0, 0, 0, 0, WINDOWING_MOUSE_LEFT_UP, 0, 0, 0, 0, 0, 0, 0};
    RAW(connection, WIRE_SEND_HARDWARE_MESSAGE, down, position);
    RAW(connection, WIRE_SEND_HARDWARE_MESSAGE, up, position);
    const uint32_t expected[] = {WINDOWING_WM_INPUT, WINDOWING_WM_MOUSEMOVE, WINDOWING_WM_LEFT_DOWN,
                                 WINDOWING_WM_INPUT, WINDOWING_WM_LEFT_UP};
    for (size_t index = 0; index < sizeof(expected) / sizeof(*expected); ++index) {
        size_t size = expected[index] == WINDOWING_WM_INPUT ? sizeof(mouse) : sizeof(mouse.hardware);
        expect_raw(connection, WIRE_GET_MESSAGE, get_input, 9, NULL, 0, message, 12, &mouse, sizeof(mouse),
                   NT_SUCCESS, size);
        CHECK(message[0] == window && message[1] == expected[index] && mouse.hardware.id);
        if (expected[index] != WINDOWING_WM_INPUT)
            expect_raw(connection, WIRE_ACCEPT_HARDWARE_MESSAGE, &mouse.hardware.id, 1,
                       NULL, 0, NULL, 0, NULL, 0, NT_SUCCESS, 0);
    }
    expect_raw(connection, WIRE_GET_MESSAGE, get_input, 9, NULL, 0, message, 12, NULL, 0, WIRE_STATUS_PENDING, 0);
    expect_raw(connection, WIRE_UPDATE_RAWINPUT_DEVICES, registration, 1, NULL, 0, NULL, 0, NULL, 0, NT_SUCCESS, 0);
}

static void test_wire_user(RuntimeContext *runtime, const TestGuest *parent)
{
    TestGuest guest = create_guest(runtime, parent->object.id, GUEST_MACHINE_ARM64, NULL, NULL);
    WineBridgeConnection *connection = guest.connection;
    uint64_t first_luid = allocate_wire_luid(parent->connection);
    CHECK(first_luid && allocate_wire_luid(connection) == first_luid + 1);
    test_wire_atoms(parent->connection, connection);
    uint8_t attributes[128];
    WineBridgeBytes name = make_attributes(attributes, sizeof(attributes), 0, 0, "WireStation");
    const uint32_t create_scope[] = {1, 0, 0};
    uint32_t station[2];
    expect_raw(connection, PROTOCOL_CREATE_STATION, create_scope, 3, &name, 1, station, 2, NULL, 0, NT_SUCCESS, 0);
    raw_close(connection, duplicate_same_object(connection, station[0]));
    expect_raw(connection, PROTOCOL_SET_STATION, station, 1, NULL, 0, NULL, 0, NULL, 0, NT_SUCCESS, 0);
    name = make_attributes(attributes, sizeof(attributes), station[0], 0, "WireDesktop");
    uint32_t desktop[2];
    expect_raw(connection, PROTOCOL_CREATE_DESKTOP, create_scope, 3, &name, 1, desktop, 2, NULL, 0, NT_SUCCESS, 0);
    raw_close(connection, duplicate_same_object(connection, desktop[0]));
    uint32_t desktop_result[4];
    CHECK(wine_bridge_current_process() == parent->process);
    OK(wine_bridge_bind_current_connection(connection));
    CHECK(wine_bridge_current_process() == guest.process);
    expect_raw(connection, PROTOCOL_SET_DESKTOP, desktop, 1, NULL, 0, desktop_result, 4, NULL, 0, NT_SUCCESS, 0);
    uint64_t locator[2];
    memcpy(locator, desktop_result, sizeof(locator));
    CHECK(locator[0] && locator[1]);
    const uint32_t thread[] = {guest.thread.id};
    uint32_t get_desktop[6];
    RAW(connection, PROTOCOL_GET_DESKTOP, thread, get_desktop);
    CHECK(!memcmp(desktop_result, get_desktop, sizeof(desktop_result)) && get_desktop[4] == desktop[0]);

    const WindowingMonitor monitor = {.raw = {0, 0, 1280, 720}, .virtual_bounds = {0, 0, 1280, 720},
                                       .flags = 1, .dpi = {96, 1}, .raw_dpi = {96, 1}};
    WineBridgeBytes topology = {&monitor, sizeof(monitor)};
    const uint32_t unchanged = 0, refresh = 1;
    uint32_t revision[2];
    expect_raw(connection, PROTOCOL_SET_MONITORS, &unchanged, 1, &topology, 1, revision, 2, NULL, 0, NT_SUCCESS, 0);
    CHECK(revision[0] == 1 && !revision[1]);
    expect_raw(connection, PROTOCOL_SET_MONITORS, &unchanged, 1, &topology, 1, revision, 2, NULL, 0, NT_SUCCESS, 0);
    CHECK(revision[0] == 1);
    expect_raw(connection, PROTOCOL_SET_MONITORS, &refresh, 1, &topology, 1, revision, 2, NULL, 0, NT_SUCCESS, 0);
    CHECK(revision[0] == 2);

    uint32_t create_window[13] = {0};
    WindowingClassInfo class_info = {.instance = 17, .procedure = UINT64_C(0x1234567887654321)};
    const uint32_t create_class[] = {41, 0, 0, 88, 0, 0, 0};
    const uint32_t create_desktop_class[] = {0x8001, 0, 0, 0, 0, 0, 0};
    WineBridgeBytes class_data = {&class_info, sizeof(class_info)};
    uint32_t class_reply[6];
    expect_raw(connection, 204, create_desktop_class, 7, &class_data, 1, class_reply, 6, NULL, 0, NT_SUCCESS, 0);
    expect_raw(connection, 204, create_class, 7, &class_data, 1, class_reply, 6, NULL, 0, NT_SUCCESS, 0);
    CHECK(class_reply[0] && class_reply[2] && class_reply[4] == 41);
    create_window[2] = class_reply[4];
    create_window[3] = 17;
    uint32_t window[6];
    RAW(connection, PROTOCOL_CREATE_WINDOW, create_window, window);
    CHECK(window[4] == 88);
    test_wire_window_timers(connection, window[0]);
    test_wire_send_message(runtime, parent, &guest, desktop[0], window[0]);
    const uint32_t key_down[] = {window[0], 1, 0x0001001b, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    uint32_t hardware_reply[6];
    RAW(connection, 121, key_down, hardware_reply);
    const uint32_t get_hardware[] = {1, 0, 0, 0, 0, 0, 0, 0, 0};
    uint32_t message_reply[12], hardware_data[12];
    expect_raw(connection, 122, get_hardware, 9, NULL, 0, message_reply, 12,
               hardware_data, sizeof(hardware_data), NT_SUCCESS, sizeof(hardware_data));
    CHECK(message_reply[0] == window[0] && message_reply[1] == 0x0100 && message_reply[2] == 0x1b);
    CHECK(hardware_data[4] != 0 && hardware_data[6] == 1);
    expect_raw(connection, 124, &hardware_data[4], 1, NULL, 0, NULL, 0, NULL, 0, NT_SUCCESS, 0);
    static const uint16_t section_name[] = u"\\KernelObjects\\__wine_session";
    MemoryMappedSection *session;
    OK(memory_mapping_open(runtime, (MemoryMappingName){section_name, sizeof(section_name) / 2 - 1}, false, &session));
    MemoryMappingInfo section = memory_mapping_info(session);
    const unsigned char *session_bytes = mmap(NULL, section.size, PROT_READ, MAP_SHARED, section.descriptor, 0);
    CHECK(session_bytes != MAP_FAILED);
    test_wire_window_hooks(&guest, session_bytes, section.size);
    enum {
        FIRST_USER_HANDLE = 0x20, USER_ENTRY_SIZE = 32, USER_ENTRY_ID_OFFSET = 16,
        USER_ENTRY_IDENTITY_OFFSET = 24, SHARED_PAYLOAD_OFFSET = 16, SHARED_PROCEDURE_OFFSET = 72
    };
    size_t entry = ((window[0] & UINT16_MAX) - FIRST_USER_HANDLE) / 2 * USER_ENTRY_SIZE;
    uint64_t window_offset, window_id, procedure, identity;
    memcpy(&window_offset, session_bytes + entry, sizeof(window_offset));
    memcpy(&window_id, session_bytes + entry + USER_ENTRY_ID_OFFSET, sizeof(window_id));
    memcpy(&identity, session_bytes + entry + USER_ENTRY_IDENTITY_OFFSET, sizeof(identity));
    CHECK(identity == ((window[0] & ~UINT32_C(0xffff)) | 1));
    CHECK(window_offset < section.size && window_id);
    memcpy(&procedure, session_bytes + window_offset + SHARED_PAYLOAD_OFFSET + SHARED_PROCEDURE_OFFSET,
           sizeof(procedure));
    CHECK(procedure == class_info.procedure);
    test_wire_window_fnid(connection, session_bytes + window_offset + SHARED_PAYLOAD_OFFSET, window[0]);
    const uint32_t register_hotkey[] = {window[0], 1, 0, 'A', 0}, unregister_hotkey[] = {window[0], 1, 0};
    uint32_t hotkey_reply[4];
    expect_raw(connection, WIRE_REGISTER_HOTKEY, register_hotkey, 5, NULL, 0, hotkey_reply, 4,
               NULL, 0, NT_NOT_SUPPORTED, 0);
    expect_raw(connection, WIRE_UNREGISTER_HOTKEY, unregister_hotkey, 3, NULL, 0, hotkey_reply, 2,
               NULL, 0, NT_NOT_SUPPORTED, 0);
    WindowingHandle child_scope;
    CHECK(windowing_user_lookup(runtime, parent->process, window[0], &child_scope) == RUNTIME_STATUS_NOT_FOUND);
    create_window[0] = window[0];
    uint32_t child[6];
    RAW(connection, PROTOCOL_CREATE_WINDOW, create_window, child);
    uint32_t tree[8];
    expect_raw(connection, PROTOCOL_WINDOW_TREE, child, 1, NULL, 0, tree, 8, NULL, 0, NT_SUCCESS, 0);
    CHECK(tree[0] == window[0]);
    uint32_t ancestors[2] = {0}, parent_reply[2];
    expect_raw(connection, 151, child, 1, NULL, 0, parent_reply, 2,
               ancestors, sizeof(uint32_t), NT_SUCCESS, sizeof(uint32_t));
    CHECK(parent_reply[0] == 2 && ancestors[0] == window[0]);
    expect_raw(connection, 151, child, 1, NULL, 0, parent_reply, 2,
               ancestors, sizeof(ancestors), NT_SUCCESS, sizeof(ancestors));
    CHECK(parent_reply[0] == 2 && ancestors[1]);
    const uint32_t cyclic_parent[] = {window[0], child[0], 0};
    expect_raw(connection, 150, cyclic_parent, 3, NULL, 0, parent_reply, 2, NULL, 0, NT_INVALID_PARAMETER, 0);
    const uint32_t move_to_desktop[] = {child[0], ancestors[1], 0};
    RAW(connection, 150, move_to_desktop, parent_reply);
    CHECK(parent_reply[0] == window[0] && parent_reply[1] == ancestors[1]);
    const uint32_t restore_parent[] = {child[0], window[0], 0};
    RAW(connection, 150, restore_parent, parent_reply);
    CHECK(parent_reply[0] == ancestors[1] && parent_reply[1] == window[0]);
    const uint32_t class_search[] = {window[0], 0, 41};
    expect_raw(connection, 153, class_search, 3, NULL, 0, parent_reply, 2, NULL, 0, NT_BUFFER_TOO_SMALL, 0);
    CHECK(parent_reply[0] == 1);
    uint32_t class_match;
    expect_raw(connection, 153, class_search, 3, NULL, 0, parent_reply, 2,
               &class_match, sizeof(class_match), NT_SUCCESS, sizeof(class_match));
    CHECK(parent_reply[0] == 1 && class_match == child[0]);

    const uint32_t list_children[] = {0, window[0], guest.thread.id, 1, 0};
    uint32_t listed[2], list_reply[2];
    expect_raw(connection, PROTOCOL_WINDOW_LIST, list_children, 5, NULL, 0, list_reply, 2,
               NULL, 0, NT_BUFFER_TOO_SMALL, 0);
    CHECK(list_reply[0] == 1);
    expect_raw(connection, PROTOCOL_WINDOW_LIST, list_children, 5, NULL, 0, list_reply, 2,
               listed, sizeof(listed), NT_SUCCESS, sizeof(*listed));
    CHECK(list_reply[0] == 1 && listed[0] == child[0]);
    const uint32_t list_desktop[] = {desktop[0], 0, 0, 0, 0};
    expect_raw(connection, PROTOCOL_WINDOW_LIST, list_desktop, 5, NULL, 0, list_reply, 2,
               listed, sizeof(listed), NT_SUCCESS, sizeof(*listed));
    CHECK(list_reply[0] == 1 && listed[0] == window[0]);

    const uint32_t make_caret[] = {child[0], 3, 10};
    const uint32_t move_show_caret[] = {7, child[0], 4, 5, UINT32_MAX, 1, 0};
    const uint32_t wrong_caret[] = {0, window[0], 0, 0, 0, 0, 0};
    const uint32_t remove_caret[] = {0, 0, 0};
    uint32_t caret[8];
    RAW(connection, PROTOCOL_SET_CARET_WINDOW, make_caret, caret);
    CHECK(!caret[0]);
    RAW(connection, PROTOCOL_SET_CARET_INFO, move_show_caret, caret);
    CHECK(caret[0] == child[0] && caret[3] == 3 && caret[4] == 10 && caret[5] == 1 && !caret[6]);
    expect_raw(connection, PROTOCOL_SET_CARET_INFO, wrong_caret, 7, NULL, 0, caret, 8,
               NULL, 0, NT_ACCESS_DENIED, 0);
    RAW(connection, PROTOCOL_SET_CARET_WINDOW, remove_caret, caret);
    CHECK(caret[0] == child[0] && caret[1] == 4 && caret[2] == 5 && caret[3] == 7 && caret[4] == 15 &&
          !caret[5] && caret[6] == 1);

    const uint32_t foreground[] = {window[0], 0, 0};
    uint32_t foreground_result[4];
    const uint32_t foreground_tid[] = {0};
    uint32_t foreground_input[4], thread_input[4];
    RAW(connection, WIRE_GET_THREAD_INPUT, foreground_tid, foreground_input);
    CHECK(!foreground_input[0] && !foreground_input[2]);
    RAW(connection, PROTOCOL_SET_FOREGROUND_WINDOW, foreground, foreground_result);
    CHECK(!foreground_result[0] && !foreground_result[2]);
    uint32_t previous_input[2];
    expect_raw(connection, PROTOCOL_SET_ACTIVE_WINDOW, window, 1, NULL, 0, previous_input, 2,
               NULL, 0, NT_SUCCESS, 0);
    CHECK(!previous_input[0]);
    expect_raw(connection, PROTOCOL_SET_FOCUS_WINDOW, child, 1, NULL, 0, previous_input, 2, NULL, 0, NT_SUCCESS, 0);
    CHECK(!previous_input[0]);
    RAW(connection, PROTOCOL_SET_FOREGROUND_WINDOW, foreground, foreground_result);
    CHECK(foreground_result[0] == window[0] && !foreground_result[1]);
    RAW(connection, WIRE_GET_THREAD_INPUT, foreground_tid, foreground_input);
    RAW(connection, WIRE_GET_THREAD_INPUT, thread, thread_input);
    CHECK(foreground_input[0] && !memcmp(foreground_input, thread_input, sizeof(thread_input)));
    uint64_t foreground_locator[2];
    memcpy(foreground_locator, foreground_input, sizeof(foreground_locator));
    uint32_t active;
    memcpy(&active, session_bytes + foreground_locator[1] + SHARED_PAYLOAD_OFFSET + sizeof(uint32_t), sizeof(active));
    CHECK(active == window[0]);

    const uint32_t capture_target[] = {child[0], 0, 0}, release_capture[] = {0, 0, 0};
    uint32_t capture[2];
    RAW(connection, PROTOCOL_SET_CAPTURE_WINDOW, capture_target, capture);
    CHECK(!capture[0] && capture[1] == child[0]);
    RAW(connection, PROTOCOL_SET_CAPTURE_WINDOW, release_capture, capture);
    CHECK(capture[0] == child[0] && !capture[1]);

    GuestObjectHandle peer_thread = {0};
    OK(processes_guest_thread_create(runtime, guest.object.id, guest.object.id,
                                     &(GuestThreadCreateInfo){.access = GUEST_THREAD_QUERY_LIMITED_ACCESS},
                                     &peer_thread));
    WineBridgeConnection *attached_peer = NULL;
    OK(wine_bridge_connect(runtime, guest.object.id, GUEST_CURRENT_PROCESS_HANDLE, peer_thread.id, &attached_peer));
    uint32_t peer_tid = wine_bridge_connection_thread(attached_peer);
    CHECK(peer_tid == peer_thread.id);
    expect_raw(attached_peer, PROTOCOL_SET_DESKTOP, desktop, 1, NULL, 0, desktop_result, 4, NULL, 0, NT_SUCCESS, 0);
    const uint32_t peer_arg[] = {peer_tid};
    uint32_t peer_input[4], peer_after[4];
    RAW(attached_peer, WIRE_GET_THREAD_INPUT, peer_arg, peer_input);
    CHECK(peer_input[0] && memcmp(peer_input, thread_input, sizeof(thread_input)));
    expect_raw(attached_peer, PROTOCOL_SET_FOCUS_WINDOW, child, 1, NULL, 0, previous_input, 2,
               NULL, 0, NT_ACCESS_DENIED, 0);
    const uint32_t attach_req[] = {peer_tid, thread[0], 1};
    expect_raw(attached_peer, WIRE_ATTACH_THREAD_INPUT, attach_req, 3, NULL, 0, NULL, 0, NULL, 0, NT_SUCCESS, 0);
    uint64_t peer_locator[2], peer_shared_id = 0;
    memcpy(peer_locator, peer_input, sizeof(peer_locator));
    memcpy(&peer_shared_id, session_bytes + peer_locator[1] + sizeof(uint64_t), sizeof(peer_shared_id));
    CHECK(peer_shared_id == 0);
    RAW(attached_peer, WIRE_GET_THREAD_INPUT, peer_arg, peer_after);
    CHECK(!memcmp(peer_after, thread_input, sizeof(thread_input)));
    expect_raw(attached_peer, PROTOCOL_SET_FOCUS_WINDOW, child, 1, NULL, 0, previous_input, 2,
               NULL, 0, NT_SUCCESS, 0);
    const uint32_t detach_req[] = {peer_tid, thread[0], 0};
    expect_raw(attached_peer, WIRE_ATTACH_THREAD_INPUT, detach_req, 3, NULL, 0, NULL, 0, NULL, 0, NT_SUCCESS, 0);
    RAW(attached_peer, WIRE_GET_THREAD_INPUT, peer_arg, peer_after);
    CHECK(peer_after[0] && memcmp(peer_after, thread_input, sizeof(thread_input)));
    expect_raw(attached_peer, PROTOCOL_SET_FOCUS_WINDOW, child, 1, NULL, 0, previous_input, 2,
               NULL, 0, NT_ACCESS_DENIED, 0);
    OK(wine_bridge_disconnect(attached_peer));
    OK(processes_guest_thread_exit(runtime, peer_thread.id, 0));

    uint32_t layered_attributes[4];
    expect_raw(connection, PROTOCOL_GET_LAYERED_ATTRIBUTES, child, 1, NULL, 0, layered_attributes, 4,
               NULL, 0, NT_INVALID_WINDOW_HANDLE, 0);

    enum { SHOW_WINDOW = 0x0040, PAINT_SURFACE = 0x00010000 };
    const uint32_t parent_position[] = {
        SHOW_WINDOW | PAINT_SURFACE, window[0], 0, 32, 40, 120, 120, 40, 50, 112, 112
    };
    const uint32_t child_position[] = {
        SHOW_WINDOW, child[0], 0, 4, 6, 90, 50, 4, 6, 90, 50
    };
    uint32_t positioned[4];
    RAW(connection, PROTOCOL_POSITION_WINDOW, parent_position, positioned);
    CHECK(positioned[2] == window[0]);
    RAW(connection, PROTOCOL_POSITION_WINDOW, child_position, positioned);
    CHECK(positioned[2] == window[0]);
    const uint32_t offset[] = {child[0], window[0], 192 | (1 << 16)};
    uint32_t relative[4];
    RAW(connection, 160, offset, relative);
    CHECK(relative[0] == 8 && relative[1] == 12 && !relative[2]);
    const uint32_t screen_geometry[] = {child[0], 3, 0}, parent_geometry[] = {child[0], 2, 0};
    uint32_t rectangles[12];
    RAW(connection, 157, screen_geometry, rectangles);
    CHECK(rectangles[0] == 44 && rectangles[1] == 56 && rectangles[2] == 130 && rectangles[3] == 100);
    RAW(connection, 157, parent_geometry, rectangles);
    CHECK(rectangles[0] == 4 && rectangles[1] == 6 && rectangles[2] == 90 && rectangles[3] == 50);
    const uint32_t set_cursor[] = {1 | 2 | 4 | 8, 77, UINT32_MAX, 127, 119, 32, 40, 120, 120};
    uint32_t cursor_reply[12];
    RAW(connection, 280, set_cursor, cursor_reply);
    CHECK(!cursor_reply[0] && !cursor_reply[1] && cursor_reply[4] == 119 && cursor_reply[5] == 119);
    const uint32_t query_cursor[] = {16, 0, 0, 0, 0, 0, 0, 0, 0};
    RAW(connection, 280, query_cursor, cursor_reply);
    CHECK(cursor_reply[0] == 77 && cursor_reply[1] == UINT32_MAX &&
          cursor_reply[8] == 1280 && cursor_reply[9] == 720);
    const uint32_t mouse_down[] = {0, 0, 60, 65, 0, 0x8003, 123, 42, 0, 0, 0, 0, 0};
    RAW(connection, 121, mouse_down, hardware_reply);
    CHECK(hardware_reply[3] == 60 && hardware_reply[4] == 65);
    expect_raw(connection, 122, get_hardware, 9, NULL, 0, message_reply, 12,
               hardware_data, sizeof(hardware_data), NT_SUCCESS, sizeof(hardware_data));
    CHECK(message_reply[0] == window[0] && message_reply[1] == 0x0200 &&
          message_reply[7] == 60 && message_reply[8] == 65 && message_reply[9] == 123 &&
          hardware_data[0] == 42 && hardware_data[6] == 2);
    const uint32_t next_hardware[] = {1, 0, 0, 0, hardware_data[4], 0, 0, 0, 0};
    expect_raw(connection, 122, next_hardware, 9, NULL, 0, message_reply, 12,
               hardware_data, sizeof(hardware_data), NT_SUCCESS, sizeof(hardware_data));
    CHECK(message_reply[1] == 0x0201 && message_reply[2] == 1 && hardware_data[4] != next_hardware[4]);
    expect_raw(connection, 124, &hardware_data[4], 1, NULL, 0, NULL, 0, NULL, 0, NT_SUCCESS, 0);
    expect_raw(connection, 124, &next_hardware[4], 1, NULL, 0, NULL, 0, NULL, 0, NT_SUCCESS, 0);
    check_key_serials(session_bytes, locator[1], foreground_locator[1]);
    test_wire_key_state(connection);
    check_key_serials(session_bytes, locator[1], foreground_locator[1]);
    test_wire_raw_mouse_keyboard(connection, window[0]);
    const uint32_t query_dc[] = {child[0], 0, 0};
    uint32_t dc_reply[12];
    WindowingRectangle clip, expected_clip = {44, 56, 112, 100};
    expect_raw(connection, PROTOCOL_GET_VISIBLE_REGION, query_dc, 3, NULL, 0, dc_reply, 12, &clip, sizeof(clip),
               NT_SUCCESS, sizeof(clip));
    CHECK(dc_reply[0] == window[0] && dc_reply[1] == 32 && dc_reply[2] == 40);
    CHECK(dc_reply[5] == 44 && dc_reply[6] == 56 && dc_reply[7] == 130 && dc_reply[8] == 100);
    CHECK(dc_reply[10] == sizeof(clip) && !memcmp(&clip, &expected_clip, sizeof(clip)));

    enum { POINT_DPI = 192 | (1 << 16) };
    const uint32_t query_point[] = {window[0], 98, 120, POINT_DPI, 0};
    uint32_t point_reply[2], hits[2] = {0};
    expect_raw(connection, PROTOCOL_WINDOWS_AT_POINT, query_point, 5, NULL, 0, point_reply, 2,
               hits, sizeof(*hits), NT_SUCCESS, sizeof(*hits));
    CHECK(point_reply[0] == 2 && hits[0] == child[0] && hits[1] == 0);
    expect_raw(connection, PROTOCOL_WINDOWS_AT_POINT, query_point, 5, NULL, 0, point_reply, 2,
               hits, sizeof(hits), NT_SUCCESS, sizeof(hits));
    CHECK(point_reply[0] == 2 && hits[0] == child[0] && hits[1] == window[0]);
    const uint32_t query_outside[] = {window[0], 10, 10, POINT_DPI, 0};
    expect_raw(connection, PROTOCOL_WINDOWS_AT_POINT, query_outside, 5, NULL, 0, point_reply, 2,
               hits, sizeof(hits), NT_SUCCESS, 0);
    CHECK(point_reply[0] == 0);

    const uint32_t message[] = {guest.thread.id, 6, 0, child[0], 0x401, 0xabcdef, 1, 123, 2, 0, 0};
    expect_raw(connection, PROTOCOL_SEND_MESSAGE, message, 11, NULL, 0, NULL, 0, NULL, 0, NT_SUCCESS, 0);
    const uint32_t get[] = {1, child[0], 0x400, 0x500, 0, 0, 0, 0, 0};
    uint32_t received[12];
    RAW(connection, PROTOCOL_GET_MESSAGE, get, received);
    CHECK(received[0] == child[0] && received[1] == message[4] && received[2] == message[5] &&
          received[3] == message[6] && received[4] == message[7] && received[5] == message[8] && received[6] == 6);

    const WireRawInputRegistration raw_gamepad = {.usage = 0x00010005, .flags = 0x100, .target = child[0]};
    const uint32_t raw_registration[] = {0};
    const WineBridgeBytes registration_data = {&raw_gamepad, sizeof(raw_gamepad)};
    expect_raw(connection, WIRE_UPDATE_RAWINPUT_DEVICES, raw_registration, 1, &registration_data, 1,
               NULL, 0, NULL, 0, NT_SUCCESS, 0);
    WindowingSwitchPad pad = {.connected = true, .buttons = WINDOWING_SWITCH_B, .left_x = 25};
    OK(windowing_submit_pad(runtime, &pad));
    const uint32_t get_raw[] = {1, child[0], WINDOWING_WM_INPUT, WINDOWING_WM_INPUT, 0, 0, 0, 0, 0};
    uint8_t raw_message[sizeof(WireHardwareMessageData) + 8 + 15];
    expect_raw(connection, PROTOCOL_GET_MESSAGE, get_raw, 9, NULL, 0, received, 12,
               raw_message, sizeof(raw_message), NT_SUCCESS, sizeof(raw_message));
    WireHardwareMessageData hardware;
    memcpy(&hardware, raw_message, sizeof(hardware));
    CHECK(received[0] == child[0] && received[1] == WINDOWING_WM_INPUT && received[6] == 7);
    CHECK(hardware.raw_input[0] == 2 && hardware.raw_input[1] == wine_hid_rawinput_handle &&
          hardware.raw_input[3] == raw_gamepad.usage && raw_message[sizeof(hardware) + 8 + 11] == 1);
    pad.buttons = WINDOWING_SWITCH_A;
    OK(windowing_submit_pad(runtime, &pad));
    uint32_t get_buffer[] = {24, 0, 0}, buffer_reply[4];
    expect_raw(connection, WIRE_GET_RAWINPUT_BUFFER, get_buffer, 3, NULL, 0, buffer_reply, 4, NULL, 0, NT_SUCCESS, 0);
    CHECK(buffer_reply[0] == 47 && buffer_reply[2] == 0);
    get_buffer[1] = 1;
    uint8_t buffered_raw[48];
    expect_raw(connection, WIRE_GET_RAWINPUT_BUFFER, get_buffer, 3, NULL, 0, buffer_reply, 4,
               buffered_raw, sizeof(buffered_raw), NT_SUCCESS, sizeof(buffered_raw));
    CHECK(buffer_reply[2] == 1 && buffered_raw[0] == 2 && buffered_raw[4] == 47 && buffered_raw[24 + 8 + 11] == 2);
    expect_raw(connection, WIRE_UPDATE_RAWINPUT_DEVICES, raw_registration, 1, NULL, 0,
               NULL, 0, NULL, 0, NT_SUCCESS, 0);

    uint32_t clipboard[2];
    expect_raw(connection, PROTOCOL_OPEN_CLIPBOARD, window, 1, NULL, 0, clipboard, 2, NULL, 0, NT_SUCCESS, 0);
    const uint32_t empty[] = {0};
    expect_raw(connection, PROTOCOL_EMPTY_CLIPBOARD, empty, 1, NULL, 0, NULL, 0, NULL, 0, NT_SUCCESS, 0);
    const char value[] = "clipboard wire";
    WineBridgeBytes data = {value, sizeof(value)};
    const uint32_t set[] = {1, 0, 0};
    expect_raw(connection, PROTOCOL_SET_CLIPBOARD, set, 3, &data, 1, clipboard, 2, NULL, 0, NT_SUCCESS, 0);
    const uint32_t query[] = {1, 0, 0, 0, 0};
    uint32_t result[4];
    char text[sizeof(value)];
    expect_raw(connection, PROTOCOL_GET_CLIPBOARD, query, 5, NULL, 0, result, 4, text, sizeof(text),
               NT_SUCCESS, sizeof(text));
    CHECK(result[1] == window[0] && result[3] == sizeof(text) && !memcmp(text, value, sizeof(text)));
    uint32_t clipboard_info[4];
    RAW(connection, 216, empty, clipboard_info);
    CHECK(clipboard_info[0] == window[0] && clipboard_info[1] == window[0] &&
          !clipboard_info[2] && clipboard_info[3] == 2);
    RAW(connection, PROTOCOL_CLOSE_CLIPBOARD, empty, clipboard);
    RAW(connection, 216, empty, clipboard_info);
    CHECK(!clipboard_info[0] && clipboard_info[1] == window[0] && clipboard_info[3] == 2);

    test_window_parity(connection, window[0], child[0], desktop[0]);
    enum { INITIALIZE_WINDOW_INFO = 147, STYLE_LAYERED = 0x00080000, LAYERED_ALPHA = 0x02 };
    const uint32_t initialize_layered[] = {child[0], 0, STYLE_LAYERED};
    expect_raw(connection, INITIALIZE_WINDOW_INFO, initialize_layered, 3, NULL, 0, NULL, 0,
               NULL, 0, NT_SUCCESS, 0);
    const uint32_t set_layered[] = {child[0], 0x1234, 192, LAYERED_ALPHA, 0};
    expect_raw(connection, PROTOCOL_SET_LAYERED_ATTRIBUTES, set_layered, 5, NULL, 0, NULL, 0,
               NULL, 0, NT_SUCCESS, 0);
    expect_raw(connection, PROTOCOL_GET_LAYERED_ATTRIBUTES, child, 1, NULL, 0, layered_attributes, 4,
               NULL, 0, NT_SUCCESS, 0);
    CHECK(layered_attributes[0] == set_layered[1] && layered_attributes[1] == set_layered[2] &&
          layered_attributes[2] == set_layered[3]);
    expect_raw(connection, PROTOCOL_DESTROY_WINDOW, child, 1, NULL, 0, NULL, 0, NULL, 0, NT_SUCCESS, 0);
    expect_raw(connection, PROTOCOL_DESTROY_WINDOW, window, 1, NULL, 0, NULL, 0, NULL, 0, NT_SUCCESS, 0);
    memcpy(&identity, session_bytes + entry + USER_ENTRY_IDENTITY_OFFSET, sizeof(identity));
    CHECK(identity == (window[0] & ~UINT32_C(0xffff)));
    CHECK(!munmap((void *)session_bytes, section.size));
    memory_mapping_release(session);

    int descriptor = open("/dev/null", O_RDONLY);
    CHECK(descriptor >= 0);
    WineBridgeConnection *observer;
    OK(wine_bridge_connect(runtime, guest.object.id, GUEST_CURRENT_PROCESS_HANDLE, 0, &observer));
    OK(wine_bridge_queue_fd(observer, 11, descriptor));
    OK(wine_bridge_disconnect(connection));
    OK(wine_bridge_guest_process_begin_exit(runtime, guest.object.id, 0, TEST_EXIT_CODE));
    OK(processes_guest_thread_exit(runtime, guest.thread.id, TEST_EXIT_CODE));
    CHECK(fcntl(descriptor, F_GETFD) == -1 && errno == EBADF);
    CHECK(wine_bridge_take_fd(observer, 11, &descriptor) == RUNTIME_STATUS_NOT_FOUND);
    OK(wine_bridge_disconnect(observer));
    OK(processes_handle_close(runtime, parent->object.id, guest.object.handle));
}

typedef struct FrontendFixture {
    RuntimeContext *runtime;
    unsigned int phase;
    bool configured;
    bool fail_initialize;
} FrontendFixture;

static RuntimeStatus initialize_frontend(void *context, const WineFrontendLaunch *launch)
{
    FrontendFixture *fixture = context;
    CHECK(fixture->phase == 0 && launch->runtime == fixture->runtime);
    CHECK(async_io_runtime_queue(launch->runtime) && launch->argc == 2);
    if (fixture->configured) {
#if CARAFE_ENABLE_CONFIG
        const CarafeConfig *config = launch->config;
        CHECK(config && !strcmp(launch->argv[0], "game.exe") && !strcmp(launch->argv[1], "-guest"));
        CHECK(!strcmp(config->working_directory, "C:/game") && config->audio.volume_percent == 73);
        CHECK(config->graphics.renderer == CARAFE_CONFIG_RENDERER_DXVK && config->graphics.width == 1600);
        CHECK(config->environment_count == 1 && !strcmp(config->environment[0].name, "WINEDEBUG") &&
              !strcmp(config->environment[0].value, "-all"));
        CHECK(!strcmp(config->input.profile, "custom") && config->input.controller_binding_count == 1);
#endif
    } else {
        CHECK(!strcmp(launch->argv[0], "wine") && !strcmp(launch->argv[1], "-original"));
    }
    fixture->phase = 1;
    return fixture->fail_initialize ? RUNTIME_STATUS_IO_ERROR : RUNTIME_STATUS_OK;
}

static RuntimeStatus run_frontend(void *context, const WineFrontendLaunch *launch)
{
    FrontendFixture *fixture = context;
    CHECK(fixture->phase == 1 && launch->runtime == fixture->runtime);
    fixture->phase = 2;
    return RUNTIME_STATUS_IO_ERROR;
}

static void shutdown_frontend(void *context, const WineFrontendLaunch *launch)
{
    FrontendFixture *fixture = context;
    CHECK(fixture->phase == 2 && launch->runtime == fixture->runtime);
    CHECK(async_io_runtime_queue(launch->runtime));
    fixture->phase = 3;
}

#if CARAFE_ENABLE_CONFIG
typedef struct FrontendSettingsFixture {
    bool fex, dxvk_config, hud, environment;
    bool raw_fex, raw_dxvk;
    bool descriptor_default_false, descriptor_override_after_default;
    const char *compatibility[8];
    const char *expected_dll_overrides;
    bool dll_overrides_match;
} FrontendSettingsFixture;

static const char *const compatibility_names[] = {
    "FEX_X87CONVERSIONROUNDING", "FEX_X87FASTSTACK", "FEX_FLAGSWITHOUTFLAGM", "FEX_BRIDGERETURN",
    "FEX_JUMPTABLES", "FEX_COMPACTRETURNS", "FEX_SLIMRETURNPOINTS", "NVK_SWITCH_CPU_WRITE_MEM_UNCACHED"
};

static RuntimeStatus check_frontend_environment(void *context, const char *name, const char *value)
{
    FrontendSettingsFixture *fixture = context;
    if (!strcmp(name, "FEX_MAXINST"))
        fixture->fex = !strcmp(value, "5000");
    else if (!strcmp(name, "FEX_MANUALSETTING"))
        fixture->raw_fex = !strcmp(value, "3");
    else if (!strcmp(name, "DXVK_CONFIG")) {
        const char *default_descriptor = strstr(value, "dxvk.enableDescriptorBuffer = False;");
        const char *override_descriptor = strstr(value, "dxvk.enableDescriptorBuffer = True;");
        fixture->descriptor_default_false = default_descriptor != NULL;
        fixture->descriptor_override_after_default =
            default_descriptor && override_descriptor && override_descriptor > default_descriptor;
        fixture->dxvk_config = strstr(value, "d3d9.presentInterval = 0;") &&
            strstr(value, "d3d9.maxFrameRate = 45;") && strstr(value, "d3d9.floatEmulation = Strict;") &&
            fixture->descriptor_default_false;
        fixture->raw_dxvk = strstr(value, "dxvk.manualSetting = True;") != NULL;
    } else if (!strcmp(name, "DXVK_HUD"))
        fixture->hud = !strcmp(value, "fps");
    else if (!strcmp(name, "WINEDEBUG"))
        fixture->environment = !strcmp(value, "-all");
    else if (!strcmp(name, "WINEDLLOVERRIDES") && fixture->expected_dll_overrides)
        fixture->dll_overrides_match = !strcmp(value, fixture->expected_dll_overrides);
    for (size_t index = 0; index < sizeof(compatibility_names) / sizeof(*compatibility_names); ++index)
        if (!strcmp(name, compatibility_names[index]))
            fixture->compatibility[index] = !strcmp(value, "1") ? "1" : !strcmp(value, "0") ? "0" : "other";
    return RUNTIME_STATUS_OK;
}

static void test_frontend_settings(RuntimeContext *runtime)
{
    static const char document[] =
        "{\"lang\":\"ru\",\"graphics\":{\"vsync\":false,\"frameLimit\":45,\"hud\":\"fps\"},"
        "\"options\":{\"fex-maxinst\":\"5000\",\"d3d9-floatEmulation\":\"Strict\","
        "\"FEX_MANUALSETTING\":\"3\",\"dxvk.manualSetting\":\"True\",\"orchestrator\":\"0\"},"
        "\"environment\":{\"WINEDEBUG\":\"-all\"},\"input\":{\"mode\":\"keyboardMouse\","
        "\"keys\":[{\"button\":\"PLUS\",\"codes\":[27,81]}]}}";
    CarafeConfig config;
    OK(config_parse(document, sizeof(document) - 1, &config));
    FrontendSettingsFixture settings = {0};
    char *original[sizeof(compatibility_names) / sizeof(*compatibility_names)] = {0};
    size_t count = sizeof(original) / sizeof(*original);
    for (size_t index = 0; index < count; ++index) {
        const char *value = getenv(compatibility_names[index]);
        if (value) {
            original[index] = strdup(value);
            CHECK(original[index]);
        }
        CHECK(unsetenv(compatibility_names[index]) == 0);
    }
    OK(wine_frontend_emit_environment(&config, check_frontend_environment, &settings));
    CHECK(settings.fex && settings.dxvk_config && settings.hud && settings.environment);
    CHECK(settings.raw_fex && settings.raw_dxvk && !strcmp(config_option(&config, "orchestrator"), "0"));

    static const char descriptor_override[] =
        "{\"lang\":\"en\",\"graphics\":{\"hud\":\"off\"},"
        "\"options\":{\"dxvk-enableDescriptorBuffer\":\"True\"}}";
    CarafeConfig descriptor_config;
    OK(config_parse(descriptor_override, sizeof(descriptor_override) - 1, &descriptor_config));
    FrontendSettingsFixture descriptor_settings = {0};
    OK(wine_frontend_emit_environment(&descriptor_config, check_frontend_environment, &descriptor_settings));
    CHECK(descriptor_settings.descriptor_default_false && descriptor_settings.descriptor_override_after_default);
    const struct { CarafeConfigRenderer renderer; const char *overrides; } renderers[] = {
        {CARAFE_CONFIG_RENDERER_WINED3D, "d3d8,d3d9,d3d10core,d3d11,dxgi=b"},
        {CARAFE_CONFIG_RENDERER_DXVK, "d3d8,d3d9,d3d10core,d3d11,dxgi=n;d3d12,d3d12core=b"},
        {CARAFE_CONFIG_RENDERER_DXVK_VKD3D, "d3d8,d3d9,d3d10core,d3d11,dxgi,d3d12,d3d12core=n"}
    };
    for (size_t index = 0; index < sizeof(renderers) / sizeof(*renderers); ++index) {
        config.graphics.renderer = renderers[index].renderer;
        settings.expected_dll_overrides = renderers[index].overrides;
        settings.dll_overrides_match = false;
        OK(wine_frontend_emit_environment(&config, check_frontend_environment, &settings));
        CHECK(settings.dll_overrides_match);
    }
    for (size_t index = 0; index < count; ++index)
        CHECK(settings.compatibility[index] && !strcmp(settings.compatibility[index], index + 1 == count ? "0" : "1"));
    CHECK(setenv("FEX_X87FASTSTACK", "0", 1) == 0);
    static const char overrides[] = "{\"environment\":{\"FEX_JUMPTABLES\":\"0\",\"NVK_SWITCH_CPU_WRITE_MEM_UNCACHED\":\"1\"}}";
    CarafeConfig override_config;
    OK(config_parse(overrides, sizeof(overrides) - 1, &override_config));
    OK(wine_frontend_apply_compatibility_environment(&override_config));
    CHECK(!strcmp(getenv("FEX_X87FASTSTACK"), "0") && !strcmp(getenv("FEX_JUMPTABLES"), "0") &&
          !strcmp(getenv("NVK_SWITCH_CPU_WRITE_MEM_UNCACHED"), "1"));
    OK(wine_frontend_emit_environment(&override_config, check_frontend_environment, &settings));
    CHECK(!strcmp(settings.compatibility[1], "0") && !strcmp(settings.compatibility[4], "0") &&
          !strcmp(settings.compatibility[7], "1"));
    for (size_t index = 0; index < count; ++index) {
        CHECK((original[index] ? setenv(compatibility_names[index], original[index], 1) :
                                 unsetenv(compatibility_names[index])) == 0);
        free(original[index]);
    }
    CHECK(!strcmp(wine_frontend_locale(config.language), "ru-RU") && !wine_frontend_locale("auto"));

    WindowingPadProfile profile;
    OK(wine_frontend_pad_profile(&config.input, &profile));
    OK(windowing_set_pad_profile(runtime, &profile));
    WindowingDisplaySample sample = {.pad = {.connected = true, .buttons = WINDOWING_SWITCH_PLUS}};
    OK(windowing_submit_display_sample(runtime, &sample));
    WindowingDisplayInput input;
    OK(windowing_take_display_input(runtime, &input));
    CHECK(input.key_count == 2);
    CHECK(input.keys[0].code == 27 && input.keys[0].down);
    CHECK(input.keys[1].code == 81 && input.keys[1].down);
    sample.pad.buttons = 0;
    OK(windowing_submit_display_sample(runtime, &sample));
    OK(windowing_take_display_input(runtime, &input));
    CHECK(input.key_count == 2 && !input.keys[0].down && !input.keys[1].down);
    OK(windowing_set_pad_profile(runtime, NULL));
}
#endif

static void test_frontend(RuntimeContext *runtime)
{
    FrontendFixture fixture = {.runtime = runtime};
    const WineFrontendOps operations = {
        .initialize = initialize_frontend, .run = run_frontend, .shutdown = shutdown_frontend, .context = &fixture
    };
    char *arguments[] = {"wine", "-original", NULL};
    CHECK(wine_bridge_run_frontend(runtime, 2, arguments, &operations) == RUNTIME_STATUS_IO_ERROR);
    CHECK(fixture.phase == 3);
    fixture.phase = 0;
    fixture.fail_initialize = true;
    CHECK(wine_bridge_run_frontend(runtime, 2, arguments, &operations) == RUNTIME_STATUS_IO_ERROR);
    CHECK(fixture.phase == 1);

#if CARAFE_ENABLE_CONFIG
    test_frontend_settings(runtime);
    char directory[] = "/tmp/carafe-wire-frontend-XXXXXX";
    CHECK(mkdtemp(directory));
    int previous = open(".", O_RDONLY);
    CHECK(previous >= 0 && chdir(directory) == 0);
    FILE *file = fopen(CARAFE_CONFIG_FILENAME, "w");
    CHECK(file && fputs("{\"executable_path\":\"game.exe\",\"arguments\":[\"-guest\"],"
                        "\"working_directory\":\"C:/game\",\"audio\":{\"volume_percent\":73},"
                        "\"graphics\":{\"renderer\":\"dxvk\",\"width\":1600},"
                        "\"environment\":{\"WINEDEBUG\":\"-all\"},\"input\":{\"profile\":\"custom\","
                        "\"controller_mapping\":{\"A\":[65]}}}", file) >= 0);
    CHECK(fclose(file) == 0);
    fixture = (FrontendFixture){.runtime = runtime, .configured = true};
    CHECK(wine_bridge_run_frontend(runtime, 2, arguments, &operations) == RUNTIME_STATUS_IO_ERROR);
    CHECK(fixture.phase == 3);
    CHECK(unlink(CARAFE_CONFIG_FILENAME) == 0 && fchdir(previous) == 0 && close(previous) == 0 && rmdir(directory) == 0);
#endif
}

#undef RAW

static void join_layer_path(char *path, const char *root, const char *entry)
{
    int length = snprintf(path, FILE_SYSTEM_PATH_CAPACITY, "%s/%s", root, entry);
    CHECK(length > 0 && length < FILE_SYSTEM_PATH_CAPACITY);
}

static void write_layer_file(const char *path, const char *content)
{
    FILE *file = fopen(path, "wb");
    CHECK(file && fputs(content, file) >= 0 && !fclose(file));
}

static void test_native_file_lookup(RuntimeContext *runtime)
{
    char save_root[] = "/tmp/carafe-native-save-XXXXXX";
    char sd_root[] = "/tmp/carafe-native-sd-XXXXXX";
    char romfs_root[] = "/tmp/carafe-native-romfs-XXXXXX";
    CHECK(mkdtemp(save_root) && mkdtemp(sd_root) && mkdtemp(romfs_root));
    char font[FILE_SYSTEM_PATH_CAPACITY], sd_font[FILE_SYSTEM_PATH_CAPACITY];
    char logical_font[FILE_SYSTEM_PATH_CAPACITY], romfs_dir[FILE_SYSTEM_PATH_CAPACITY];
    char logical_dir[FILE_SYSTEM_PATH_CAPACITY], bundled_entry[FILE_SYSTEM_PATH_CAPACITY];
    join_layer_path(font, romfs_root, "bundled.ttf");
    join_layer_path(sd_font, sd_root, "bundled.ttf");
    join_layer_path(logical_font, save_root, "bundled.ttf");
    join_layer_path(romfs_dir, romfs_root, "Directory");
    join_layer_path(logical_dir, save_root, "Directory");
    join_layer_path(bundled_entry, romfs_dir, "Éasset");
    CHECK(!mkdir(romfs_dir, 0700) && !mkdir(logical_dir, 0700));
    write_layer_file(font, "font");
    write_layer_file(bundled_entry, "asset data");
    CHECK(file_system_index_romfs_root(romfs_root) == RUNTIME_STATUS_OK);

    FileSystemState *state = file_system_lock_state(runtime);
    CHECK(state && !state->drive_c_read_layers[0] && !state->drive_c_read_layers[1]);
    char *previous_root = state->drive_c;
    state->drive_c = save_root;
    state->drive_c_read_layers[0] = sd_root;
    state->drive_c_read_layers[1] = romfs_root;
    file_system_unlock_state();

    char physical[FILE_SYSTEM_PATH_CAPACITY];
    CHECK(!wine_native_file_lookup(runtime, logical_font, false, false, NULL, physical));
    CHECK(!strcmp(physical, font));
    char alternate[FILE_SYSTEM_PATH_CAPACITY];
    join_layer_path(alternate, save_root, "DIRECTORY/éASSET");
    struct stat indexed_info;
    CHECK(!wine_native_file_lookup(runtime, alternate, false, true, &indexed_info, physical));
    CHECK(!strcmp(physical, bundled_entry) && S_ISREG(indexed_info.st_mode));
    CHECK(!unlink(bundled_entry));
    CHECK(!wine_native_file_lookup(runtime, alternate, false, false, NULL, physical));
    CHECK(!strcmp(physical, bundled_entry));
    write_layer_file(bundled_entry, "asset data");
    char new_entry[FILE_SYSTEM_PATH_CAPACITY], logical_new_entry[FILE_SYSTEM_PATH_CAPACITY];
    join_layer_path(new_entry, romfs_dir, "not-in-index");
    join_layer_path(logical_new_entry, logical_dir, "not-in-index");
    write_layer_file(new_entry, "not indexed");
    CHECK(wine_native_file_lookup(runtime, logical_new_entry, false, false, &indexed_info, physical) < 0);
    CHECK(errno == ENOENT && !unlink(new_entry));
    CHECK(!fopen(logical_font, "rb") && errno == ENOENT);
    FILE *opened = wine_native_open_read_file(runtime, logical_font);
    CHECK(opened && fgetc(opened) == 'f' && !fclose(opened));
    write_layer_file(sd_font, "sd");
    CHECK(!wine_native_file_lookup(runtime, logical_font, false, false, NULL, physical));
    CHECK(!strcmp(physical, sd_font));
    opened = wine_native_open_read_file(runtime, logical_font);
    CHECK(opened && fgetc(opened) == 's' && fgetc(opened) == 'd' && !fclose(opened));
    write_layer_file(logical_font, "save");
    CHECK(!wine_native_file_lookup(runtime, logical_font, false, false, NULL, physical));
    CHECK(!strcmp(physical, logical_font));
    opened = wine_native_open_read_file(runtime, logical_font);
    CHECK(opened && fgetc(opened) == 's' && fgetc(opened) == 'a' && !fclose(opened));
    CHECK(!wine_native_file_lookup(runtime, sd_font, true, false, NULL, physical));
    CHECK(!strcmp(physical, sd_font));

    unsigned layer = 0;
    DIR *directory = wine_native_open_directory(runtime, logical_dir, &layer);
    CHECK(directory && layer == 1 && !closedir(directory));
    directory = wine_native_open_directory(runtime, logical_dir, &layer);
    CHECK(directory && layer == 3);
    bool found_asset = false;
    for (struct dirent *entry; (entry = readdir(directory));) {
        if (strcmp(entry->d_name, "Éasset"))
            continue;
        char path[FILE_SYSTEM_PATH_CAPACITY];
        join_layer_path(path, logical_dir, entry->d_name);
        struct stat info;
        CHECK(!wine_native_file_lookup(runtime, path, false, true, &info, physical));
        CHECK(!strcmp(physical, bundled_entry) && S_ISREG(info.st_mode) &&
              info.st_size == (off_t)(sizeof("asset data") - 1));
        found_asset = true;
    }
    CHECK(found_asset && !closedir(directory));
    CHECK(!wine_native_open_directory(runtime, logical_dir, &layer) && errno == ENOENT);
    CHECK(!rmdir(logical_dir));
    write_layer_file(logical_dir, "not a directory");
    layer = 0;
    CHECK(!wine_native_open_directory(runtime, logical_dir, &layer) && errno == ENOTDIR);

    file_system_release_romfs_index();
    state = file_system_lock_state(runtime);
    CHECK(state);
    state->drive_c = previous_root;
    state->drive_c_read_layers[0] = state->drive_c_read_layers[1] = NULL;
    file_system_unlock_state();
    CHECK(!unlink(logical_font) && !unlink(sd_font) && !unlink(font));
    CHECK(!unlink(logical_dir) && !unlink(bundled_entry) && !rmdir(romfs_dir));
    CHECK(!rmdir(save_root) && !rmdir(sd_root) && !rmdir(romfs_root));
}

static void pak_write_u32_le(unsigned char *out, uint32_t value)
{
    out[0] = (unsigned char)(value & 0xffu);
    out[1] = (unsigned char)((value >> 8) & 0xffu);
    out[2] = (unsigned char)((value >> 16) & 0xffu);
    out[3] = (unsigned char)((value >> 24) & 0xffu);
}

static void pak_write_u64_le(unsigned char *out, uint64_t value)
{
    pak_write_u32_le(out, (uint32_t)(value & 0xffffffffu));
    pak_write_u32_le(out + 4, (uint32_t)(value >> 32));
}

static void write_single_file_pak(const char *path, const char *name, const char *key,
                                  const unsigned char *data, uint64_t size)
{
    const char *names[2] = {"", name};
    const char *keys[2] = {"", key};
    char strings[256];
    uint32_t name_off[2], key_off[2], str_size = 0;
    for (uint32_t i = 0; i < 2; ++i) {
        size_t nl = strlen(names[i]) + 1, kl = strlen(keys[i]) + 1;
        CHECK(str_size + nl + kl <= sizeof(strings));
        name_off[i] = str_size;
        memcpy(strings + str_size, names[i], nl);
        str_size += (uint32_t)nl;
        key_off[i] = str_size;
        memcpy(strings + str_size, keys[i], kl);
        str_size += (uint32_t)kl;
    }

    uint32_t buckets[16];
    for (uint32_t i = 0; i < 16; ++i)
        buckets[i] = GAME_PAK_EMPTY_BUCKET;
    uint64_t hashes[2] = {game_pak_fnv1a64(keys[0], strlen(keys[0])),
                          game_pak_fnv1a64(keys[1], strlen(keys[1]))};
    for (uint32_t i = 0; i < 2; ++i) {
        uint32_t slot = (uint32_t)hashes[i] & 15u;
        while (buckets[slot] != GAME_PAK_EMPTY_BUCKET)
            slot = (slot + 1u) & 15u;
        buckets[slot] = i;
    }

    uint64_t index_size = 2 * sizeof(GamePakEntry) + 16 * sizeof(uint32_t) + str_size;
    uint64_t data_offset = sizeof(GamePakHeader) + index_size;
    unsigned char *index_buf = malloc((size_t)index_size);
    CHECK(index_buf);
    unsigned char *ptr = index_buf;
    for (uint32_t i = 0; i < 2; ++i) {
        pak_write_u32_le(ptr + 0, i == 0 ? GAME_PAK_NO_PARENT : 0);
        pak_write_u32_le(ptr + 4, i == 0 ? 1 : 0);
        pak_write_u32_le(ptr + 8, i == 0 ? 1 : 0);
        pak_write_u32_le(ptr + 12, name_off[i]);
        pak_write_u32_le(ptr + 16, (uint32_t)strlen(names[i]));
        pak_write_u32_le(ptr + 20, key_off[i]);
        pak_write_u32_le(ptr + 24, (uint32_t)strlen(keys[i]));
        pak_write_u32_le(ptr + 28, i == 0 ? GAME_PAK_ENTRY_DIR : GAME_PAK_ENTRY_FILE);
        pak_write_u32_le(ptr + 32, GAME_PAK_COMPRESSION_NONE);
        pak_write_u32_le(ptr + 36, 0);
        pak_write_u64_le(ptr + 40, i == 0 ? 0 : data_offset);
        pak_write_u64_le(ptr + 48, i == 0 ? 0 : size);
        pak_write_u64_le(ptr + 56, hashes[i]);
        ptr += sizeof(GamePakEntry);
    }
    for (uint32_t i = 0; i < 16; ++i) {
        pak_write_u32_le(ptr, buckets[i]);
        ptr += sizeof(uint32_t);
    }
    memcpy(ptr, strings, str_size);

    unsigned char hdr[sizeof(GamePakHeader)];
    memcpy(hdr, "CRFPK001", 8);
    pak_write_u32_le(hdr + 8, GAME_PAK_VERSION);
    pak_write_u32_le(hdr + 12, 0);
    pak_write_u32_le(hdr + 16, GAME_PAK_DEFAULT_BLOCK_SIZE);
    pak_write_u32_le(hdr + 20, 2);
    pak_write_u32_le(hdr + 24, str_size);
    pak_write_u32_le(hdr + 28, 16);
    pak_write_u64_le(hdr + 32, sizeof(GamePakHeader));
    pak_write_u64_le(hdr + 40, index_size);
    pak_write_u64_le(hdr + 48, data_offset);
    pak_write_u32_le(hdr + 56, game_pak_crc32(index_buf, (size_t)index_size));
    pak_write_u32_le(hdr + 60, 0);

    FILE *fp = fopen(path, "wb");
    CHECK(fp);
    CHECK(fwrite(hdr, 1, sizeof(hdr), fp) == sizeof(hdr));
    CHECK(fwrite(index_buf, 1, (size_t)index_size, fp) == (size_t)index_size);
    CHECK(fwrite(data, 1, (size_t)size, fp) == (size_t)size);
    CHECK(!fclose(fp));
    free(index_buf);
}

static FileSystemStatus test_pak_overlay_resolve(void *context, GuestProcess *process, char drive,
                                                 const char *relative_path, bool modifying,
                                                 char *out_path, size_t capacity)
{
    (void)context;
    (void)process;
    (void)drive;
    (void)relative_path;
    (void)modifying;
    (void)out_path;
    (void)capacity;
    return FILE_SYSTEM_NAME_NOT_FOUND;
}

static void test_game_pak_dll_mapping(RuntimeContext *runtime, const TestGuest *guest)
{
    char pe_tmp[] = "/tmp/carafe-pak-pe-XXXXXX";
    int pe_fd = mkstemp(pe_tmp);
    CHECK(pe_fd >= 0);
    unlink(pe_tmp);
    write_mapping_pe(pe_fd, GUEST_MACHINE_X86);
    struct stat pe_stat;
    CHECK(!fstat(pe_fd, &pe_stat) && pe_stat.st_size > 0);
    unsigned char *pe_bytes = malloc((size_t)pe_stat.st_size);
    CHECK(pe_bytes && lseek(pe_fd, 0, SEEK_SET) == 0);
    CHECK(read(pe_fd, pe_bytes, (size_t)pe_stat.st_size) == pe_stat.st_size);
    CHECK(!close(pe_fd));

    char save_root[] = "/tmp/carafe-pak-save-XXXXXX";
    char sd_root[] = "/tmp/carafe-pak-sd-XXXXXX";
    char romfs_root[] = "/tmp/carafe-pak-romfs-XXXXXX";
    CHECK(mkdtemp(save_root) && mkdtemp(sd_root) && mkdtemp(romfs_root));
    char game_dir[FILE_SYSTEM_PATH_CAPACITY];
    char pak_path[FILE_SYSTEM_PATH_CAPACITY];
    join_layer_path(game_dir, romfs_root, "game");
    CHECK(!mkdir(game_dir, 0700));
    join_layer_path(pak_path, game_dir, "game.pak");
    write_single_file_pak(pak_path, "UnityPlayer.dll", "unityplayer.dll", pe_bytes, (uint64_t)pe_stat.st_size);
    free(pe_bytes);

    static const FileSystemOverlayProvider pak_overlay = {.resolve = test_pak_overlay_resolve};
    CHECK(file_system_register_overlay(runtime, &pak_overlay, (void *)&pak_overlay) == FILE_SYSTEM_SUCCESS);

    FileSystemState *state = file_system_lock_state(runtime);
    CHECK(state && state->overlay.resolve);
    char *previous_root = state->drive_c;
    state->drive_c = save_root;
    state->drive_c_read_layers[0] = sd_root;
    state->drive_c_read_layers[1] = romfs_root;
    file_system_release_game_pak_locked(state);
    file_system_unlock_state();

    char logical_dll[FILE_SYSTEM_PATH_CAPACITY];
    char physical_dll[FILE_SYSTEM_PATH_CAPACITY];
    struct stat native_info = {0};
    join_layer_path(logical_dll, save_root, "game/UnityPlayer.dll");
    CHECK(!wine_native_file_lookup(runtime, logical_dll, false, false, &native_info, physical_dll));
    CHECK(S_ISREG(native_info.st_mode) && native_info.st_size == pe_stat.st_size);
    FILE *native_fp = wine_native_open_read_file(runtime, logical_dll);
    CHECK(native_fp && !fclose(native_fp));

    uint32_t file = raw_open_file(guest->connection, "\\??\\C:\\game\\UnityPlayer.dll",
                                  FILE_SYSTEM_READ_DATA, FILE_SYSTEM_OPEN_NON_DIRECTORY);
    uint32_t mapping = create_wire_mapping(guest->connection, file, 5, MEMORY_SEC_IMAGE, 0, NULL);
    raw_close(guest->connection, file);

    uint32_t info[] = {mapping, 4, 0};
    uint32_t reply[8];
    uint8_t data[512];
    expect_raw(guest->connection, PROTOCOL_GET_MAPPING_INFO, info, 3, NULL, 0, reply, 8, data, sizeof(data),
               NT_SUCCESS, 96 + 8 + (uint32_t)(strlen("\\??\\C:\\game\\UnityPlayer.dll") * sizeof(uint16_t)));
    int image_fd = take_mapping_fd(guest->connection, mapping);
    struct stat mapped_stat;
    CHECK(!fstat(image_fd, &mapped_stat) && mapped_stat.st_size == pe_stat.st_size);
    CHECK(!close(image_fd));
    raw_close(guest->connection, mapping);

    uint32_t dir_handle = raw_open_file(guest->connection, "\\??\\C:\\game",
                                        FILE_SYSTEM_READ_DATA, FILE_SYSTEM_OPEN_DIRECTORY);
    uint8_t attributes[128];
    WineBridgeBytes relative_name = make_attributes(attributes, sizeof(attributes), dir_handle,
                                                    WIRE_OBJ_CASE_INSENSITIVE, "unityplayer.dll");
    uint32_t create[] = {FILE_SYSTEM_READ_DATA, FILE_SYSTEM_SHARE_READ | FILE_SYSTEM_SHARE_DELETE,
                         FILE_SYSTEM_OPEN_EXISTING, FILE_SYSTEM_OPEN_NON_DIRECTORY, 0};
    uint32_t rel_file[2] = {0};
    expect_raw(guest->connection, PROTOCOL_CREATE_FILE, create, 5, &relative_name, 1, rel_file, 2, NULL, 0,
               NT_SUCCESS, 0);
    raw_close(guest->connection, rel_file[0]);
    raw_close(guest->connection, dir_handle);

    state = file_system_lock_state(runtime);
    CHECK(state);
    file_system_release_game_pak_locked(state);
    state->drive_c = previous_root;
    state->drive_c_read_layers[0] = state->drive_c_read_layers[1] = NULL;
    file_system_unlock_state();
    CHECK(file_system_unregister_overlay(runtime, (void *)&pak_overlay) == FILE_SYSTEM_SUCCESS);
    CHECK(!unlink(pak_path) && !rmdir(game_dir));
    CHECK(!rmdir(save_root) && !rmdir(sd_root) && !rmdir(romfs_root));
}

typedef struct TestAddressWait {
    uint64_t next, previous, address;
} TestAddressWait;

typedef struct AddressWaitTermination {
    RuntimeContext *runtime;
    uint32_t thread;
    sem_t registered, ending;
    TestAddressWait queue, survivor;
    int32_t lock;
} AddressWaitTermination;

static void wake_address_wait(void *value)
{
    CHECK(sem_post(value) == 0);
}

static void address_wait_yield(void)
{
    CHECK(sched_yield() == 0);
}

static void *terminate_address_wait(void *value)
{
    AddressWaitTermination *test = value;
    TestAddressWait pending = {(uintptr_t)&test->survivor, (uintptr_t)&test->queue, 1};
    test->queue = (TestAddressWait){(uintptr_t)&pending, (uintptr_t)&test->survivor, 0};
    test->survivor = (TestAddressWait){(uintptr_t)&test->queue, (uintptr_t)&pending, 2};
    WineAddressWaitExit descriptor = {WINE_ADDRESS_WAIT_EXIT_MAGIC, sizeof(uint64_t),
                                      (uintptr_t)&pending, (uintptr_t)&test->lock};
    CHECK(wine_address_wait_publish(&descriptor));
    OK(processes_guest_thread_set_termination_wait(test->runtime, test->thread, wake_address_wait, &test->ending));
    CHECK(sem_post(&test->registered) == 0 && sem_wait(&test->ending) == 0);
    uint32_t exit_code = 0;
    CHECK(processes_guest_thread_wait_until_runnable(test->runtime, test->thread, &exit_code) ==
          RUNTIME_STATUS_PERMISSION_DENIED && exit_code == TEST_EXIT_CODE);
    OK(processes_guest_thread_set_termination_wait(test->runtime, test->thread, NULL, NULL));
    wine_address_wait_unlink(address_wait_yield, NULL);
    CHECK(!pending.address && !test->lock);
    wine_address_wait_unlink(address_wait_yield, NULL);
    OK(processes_guest_thread_exit(test->runtime, test->thread, exit_code));
    return NULL;
}

static void test_address_wait_termination(RuntimeContext *runtime, const TestGuest *guest)
{
    GuestObjectHandle thread;
    const GuestThreadCreateInfo info = {.access = GUEST_THREAD_QUERY_LIMITED_ACCESS};
    OK(processes_guest_thread_create(runtime, guest->object.id, guest->object.id, &info, &thread));
    AddressWaitTermination test = {.runtime = runtime, .thread = thread.id};
    CHECK(!sem_init(&test.registered, 0, 0) && !sem_init(&test.ending, 0, 0));
    pthread_t host;
    CHECK(pthread_create(&host, NULL, terminate_address_wait, &test) == 0);
    CHECK(sem_wait(&test.registered) == 0);
    OK(processes_guest_thread_terminate(runtime, thread.id, TEST_EXIT_CODE));
    CHECK(!pthread_join(host, NULL));
    CHECK(test.queue.next == (uintptr_t)&test.survivor && test.queue.previous == (uintptr_t)&test.survivor);
    CHECK(test.survivor.next == (uintptr_t)&test.queue && test.survivor.previous == (uintptr_t)&test.queue);
    CHECK(test.survivor.address == 2);
    CHECK(!sem_destroy(&test.registered) && !sem_destroy(&test.ending));
    OK(processes_handle_close(runtime, guest->object.id, thread.handle));
}

static bool filter_test_menu_chord(void *context, WindowingSwitchPad *pad, uint64_t now_ns)
{
    const uint64_t held = pad->buttons;
    const bool chord = (held & SETTINGS_MENU_CHORD) == SETTINGS_MENU_CHORD;
    pad->buttons = wine_bridge_filter_menu_chord(context, held, chord, now_ns);
    return chord;
}

static void check_menu_chord_sample(RuntimeContext *runtime, uint64_t held, uint64_t now_ns, uint64_t expected)
{
    const WindowingDisplaySample sample = {.pad = {.buttons = held, .connected = true}, .now_ns = now_ns};
    OK(windowing_submit_display_sample(runtime, &sample));
    WindowingSwitchPad game_pad;
    OK(windowing_get_switch_pad(runtime, &game_pad));
    CHECK(game_pad.buttons == expected);
    WindowingGamepad xinput;
    OK(windowing_get_gamepad(runtime, 0, &xinput));
    CHECK((xinput.buttons & WINDOWING_XINPUT_START) ==
          ((expected & WINDOWING_SWITCH_PLUS) ? WINDOWING_XINPUT_START : 0));
}

static void test_menu_chord(RuntimeContext *runtime)
{
    enum { FRAME_NS = 16 * 1000 * 1000 };
    const uint64_t plus = WINDOWING_SWITCH_PLUS;
    const uint64_t prefix = WINDOWING_SWITCH_MINUS | WINDOWING_SWITCH_L | WINDOWING_SWITCH_R;
    SettingsChord state = {0};
    OK(windowing_capture_pad(runtime, filter_test_menu_chord, &state));
    check_menu_chord_sample(runtime, plus | WINDOWING_SWITCH_A, FRAME_NS, WINDOWING_SWITCH_A);
    check_menu_chord_sample(runtime, plus | WINDOWING_SWITCH_MINUS, 2 * FRAME_NS, WINDOWING_SWITCH_MINUS);
    check_menu_chord_sample(runtime, plus | WINDOWING_SWITCH_MINUS | WINDOWING_SWITCH_L, 3 * FRAME_NS,
                            WINDOWING_SWITCH_MINUS | WINDOWING_SWITCH_L);
    check_menu_chord_sample(runtime, SETTINGS_MENU_CHORD, 4 * FRAME_NS, 0);
    check_menu_chord_sample(runtime, 0, 5 * FRAME_NS, 0);

    check_menu_chord_sample(runtime, prefix, 6 * FRAME_NS, prefix);
    check_menu_chord_sample(runtime, SETTINGS_MENU_CHORD, 7 * FRAME_NS, 0);
    check_menu_chord_sample(runtime, 0, 8 * FRAME_NS, 0);

    check_menu_chord_sample(runtime, plus, 9 * FRAME_NS, 0);
    check_menu_chord_sample(runtime, 0, 10 * FRAME_NS, plus);
    check_menu_chord_sample(runtime, 0, 11 * FRAME_NS, plus);
    check_menu_chord_sample(runtime, 0, 13 * FRAME_NS, 0);
    OK(windowing_capture_pad(runtime, NULL, NULL));
}

#if CARAFE_ENABLE_CONFIG && CARAFE_ENABLE_OVERLAY
void test_display_recovery(void);
#endif
#ifdef CARAFE_TEST_SETTINGS_SAVE
void test_settings_save(RuntimeContext *runtime);
#endif
#ifdef CARAFE_TEST_AUDIO_ABI
void test_audio_abi(RuntimeContext *runtime);
#endif

int main(void)
{
    CHECK(!wine_bridge_active_runtime() && !wine_bridge_current_process());
    RuntimeContext *runtime;
    OK(runtime_create(&runtime));
    OK(runtime_discover_modules(runtime));
    RuntimeStatus initialized = runtime_initialize(runtime);
    if (initialized != RUNTIME_STATUS_OK)
        fprintf(stderr, "runtime initialization: %s\n", runtime_status_to_string(initialized));
    OK(initialized);
    test_menu_chord(runtime);
    CHECK(wine_bridge_active_runtime() == runtime && !wine_bridge_current_process());
    OK(wine_bridge_start(runtime, 0, NULL));
    test_native_file_lookup(runtime);
#if CARAFE_ENABLE_CONFIG && CARAFE_ENABLE_OVERLAY
    test_display_recovery();
#endif
    CHECK(wine_bridge_server_protocol_version() == 963);
    check_runtime_ports(runtime);
    sem_t ready;
    CHECK(sem_init(&ready, 0, 0) == 0);
    TestGuest root = create_guest(runtime, 0, GUEST_MACHINE_ARM64, &delivery, &ready);
    test_address_wait_termination(runtime, &root);
    test_wire_list_processes(runtime, &root);
    CHECK(wine_bridge_current_process() == root.process);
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
    test_process_bind_rollback(runtime, &root);
    test_sync(runtime, &root);
    test_descriptor_handoff(runtime, &root);
    test_overlapped_pipe(runtime, &root, &ready);
    test_file_backing(runtime, &root);
    test_device_routes(runtime, &root);
    test_wire_network_devices(runtime, &root, &ready);
    test_wire_hid(runtime, &root, &ready);
    test_wire_sync(&root);
    test_wire_object_directories(runtime, &root);
    test_wire_next_thread(&root);
    test_wire_thread_lifecycle(&root);
    test_wire_thread_teardown(runtime, &root);
    test_wire_processes(runtime, &root);
    test_wire_file_and_fd(runtime, &root);
    test_wire_pipe(runtime, &root, &ready);
    test_wire_synchronous_pipe(&root, &ready);
    test_wire_anonymous_mapping(&root);
    test_wire_wow64_mapping(runtime, &root);
    test_wire_file_mapping(runtime, &root, MEMORY_SEC_COMMIT, GUEST_MACHINE_X64);
    test_wire_file_mapping(runtime, &root, MEMORY_SEC_RESERVE, GUEST_MACHINE_X64);
    test_wire_file_mapping_coherence(runtime, &root);
    test_wire_file_mapping(runtime, &root, MEMORY_SEC_IMAGE, GUEST_MACHINE_X86);
    test_shared_pe_sections(runtime, &root);
    test_wire_file_mapping(runtime, &root, MEMORY_SEC_IMAGE, GUEST_MACHINE_X64);
    test_wire_completion_wait(runtime, &root);
    test_wire_registry(runtime, &root);
    test_wire_user(runtime, &root);
    CHECK(!wine_bridge_current_connection() && wine_bridge_current_process() == root.process);
#ifdef CARAFE_TEST_AUDIO_ABI
    test_audio_abi(runtime);
#endif
    test_frontend(runtime);
    test_repeat_guest_exit(runtime, &root, &fixture);
    MemoryNativeHeapStats stats;
    OK(memory_native_heap_stats(runtime, &stats));
    CHECK(stats.backing_bytes == 0);
    OK(wine_bridge_disconnect(root.connection));
    OK(wine_bridge_guest_process_begin_exit(runtime, root.object.id, 0, TEST_EXIT_CODE));
    OK(processes_guest_thread_exit(runtime, root.thread.id, TEST_EXIT_CODE));
    OK(runtime_shutdown(runtime));
    CHECK(!wine_bridge_active_runtime() && !wine_bridge_current_process());
    CHECK(!async_io_runtime_queue(runtime) && !networking_runtime(runtime));
    CHECK(!hot_path_get_graphics(runtime_hot_path(runtime)) && !hot_path_get_translation(runtime_hot_path(runtime)));
    OK(runtime_initialize(runtime));
    OK(wine_bridge_start(runtime, 0, NULL));
    check_runtime_ports(runtime);
    TestGuest wow64_root = create_guest(runtime, 0, GUEST_MACHINE_X86, NULL, NULL);
    test_game_pak_dll_mapping(runtime, &wow64_root);
    test_wire_file_mapping(runtime, &wow64_root, MEMORY_SEC_IMAGE, GUEST_MACHINE_ARM64);
    test_wire_file_mapping(runtime, &wow64_root, MEMORY_SEC_IMAGE, GUEST_MACHINE_X86);
    TestGuest wow64_child = create_guest(runtime, wow64_root.object.id, GUEST_MACHINE_X86, NULL, NULL);
    test_direct_guest_mapping(runtime, &wow64_root, &wow64_child);
    test_wire_file_mapping(runtime, &wow64_child, MEMORY_SEC_IMAGE, GUEST_MACHINE_ARM64);
    test_wire_file_mapping(runtime, &wow64_child, MEMORY_SEC_IMAGE, GUEST_MACHINE_X86);
    test_wire_file_mapping_coherence(runtime, &wow64_child);
    exit_child(runtime, &wow64_root, &wow64_child);
    OK(processes_handle_close(runtime, wow64_root.object.id, wow64_child.object.handle));
    OK(wine_bridge_disconnect(wow64_root.connection));
    OK(wine_bridge_guest_process_begin_exit(runtime, wow64_root.object.id, 0, TEST_EXIT_CODE));
    OK(processes_guest_thread_exit(runtime, wow64_root.thread.id, TEST_EXIT_CODE));
#ifdef CARAFE_TEST_SETTINGS_SAVE
    test_settings_save(runtime);
#endif
    OK(runtime_destroy(runtime));
    CHECK(sem_destroy(&ready) == 0);
    return EXIT_SUCCESS;
}
