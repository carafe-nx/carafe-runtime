#include <stdlib.h>
#include <string.h>

#include "hid_devices.h"
#include "named_pipes.h"

#include "protocol_io_internal.h"

#define WIRE_STATUS_NOT_FOUND UINT32_C(0xc0000225)

static WineBridgeNtStatus submit_async(WireFrame *frame, const AsyncRegistration *registration)
{
    AsyncSubmission reply;
    RuntimeStatus status = wire_submit_async(frame, registration, &reply);
    return status == RUNTIME_STATUS_OK ? reply.result.status : wire_status(status);
}

WineBridgeNtStatus wire_io_register_async(WireFrame *frame)
{
    const WireRegisterAsyncRequest *input = &frame->input.register_async;
    if (input->count < 0)
        return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
    AsyncRegistration registration;
    RuntimeStatus status = wire_registration(frame, input->async, WIRE_HANDLE_ANY, &registration);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    switch (input->type) {
    case WIRE_ASYNC_READ: registration.direction = ASYNC_READ; break;
    case WIRE_ASYNC_WRITE: registration.direction = ASYNC_WRITE; break;
    case WIRE_ASYNC_WAIT: return WINE_BRIDGE_STATUS_NOT_IMPLEMENTED;
    default: return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
    }
    registration.count = (uint32_t)input->count;
    return submit_async(frame, &registration);
}

WineBridgeNtStatus wire_io_cancel_async(WireFrame *frame)
{
    const WireCancelAsyncRequest *input = &frame->input.cancel_async;
    AsyncRegistration registration;
    RuntimeStatus status = wire_registration(frame, (WireAsyncData){.handle = input->handle}, WIRE_HANDLE_ANY,
                                             &registration);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    AsyncCancelRequest request = {.handle = registration.handle, .iosb = input->iosb,
                                  .thread_id = input->only_thread ? registration.thread_id : 0};
    size_t cancelled;
    status = async_queue_cancel(async_io_runtime_queue(frame->connection->runtime), wire_pid(frame),
                                request.handle, request.iosb, request.thread_id, &cancelled);
    return status == RUNTIME_STATUS_NOT_FOUND ? WIRE_STATUS_NOT_FOUND : wire_status(status);
}

WineBridgeNtStatus wire_io_get_async_result(WireFrame *frame)
{
    WineBridgeConnection *connection = frame->connection;
    const AsyncOperation *operation = &connection->async_apc_operation;
    const AsyncRegistration *registration = &operation->registration;
    if (!operation->id || connection->async_read_delivered ||
        registration->user != frame->input.get_async_result.user_arg ||
        registration->direction != ASYNC_READ)
        return WIRE_STATUS_NOT_FOUND;
    if (frame->reply->capacity < registration->count)
        return WINE_BRIDGE_STATUS_BUFFER_TOO_SMALL;
    AsyncResult result;
    if (wine_hid_has_endpoint(connection->runtime, wire_pid(frame), registration->handle)) {
        const FileSystemRequest read = {.handle = registration->handle, .arguments.read = {
            .buffer = frame->reply->data, .size = registration->count, .offset = FILE_SYSTEM_USE_FILE_POSITION
        }};
        FileSystemReply output = {0};
        FileSystemStatus status = file_system_execute(connection->runtime, connection->process, FILE_SYSTEM_OP_READ,
                                                       &read, &output);
        result = (AsyncResult){status, output.io.information};
    } else {
        result = named_pipes_read(connection->runtime, connection->process, registration->handle,
                                 frame->reply->data, registration->count);
    }
    connection->async_read_delivered = true;
    if (result.information > registration->count)
        return WINE_BRIDGE_STATUS_UNSUCCESSFUL;
    frame->reply->size = (size_t)result.information;
    return result.status;
}

static FileSystemStatus arm_hid_reads_on_handle(WireFrame *frame, const WireHandle *handle)
{
    uint32_t synchronous = (handle->options & WIRE_FILE_SYNCHRONOUS_IO) != 0;
    const FileSystemRequest control = {.handle = handle->native, .arguments.control = {
        .code = WINE_HID_IOCTL_ARM_READ, .input = &synchronous, .input_size = sizeof(synchronous)
    }};
    FileSystemReply reply;
    return file_system_execute(frame->connection->runtime, frame->connection->process, FILE_SYSTEM_OP_CONTROL,
                               &control, &reply);
}

WineBridgeNtStatus wire_io_submit_hid_read(WireFrame *frame, const WireHandle *handle, AsyncRegistration registration,
                                         size_t capacity, uint32_t *wait)
{
    FileSystemStatus armed = arm_hid_reads_on_handle(frame, handle);
    if (armed != FILE_SYSTEM_SUCCESS)
        return armed;
    registration.direction = ASYNC_READ;
    registration.count = (uint32_t)capacity;
    bool synchronous = (handle->options & WIRE_FILE_SYNCHRONOUS_IO) != 0;
    AsyncSubmission submission;
    RuntimeStatus status = wire_submit_pipe_io(frame, &registration, synchronous, wait, &submission);
    return status == RUNTIME_STATUS_OK ? submission.result.status : wire_status(status);
}
