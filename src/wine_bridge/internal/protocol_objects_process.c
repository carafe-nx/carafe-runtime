#include <string.h>
#include <unistd.h>

#include "protocol_objects_internal.h"

#if CARAFE_SWITCH_WINE_FRONTEND
#define __WINESRC__
#include <windef.h>
#include <wine/server_protocol.h>
#undef __WINESRC__

_Static_assert((unsigned)REQ_get_thread_context == WIRE_GET_THREAD_CONTEXT &&
               (unsigned)REQ_set_thread_context == WIRE_SET_THREAD_CONTEXT, "thread context opcodes");
_Static_assert(sizeof(struct get_thread_context_request) == sizeof(WireGetThreadContextRequest), "get context request");
_Static_assert(sizeof(struct set_thread_context_request) == sizeof(WireSetThreadContextRequest), "set context request");
_Static_assert(sizeof(struct get_thread_context_reply) == sizeof(WireGetThreadContextReply), "get context reply");
_Static_assert(sizeof(struct set_thread_context_reply) == sizeof(WireSetThreadContextReply), "set context reply");
_Static_assert(offsetof(struct context_data, ctl) == offsetof(WireThreadContext, control), "context control offset");
_Static_assert(offsetof(struct context_data, integer) == offsetof(WireThreadContext, integer), "context integer offset");
_Static_assert(offsetof(struct context_data, seg) == offsetof(WireThreadContext, segments), "context segments offset");
_Static_assert(offsetof(struct context_data, fp) == offsetof(WireThreadContext, floating_point), "context float offset");
_Static_assert(offsetof(struct context_data, debug) == offsetof(WireThreadContext, debug), "context debug offset");
_Static_assert(offsetof(struct context_data, ext) == offsetof(WireThreadContext, extended), "context extended offset");
_Static_assert(offsetof(struct context_data, exec_space) == offsetof(WireThreadContext, execution_space),
               "context execution space offset");
_Static_assert(offsetof(struct context_data, ymm) == offsetof(WireThreadContext, ymm), "context YMM offset");
_Static_assert(offsetof(struct context_data, tls) == offsetof(WireThreadContext, thread_pointer), "context TLS offset");
#endif

enum {
    WIRE_THREAD_CREATE_SUSPENDED = 1,
    WIRE_THREAD_INFO_TERMINATED = 0x02,
    WIRE_THREAD_INFO_LAST = 0x04,
    WIRE_DEFAULT_THREAD_AFFINITY = 0x0f,
};

#define WIRE_STATUS_THREAD_TERMINATING UINT32_C(0xc000004b)
#define WIRE_STATUS_SUSPEND_COUNT_EXCEEDED UINT32_C(0xc000004a)
#define WIRE_STATUS_PORT_NOT_SET UINT32_C(0xc0000353)

extern RuntimeStatus processes_get_next_thread(RuntimeContext *runtime, uint32_t guest_pid, uint32_t previous_tid,
                                               uint32_t *out_next_tid) __attribute__((weak));

WineBridgeNtStatus wire_object_publish_process_handle(WireFrame *frame, WireHandleKind kind, ServerHandle native, uint32_t id,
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

WineBridgeNtStatus wire_object_open_process_object(WireFrame *frame, bool thread)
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
    return wire_object_publish_process_handle(frame, thread ? WIRE_HANDLE_THREAD : WIRE_HANDLE_PROCESS, native, request.id, attributes,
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
    result = wire_object_publish_process_handle(frame, WIRE_HANDLE_THREAD, thread.handle, thread.id,
                                    attributes.value.attributes, &cookie);
    if (result == WINE_BRIDGE_STATUS_SUCCESS && request_fd >= 0) {
        status = wine_bridge_stage_thread(frame->connection, thread.id, request_fd);
        if (status != RUNTIME_STATUS_OK) {
            result = wire_object_close_wire_handle(frame, cookie);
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

WineBridgeNtStatus wire_object_new_thread(WireFrame *frame)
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

WineBridgeNtStatus wire_object_init_thread(WireFrame *frame)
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
    if (processes_guest_execution_mode(connection->process) != GUEST_EXECUTION_WOW64_X86) {
        uint32_t exit_code;
        status = processes_guest_thread_wait_until_runnable(connection->runtime, connection->thread_id, &exit_code);
        return status == RUNTIME_STATUS_PERMISSION_DENIED ? WIRE_STATUS_THREAD_TERMINATING : wire_status(status);
    }
    const GuestThreadHandleRequest request = {.handle = GUEST_CURRENT_THREAD_HANDLE,
                                               .calling_thread_id = connection->thread_id};
    GuestThreadRecord thread;
    WineBridgeNtStatus result = wire_call(frame, false, PROCESSES_QUERY_THREAD, &request, sizeof(request),
                                          &thread, sizeof(thread), NULL);
    if (result != WINE_BRIDGE_STATUS_SUCCESS)
        return result;
    const WireInitThreadReply output = {.suspend = thread.suspend_count != 0};
    memcpy(&frame->output, &output, sizeof(output));
    return thread.termination_requested ? WIRE_STATUS_THREAD_TERMINATING : WINE_BRIDGE_STATUS_SUCCESS;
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

WineBridgeNtStatus wire_object_set_thread_info(WireFrame *frame)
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

WineBridgeNtStatus wire_object_process_operation(WireFrame *frame, uint32_t opcode)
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

WineBridgeNtStatus wire_object_get_thread_times(WireFrame *frame)
{
    WireHandle handle;
    frame->thread_times.unix_pid = frame->thread_times.unix_tid = WIRE_NO_UNIX_TASK;
    RuntimeStatus status = wire_lookup(frame, frame->input.get_process_info.handle, WIRE_HANDLE_THREAD, &handle);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    GuestThreadHandleRequest request = {.handle = handle.native, .calling_thread_id = frame->connection->thread_id};
    GuestThreadRecord thread;
    WineBridgeNtStatus result = wire_call(frame, false, PROCESSES_QUERY_THREAD, &request, sizeof(request),
                                          &thread, sizeof(thread), NULL);
    if (result == WINE_BRIDGE_STATUS_SUCCESS) {
        frame->thread_times.creation_time = thread.start_time;
        frame->thread_times.exit_time = thread.exit_time;
    }
    return result;
}

WineBridgeNtStatus wire_object_queue_apc(WireFrame *frame)
{
    WireHandle thread;
    RuntimeStatus status = wire_lookup(frame, frame->queue_apc.handle, WIRE_HANDLE_THREAD, &thread);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    if (frame->queue_apc.reserve_handle) {
        WireHandle reserve;
        status = wire_lookup(frame, frame->queue_apc.reserve_handle, WIRE_HANDLE_RESERVE, &reserve);
        if (status != RUNTIME_STATUS_OK)
            return wire_status(status);
    }
    bool self = false;
    status = processes_guest_thread_queue_apc(frame->connection->runtime, wire_pid(frame), thread.native,
        frame->connection->thread_id, frame->data.data, frame->data.size, &self);
    frame->apc_output.self = self;
    return wire_status(status);
}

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

WineBridgeNtStatus wire_object_list_processes(WireFrame *frame)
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

WineBridgeNtStatus wire_object_thread_handle_info(WireFrame *frame)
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

WineBridgeNtStatus wire_object_thread_operation(WireFrame *frame, uint32_t opcode, uint32_t cookie)
{
    WireHandle handle;
    RuntimeStatus status = wire_lookup(frame, cookie, WIRE_HANDLE_THREAD, &handle);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    GuestThreadHandleRequest request = {.handle = handle.native, .calling_thread_id = frame->connection->thread_id};
    if (opcode == WIRE_TERMINATE_THREAD) {
        bool self;
        status = processes_guest_thread_request_termination(frame->connection->runtime, wire_pid(frame), handle.native,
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

enum {
    WIRE_CONTEXT_CONTROL = 1u << 0,
    WIRE_CONTEXT_INTEGER = 1u << 1,
    WIRE_CONTEXT_SEGMENTS = 1u << 2,
    WIRE_CONTEXT_FLOAT = 1u << 3,
    WIRE_CONTEXT_DEBUG = 1u << 4,
    WIRE_CONTEXT_EXTENDED = 1u << 5,
    WIRE_CONTEXT_YMM = 1u << 6,
    WIRE_CONTEXT_EXECUTION_SPACE = 1u << 7,
    WIRE_CONTEXT_TLS = 1u << 8,
    WIRE_CONTEXT_ALL_FLAGS = (WIRE_CONTEXT_TLS << 1) - 1
};

typedef struct WireContextOperation {
    WireThreadContext records[WIRE_MAX_THREAD_CONTEXTS];
    size_t count;
    uint32_t machine;
    uint32_t flags;
    uint32_t native_flags;
    bool set;
    WineBridgeNtStatus transfer_status;
} WireContextOperation;

#if CARAFE_SWITCH_WINE_FRONTEND
extern WineBridgeNtStatus carafe_wine_transfer_stopped_i386(const GuestThreadEnvironment *environment,
                                                            void *context, uint32_t flags, bool wire, bool set);
#endif

static bool supported_context_machine(uint32_t machine)
{
    return machine == GUEST_MACHINE_X86 || machine == GUEST_MACHINE_X64 || machine == GUEST_MACHINE_ARM64;
}

static void copy_context_groups(WireThreadContext *destination, const WireThreadContext *source, uint32_t flags)
{
    if (flags & WIRE_CONTEXT_CONTROL)
        memcpy(destination->control, source->control, sizeof(destination->control));
    if (flags & WIRE_CONTEXT_INTEGER)
        memcpy(destination->integer, source->integer, sizeof(destination->integer));
    if (flags & WIRE_CONTEXT_SEGMENTS)
        memcpy(destination->segments, source->segments, sizeof(destination->segments));
    if (flags & WIRE_CONTEXT_FLOAT)
        memcpy(destination->floating_point, source->floating_point, sizeof(destination->floating_point));
    if (flags & WIRE_CONTEXT_DEBUG)
        memcpy(destination->debug, source->debug, sizeof(destination->debug));
    if (flags & WIRE_CONTEXT_EXTENDED)
        memcpy(destination->extended, source->extended, sizeof(destination->extended));
    if (flags & WIRE_CONTEXT_YMM)
        memcpy(destination->ymm, source->ymm, sizeof(destination->ymm));
    if (flags & WIRE_CONTEXT_EXECUTION_SPACE)
        destination->execution_space = source->execution_space;
    if (flags & WIRE_CONTEXT_TLS)
        destination->thread_pointer = source->thread_pointer;
    destination->flags |= flags;
}

static WireThreadContext *find_context_record(const WireStoppedContext *frame, uint32_t machine)
{
    for (size_t index = 0; frame && index < frame->count; ++index) {
        if (frame->records[index].machine == machine)
            return &frame->records[index];
    }
    return NULL;
}

static RuntimeStatus transfer_i386_wire(const GuestThreadEnvironment *environment, WireContextOperation *operation,
                                        WireThreadContext *context, uint32_t flags)
{
#if CARAFE_SWITCH_WINE_FRONTEND
    operation->transfer_status = carafe_wine_transfer_stopped_i386(environment, context, flags, true, operation->set);
    return RUNTIME_STATUS_OK;
#else
    (void)environment;
    (void)operation;
    (void)context;
    (void)flags;
    return RUNTIME_STATUS_NOT_SUPPORTED;
#endif
}

static RuntimeStatus get_stopped_context(const GuestThreadEnvironment *environment, const WireStoppedContext *frame,
                                         WireContextOperation *operation)
{
    const WireThreadContext *source = find_context_record(frame, operation->machine);
    if ((!source || !source->flags) && operation->machine == GUEST_MACHINE_X86) {
        operation->count = 1;
        return transfer_i386_wire(environment, operation, &operation->records[0], operation->flags);
    }
    if (!source)
        return RUNTIME_STATUS_NOT_SUPPORTED;
    WireThreadContext *destination = &operation->records[0];
    destination->machine = source->machine;
    copy_context_groups(destination, source, source->flags & operation->flags);
    operation->count = 1;
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus set_stopped_context(const GuestThreadEnvironment *environment, WireStoppedContext *frame,
                                         WireContextOperation *operation)
{
    WireThreadContext *destinations[WIRE_MAX_THREAD_CONTEXTS] = {0};
    WireThreadContext *i386_update = NULL;
    for (size_t index = 0; index < operation->count; ++index) {
        WireThreadContext *update = &operation->records[index];
        update->flags &= ~WIRE_CONTEXT_EXECUTION_SPACE;
        if (index && update->machine != GUEST_MACHINE_ARM64)
            update->flags &= ~operation->native_flags;
        if (!update->flags)
            continue;
        destinations[index] = find_context_record(frame, update->machine);
        if (update->machine == GUEST_MACHINE_X86 && (!destinations[index] || !destinations[index]->flags)) {
            i386_update = update;
            destinations[index] = NULL;
        } else if (!destinations[index] || !frame->writable) {
            return RUNTIME_STATUS_NOT_SUPPORTED;
        }
    }
    if (i386_update) {
        RuntimeStatus status = transfer_i386_wire(environment, operation, i386_update, i386_update->flags);
        if (status != RUNTIME_STATUS_OK || operation->transfer_status != WINE_BRIDGE_STATUS_SUCCESS)
            return status;
    }
    for (size_t index = 0; index < operation->count; ++index) {
        if (destinations[index]) {
            copy_context_groups(destinations[index], &operation->records[index], operation->records[index].flags);
            frame->changed = true;
        }
    }
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus access_wire_context(const GuestThreadEnvironment *environment, void *frame, void *data)
{
    WireContextOperation *operation = data;
    return operation->set ? set_stopped_context(environment, frame, operation) :
                            get_stopped_context(environment, frame, operation);
}

static WineBridgeNtStatus access_stopped_thread(WireFrame *frame, uint32_t cookie, bool set,
                                                 GuestStoppedContextOperation transfer, void *data, bool *out_self)
{
    WireHandle handle;
    RuntimeStatus status = wire_lookup(frame, cookie, WIRE_HANDLE_THREAD, &handle);
    if (status == RUNTIME_STATUS_OK)
        status = processes_guest_thread_access_context(frame->connection->runtime, wire_pid(frame), handle.native,
                                                        frame->connection->thread_id, set, transfer, data, out_self);
    return status == RUNTIME_STATUS_BUSY ? WINE_BRIDGE_STATUS_UNSUCCESSFUL : wire_status(status);
}

WineBridgeNtStatus wire_object_get_thread_context(WireFrame *frame)
{
    WireGetThreadContextRequest input;
    memcpy(&input, &frame->input, sizeof(input));
    if (frame->data.size || input.context || !supported_context_machine(input.machine) ||
        (input.flags & ~WIRE_CONTEXT_ALL_FLAGS) || (input.native_flags & ~input.flags))
        return WINE_BRIDGE_STATUS_INVALID_PARAMETER;

    WireContextOperation operation = {.machine = input.machine, .flags = input.flags};
    bool self = false;
    WineBridgeNtStatus status = access_stopped_thread(frame, input.handle, false, access_wire_context, &operation, &self);
    const WireGetThreadContextReply output = {.self = self};
    memcpy(&frame->output, &output, sizeof(output));
    if (status != WINE_BRIDGE_STATUS_SUCCESS)
        return status;
    if (operation.transfer_status != WINE_BRIDGE_STATUS_SUCCESS)
        return operation.transfer_status;
    const size_t size = operation.count * sizeof(operation.records[0]);
    if (size > frame->reply->capacity)
        return WINE_BRIDGE_STATUS_BUFFER_TOO_SMALL;
    if (size) {
        memcpy(frame->reply->data, operation.records, size);
        frame->reply->size = size;
    }
    return WINE_BRIDGE_STATUS_SUCCESS;
}

WineBridgeNtStatus wire_object_set_thread_context(WireFrame *frame)
{
    WireSetThreadContextRequest input;
    memcpy(&input, &frame->input, sizeof(input));
    if (!frame->data.size || frame->data.size % sizeof(WireThreadContext) ||
        frame->data.size > WIRE_MAX_THREAD_CONTEXTS * sizeof(WireThreadContext) ||
        (input.native_flags & ~WIRE_CONTEXT_ALL_FLAGS))
        return WINE_BRIDGE_STATUS_INVALID_PARAMETER;

    WireContextOperation operation = {.set = true, .native_flags = input.native_flags,
                                      .count = frame->data.size / sizeof(WireThreadContext)};
    memcpy(operation.records, frame->data.data, frame->data.size);
    for (size_t index = 0; index < operation.count; ++index) {
        if (!supported_context_machine(operation.records[index].machine) ||
            (operation.records[index].flags & ~WIRE_CONTEXT_ALL_FLAGS) ||
            (index && operation.records[index].machine == operation.records[0].machine))
            return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
    }
    bool self = false;
    WineBridgeNtStatus status = access_stopped_thread(frame, input.handle, true, access_wire_context, &operation, &self);
    const WireSetThreadContextReply output = {.self = self};
    memcpy(&frame->output, &output, sizeof(output));
    return status == WINE_BRIDGE_STATUS_SUCCESS ? operation.transfer_status : status;
}

#if CARAFE_SWITCH_WINE_FRONTEND
typedef struct RawWow64ContextOperation {
    void *context;
    WineBridgeNtStatus status;
    bool set;
} RawWow64ContextOperation;

static RuntimeStatus access_raw_i386_context(const GuestThreadEnvironment *environment, void *frame, void *data)
{
    (void)frame;
    RawWow64ContextOperation *operation = data;
    operation->status = carafe_wine_transfer_stopped_i386(environment, operation->context, 0, false, operation->set);
    return RUNTIME_STATUS_OK;
}

WineBridgeNtStatus carafe_wine_access_remote_i386_context(uint32_t handle, void *context, int set)
{
    WineBridgeConnection *connection = wine_bridge_current_connection();
    if (!connection)
        return WINE_BRIDGE_STATUS_INVALID_HANDLE;
    WireFrame frame = {.connection = connection};
    RawWow64ContextOperation operation = {.context = context, .set = set != 0};
    bool self = false;
    WineBridgeNtStatus status = access_stopped_thread(&frame, handle, operation.set, access_raw_i386_context,
                                                      &operation, &self);
    if (status != WINE_BRIDGE_STATUS_SUCCESS)
        return status;
    return self ? WINE_BRIDGE_STATUS_INVALID_PARAMETER : operation.status;
}
#endif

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

WineBridgeNtStatus wire_object_get_next_thread(WireFrame *frame)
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
    return wire_object_publish_process_handle(frame, WIRE_HANDLE_THREAD, native, thread_id, request->attributes,
                                  &frame->output.open_thread.handle);
}
