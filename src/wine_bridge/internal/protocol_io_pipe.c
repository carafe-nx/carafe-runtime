#include <stdlib.h>
#include <string.h>

#include "named_pipes.h"

#include "protocol_io_internal.h"

enum {
    WIRE_PIPE_MESSAGE_WRITE = 1,
    WIRE_PIPE_MESSAGE_READ = 2,
    WIRE_PIPE_UNLIMITED_INSTANCES = 255,
};

typedef struct WirePipePeek {
    uint32_t state;
    uint32_t read_data_available;
    uint32_t number_of_messages;
    uint32_t message_length;
} WirePipePeek;

_Static_assert(sizeof(WirePipePeek) == 16, "pipe peek wire size");

static uint32_t pipe_access(uint32_t access)
{
    access = wire_io_file_access(access);
    uint32_t result = access & FILE_SYSTEM_READ_DATA ? NAMED_PIPE_READ_ACCESS : 0;
    if (access & (FILE_SYSTEM_WRITE_DATA | FILE_SYSTEM_APPEND_DATA))
        result |= NAMED_PIPE_WRITE_ACCESS;
    return result;
}

WineBridgeNtStatus wire_io_open_pipe_client(WireFrame *frame, WineBridgeBytes name, uint32_t access, uint32_t options,
                                           uint32_t attributes, uint32_t *out_handle)
{
    uint16_t *characters;
    size_t length;
    RuntimeStatus status = wire_utf16(name, &characters, &length);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    const NamedPipeOpenRequest request = {
        .name = {characters, length}, .access = pipe_access(access), .overlapped = !(options & WIRE_FILE_SYNCHRONOUS_IO)
    };
    NamedPipeOpenReply result = named_pipes_open(frame->connection->runtime, frame->connection->process, &request);
    free(characters);
    if (result.status)
        return result.status;
    WireHandle handle = {.native = result.handle, .kind = WIRE_HANDLE_PIPE, .access = wire_io_file_access(access),
                         .options = options, .flags = wire_flags_from_attributes(attributes)};
    return wire_io_publish_io_handle(frame, handle, out_handle);
}

WineBridgeNtStatus wire_io_create_pipe(WireFrame *frame)
{
    const WireCreateNamedPipeRequest *input = &frame->input.create_named_pipe;
    WireAttributes attributes;
    RuntimeStatus status = wire_attributes(frame->data, &attributes);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    if (attributes.remaining.size || !attributes.name.size)
        return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
    if (input->flags & ~(WIRE_PIPE_MESSAGE_WRITE | WIRE_PIPE_MESSAGE_READ))
        return WINE_BRIDGE_STATUS_NOT_IMPLEMENTED;
    uint16_t *name;
    size_t length;
    WineBridgeNtStatus answer = wire_qualify_object_name(frame, attributes.value.rootdir, attributes.name,
                                                        &name, &length);
    if (answer != WINE_BRIDGE_STATUS_SUCCESS)
        return answer;
    const NamedPipeCreateRequest request = {
        .name = {name, length}, .server_access = pipe_access(input->access),
        .maximum_instances = input->maxinstances == UINT32_MAX ? WIRE_PIPE_UNLIMITED_INSTANCES : input->maxinstances,
        .inbound_capacity = input->insize, .outbound_capacity = input->outsize,
        .message_type = (input->flags & WIRE_PIPE_MESSAGE_WRITE) != 0,
        .message_read = (input->flags & WIRE_PIPE_MESSAGE_READ) != 0,
        .overlapped = !(input->options & WIRE_FILE_SYNCHRONOUS_IO)
    };
    NamedPipeOpenReply reply;
    answer = wire_call(frame, false, NAMED_PIPE_OPCODE_CREATE, &request, sizeof(request), &reply, sizeof(reply), NULL);
    free(name);
    if (answer != WINE_BRIDGE_STATUS_SUCCESS)
        return answer;
    if (reply.status)
        return reply.status;
    WireHandle handle = {.native = reply.handle, .kind = WIRE_HANDLE_PIPE, .access = wire_io_file_access(input->access),
                         .options = input->options, .flags = wire_flags_from_attributes(attributes.value.attributes)};
    answer = wire_io_publish_io_handle(frame, handle, &frame->output.create_named_pipe.handle);
    frame->output.create_named_pipe.created = answer == WINE_BRIDGE_STATUS_SUCCESS;
    return answer;
}

WineBridgeNtStatus wire_io_set_pipe_info(WireFrame *frame)
{
    const WireSetNamedPipeInfoRequest *input = &frame->input.set_named_pipe_info;
    if (input->flags & ~WIRE_PIPE_MESSAGE_READ)
        return WINE_BRIDGE_STATUS_NOT_IMPLEMENTED;
    WireHandle handle;
    RuntimeStatus status = wire_lookup(frame, input->handle, WIRE_HANDLE_PIPE, &handle);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    const NamedPipeSetInfoRequest request = {.handle = handle.native,
                                              .message_read = (input->flags & WIRE_PIPE_MESSAGE_READ) != 0};
    AsyncNtStatus reply;
    WineBridgeNtStatus answer = wire_call(frame, false, NAMED_PIPE_OPCODE_SET_INFO, &request, sizeof(request),
                                          &reply, sizeof(reply), NULL);
    return answer == WINE_BRIDGE_STATUS_SUCCESS ? reply : answer;
}

WineBridgeNtStatus wire_io_continue_pipe_write(WireFrame *frame, AsyncRegistration registration, size_t transferred,
                                              bool synchronous)
{
    if (!registration.iosb || !registration.user || frame->data.size > SIZE_MAX - sizeof(WirePipeWrite))
        return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
    WirePipeWrite *write = malloc(sizeof(*write) + frame->data.size);
    if (!write)
        return WINE_BRIDGE_STATUS_NO_MEMORY;
    write->size = frame->data.size;
    write->transferred = transferred;
    memcpy(write->data, frame->data.data, write->size);
    registration.direction = ASYNC_WRITE;
    registration.count = (uint32_t)write->size;
    AsyncSubmission submission;
    RuntimeStatus status = wire_submit_pipe_io(frame, &registration, synchronous, &frame->output.write.wait,
                                               &submission);
    if (status == RUNTIME_STATUS_OK && submission.result.status == ASYNC_STATUS_PENDING)
        wire_keep_pipe_write(frame, submission.id, write);
    else
        free(write);
    return status == RUNTIME_STATUS_OK ? submission.result.status : wire_status(status);
}

WineBridgeNtStatus wire_io_pipe_ioctl(WireFrame *frame, uint32_t options)
{
    const WireIoctlRequest *input = &frame->input.ioctl;
    if (input->code != NAMED_PIPE_FSCTL_LISTEN && input->code != NAMED_PIPE_FSCTL_PEEK &&
        input->code != NAMED_PIPE_FSCTL_DISCONNECT)
        return WINE_BRIDGE_STATUS_NOT_IMPLEMENTED;
    if (frame->data.size)
        return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
    NamedPipeIoctlRequest request = {.code = input->code};
    RuntimeStatus status = wire_registration(frame, input->async, WIRE_HANDLE_PIPE, &request.registration);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    if (input->code == NAMED_PIPE_FSCTL_PEEK) {
        if (frame->reply->capacity < sizeof(WirePipePeek))
            return WINE_BRIDGE_STATUS_BUFFER_TOO_SMALL;
        request.buffer = (uint8_t *)frame->reply->data + sizeof(WirePipePeek);
        request.capacity = frame->reply->capacity - sizeof(WirePipePeek);
    }
    NamedPipeIoctlReply reply;
    WineBridgeNtStatus answer = wire_call(frame, false, NAMED_PIPE_OPCODE_IOCTL, &request, sizeof(request),
                                          &reply, sizeof(reply), NULL);
    if (answer != WINE_BRIDGE_STATUS_SUCCESS)
        return answer;
    frame->output.ioctl.options = options;
    if (input->code == NAMED_PIPE_FSCTL_LISTEN)
        return reply.submission.result.status;
    if (input->code == NAMED_PIPE_FSCTL_PEEK && (reply.submission.result.status == ASYNC_STATUS_SUCCESS ||
                                               reply.submission.result.status == NAMED_PIPE_STATUS_BUFFER_OVERFLOW)) {
        if (reply.submission.result.information > request.capacity)
            return WINE_BRIDGE_STATUS_UNSUCCESSFUL;
        WirePipePeek peek = {
            .state = reply.peek.state, .read_data_available = reply.peek.bytes_available,
            .number_of_messages = reply.peek.message_count, .message_length = reply.peek.message_length
        };
        memcpy(frame->reply->data, &peek, sizeof(peek));
        frame->reply->size = sizeof(peek) + (size_t)reply.submission.result.information;
        reply.submission.result.information = frame->reply->size;
    }
    return wire_io_finish_io(frame, &request.registration, reply.submission.result);
}
