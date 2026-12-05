#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "named_pipes.h"
#include "protocol_internal.h"
#include "registry.h"
#include "synchronization.h"

enum {
    WIRE_APC_RESULT_SIZE = 40,
    WIRE_APC_CALL_SIZE = 64,
    WIRE_APC_ASYNC_IO = 2,
    WIRE_SELECT_NONE = 0,
    WIRE_SELECT_WAIT,
    WIRE_SELECT_WAIT_ALL,
    WIRE_SELECT_SIGNAL_AND_WAIT,
    WIRE_SELECT_KEYED_WAIT,
    WIRE_SELECT_KEYED_RELEASE,
    WIRE_SELECT_ALERTABLE = 1,
    WIRE_SELECT_INTERRUPTIBLE = 2,
    WIRE_THREAD_CREATE_SUSPENDED = 1,
    WIRE_THREAD_INFO_TERMINATED = 0x02,
    WIRE_THREAD_INFO_LAST = 0x04,
    WIRE_DEFAULT_THREAD_AFFINITY = 0x0f,
    WIRE_MODIFY_STATE = 2,
    WIRE_QUERY_STATE = 1,
    WIRE_KEY_QUERY_VALUE = 1,
    WIRE_KEY_SET_VALUE = 2,
    WIRE_KEY_CREATE_SUB_KEY = 4,
    WIRE_KEY_ENUMERATE_SUB_KEYS = 8,
    WIRE_DELETE_ACCESS = 0x10000,
    WIRE_ABANDONED_WAIT = 0x80,
    WIRE_TICKS_PER_SECOND = 10000000,
    WIRE_NANOSECONDS_PER_TICK = 100,
    WIRE_NANOSECONDS_PER_MILLISECOND = 1000000
};

#define WIRE_STATUS_ALERTED UINT32_C(0x00000101)
#define WIRE_STATUS_KERNEL_APC UINT32_C(0x00000100)
#define WIRE_STATUS_THREAD_TERMINATING UINT32_C(0xc000004b)
#define WIRE_STATUS_SUSPEND_COUNT_EXCEEDED UINT32_C(0xc000004a)
#define WIRE_STATUS_NOT_SAME_OBJECT UINT32_C(0xc00001ac)
#define WIRE_STATUS_PORT_NOT_SET UINT32_C(0xc0000353)
#define WIRE_STATUS_KEY_DELETED UINT32_C(0xc000017c)
#define WIRE_CURRENT_PROCESS_TOKEN (UINT32_MAX - UINT32_C(3))
#define WIRE_CURRENT_EFFECTIVE_TOKEN (UINT32_MAX - UINT32_C(5))

enum { WIRE_TOKEN_USER = 1 };

extern RuntimeStatus processes_get_next_thread(RuntimeContext *runtime, uint32_t guest_pid, uint32_t previous_tid,
                                               uint32_t *out_next_tid) __attribute__((weak));

typedef struct WireAsyncApcCall {
    uint32_t type;
    uint32_t status;
    uint64_t user;
    uint64_t iosb;
    uint32_t information;
    uint8_t padding[36];
} WireAsyncApcCall;
_Static_assert(sizeof(WireAsyncApcCall) == WIRE_APC_CALL_SIZE, "async APC call wire size");

typedef struct WireAsyncApcResult {
    uint32_t type;
    uint32_t status;
    uint32_t information;
} WireAsyncApcResult;

static WineBridgeNtStatus publish_process_handle(WireFrame *frame, WireHandleKind kind, ServerHandle native, uint32_t id,
                                               uint32_t attributes, uint32_t *out_handle)
{
    WireHandle handle = {.kind = kind, .native = native, .identity = id,
                         .flags = wire_flags_from_attributes(attributes)};
    RuntimeStatus status = wire_publish(frame, handle, false, out_handle);
    if (status != RUNTIME_STATUS_OK) {
        RuntimeStatus cleanup = processes_handle_close(frame->connection->runtime, wire_pid(frame), native);
        if (cleanup != RUNTIME_STATUS_OK)
            return wire_status(cleanup);
    }
    return wire_status(status);
}

static WineBridgeNtStatus close_wire_handle(WireFrame *frame, uint32_t cookie)
{
    WireHandle handle;
    RuntimeStatus status = wire_lookup(frame, cookie, WIRE_HANDLE_ANY, &handle);
    if (status != RUNTIME_STATUS_OK)
        return WINE_BRIDGE_STATUS_INVALID_HANDLE;
    status = wire_remove(frame, cookie, handle.kind, &handle);
    if (status != RUNTIME_STATUS_OK)
        return status == RUNTIME_STATUS_PERMISSION_DENIED ? WIRE_STATUS_HANDLE_NOT_CLOSABLE : wire_status(status);
    if (cookie == frame->connection->completion_wait_cookie)
        frame->connection->completion_wait_cookie = 0;
    switch (handle.kind) {
    case WIRE_HANDLE_PROCESS:
    case WIRE_HANDLE_THREAD:
    case WIRE_HANDLE_WAITABLE:
        return wire_status(processes_handle_close(frame->connection->runtime, wire_pid(frame), handle.native));
    case WIRE_HANDLE_FILE:
    case WIRE_HANDLE_AFD:
    case WIRE_HANDLE_NSI: {
        const FileSystemRequest input = {.handle = handle.native};
        FileSystemReply reply;
        return file_system_execute(frame->connection->runtime, frame->connection->process,
                                   FILE_SYSTEM_OP_CLOSE, &input, &reply);
    }
    case WIRE_HANDLE_PIPE:
        return wire_status(named_pipes_close(frame->connection->runtime, frame->connection->process, handle.native));
    case WIRE_HANDLE_PORT:
        return wire_status(async_io_close_port(frame->connection->runtime, frame->connection->process, handle.native));
    default:
        return WINE_BRIDGE_STATUS_SUCCESS;
    }
}

static WineBridgeNtStatus duplicate_wire_handle(WireFrame *frame)
{
    const WireDuplicateHandleRequest *input = &frame->input.duplicate_handle;
    WireHandle source_process, destination_process;
    RuntimeStatus status = wire_lookup(frame, input->source_process, WIRE_HANDLE_PROCESS, &source_process);
    if (status == RUNTIME_STATUS_OK)
        status = wire_lookup(frame, input->destination_process, WIRE_HANDLE_PROCESS, &destination_process);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    const uint32_t process_id = wire_pid(frame);
    if ((input->source_process != WIRE_CURRENT_PROCESS && source_process.identity != process_id) ||
        (input->destination_process != WIRE_CURRENT_PROCESS && destination_process.identity != process_id))
        return WINE_BRIDGE_STATUS_NOT_IMPLEMENTED;

    WireHandleKind kind = WIRE_HANDLE_ANY;
    if (input->source_handle == WIRE_CURRENT_PROCESS)
        kind = WIRE_HANDLE_PROCESS;
    else if (input->source_handle == WIRE_CURRENT_THREAD)
        kind = WIRE_HANDLE_THREAD;
    WireHandle source;
    status = wire_lookup(frame, input->source_handle, kind, &source);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    if (source.kind != WIRE_HANDLE_PROCESS && source.kind != WIRE_HANDLE_THREAD &&
        source.kind != WIRE_HANDLE_WAITABLE)
        return WINE_BRIDGE_STATUS_NOT_IMPLEMENTED;
    if ((input->options & GUEST_DUPLICATE_CLOSE_SOURCE) && (source.flags & WIRE_HANDLE_PROTECT_FROM_CLOSE))
        return WIRE_STATUS_HANDLE_NOT_CLOSABLE;

    RuntimeContext *runtime = frame->connection->runtime;
    const GuestHandleDuplicate request = {
        .source_process = source_process.native, .destination_process = destination_process.native,
        .source_handle = source.native, .calling_thread_id = frame->connection->thread_id, .access = input->access,
        .options = input->options, .inheritable = (input->attributes & WIRE_OBJ_INHERIT) != 0
    };
    ServerHandle native;
    status = processes_handle_duplicate(runtime, process_id, &request, &native);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    if ((input->options & GUEST_DUPLICATE_CLOSE_SOURCE) && kind == WIRE_HANDLE_ANY) {
        WireHandle closed;
        status = wire_remove(frame, input->source_handle, source.kind, &closed);
    }
    if (status == RUNTIME_STATUS_OK) {
        uint32_t identity = source.identity;
        if (input->source_handle == WIRE_CURRENT_PROCESS)
            identity = process_id;
        else if (input->source_handle == WIRE_CURRENT_THREAD)
            identity = frame->connection->thread_id;
        return publish_process_handle(frame, source.kind, native, identity, input->attributes,
                                      &frame->output.duplicate_handle.handle);
    }
    RuntimeStatus cleanup = processes_handle_close(runtime, process_id, native);
    return wire_status(cleanup == RUNTIME_STATUS_OK ? status : cleanup);
}

static RuntimeStatus lookup_comparable_handle(WireFrame *frame, uint32_t cookie, WireHandle *out)
{
    WireHandleKind kind = WIRE_HANDLE_ANY;
    if (cookie == WIRE_CURRENT_PROCESS)
        kind = WIRE_HANDLE_PROCESS;
    else if (cookie == WIRE_CURRENT_THREAD)
        kind = WIRE_HANDLE_THREAD;
    RuntimeStatus status = wire_lookup(frame, cookie, kind, out);
    if (status == RUNTIME_STATUS_OK && kind != WIRE_HANDLE_ANY)
        out->identity = kind == WIRE_HANDLE_PROCESS ? wire_pid(frame) : frame->connection->thread_id;
    return status;
}

static WineBridgeNtStatus compare_wire_objects(WireFrame *frame)
{
    const WireCompareObjectsRequest *input = &frame->input.compare_objects;
    WireHandle first, second;
    RuntimeStatus status = lookup_comparable_handle(frame, input->first, &first);
    if (status == RUNTIME_STATUS_OK)
        status = lookup_comparable_handle(frame, input->second, &second);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    if (first.kind != second.kind)
        return WIRE_STATUS_NOT_SAME_OBJECT;
    if (input->first == input->second)
        return WINE_BRIDGE_STATUS_SUCCESS;
    if (first.kind == WIRE_HANDLE_PROCESS || first.kind == WIRE_HANDLE_THREAD)
        return first.identity == second.identity ? WINE_BRIDGE_STATUS_SUCCESS : WIRE_STATUS_NOT_SAME_OBJECT;
    if (first.kind != WIRE_HANDLE_WAITABLE)
        return WINE_BRIDGE_STATUS_NOT_IMPLEMENTED;

    RuntimeContext *runtime = frame->connection->runtime;
    uint32_t pid = wire_pid(frame);
    ServerObject *first_object = NULL, *second_object = NULL;
    status = processes_handle_lookup(runtime, pid, first.native, 0, &first_object);
    if (status == RUNTIME_STATUS_OK)
        status = processes_handle_lookup(runtime, pid, second.native, 0, &second_object);
    bool same = first_object == second_object;
    server_object_release(second_object);
    server_object_release(first_object);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    return same ? WINE_BRIDGE_STATUS_SUCCESS : WIRE_STATUS_NOT_SAME_OBJECT;
}

static WineBridgeNtStatus object_directory(WireFrame *frame)
{
    uint32_t *handle = &frame->directory_output.handle;
    if (frame->header->opcode == WIRE_OPEN_DIRECTORY) {
        const WireOpenDirectoryRequest *request = &frame->open_directory;
        return wire_object_directory(frame, false, request->rootdir, request->access, request->attributes,
                                     frame->data, handle);
    }
    WireAttributes attributes;
    RuntimeStatus status = wire_attributes(frame->data, &attributes);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    if (attributes.remaining.size)
        return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
    return wire_object_directory(frame, true, attributes.value.rootdir, frame->create_directory.access,
                                 attributes.value.attributes, attributes.name, handle);
}

static WineBridgeNtStatus open_process_object(WireFrame *frame, bool thread)
{
    GuestOpenRequest request = thread ?
        (GuestOpenRequest){.id = frame->input.open_thread.tid, .access = frame->input.open_thread.access} :
        (GuestOpenRequest){.id = frame->input.open_process.pid, .access = frame->input.open_process.access};
    ServerHandle native;
    WineBridgeNtStatus status = wire_call(frame, false, thread ? PROCESSES_OPEN_THREAD : PROCESSES_OPEN_PROCESS,
                                         &request, sizeof(request), &native, sizeof(native), NULL);
    if (status != WINE_BRIDGE_STATUS_SUCCESS)
        return status;
    uint32_t attributes = thread ? frame->input.open_thread.attributes : frame->input.open_process.attributes;
    if (attributes & WIRE_OBJ_INHERIT) {
        RuntimeStatus native_status = processes_handle_set_inheritable(frame->connection->runtime, wire_pid(frame),
                                                                      native, true);
        if (native_status != RUNTIME_STATUS_OK) {
            RuntimeStatus cleanup = processes_handle_close(frame->connection->runtime, wire_pid(frame), native);
            return wire_status(cleanup == RUNTIME_STATUS_OK ? native_status : cleanup);
        }
    }
    return publish_process_handle(frame, thread ? WIRE_HANDLE_THREAD : WIRE_HANDLE_PROCESS, native, request.id, attributes,
                                  thread ? &frame->output.open_thread.handle : &frame->output.open_process.handle);
}

static WineBridgeNtStatus create_thread(WireFrame *frame, int request_fd)
{
    const WireNewThreadRequest *input = &frame->input.new_thread;
    WireAttributes attributes;
    RuntimeStatus status = wire_attributes(frame->data, &attributes);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    if (attributes.remaining.size)
        return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
    WireHandle process = {.native = GUEST_CURRENT_PROCESS_HANDLE, .identity = wire_pid(frame)};
    if (input->process)
        status = wire_lookup(frame, input->process, WIRE_HANDLE_PROCESS, &process);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    if (request_fd >= 0 && process.identity != wire_pid(frame) && process.native != GUEST_CURRENT_PROCESS_HANDLE)
        return WINE_BRIDGE_STATUS_NOT_SUPPORTED;
    GuestThreadCreateRequest request = {
        .process = process.native,
        .info = {
            .access = input->access,
            .suspended = (input->flags & WIRE_THREAD_CREATE_SUSPENDED) != 0,
            .is_system = input->is_system != 0,
            .inheritable = (attributes.value.attributes & WIRE_OBJ_INHERIT) != 0
        }
    };
    GuestObjectHandle thread;
    WineBridgeNtStatus result = wire_call(frame, false, PROCESSES_CREATE_THREAD, &request, sizeof(request),
                                         &thread, sizeof(thread), NULL);
    if (result != WINE_BRIDGE_STATUS_SUCCESS)
        return result;
    uint32_t cookie;
    result = publish_process_handle(frame, WIRE_HANDLE_THREAD, thread.handle, thread.id,
                                    attributes.value.attributes, &cookie);
    if (result == WINE_BRIDGE_STATUS_SUCCESS && request_fd >= 0) {
        status = wine_bridge_stage_thread(frame->connection, thread.id, request_fd);
        if (status != RUNTIME_STATUS_OK) {
            result = close_wire_handle(frame, cookie);
            if (result == WINE_BRIDGE_STATUS_SUCCESS)
                result = wire_status(status);
        }
    }
    if (result != WINE_BRIDGE_STATUS_SUCCESS) {
        status = processes_guest_thread_exit(frame->connection->runtime, thread.id, result);
        return status == RUNTIME_STATUS_OK ? result : wire_status(status);
    }
    frame->output.new_thread.tid = thread.id;
    frame->output.new_thread.handle = cookie;
    return WINE_BRIDGE_STATUS_SUCCESS;
}

static WineBridgeNtStatus new_thread(WireFrame *frame)
{
    int request_fd = -1;
    int source = frame->input.new_thread.request_fd;
    if (source >= 0) {
        RuntimeStatus status = wine_bridge_take_client_descriptor(frame->connection, source, &request_fd);
        if (status != RUNTIME_STATUS_OK)
            return wire_status(status);
    }
    WineBridgeNtStatus result = create_thread(frame, request_fd);
    if (result != WINE_BRIDGE_STATUS_SUCCESS && request_fd >= 0 && close(request_fd) != 0)
        return WINE_BRIDGE_STATUS_IO_DEVICE_ERROR;
    return result;
}

static WineBridgeNtStatus init_thread(WireFrame *frame)
{
    WineBridgeConnection *connection = frame->connection;
    const WireInitThreadRequest *input = &frame->init_thread;
    if (frame->data.size)
        return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
    RuntimeStatus status = wine_bridge_init_thread_descriptors(connection, input->reply_fd, input->wait_fd);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    GuestClientId client_id = {.process_id = wire_pid(frame), .thread_id = connection->thread_id};
    status = processes_guest_thread_initialize(connection->runtime, client_id, input->teb, input->entry);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    uint32_t exit_code;
    status = processes_guest_thread_wait_until_runnable(connection->runtime, connection->thread_id, &exit_code);
    return status == RUNTIME_STATUS_PERMISSION_DENIED ? WIRE_STATUS_THREAD_TERMINATING : wire_status(status);
}

static uint64_t thread_system_affinity(void)
{
#if CARAFE_SWITCH_WINE_FRONTEND
    extern uintptr_t horizon_get_system_affinity_mask(void);
    return horizon_get_system_affinity_mask();
#else
    return WIRE_DEFAULT_THREAD_AFFINITY;
#endif
}

static WineBridgeNtStatus set_thread_info(WireFrame *frame)
{
    const WireSetThreadInfoRequest *input = &frame->set_thread_info;
    WireHandle handle;
    RuntimeStatus status = wire_lookup(frame, input->handle, WIRE_HANDLE_THREAD, &handle);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    const GuestThreadUpdate update = {
        .mask = input->mask, .priority = input->priority, .base_priority = input->base_priority,
        .affinity = input->affinity & thread_system_affinity(), .entry_point = input->entry_point
    };
    status = processes_guest_thread_update(frame->connection->runtime, wire_pid(frame), handle.native,
                                           frame->connection->thread_id, &update);
    return wire_status(status);
}

static WineBridgeNtStatus process_operation(WireFrame *frame, uint32_t opcode)
{
    const bool terminate = opcode == WIRE_TERMINATE_PROCESS;
    uint32_t cookie = terminate ? frame->input.terminate_process.handle : frame->input.get_process_info.handle;
    WireHandle handle;
    RuntimeStatus status = wire_lookup(frame, cookie, WIRE_HANDLE_PROCESS, &handle);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    if (terminate) {
        frame->output.terminate_process.self = cookie == WIRE_CURRENT_PROCESS || handle.identity == wire_pid(frame);
        const GuestTerminateRequest request = {
            .handle = handle.native, .exit_code = (uint32_t)frame->input.terminate_process.exit_code,
            .calling_thread_id = frame->connection->thread_id
        };
        return wire_call(frame, false, PROCESSES_TERMINATE_PROCESS, &request, sizeof(request), NULL, 0, NULL);
    }
    GuestProcessRecord result;
    WineBridgeNtStatus answer = wire_call(frame, false, PROCESSES_QUERY_PROCESS, &handle.native, sizeof(handle.native),
                                         &result, sizeof(result), NULL);
    if (answer == WINE_BRIDGE_STATUS_SUCCESS && opcode == WIRE_GET_PROCESS_DEBUG_INFO) {
        frame->output.get_process_debug_info.debug_children = 1;
        return WIRE_STATUS_PORT_NOT_SET;
    }
    if (answer == WINE_BRIDGE_STATUS_SUCCESS) {
        WireGetProcessInfoReply *output = &frame->output.get_process_info;
        output->pid = result.process_id;
        output->ppid = result.parent_process_id;
        output->peb = result.environment.native_peb;
        output->machine = result.image_machine;
        output->exit_code = (int32_t)result.exit_code;
    }
    return answer;
}

enum { WIRE_PROCESS_ALIGNMENT = 8, WIRE_NORMAL_PROCESS_PRIORITY = 8, WIRE_NO_UNIX_TASK = -1 };

typedef struct WireProcessCensus {
    WireListProcessesReply *totals;
    WineBridgeProtocolReply *reply;
    uint8_t *next_thread;
} WireProcessCensus;

static RuntimeStatus encode_census_process(void *context, const GuestProcessCensusEntry *entry)
{
    WireProcessCensus *census = context;
    WireListProcessesReply *totals = census->totals;
    const uint64_t alignment_mask = WIRE_PROCESS_ALIGNMENT - 1;
    const uint64_t start = (totals->info_size + alignment_mask) & ~alignment_mask;
    const uint64_t name_end = start + sizeof(WireProcessInfo) + entry->image_name_bytes;
    const uint64_t threads = (name_end + alignment_mask) & ~alignment_mask;
    const uint64_t end = threads + (uint64_t)entry->thread_count * sizeof(WireThreadInfo);
    if (end > UINT32_MAX || entry->handle_count > INT32_MAX)
        return RUNTIME_STATUS_LIMIT_REACHED;

    ++totals->process_count;
    totals->total_thread_count += (int32_t)entry->thread_count;
    totals->total_name_len += entry->image_name_bytes;
    totals->info_size = (uint32_t)end;
    census->next_thread = NULL;
    if (end > census->reply->capacity)
        return RUNTIME_STATUS_OK;

    uint8_t *data = census->reply->data;
    const WireProcessInfo process = {
        .start_time = entry->start_time, .name_len = entry->image_name_bytes,
        .thread_count = (int32_t)entry->thread_count, .priority = WIRE_NORMAL_PROCESS_PRIORITY,
        .pid = entry->process_id, .parent_pid = entry->parent_process_id, .session_id = WIRE_ROOT_SESSION_ID,
        .handle_count = (int32_t)entry->handle_count, .unix_pid = WIRE_NO_UNIX_TASK
    };
    memcpy(data + start, &process, sizeof(process));
    if (entry->image_name_bytes)
        memcpy(data + start + sizeof(process), entry->image_name, entry->image_name_bytes);
    memset(data + name_end, 0, (size_t)(threads - name_end));
    census->next_thread = data + threads;
    return RUNTIME_STATUS_OK;
}

static void encode_census_thread(void *context, const GuestThreadRecord *entry)
{
    WireProcessCensus *census = context;
    if (!census->next_thread)
        return;
    const WireThreadInfo thread = {
        .start_time = entry->start_time, .tid = entry->client_id.thread_id,
        .base_priority = entry->base_priority, .current_priority = entry->priority, .unix_tid = WIRE_NO_UNIX_TASK,
        .teb = entry->environment.native_teb, .entry_point = entry->entry_point
    };
    memcpy(census->next_thread, &thread, sizeof(thread));
    census->next_thread += sizeof(thread);
}

static WineBridgeNtStatus list_processes(WireFrame *frame)
{
    const GuestProcessCensusVisitor visitor = {.process = encode_census_process, .thread = encode_census_thread};
    WireProcessCensus census = {.totals = &frame->output.list_processes, .reply = frame->reply};
    RuntimeStatus status = processes_guest_visit_census(frame->connection->runtime, &visitor, &census);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    if (census.totals->info_size > frame->reply->capacity)
        return WIRE_STATUS_INFO_LENGTH_MISMATCH;
    frame->reply->size = census.totals->info_size;
    return WINE_BRIDGE_STATUS_SUCCESS;
}

static WineBridgeNtStatus thread_handle_info(WireFrame *frame)
{
    const uint32_t cookie = frame->input.get_process_info.handle;
    WireHandle handle;
    RuntimeStatus status = wire_lookup(frame, cookie, WIRE_HANDLE_THREAD, &handle);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    GuestThreadHandleInfo info;
    status = processes_guest_thread_handle_info(frame->connection->runtime, wire_pid(frame), handle.native,
                                                frame->connection->thread_id, &info);
    if (status == RUNTIME_STATUS_OK) {
        frame->output.get_object_info.access = info.access;
        frame->output.get_object_info.reference_count = info.reference_count > UINT32_MAX ?
                                                       UINT32_MAX : (uint32_t)info.reference_count;
        frame->output.get_object_info.handle_count = info.handle_count > UINT32_MAX ?
                                                    UINT32_MAX : (uint32_t)info.handle_count;
    }
    return wire_status(status);
}

static WineBridgeNtStatus thread_operation(WireFrame *frame, uint32_t opcode, uint32_t cookie)
{
    WireHandle handle;
    RuntimeStatus status = wire_lookup(frame, cookie, WIRE_HANDLE_THREAD, &handle);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    GuestThreadHandleRequest request = {.handle = handle.native, .calling_thread_id = frame->connection->thread_id};
    if (opcode == WIRE_TERMINATE_THREAD) {
        bool self;
        status = processes_guest_thread_request_self_exit(frame->connection->runtime, wire_pid(frame), handle.native,
                    request.calling_thread_id, (uint32_t)frame->input.terminate_thread.exit_code, &self);
        frame->output.terminate_thread.self = self;
        return wine_bridge_runtime_to_ntstatus(status);
    }
    if (opcode == WIRE_GET_THREAD_INFO) {
        request.access = frame->input.get_thread_info.access;
        GuestThreadRecord result;
        WineBridgeNtStatus answer = wire_call(frame, false, PROCESSES_QUERY_THREAD, &request, sizeof(request),
                                             &result, sizeof(result), NULL);
        if (answer == WINE_BRIDGE_STATUS_SUCCESS) {
            WireGetThreadInfoReply *output = &frame->output.get_thread_info;
            output->pid = result.client_id.process_id;
            output->tid = result.client_id.thread_id;
            output->teb = result.exited ? 0 : result.environment.native_teb;
            output->entry_point = result.entry_point;
            output->affinity = result.affinity ? result.affinity : thread_system_affinity();
            output->exit_code = (int32_t)result.exit_code;
            output->priority = result.priority;
            output->base_priority = result.base_priority;
            output->suspend_count = (int32_t)result.suspend_count;
            output->flags = (result.exited ? WIRE_THREAD_INFO_TERMINATED : 0) |
                            (result.last_thread ? WIRE_THREAD_INFO_LAST : 0);
        }
        return answer;
    }
    uint32_t previous;
    WineBridgeNtStatus answer = wire_call(frame, false, opcode, &request, sizeof(request),
                                         &previous, sizeof(previous), NULL);
    if (answer == WINE_BRIDGE_STATUS_SUCCESS) {
        if (opcode == WIRE_SUSPEND_THREAD)
            frame->output.suspend_thread.count = (int32_t)previous;
        else
            frame->output.resume_thread.count = (int32_t)previous;
    }
    return opcode == WIRE_SUSPEND_THREAD && answer == WINE_BRIDGE_STATUS_BUFFER_TOO_SMALL ?
           WIRE_STATUS_SUSPEND_COUNT_EXCEEDED : answer;
}

static RuntimeStatus find_next_thread(const WireFrame *frame, const GuestProcessRecord *process,
                                      uint32_t previous, bool reverse, uint32_t *out_thread)
{
    uint32_t bound = previous ? previous : UINT32_MAX;
    if (!processes_get_next_thread) {
        if (!process->live_threads)
            return RUNTIME_STATUS_NOT_FOUND;
        if (process->live_threads != 1 || process->process_id != wire_pid(frame))
            return RUNTIME_STATUS_NOT_SUPPORTED;
        uint32_t thread = frame->connection->thread_id;
        if (reverse ? thread >= bound : thread <= previous)
            return RUNTIME_STATUS_NOT_FOUND;
        *out_thread = thread;
        return RUNTIME_STATUS_OK;
    }
    RuntimeContext *runtime = frame->connection->runtime;
    if (!reverse)
        return processes_get_next_thread(runtime, process->process_id, previous, out_thread);
    uint32_t candidate = 0;
    RuntimeStatus status;
    while ((status = processes_get_next_thread(runtime, process->process_id, candidate, out_thread)) == RUNTIME_STATUS_OK &&
           *out_thread < bound)
        candidate = *out_thread;
    if (status != RUNTIME_STATUS_OK && status != RUNTIME_STATUS_NOT_FOUND)
        return status;
    *out_thread = candidate;
    return candidate ? RUNTIME_STATUS_OK : RUNTIME_STATUS_NOT_FOUND;
}

static WineBridgeNtStatus get_next_thread(WireFrame *frame)
{
    const WireGetNextThreadRequest *request = &frame->get_next_thread;
    if (request->flags > 1)
        return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
    WireHandle process;
    RuntimeStatus status = wire_lookup(frame, request->process, WIRE_HANDLE_PROCESS, &process);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    RuntimeContext *runtime = frame->connection->runtime;
    GuestProcessRecord process_record;
    status = processes_guest_process_query(runtime, wire_pid(frame), process.native, &process_record);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    uint32_t previous = 0;
    if (request->last) {
        WireHandle thread;
        status = wire_lookup(frame, request->last, WIRE_HANDLE_THREAD, &thread);
        if (status != RUNTIME_STATUS_OK)
            return wire_status(status);
        previous = request->last == WIRE_CURRENT_THREAD ? frame->connection->thread_id : thread.identity;
    }
    uint32_t thread_id;
    status = find_next_thread(frame, &process_record, previous, request->flags != 0, &thread_id);
    if (status == RUNTIME_STATUS_NOT_FOUND)
        return WIRE_STATUS_NO_MORE_ENTRIES;
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    ServerHandle native;
    status = processes_guest_thread_open(runtime, wire_pid(frame), thread_id, request->access, &native);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    if (request->attributes & WIRE_OBJ_INHERIT) {
        status = processes_handle_set_inheritable(runtime, wire_pid(frame), native, true);
        if (status != RUNTIME_STATUS_OK) {
            RuntimeStatus cleanup = processes_handle_close(runtime, wire_pid(frame), native);
            return wire_status(cleanup == RUNTIME_STATUS_OK ? status : cleanup);
        }
    }
    return publish_process_handle(frame, WIRE_HANDLE_THREAD, native, thread_id, request->attributes,
                                  &frame->output.open_thread.handle);
}

static RuntimeStatus current_sync_thread(WireFrame *frame, SynchronizationThread **out_thread)
{
    return processes_guest_thread_synchronization(frame->connection->runtime, frame->connection->thread_id, out_thread);
}

static uint32_t synchronization_access(uint32_t access)
{
    if (access & (WIRE_GENERIC_READ | WIRE_GENERIC_ALL))
        access |= WIRE_SYNCHRONIZE | WIRE_QUERY_STATE;
    if (access & (WIRE_GENERIC_WRITE | WIRE_GENERIC_ALL))
        access |= WIRE_SYNCHRONIZE | WIRE_MODIFY_STATE;
    return access;
}

static WineBridgeNtStatus publish_waitable(WireFrame *frame, ServerObject *object, uint32_t access, uint32_t flags,
                                          uint32_t *out_handle)
{
    ServerHandle native;
    RuntimeStatus status = processes_handle_allocate(frame->connection->runtime, wire_pid(frame), object,
                                                     synchronization_access(access), (flags & WIRE_OBJ_INHERIT) != 0,
                                                     &native);
    server_object_release(object);
    return status == RUNTIME_STATUS_OK ? publish_process_handle(frame, WIRE_HANDLE_WAITABLE, native, 0, flags, out_handle) :
                                        wire_status(status);
}

static WineBridgeNtStatus waitable_name(WireFrame *frame, uint32_t root, uint32_t attributes, WineBridgeBytes input,
                                        char **out_name)
{
    uint16_t *name;
    size_t units;
    WineBridgeNtStatus status = wire_scoped_name(frame, root, attributes, input, &name, &units);
    if (status != WINE_BRIDGE_STATUS_SUCCESS)
        return status;
    RuntimeStatus converted = wire_utf8((WineBridgeBytes){name, units * sizeof(*name)}, out_name);
    free(name);
    return wire_status(converted);
}

static WineBridgeNtStatus create_waitable(WireFrame *frame, uint32_t opcode, uint32_t access,
                                         SynchronizationCreateRequest request, uint32_t *out_handle)
{
    WireAttributes attributes;
    RuntimeStatus status = wire_attributes(frame->data, &attributes);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    if (attributes.remaining.size)
        return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
    char *name;
    WineBridgeNtStatus result = waitable_name(frame, attributes.value.rootdir, attributes.value.attributes,
                                              attributes.name, &name);
    if (result != WINE_BRIDGE_STATUS_SUCCESS)
        return result;
    request.name = name;
    SynchronizationCreateReply reply;
    result = wire_call(frame, false, opcode, &request, sizeof(request), &reply, sizeof(reply), NULL);
    free(name);
    if (result != WINE_BRIDGE_STATUS_SUCCESS)
        return result;
    if (!reply.created && !(attributes.value.attributes & WIRE_OBJ_OPENIF)) {
        server_object_release(reply.object);
        return WINE_BRIDGE_STATUS_NAME_COLLISION;
    }
    result = publish_waitable(frame, reply.object, access, attributes.value.attributes, out_handle);
    return result == WINE_BRIDGE_STATUS_SUCCESS && !reply.created ? WIRE_STATUS_OBJECT_NAME_EXISTS : result;
}

static WineBridgeNtStatus open_waitable(WireFrame *frame, uint32_t opcode, uint32_t access, uint32_t attributes,
                                       uint32_t root, uint32_t *out_handle)
{
    char *name;
    WineBridgeNtStatus result = waitable_name(frame, root, attributes, frame->data, &name);
    if (result != WINE_BRIDGE_STATUS_SUCCESS || !name)
        return result == WINE_BRIDGE_STATUS_SUCCESS ? WINE_BRIDGE_STATUS_INVALID_PARAMETER : result;
    SynchronizationOpenRequest request = {.name = name};
    ServerObject *object;
    result = wire_call(frame, false, opcode, &request, sizeof(request), &object, sizeof(object), NULL);
    free(name);
    if (result != WINE_BRIDGE_STATUS_SUCCESS)
        return result == WINE_BRIDGE_STATUS_INVALID_HANDLE ? WIRE_STATUS_OBJECT_NAME_NOT_FOUND : result;
    return publish_waitable(frame, object, access, attributes, out_handle);
}

static RuntimeStatus reference_waitable(WireFrame *frame, uint32_t cookie, uint32_t access, ServerObject **out_object)
{
    WireHandle handle;
    RuntimeStatus status = wire_lookup(frame, cookie, WIRE_HANDLE_ANY, &handle);
    if (status != RUNTIME_STATUS_OK)
        return status;
    if (handle.kind != WIRE_HANDLE_WAITABLE && handle.kind != WIRE_HANDLE_PROCESS && handle.kind != WIRE_HANDLE_THREAD)
        return RUNTIME_STATUS_NOT_SUPPORTED;
    status = processes_handle_lookup(frame->connection->runtime, wire_pid(frame), handle.native, access, out_object);
    if (status == RUNTIME_STATUS_OK && !synchronization_wait_queue(*out_object)) {
        server_object_release(*out_object);
        *out_object = NULL;
        return RUNTIME_STATUS_NOT_FOUND;
    }
    return status;
}

static WineBridgeNtStatus run_event(WireFrame *frame, ServerObject *object)
{
    if (frame->header->opcode == WIRE_EVENT_OP) {
        int32_t operation = frame->input.event_op.op;
        if (operation < SYNCHRONIZATION_PULSE_EVENT || operation > SYNCHRONIZATION_RESET_EVENT)
            return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
        SynchronizationEventRequest request = {.object = object, .operation = (SynchronizationEventOperation)operation};
        bool previous = false;
        WineBridgeNtStatus answer = wire_call(frame, true, SYNCHRONIZATION_EVENT_OP, &request, sizeof(request),
                                              &previous, sizeof(previous), NULL);
        frame->output.event_op.state = previous;
        return answer;
    }
    SynchronizationObjectRequest request = {.object = object};
    SynchronizationEventState state = {0};
    WineBridgeNtStatus answer = wire_call(frame, true, SYNCHRONIZATION_QUERY_EVENT, &request, sizeof(request),
                                          &state, sizeof(state), NULL);
    frame->output.query_event.manual_reset = state.manual_reset;
    frame->output.query_event.state = state.signaled;
    return answer;
}

static WineBridgeNtStatus run_mutex(WireFrame *frame, ServerObject *object)
{
    SynchronizationMutexRequest request = {.object = object};
    RuntimeStatus status = current_sync_thread(frame, &request.thread);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    if (frame->header->opcode == WIRE_RELEASE_MUTEX)
        return wire_call(frame, true, SYNCHRONIZATION_RELEASE_MUTEX, &request, sizeof(request),
                         &frame->output.release_mutex.prev_count, sizeof(uint32_t), NULL);
    SynchronizationMutexState state = {0};
    WineBridgeNtStatus answer = wire_call(frame, true, SYNCHRONIZATION_QUERY_MUTEX, &request, sizeof(request),
                                          &state, sizeof(state), NULL);
    frame->output.query_mutex.count = state.recursion;
    frame->output.query_mutex.owned = state.owned_by_thread;
    frame->output.query_mutex.abandoned = state.abandoned;
    return answer;
}

static WineBridgeNtStatus run_semaphore(WireFrame *frame, ServerObject *object)
{
    if (frame->header->opcode == WIRE_RELEASE_SEMAPHORE) {
        SynchronizationSemaphoreRequest request = {.object = object, .count = frame->input.release_semaphore.count};
        return wire_call(frame, true, SYNCHRONIZATION_RELEASE_SEMAPHORE, &request, sizeof(request),
                         &frame->output.release_semaphore.prev_count, sizeof(uint32_t), NULL);
    }
    SynchronizationObjectRequest request = {.object = object};
    SynchronizationSemaphoreState state = {0};
    WineBridgeNtStatus answer = wire_call(frame, true, SYNCHRONIZATION_QUERY_SEMAPHORE, &request, sizeof(request),
                                          &state, sizeof(state), NULL);
    frame->output.query_semaphore.current = state.count;
    frame->output.query_semaphore.max = state.maximum;
    return answer;
}

static WineBridgeNtStatus run_timer(WireFrame *frame, ServerObject *object)
{
    SynchronizationObjectRequest request = {.object = object};
    bool previous = false;
    switch (frame->header->opcode) {
    case WIRE_SET_TIMER: {
        const WireSetTimerRequest *input = &frame->input.set_timer;
        if (input->callback || input->arg)
            return WINE_BRIDGE_STATUS_NOT_IMPLEMENTED;
        if (input->period < 0)
            return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
        SynchronizationTimerRequest timer = {
            .object = object, .period_nanoseconds = (uint64_t)input->period * WIRE_NANOSECONDS_PER_MILLISECOND
        };
        RuntimeStatus status = wire_timeout(input->expire, false, &timer.delay_nanoseconds);
        if (status != RUNTIME_STATUS_OK)
            return wire_status(status);
        WineBridgeNtStatus answer = wire_call(frame, false, SYNCHRONIZATION_SET_TIMER, &timer, sizeof(timer),
                                              &previous, sizeof(previous), NULL);
        frame->output.set_timer.signaled = previous;
        return answer;
    }
    case WIRE_CANCEL_TIMER: {
        WineBridgeNtStatus answer = wire_call(frame, false, SYNCHRONIZATION_CANCEL_TIMER, &request, sizeof(request),
                                              &previous, sizeof(previous), NULL);
        frame->output.cancel_timer.signaled = previous;
        return answer;
    }
    default: {
        SynchronizationTimerState state;
        WineBridgeNtStatus answer = wire_call(frame, false, SYNCHRONIZATION_QUERY_TIMER, &request, sizeof(request),
                                              &state, sizeof(state), NULL);
        if (answer != WINE_BRIDGE_STATUS_SUCCESS)
            return answer;
        frame->output.get_timer_info.signaled = state.signaled;
        if (state.armed) {
            struct timespec time;
            if (clock_gettime(CLOCK_MONOTONIC, &time))
                return WINE_BRIDGE_STATUS_IO_DEVICE_ERROR;
            int64_t now = (int64_t)time.tv_sec * WIRE_TICKS_PER_SECOND + time.tv_nsec / WIRE_NANOSECONDS_PER_TICK;
            int64_t remaining = (int64_t)(state.remaining_nanoseconds / WIRE_NANOSECONDS_PER_TICK);
            frame->output.get_timer_info.when = remaining <= INT64_MAX - now ? -(now + remaining) : -INT64_MAX;
        }
        return answer;
    }
    }
}

static WineBridgeNtStatus operate_waitable(WireFrame *frame, uint32_t handle, uint32_t access,
                                          WineBridgeNtStatus (*run)(WireFrame *, ServerObject *))
{
    ServerObject *object;
    RuntimeStatus status = reference_waitable(frame, handle, access, &object);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    WineBridgeNtStatus answer = run(frame, object);
    server_object_release(object);
    return answer;
}

static RuntimeStatus select_handles(WireFrame *frame, SynchronizationSelectRequest *request, ServerObject **objects,
                                    const uint8_t *operation, size_t size)
{
    if (!size)
        return RUNTIME_STATUS_OK;
    uint32_t opcode;
    if (size < sizeof(opcode))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    memcpy(&opcode, operation, sizeof(opcode));
    operation += sizeof(opcode);
    size -= sizeof(opcode);
    uint32_t handles[SYNCHRONIZATION_MAX_WAIT_OBJECTS];
    switch (opcode) {
    case WIRE_SELECT_NONE:
        return size ? RUNTIME_STATUS_INVALID_ARGUMENT : RUNTIME_STATUS_OK;
    case WIRE_SELECT_WAIT:
    case WIRE_SELECT_WAIT_ALL: {
        if (!size || size % sizeof(*handles) || size > sizeof(handles))
            return RUNTIME_STATUS_INVALID_ARGUMENT;
        memcpy(handles, operation, size);
        request->wait_all = opcode == WIRE_SELECT_WAIT_ALL;
        for (size_t index = 0; index < size / sizeof(*handles); ++index) {
            RuntimeStatus status = reference_waitable(frame, handles[index], WIRE_SYNCHRONIZE, &objects[index]);
            if (status != RUNTIME_STATUS_OK)
                return status;
            ++request->count;
        }
        return RUNTIME_STATUS_OK;
    }
    case WIRE_SELECT_SIGNAL_AND_WAIT: {
        if (size != sizeof(*handles) && size != 2 * sizeof(*handles))
            return RUNTIME_STATUS_INVALID_ARGUMENT;
        memcpy(handles, operation, size);
        RuntimeStatus status = reference_waitable(frame, handles[0], WIRE_SYNCHRONIZE, &objects[0]);
        if (status != RUNTIME_STATUS_OK)
            return status;
        request->count = 1;
        return size == sizeof(*handles) ? RUNTIME_STATUS_OK :
            reference_waitable(frame, handles[1], WIRE_MODIFY_STATE, &request->signal);
    }
    case WIRE_SELECT_KEYED_WAIT:
    case WIRE_SELECT_KEYED_RELEASE: {
        uint64_t key;
        if (size != sizeof(*handles) + sizeof(key))
            return RUNTIME_STATUS_INVALID_ARGUMENT;
        memcpy(handles, operation, sizeof(*handles));
        memcpy(&key, operation + sizeof(*handles), sizeof(key));
        if (key > UINTPTR_MAX)
            return RUNTIME_STATUS_INVALID_ARGUMENT;
        request->key = (uintptr_t)key;
        request->release_key = opcode == WIRE_SELECT_KEYED_RELEASE;
        return reference_waitable(frame, handles[0], WIRE_SYNCHRONIZE, &request->keyed_event);
    }
    default:
        return RUNTIME_STATUS_NOT_SUPPORTED;
    }
}

static WineBridgeNtStatus select_result(WireFrame *frame, SynchronizationWaitResult result)
{
    frame->output.select.signaled = 1;
    switch (result.reason) {
    case SYNCHRONIZATION_SIGNALED:
        return (WineBridgeNtStatus)result.index;
    case SYNCHRONIZATION_ABANDONED:
        return WIRE_ABANDONED_WAIT + (WineBridgeNtStatus)result.index;
    case SYNCHRONIZATION_TIMED_OUT:
        return WIRE_STATUS_TIMEOUT;
    case SYNCHRONIZATION_ALERTED:
        return WIRE_STATUS_ALERTED;
    case SYNCHRONIZATION_THREAD_EXITED:
        return WIRE_STATUS_THREAD_TERMINATING;
    default:
        return WINE_BRIDGE_STATUS_NOT_IMPLEMENTED;
    }
}

static RuntimeStatus finish_async_apc(WireFrame *frame, AsyncQueue *queue)
{
    WineBridgeConnection *connection = frame->connection;
    uint32_t cookie = frame->input.select.prev_apc;
    if (!cookie)
        return connection->async_apc_operation.id || connection->async_apc_completed ?
            RUNTIME_STATUS_INVALID_ARGUMENT : RUNTIME_STATUS_OK;
    if ((!connection->async_apc_operation.id && !connection->async_apc_completed) ||
        cookie != connection->async_apc_cookie)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    WireAsyncApcResult result;
    memcpy(&result, frame->data.data, sizeof(result));
    if (result.type != WIRE_APC_ASYNC_IO || result.status == ASYNC_STATUS_ALERTED)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    if (connection->async_apc_completed) {
        connection->async_apc_completed = false;
        return RUNTIME_STATUS_OK;
    }
    RuntimeStatus status = async_queue_set_result(queue, wire_pid(frame), connection->async_apc_operation.id,
                                                   (AsyncResult){result.status, result.information}, true);
    if (status == RUNTIME_STATUS_OK)
        connection->async_apc_operation = (AsyncOperation){0};
    return status;
}

static void send_async_apc(WireFrame *frame, const AsyncOperation *operation, AsyncResult result, bool completed)
{
    WineBridgeConnection *connection = frame->connection;
    if (++connection->async_apc_cookie == 0)
        ++connection->async_apc_cookie;
    connection->async_apc_operation = completed ? (AsyncOperation){0} : *operation;
    connection->async_apc_completed = completed;
    connection->async_read_delivered = false;
    const WireAsyncApcCall call = {
        .type = WIRE_APC_ASYNC_IO, .status = result.status,
        .user = operation->registration.user, .iosb = completed ? 0 : operation->registration.iosb,
        .information = (uint32_t)result.information
    };
    memcpy(frame->reply->data, &call, sizeof(call));
    frame->reply->size = sizeof(call);
    frame->output.select.apc_handle = connection->async_apc_cookie;
    frame->output.select.signaled = 1;
}

static RuntimeStatus retry_pipe_write(WireFrame *frame, const AsyncOperation *operation,
                                      WirePipeWrite *write, AsyncResult *out_result)
{
    WineBridgeConnection *connection = frame->connection;
    RuntimeStatus status = named_pipes_retry(connection->runtime, connection->process, operation,
                                             write->data, write->size, &write->transferred, out_result);
    if (status == RUNTIME_STATUS_OK && out_result->status == ASYNC_STATUS_PENDING)
        wire_keep_pipe_write(frame, operation->id, write);
    else
        free(write);
    return status;
}

static WineBridgeNtStatus wait_for_selection(WireFrame *frame, SynchronizationSelectRequest request, AsyncQueue *queue)
{
    for (;;) {
        SynchronizationWaitResult result;
        WineBridgeNtStatus answer = wire_call(frame, true, SYNCHRONIZATION_SELECT, &request, sizeof(request),
                                              &result, sizeof(result), NULL);
        if (answer != WINE_BRIDGE_STATUS_SUCCESS)
            return answer;
        if (result.reason != SYNCHRONIZATION_KERNEL_APC || result.apc != WINE_BRIDGE_ASYNC_APC)
            return select_result(frame, result);
        AsyncOperation operation;
        AsyncResult completion;
        RuntimeStatus status = async_queue_take_ready(queue, wire_pid(frame), frame->connection->thread_id,
                                                       &operation, &completion);
        if (status == RUNTIME_STATUS_OK) {
            if (frame->reply->capacity < WIRE_APC_CALL_SIZE) {
                status = async_queue_set_result(queue, wire_pid(frame), operation.id,
                                                (AsyncResult){WINE_BRIDGE_STATUS_BUFFER_TOO_SMALL, 0}, true);
                return status == RUNTIME_STATUS_OK ? WINE_BRIDGE_STATUS_BUFFER_TOO_SMALL : wire_status(status);
            }
            WirePipeWrite *write = wire_take_pipe_write(frame, operation.id);
            if (!write) {
                send_async_apc(frame, &operation, completion, false);
                return WIRE_STATUS_KERNEL_APC;
            }
            status = retry_pipe_write(frame, &operation, write, &completion);
            if (status == RUNTIME_STATUS_OK && completion.status != ASYNC_STATUS_PENDING) {
                send_async_apc(frame, &operation, completion, true);
                return WIRE_STATUS_KERNEL_APC;
            }
        }
        if (status != RUNTIME_STATUS_OK && status != RUNTIME_STATUS_NOT_FOUND)
            return wire_status(status);
        request.signal = NULL;
        status = wire_timeout(frame->input.select.timeout, true, &request.timeout_nanoseconds);
        if (status != RUNTIME_STATUS_OK)
            return wire_status(status);
    }
}

static WineBridgeNtStatus select_wait(WireFrame *frame)
{
    const WireSelectRequest *input = &frame->input.select;
    if (frame->data.size < WIRE_APC_RESULT_SIZE || input->size > frame->data.size - WIRE_APC_RESULT_SIZE)
        return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
    if (input->flags & ~(WIRE_SELECT_ALERTABLE | WIRE_SELECT_INTERRUPTIBLE))
        return WINE_BRIDGE_STATUS_NOT_IMPLEMENTED;
    size_t context_size = frame->data.size - WIRE_APC_RESULT_SIZE - input->size;
    if (context_size) {
        if (input->size || input->timeout || input->flags != WIRE_SELECT_INTERRUPTIBLE ||
            (context_size != WIRE_THREAD_CONTEXT_SIZE && context_size != 2 * WIRE_THREAD_CONTEXT_SIZE))
            return WINE_BRIDGE_STATUS_NOT_IMPLEMENTED;
        uint32_t exit_code;
        RuntimeStatus gate = processes_guest_thread_wait_until_runnable(frame->connection->runtime,
                                                                       frame->connection->thread_id, &exit_code);
        frame->output.select.signaled = 1;
        return gate == RUNTIME_STATUS_PERMISSION_DENIED ? WIRE_STATUS_THREAD_TERMINATING : wire_status(gate);
    }
    ServerObject *objects[SYNCHRONIZATION_MAX_WAIT_OBJECTS];
    SynchronizationSelectRequest request = {.objects = objects, .alertable = (input->flags & WIRE_SELECT_ALERTABLE) != 0};
    RuntimeStatus status = current_sync_thread(frame, &request.thread);
    const uint8_t *operation = (const uint8_t *)frame->data.data + WIRE_APC_RESULT_SIZE;
    if (status == RUNTIME_STATUS_OK)
        status = wire_timeout(input->timeout, true, &request.timeout_nanoseconds);
    if (status == RUNTIME_STATUS_OK)
        status = select_handles(frame, &request, objects, operation, input->size);
    AsyncQueue *queue = async_io_runtime_queue(frame->connection->runtime);
    if (status == RUNTIME_STATUS_OK)
        status = finish_async_apc(frame, queue);
    WineBridgeNtStatus answer = wire_status(status);
    if (status == RUNTIME_STATUS_OK)
        answer = wait_for_selection(frame, request, queue);
    uint32_t selection[2];
    if (answer == WINE_BRIDGE_STATUS_SUCCESS && input->size == sizeof(selection)) {
        memcpy(selection, operation, sizeof(selection));
        if (selection[0] == WIRE_SELECT_WAIT)
            answer = wire_finish_pipe_wait(frame, selection[1]);
    }
    for (size_t index = 0; index < request.count; ++index)
        server_object_release(objects[index]);
    server_object_release(request.signal);
    server_object_release(request.keyed_event);
    return answer;
}

static bool registry_access(uint32_t access, uint32_t required)
{
    const uint32_t all_rights = WIRE_GENERIC_ALL | WIRE_MAXIMUM_ALLOWED;
    if (access & (WIRE_GENERIC_READ | all_rights))
        access |= WIRE_KEY_QUERY_VALUE | WIRE_KEY_ENUMERATE_SUB_KEYS;
    if (access & (WIRE_GENERIC_WRITE | all_rights))
        access |= WIRE_KEY_SET_VALUE | WIRE_KEY_CREATE_SUB_KEY;
    if (access & all_rights)
        access |= WIRE_DELETE_ACCESS;
    return (access & required) == required;
}

static WineBridgeNtStatus get_registry_value(WireFrame *frame, const RegistryServerRequest *request)
{
    size_t capacity = frame->reply->capacity;
    if (capacity > SIZE_MAX - sizeof(RegistryServerReply))
        return WINE_BRIDGE_STATUS_BUFFER_TOO_SMALL;
    RegistryServerReply local;
    RegistryServerReply *output = capacity ? malloc(sizeof(*output) + capacity) : &local;
    if (!output)
        return WINE_BRIDGE_STATUS_NO_MEMORY;
    size_t written;
    WineBridgeNtStatus status = wire_call(frame, false, REGISTRY_OPCODE_QUERY_VALUE, request, sizeof(*request),
                                         output, sizeof(*output) + capacity, &written);
    if (status == WINE_BRIDGE_STATUS_BUFFER_TOO_SMALL && written == sizeof(*output) && capacity &&
        output->value_size > capacity && output->value_size <= UINT32_MAX &&
        output->value_size <= SIZE_MAX - sizeof(*output)) {
        size_t required = output->value_size;
        RegistryServerReply *expanded = realloc(output, sizeof(*output) + required);
        if (!expanded) {
            free(output);
            return WINE_BRIDGE_STATUS_NO_MEMORY;
        }
        output = expanded;
        status = wire_call(frame, false, REGISTRY_OPCODE_QUERY_VALUE, request, sizeof(*request),
                           output, sizeof(*output) + required, &written);
    }
    if (written >= sizeof(*output) && output->value_size <= UINT32_MAX) {
        frame->output.get_key_value.type = (int32_t)output->value_type;
        frame->output.get_key_value.total = (uint32_t)output->value_size;
        if (status == WINE_BRIDGE_STATUS_SUCCESS && written - sizeof(*output) == output->value_size) {
            size_t copied = output->value_size < capacity ? output->value_size : capacity;
            if (copied)
                memcpy(frame->reply->data, output + 1, copied);
            frame->reply->size = copied;
        } else if (status == WINE_BRIDGE_STATUS_BUFFER_TOO_SMALL && !capacity) {
            status = WINE_BRIDGE_STATUS_SUCCESS;
        }
    }
    if (capacity)
        free(output);
    if (status == WINE_BRIDGE_STATUS_INVALID_HANDLE) {
        frame->output.get_key_value.type = -1;
        return WIRE_STATUS_OBJECT_NAME_NOT_FOUND;
    }
    return status;
}

static RegistryInformation registry_information(bool value, uint32_t info_class)
{
    static const RegistryInformation keys[] = {
        REGISTRY_KEY_BASIC_INFORMATION, REGISTRY_KEY_NODE_INFORMATION, REGISTRY_KEY_FULL_INFORMATION,
        REGISTRY_KEY_NAME_INFORMATION, REGISTRY_KEY_CACHED_INFORMATION
    };
    static const RegistryInformation values[] = {
        REGISTRY_VALUE_BASIC_INFORMATION, REGISTRY_VALUE_FULL_INFORMATION, REGISTRY_VALUE_PARTIAL_INFORMATION
    };
    size_t count = value ? sizeof(values) / sizeof(*values) : sizeof(keys) / sizeof(*keys);
    return info_class < count ? (value ? values[info_class] : keys[info_class]) : REGISTRY_ENUMERATION;
}

static void encode_registry_information(WireFrame *frame, const RegistryServerReply *result, bool value)
{
    if (value) {
        size_t name_bytes = result->name_size < frame->reply->size ? result->name_size : frame->reply->size;
        frame->output.enum_key_value.type = result->value_type;
        frame->output.enum_key_value.total = (uint32_t)result->information_size;
        frame->output.enum_key_value.namelen = (uint32_t)name_bytes;
        return;
    }
    WireEnumKeyReply *output = &frame->output.enum_key;
    const RegistryKeyStatistics *statistics = &result->statistics;
    output->subkeys = (uint32_t)statistics->subkeys;
    output->max_subkey = (uint32_t)statistics->longest_subkey;
    output->max_class = (uint32_t)statistics->longest_class;
    output->values = (uint32_t)statistics->values;
    output->max_value = (uint32_t)statistics->longest_value;
    output->max_data = (uint32_t)statistics->largest_data;
    output->modif = statistics->last_write_time;
    output->total = (uint32_t)result->information_size;
    output->namelen = (uint32_t)result->name_size;
}

static WineBridgeNtStatus read_registry_information(WireFrame *frame, const RegistryServerRequest *request, bool value)
{
    enum { LOCAL_PAYLOAD_SIZE = 1024 };
    RegistryServerReply local;
    unsigned char storage[sizeof(local) + LOCAL_PAYLOAD_SIZE];
    const size_t capacity = frame->reply->capacity;
    if (capacity > SIZE_MAX - sizeof(local))
        return WINE_BRIDGE_STATUS_BUFFER_TOO_SMALL;
    unsigned char *buffer = capacity <= LOCAL_PAYLOAD_SIZE ? storage : malloc(sizeof(local) + capacity);
    if (!buffer)
        return WINE_BRIDGE_STATUS_NO_MEMORY;
    size_t written;
    WineBridgeNtStatus status = wire_call(frame, false, value ? REGISTRY_OPCODE_ENUM_VALUE : REGISTRY_OPCODE_ENUM_KEY,
        request, sizeof(*request), buffer, sizeof(local) + capacity, &written);
    if (status == WINE_BRIDGE_STATUS_SUCCESS && written < sizeof(local))
        status = WINE_BRIDGE_STATUS_UNSUCCESSFUL;
    if (status == WINE_BRIDGE_STATUS_SUCCESS) {
        memcpy(&local, buffer, sizeof(local));
        frame->reply->size = written - sizeof(local);
        if (frame->reply->size)
            memcpy(frame->reply->data, buffer + sizeof(local), frame->reply->size);
        encode_registry_information(frame, &local, value);
    }
    if (buffer != storage)
        free(buffer);
    if (status == WINE_BRIDGE_STATUS_INVALID_HANDLE)
        return WIRE_STATUS_NO_MORE_ENTRIES;
    return status == WINE_BRIDGE_STATUS_INVALID_PARAMETER ? WIRE_STATUS_KEY_DELETED : status;
}

static WineBridgeNtStatus query_registry_information(WireFrame *frame, bool value)
{
    const WireEnumKeyRequest *input = value ? &frame->input.enum_key_value : &frame->input.enum_key;
    RegistryInformation information = registry_information(value, input->info_class);
    if (frame->data.size || information == REGISTRY_ENUMERATION)
        return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
    bool self = !value && input->index == -1;
    WireHandle key;
    RuntimeStatus status = wire_lookup(frame, input->hkey, WIRE_HANDLE_KEY, &key);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    uint32_t access = value ? WIRE_KEY_QUERY_VALUE : WIRE_KEY_ENUMERATE_SUB_KEYS;
    if (!self && !registry_access(key.access, access))
        return WINE_BRIDGE_STATUS_ACCESS_DENIED;
    if (!self && input->index < 0)
        return WIRE_STATUS_NO_MORE_ENTRIES;
    const RegistryServerRequest request = {.key = key.native, .index = self ? SIZE_MAX : (size_t)input->index,
                                           .information = information};
    return read_registry_information(frame, &request, value);
}

static WineBridgeNtStatus registry_operation(WireFrame *frame, uint32_t cookie, uint32_t required,
                                            WineBridgeBytes name, RegistryServerRequest request)
{
    uint32_t opcode = frame->header->opcode;
    if (cookie) {
        WireHandle key;
        RuntimeStatus status = wire_lookup(frame, cookie, WIRE_HANDLE_KEY, &key);
        if (status != RUNTIME_STATUS_OK)
            return wire_status(status);
        if (!registry_access(key.access, required))
            return WINE_BRIDGE_STATUS_ACCESS_DENIED;
        request.key = key.native;
    } else if (opcode != WIRE_CREATE_KEY && opcode != WIRE_OPEN_KEY) {
        return WINE_BRIDGE_STATUS_INVALID_HANDLE;
    }

    uint16_t *characters;
    RuntimeStatus status = wire_utf16(name, &characters, &request.name.units);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    request.name.data = characters;
    request.name.encoding = REGISTRY_UTF16;
    RegistryServerReply reply;
    WineBridgeNtStatus answer;
    if (opcode == WIRE_CREATE_KEY || opcode == WIRE_OPEN_KEY) {
        answer = wire_call(frame, false, opcode, &request, sizeof(request), &reply, sizeof(reply), NULL);
        if (answer == WINE_BRIDGE_STATUS_SUCCESS) {
            WireHandle handle = {
                .kind = WIRE_HANDLE_KEY, .native = reply.key.key,
                .access = opcode == WIRE_CREATE_KEY ? frame->input.create_key.access : frame->input.open_key.access
            };
            answer = wire_status(wire_publish(frame, handle, false, opcode == WIRE_CREATE_KEY ?
                                              &frame->output.create_key.hkey : &frame->output.open_key.hkey));
            if (answer == WINE_BRIDGE_STATUS_SUCCESS && opcode == WIRE_CREATE_KEY && !reply.key.created)
                answer = WIRE_STATUS_OBJECT_NAME_EXISTS;
        } else if (answer == WINE_BRIDGE_STATUS_INVALID_HANDLE) {
            answer = WIRE_STATUS_OBJECT_NAME_NOT_FOUND;
        }
    } else if (opcode == WIRE_GET_KEY_VALUE) {
        answer = get_registry_value(frame, &request);
    } else {
        answer = wire_call(frame, false, opcode, &request, sizeof(request), NULL, 0, NULL);
    }
    free(characters);
    return answer;
}

static WineBridgeNtStatus local_user_token_sid(WireFrame *frame)
{
    const WireGetTokenSidRequest *request = &frame->input.get_token_sid;
    if (frame->data.size)
        return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
    if (request->handle != WIRE_CURRENT_PROCESS_TOKEN && request->handle != WIRE_CURRENT_EFFECTIVE_TOKEN)
        return WINE_BRIDGE_STATUS_INVALID_HANDLE;
    if (request->which_sid != WIRE_TOKEN_USER)
        return WINE_BRIDGE_STATUS_NOT_IMPLEMENTED;
    size_t size;
    const uint8_t *sid = registry_local_user_sid(&size);
    frame->output.get_token_sid.sid_length = (uint32_t)size;
    if (frame->reply->capacity < size)
        return WINE_BRIDGE_STATUS_BUFFER_TOO_SMALL;
    memcpy(frame->reply->data, sid, size);
    frame->reply->size = size;
    return WINE_BRIDGE_STATUS_SUCCESS;
}

static WineBridgeNtStatus registry_request(WireFrame *frame)
{
    switch (frame->header->opcode) {
    case WIRE_CREATE_KEY: {
        WireAttributes attributes;
        RuntimeStatus status = wire_attributes(frame->data, &attributes);
        if (status != RUNTIME_STATUS_OK)
            return wire_status(status);
        if (attributes.remaining.size % sizeof(uint16_t))
            return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
        if (attributes.remaining.size)
            return WINE_BRIDGE_STATUS_NOT_IMPLEMENTED;
        RegistryServerRequest request = {.options = frame->input.create_key.options};
        return registry_operation(frame, attributes.value.rootdir, WIRE_KEY_CREATE_SUB_KEY, attributes.name, request);
    }
    case WIRE_OPEN_KEY:
        return registry_operation(frame, frame->input.open_key.parent, 0, frame->data, (RegistryServerRequest){0});
    case WIRE_DELETE_KEY:
        return frame->data.size ? WINE_BRIDGE_STATUS_INVALID_PARAMETER :
            registry_operation(frame, frame->input.delete_key.hkey, WIRE_DELETE_ACCESS, frame->data,
                               (RegistryServerRequest){0});
    case WIRE_SET_KEY_VALUE: {
        size_t length = frame->input.set_key_value.namelen;
        if (length > frame->data.size)
            return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
        const uint8_t *data = frame->data.data;
        RegistryServerRequest request = {
            .type = (uint32_t)frame->input.set_key_value.type, .data = length < frame->data.size ? data + length : NULL,
            .data_size = frame->data.size - length
        };
        return registry_operation(frame, frame->input.set_key_value.hkey, WIRE_KEY_SET_VALUE,
                                  (WineBridgeBytes){data, length}, request);
    }
    case WIRE_GET_KEY_VALUE:
        return registry_operation(frame, frame->input.get_key_value.hkey, WIRE_KEY_QUERY_VALUE,
                                  frame->data, (RegistryServerRequest){0});
    case WIRE_ENUM_KEY:
    case WIRE_ENUM_KEY_VALUE:
        return query_registry_information(frame, frame->header->opcode == WIRE_ENUM_KEY_VALUE);
    default:
        return registry_operation(frame, frame->input.delete_key_value.hkey, WIRE_KEY_SET_VALUE,
                                  frame->data, (RegistryServerRequest){0});
    }
}

static WineBridgeNtStatus allocate_locally_unique_id(WireFrame *frame)
{
    static _Atomic uint64_t next_identifier = 1;
    if (frame->data.size)
        return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
    uint64_t identifier = atomic_fetch_add_explicit(&next_identifier, 1, memory_order_relaxed);
    frame->output.allocate_luid.low = (uint32_t)identifier;
    frame->output.allocate_luid.high = (int32_t)(identifier >> 32);
    return WINE_BRIDGE_STATUS_SUCCESS;
}

WineBridgeNtStatus wine_wire_objects(WireFrame *frame)
{
    if (frame->header->opcode == WIRE_CREATE_DIRECTORY || frame->header->opcode == WIRE_OPEN_DIRECTORY)
        return object_directory(frame);
    if (frame->header->opcode == WIRE_GET_DIRECTORY_ENTRIES)
        return wire_list_object_directory(frame);
    uint32_t opcode = frame->header->opcode;
    switch (opcode) {
    case WIRE_ALLOCATE_LOCALLY_UNIQUE_ID:
        return allocate_locally_unique_id(frame);
    case WIRE_GET_TOKEN_SID:
        return local_user_token_sid(frame);
    case WIRE_GET_OBJECT_INFO:
        return thread_handle_info(frame);
    case WIRE_DUPLICATE_HANDLE:
        return duplicate_wire_handle(frame);
    case WIRE_COMPARE_OBJECTS:
        return compare_wire_objects(frame);
    case WIRE_NEW_THREAD:
        return new_thread(frame);
    case WIRE_INIT_THREAD:
        return init_thread(frame);
    case WIRE_SET_THREAD_INFO:
        return set_thread_info(frame);
    case WIRE_SELECT:
        return select_wait(frame);
    case WIRE_CREATE_EVENT: {
        const WireCreateEventRequest *input = &frame->input.create_event;
        SynchronizationCreateRequest request = {.initial.event = {input->manual_reset != 0, input->initial_state != 0}};
        return create_waitable(frame, opcode, input->access, request, &frame->output.create_event.handle);
    }
    case WIRE_CREATE_KEYED_EVENT:
        return create_waitable(frame, opcode, frame->input.create_keyed_event.access, (SynchronizationCreateRequest){0},
                               &frame->output.create_keyed_event.handle);
    case WIRE_CREATE_MUTEX: {
        SynchronizationCreateRequest request = {0};
        if (frame->input.create_mutex.owned) {
            RuntimeStatus status = current_sync_thread(frame, &request.initial.mutex.initial_owner);
            if (status != RUNTIME_STATUS_OK)
                return wire_status(status);
        }
        return create_waitable(frame, opcode, frame->input.create_mutex.access, request, &frame->output.create_mutex.handle);
    }
    case WIRE_CREATE_SEMAPHORE: {
        const WireCreateSemaphoreRequest *input = &frame->input.create_semaphore;
        SynchronizationCreateRequest request = {.initial.semaphore = {input->initial, input->max}};
        return create_waitable(frame, opcode, input->access, request, &frame->output.create_semaphore.handle);
    }
    case WIRE_CREATE_TIMER: {
        const WireCreateTimerRequest *input = &frame->input.create_timer;
        SynchronizationCreateRequest request = {.initial.timer = {input->manual != 0}};
        return create_waitable(frame, opcode, input->access, request, &frame->output.create_timer.handle);
    }
    case WIRE_OPEN_EVENT:
        return open_waitable(frame, opcode, frame->input.open_event.access, frame->input.open_event.attributes,
                             frame->input.open_event.rootdir, &frame->output.open_event.handle);
    case WIRE_OPEN_KEYED_EVENT:
        return open_waitable(frame, opcode, frame->input.open_keyed_event.access, frame->input.open_keyed_event.attributes,
                             frame->input.open_keyed_event.rootdir, &frame->output.open_keyed_event.handle);
    case WIRE_OPEN_MUTEX:
        return open_waitable(frame, opcode, frame->input.open_mutex.access, frame->input.open_mutex.attributes,
                             frame->input.open_mutex.rootdir, &frame->output.open_mutex.handle);
    case WIRE_OPEN_SEMAPHORE:
        return open_waitable(frame, opcode, frame->input.open_semaphore.access, frame->input.open_semaphore.attributes,
                             frame->input.open_semaphore.rootdir, &frame->output.open_semaphore.handle);
    case WIRE_OPEN_TIMER:
        return open_waitable(frame, opcode, frame->input.open_timer.access, frame->input.open_timer.attributes,
                             frame->input.open_timer.rootdir, &frame->output.open_timer.handle);
    case WIRE_CREATE_KEY:
    case WIRE_OPEN_KEY:
    case WIRE_DELETE_KEY:
    case WIRE_SET_KEY_VALUE:
    case WIRE_GET_KEY_VALUE:
    case WIRE_ENUM_KEY:
    case WIRE_ENUM_KEY_VALUE:
    case WIRE_DELETE_KEY_VALUE:
        return registry_request(frame);
    default:
        break;
    }
    if (frame->data.size)
        return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
    switch (opcode) {
    case WIRE_CLOSE_HANDLE:
        return close_wire_handle(frame, frame->input.close_handle.handle);
    case WIRE_GET_NEXT_THREAD:
        return get_next_thread(frame);
    case WIRE_LIST_PROCESSES:
        return list_processes(frame);
    case WIRE_SET_HANDLE_INFO: {
        const WireSetHandleInfoRequest *request = &frame->set_handle_info;
        return wire_status(wire_handle_flags(frame, request->handle, request->flags, request->mask,
                                             &frame->handle_info_output.old_flags));
    }
    case WIRE_OPEN_PROCESS:
    case WIRE_OPEN_THREAD:
        return open_process_object(frame, opcode == WIRE_OPEN_THREAD);
    case WIRE_GET_PROCESS_INFO:
    case WIRE_GET_PROCESS_DEBUG_INFO:
    case WIRE_TERMINATE_PROCESS:
        return process_operation(frame, opcode);
    case WIRE_GET_THREAD_INFO:
        return thread_operation(frame, opcode, frame->input.get_thread_info.handle);
    case WIRE_TERMINATE_THREAD:
        return thread_operation(frame, opcode, frame->input.terminate_thread.handle);
    case WIRE_SUSPEND_THREAD:
        return thread_operation(frame, opcode, frame->input.suspend_thread.handle);
    case WIRE_RESUME_THREAD:
        return thread_operation(frame, opcode, frame->input.resume_thread.handle);
    case WIRE_EVENT_OP:
        return operate_waitable(frame, frame->input.event_op.handle, WIRE_MODIFY_STATE, run_event);
    case WIRE_QUERY_EVENT:
        return operate_waitable(frame, frame->input.query_event.handle, WIRE_QUERY_STATE, run_event);
    case WIRE_RELEASE_MUTEX:
        return operate_waitable(frame, frame->input.release_mutex.handle, 0, run_mutex);
    case WIRE_QUERY_MUTEX:
        return operate_waitable(frame, frame->input.query_mutex.handle, WIRE_QUERY_STATE, run_mutex);
    case WIRE_RELEASE_SEMAPHORE:
        return operate_waitable(frame, frame->input.release_semaphore.handle, WIRE_MODIFY_STATE, run_semaphore);
    case WIRE_QUERY_SEMAPHORE:
        return operate_waitable(frame, frame->input.query_semaphore.handle, WIRE_QUERY_STATE, run_semaphore);
    case WIRE_SET_TIMER:
        return operate_waitable(frame, frame->input.set_timer.handle, WIRE_MODIFY_STATE, run_timer);
    case WIRE_CANCEL_TIMER:
        return operate_waitable(frame, frame->input.cancel_timer.handle, WIRE_MODIFY_STATE, run_timer);
    case WIRE_GET_TIMER_INFO:
        return operate_waitable(frame, frame->input.get_timer_info.handle, WIRE_QUERY_STATE, run_timer);
    default:
        return WINE_BRIDGE_STATUS_NOT_IMPLEMENTED;
    }
}
