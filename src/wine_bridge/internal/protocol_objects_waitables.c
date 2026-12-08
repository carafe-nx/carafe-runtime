#include <stdlib.h>
#include <time.h>

#include "protocol_objects_internal.h"

enum {
    WIRE_MODIFY_STATE = 2,
    WIRE_QUERY_STATE = 1,
    WIRE_TICKS_PER_SECOND = 10000000,
    WIRE_NANOSECONDS_PER_TICK = 100,
    WIRE_NANOSECONDS_PER_MILLISECOND = 1000000,
};

RuntimeStatus wire_object_current_sync_thread(WireFrame *frame, SynchronizationThread **out_thread)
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
    return status == RUNTIME_STATUS_OK ? wire_object_publish_process_handle(frame, WIRE_HANDLE_WAITABLE, native, 0, flags, out_handle) :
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

WineBridgeNtStatus wire_object_create_waitable(WireFrame *frame, uint32_t opcode, uint32_t access,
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

WineBridgeNtStatus wire_object_open_waitable(WireFrame *frame, uint32_t opcode, uint32_t access, uint32_t attributes,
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

RuntimeStatus wire_object_reference_waitable(WireFrame *frame, uint32_t cookie, uint32_t access, ServerObject **out_object)
{
    WireHandle handle;
    RuntimeStatus status = wire_lookup(frame, cookie, WIRE_HANDLE_ANY, &handle);
    if (status != RUNTIME_STATUS_OK)
        return status;
    return wire_object_reference_waitable_handle(frame, &handle, access, out_object);
}

RuntimeStatus wire_object_reference_waitable_handle(WireFrame *frame, const WireHandle *handle, uint32_t access,
                                                    ServerObject **out_object)
{
    if (handle->kind == WIRE_HANDLE_PORT) {
        if (access != WIRE_SYNCHRONIZE)
            return RUNTIME_STATUS_NOT_SUPPORTED;
        if (!(handle->access & (WIRE_SYNCHRONIZE | WIRE_GENERIC_ALL)))
            return RUNTIME_STATUS_PERMISSION_DENIED;
        return async_io_completion_waitable(frame->connection->runtime, frame->connection->process,
                                             handle->native, out_object);
    }
    if (handle->kind != WIRE_HANDLE_WAITABLE && handle->kind != WIRE_HANDLE_RESERVE &&
        handle->kind != WIRE_HANDLE_PROCESS && handle->kind != WIRE_HANDLE_THREAD)
        return RUNTIME_STATUS_NOT_SUPPORTED;
    RuntimeStatus status = processes_handle_lookup(frame->connection->runtime, wire_pid(frame), handle->native,
                                                  access, out_object);
    if (status == RUNTIME_STATUS_OK && !synchronization_wait_queue(*out_object)) {
        server_object_release(*out_object);
        *out_object = NULL;
        return RUNTIME_STATUS_NOT_FOUND;
    }
    return status;
}

WineBridgeNtStatus wire_object_allocate_reserve(WireFrame *frame)
{
    const SynchronizationCreateRequest request = {.initial.event = {.manual_reset = true, .signaled = true}};
    SynchronizationCreateReply reply;
    RuntimeContext *runtime = frame->connection->runtime;
    RuntimeStatus status = synchronization_create(synchronization_get_domain(runtime), SYNCHRONIZATION_EVENT,
                                                   &request, &reply);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    ServerHandle native;
    status = processes_handle_allocate(runtime, wire_pid(frame), reply.object, WIRE_SYNCHRONIZE, false, &native);
    server_object_release(reply.object);
    return status == RUNTIME_STATUS_OK ? wire_object_publish_process_handle(frame, WIRE_HANDLE_RESERVE, native,
        0, 0, &frame->directory_output.handle) : wire_status(status);
}

WineBridgeNtStatus wire_object_run_event(WireFrame *frame, ServerObject *object)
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

WineBridgeNtStatus wire_object_run_mutex(WireFrame *frame, ServerObject *object)
{
    SynchronizationMutexRequest request = {.object = object};
    RuntimeStatus status = wire_object_current_sync_thread(frame, &request.thread);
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

WineBridgeNtStatus wire_object_run_semaphore(WireFrame *frame, ServerObject *object)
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

WineBridgeNtStatus wire_object_run_timer(WireFrame *frame, ServerObject *object)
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

WineBridgeNtStatus wire_object_operate_waitable(WireFrame *frame, uint32_t handle, uint32_t access,
                                          WineBridgeNtStatus (*run)(WireFrame *, ServerObject *))
{
    ServerObject *object;
    RuntimeStatus status = wire_object_reference_waitable(frame, handle, access, &object);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    WineBridgeNtStatus answer = run(frame, object);
    server_object_release(object);
    return answer;
}
