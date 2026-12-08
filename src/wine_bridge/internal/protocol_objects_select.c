#include <stdlib.h>
#include <string.h>

#include "named_pipes.h"

#include "protocol_objects_internal.h"
#include "protocol_user_internal.h"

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
    WIRE_MODIFY_STATE = 2,
    WIRE_ABANDONED_WAIT = 0x80,
};

#define WIRE_STATUS_ALERTED UINT32_C(0x00000101)
#define WIRE_STATUS_USER_APC UINT32_C(0x000000c0)
#define WIRE_STATUS_KERNEL_APC UINT32_C(0x00000100)
#define WIRE_STATUS_THREAD_TERMINATING UINT32_C(0xc000004b)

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

static RuntimeStatus select_handles(WireFrame *frame, SynchronizationSelectRequest *request, ServerObject **objects,
                                    const uint8_t *operation, size_t size, bool *waits_on_queue)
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
            WireHandle handle;
            RuntimeStatus status = wire_lookup(frame, handles[index], WIRE_HANDLE_ANY, &handle);
            if (status == RUNTIME_STATUS_OK)
                status = wire_object_reference_waitable_handle(frame, &handle, WIRE_SYNCHRONIZE, &objects[index]);
            if (status != RUNTIME_STATUS_OK)
                return status;
            if (handle.kind == WIRE_HANDLE_WAITABLE && handle.identity == frame->connection->thread_id)
                *waits_on_queue = true;
            ++request->count;
        }
        return RUNTIME_STATUS_OK;
    }
    case WIRE_SELECT_SIGNAL_AND_WAIT: {
        if (size != sizeof(*handles) && size != 2 * sizeof(*handles))
            return RUNTIME_STATUS_INVALID_ARGUMENT;
        memcpy(handles, operation, size);
        RuntimeStatus status = wire_object_reference_waitable(frame, handles[0], WIRE_SYNCHRONIZE, &objects[0]);
        if (status != RUNTIME_STATUS_OK)
            return status;
        request->count = 1;
        return size == sizeof(*handles) ? RUNTIME_STATUS_OK :
            wire_object_reference_waitable(frame, handles[1], WIRE_MODIFY_STATE, &request->signal);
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
        return wire_object_reference_waitable(frame, handles[0], WIRE_SYNCHRONIZE, &request->keyed_event);
    }
    default:
        return RUNTIME_STATUS_NOT_SUPPORTED;
    }
}

static WineBridgeNtStatus select_result(SynchronizationWaitResult result)
{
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

static WineBridgeNtStatus wait_for_resume(WireFrame *frame)
{
    uint32_t exit_code;
#if CARAFE_SWITCH_WINE_FRONTEND
    RuntimeStatus status = carafe_wine_wait_at_checkpoint(frame->connection, &exit_code);
#else
    RuntimeStatus status = processes_guest_thread_wait_until_runnable(frame->connection->runtime,
                                                                       frame->connection->thread_id, &exit_code);
#endif
    return status == RUNTIME_STATUS_PERMISSION_DENIED ? WIRE_STATUS_THREAD_TERMINATING : wire_status(status);
}

static WineBridgeNtStatus suspend_with_context(WireFrame *frame, const void *data, size_t size)
{
    WireThreadContext records[WIRE_MAX_THREAD_CONTEXTS];
    memcpy(records, data, size);
    WireStoppedContext stopped = {.records = records, .count = size / sizeof(records[0]),
                                  .writable = frame->reply->capacity >= WIRE_APC_CALL_SIZE + size};
    uint32_t exit_code;
    RuntimeStatus status = processes_guest_thread_wait_with_context(frame->connection->runtime,
        frame->connection->thread_id, &stopped, NULL, &exit_code);
    if (status == RUNTIME_STATUS_OK && stopped.changed) {
        unsigned char *reply = frame->reply->data;
        memset(reply, 0, WIRE_APC_CALL_SIZE);
        memcpy(reply + WIRE_APC_CALL_SIZE, records, size);
        frame->reply->size = WIRE_APC_CALL_SIZE + size;
    }
    return status == RUNTIME_STATUS_PERMISSION_DENIED ? WIRE_STATUS_THREAD_TERMINATING : wire_status(status);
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

static WineBridgeNtStatus wait_for_selection(WireFrame *frame, SynchronizationSelectRequest request, AsyncQueue *queue,
                                             bool waits_on_queue)
{
    bool timer_elapsed = false;
    for (;;) {
        RuntimeStatus status = wire_timeout(frame->input.select.timeout, true, &request.timeout_nanoseconds);
        if (status != RUNTIME_STATUS_OK)
            return wire_status(status);
        if (timer_elapsed && !request.timeout_nanoseconds)
            return WIRE_STATUS_TIMEOUT;
        WireQueueDeadline deadline = WIRE_QUEUE_WAIT_ORIGINAL;
        if (waits_on_queue) {
            status = wire_user_limit_queue_wait(frame, &request.timeout_nanoseconds, &deadline);
            if (status != RUNTIME_STATUS_OK)
                return wire_status(status);
        }
        SynchronizationWaitResult result;
        WineBridgeNtStatus answer = wire_call(frame, true, SYNCHRONIZATION_SELECT, &request, sizeof(request),
                                              &result, sizeof(result), NULL);
        if (answer != WINE_BRIDGE_STATUS_SUCCESS)
            return answer;
        timer_elapsed = result.reason == SYNCHRONIZATION_TIMED_OUT && deadline == WIRE_QUEUE_WAIT_TIMER;
        if (timer_elapsed)
            continue;
        if (result.reason == SYNCHRONIZATION_TIMED_OUT && deadline == WIRE_QUEUE_WAIT_SEND) {
            status = windowing_set_queue_mask(frame->connection->runtime, frame->connection->process,
                                              frame->connection->thread_id, 0, 0);
            return status == RUNTIME_STATUS_OK ? WIRE_STATUS_TIMEOUT : wire_status(status);
        }
        if (result.reason == SYNCHRONIZATION_THREAD_STOPPED) {
            answer = wait_for_resume(frame);
            if (answer != WINE_BRIDGE_STATUS_SUCCESS)
                return answer;
            continue;
        }
        if (result.reason == SYNCHRONIZATION_USER_APC) {
            status = processes_guest_thread_take_apc(frame->connection->runtime, frame->connection->thread_id,
                frame->reply->data, frame->reply->capacity, &frame->reply->size);
            return status == RUNTIME_STATUS_OK ? WIRE_STATUS_USER_APC : wire_status(status);
        }
        if (result.reason != SYNCHRONIZATION_KERNEL_APC || result.apc != WINE_BRIDGE_ASYNC_APC)
            return select_result(result);
        AsyncOperation operation;
        AsyncResult completion;
        status = async_queue_take_ready(queue, wire_pid(frame), frame->connection->thread_id, &operation, &completion);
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
    }
}

WineBridgeNtStatus wire_object_select_wait(WireFrame *frame)
{
    frame->output.select.signaled = 1;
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
        return suspend_with_context(frame, (const uint8_t *)frame->data.data + WIRE_APC_RESULT_SIZE, context_size);
    }
    ServerObject *objects[SYNCHRONIZATION_MAX_WAIT_OBJECTS];
    bool waits_on_queue = false;
    SynchronizationSelectRequest request = {.objects = objects, .alertable = (input->flags & WIRE_SELECT_ALERTABLE) != 0};
    RuntimeStatus status = wire_object_current_sync_thread(frame, &request.thread);
    const uint8_t *operation = (const uint8_t *)frame->data.data + WIRE_APC_RESULT_SIZE;
    if (status == RUNTIME_STATUS_OK)
        status = select_handles(frame, &request, objects, operation, input->size, &waits_on_queue);
    AsyncQueue *queue = async_io_runtime_queue(frame->connection->runtime);
    if (status == RUNTIME_STATUS_OK)
        status = finish_async_apc(frame, queue);
    WineBridgeNtStatus answer = wire_status(status);
    if (status == RUNTIME_STATUS_OK)
        answer = wait_for_selection(frame, request, queue, waits_on_queue);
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
