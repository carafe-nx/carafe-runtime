#include "unix_calls_audio_internal.h"
#include "../protocol_objects_internal.h"

#define AUDIO_EVENT_NOT_SET AUDIO_CLIENT_ERROR(0x14)
#define AUDIO_EVENT_NOT_EXPECTED AUDIO_CLIENT_ERROR(0x11)
#define AUDIO_BUFFER_PENDING AUDIO_CLIENT_ERROR(0x0b)
#define AUDIO_INVALID_SIZE AUDIO_CLIENT_ERROR(0x09)
#define AUDIO_OUT_OF_ORDER AUDIO_CLIENT_ERROR(0x07)
#define AUDIO_WRONG_ENDPOINT AUDIO_CLIENT_ERROR(0x03)
typedef struct AudioCreateArguments {
    const WCHAR *name;
    const char *device;
    uint32_t flow, share, flags;
    int64_t duration, period;
    const WAVEFORMATEX *format;
    HRESULT result;
    uint32_t *channels;
    WineAudioStream *stream;
} AudioCreateArguments;

typedef struct AudioCreateArguments32 {
    uint32_t name, device, flow, share, flags;
    int64_t duration, period;
    uint32_t format;
    HRESULT result;
    uint32_t channels, stream;
} AudioCreateArguments32;

typedef struct AudioRenderArguments {
    WineAudioStream stream;
    uint32_t frames;
    HRESULT result;
    BYTE **data;
} AudioRenderArguments;

typedef struct AudioRenderArguments32 {
    WineAudioStream stream;
    uint32_t frames;
    HRESULT result;
    uint32_t data;
} AudioRenderArguments32;

typedef struct AudioReleaseRenderArguments {
    WineAudioStream stream;
    uint32_t frames, flags;
    HRESULT result;
} AudioReleaseRenderArguments;

typedef struct AudioCaptureArguments {
    WineAudioStream stream;
    HRESULT result;
    BYTE **data;
    uint32_t *frames, *flags;
    uint64_t *device_position, *counter;
} AudioCaptureArguments;

typedef struct AudioCaptureArguments32 {
    WineAudioStream stream;
    HRESULT result;
    uint32_t data, frames, flags, device_position, counter;
} AudioCaptureArguments32;

typedef struct AudioReleaseCaptureArguments {
    WineAudioStream stream;
    uint32_t frames;
    HRESULT result;
} AudioReleaseCaptureArguments;

_Static_assert(offsetof(AudioCreateArguments, channels) == 64 && sizeof(AudioCreateArguments) == 80 &&
               offsetof(AudioCreateArguments32, duration) == 24 && sizeof(AudioCreateArguments32) == 56,
               "Pinned Wine stream creation layouts");
_Static_assert(offsetof(AudioRenderArguments, data) == 16 && offsetof(AudioRenderArguments32, data) == 16 &&
               offsetof(AudioCaptureArguments, data) == 16 && offsetof(AudioCaptureArguments32, data) == 12,
               "Pinned Wine audio stream pointer offsets");

static HRESULT audio_open_stream(AudioCreateArguments *request)
{
    if (!request->channels || !request->stream)
        return E_INVALIDARG;
    *request->stream = 0;
    AudioFormat format;
    if (request->flow != AUDIO_RENDER_FLOW || !decode_audio_format(request->format, &format))
        return AUDIO_UNSUPPORTED_FORMAT;
    if (request->share != AUDIO_SHARED_MODE)
        return AUDIO_EXCLUSIVE_NOT_ALLOWED;
    if (request->flags & AUDIO_RATE_ADJUST || request->duration < 0 ||
        request->duration > AUDIO_MAX_BUFFER_SECONDS * AUDIO_REFERENCE_UNITS_PER_SECOND)
        return E_INVALIDARG;

    RuntimeContext *runtime = wine_bridge_active_runtime();
    GuestProcess *owner = wine_bridge_current_process();
    if (!runtime)
        return AUDIO_DEVICE_INVALIDATED;
    uint64_t frames = ((uint64_t)request->duration * format.sample_rate + AUDIO_REFERENCE_UNITS_PER_SECOND - 1) /
                      AUDIO_REFERENCE_UNITS_PER_SECOND;
    uint32_t minimum = (AUDIO_MIN_BUFFER_PERIODS * AUDIO_OUTPUT_PERIOD_FRAMES * format.sample_rate +
                        AUDIO_OUTPUT_RATE - 1) / AUDIO_OUTPUT_RATE;
    if (frames < minimum)
        frames = minimum;
    AudioStreamConfig config = {
        .format = format, .source_capacity_frames = (uint32_t)frames,
        .event_driven = (request->flags & AUDIO_EVENT_CALLBACK) != 0
    };
    AudioStreamHandle stream;
    RuntimeStatus status = audio_stream_open(runtime, owner, &config, &stream);
    if (status != RUNTIME_STATUS_OK)
        return audio_client_status(status);
    const ULONG_PTR guest_address_mask = ~(ULONG_PTR)(MEMORY_WIDE_BASE - 1);
    void *address = NULL;
    SIZE_T size = sizeof(WineAudioBuffer) + frames * request->format->nBlockAlign;
    NTSTATUS allocation_status = NtAllocateVirtualMemory(NtCurrentProcess(), &address, guest_address_mask,
                                                         &size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (allocation_status != STATUS_SUCCESS) {
        RuntimeStatus close_status = audio_stream_close(runtime, stream);
        return close_status == RUNTIME_STATUS_OK ? E_OUTOFMEMORY : audio_client_status(close_status);
    }
    WineAudioBuffer *buffer = address;
    *buffer = (WineAudioBuffer){.owner = owner, .stream = stream, .flags = request->flags};
    *request->stream = (uintptr_t)buffer;
    *request->channels = format.channels;
    return S_OK;
}

NTSTATUS audio_create(void *arguments)
{
    AudioCreateArguments *request = arguments;
    if (!request)
        return STATUS_INVALID_PARAMETER;
    request->result = audio_open_stream(request);
    return STATUS_SUCCESS;
}

NTSTATUS audio_create32(void *arguments)
{
    AudioCreateArguments32 *request = arguments;
    if (!request)
        return STATUS_INVALID_PARAMETER;
    AudioCreateArguments native = {
        .flow = request->flow, .share = request->share, .flags = request->flags,
        .duration = request->duration, .format = GUEST_POINTER(request->format),
        .channels = GUEST_POINTER(request->channels), .stream = GUEST_POINTER(request->stream)
    };
    request->result = audio_open_stream(&native);
    return STATUS_SUCCESS;
}

WineAudioBuffer *audio_buffer(WineAudioStream stream)
{
    WineAudioBuffer *buffer = GUEST_POINTER(stream);
    return buffer && buffer->owner == wine_bridge_current_process() ? buffer : NULL;
}

RuntimeStatus audio_refresh_state(RuntimeContext *runtime, const WineAudioBuffer *buffer,
                                         AudioStreamState *state)
{
    RuntimeStatus status = audio_pump(runtime);
    if (status == RUNTIME_STATUS_OK)
        status = audio_stream_get_state(runtime, buffer->stream, state);
    return status;
}

NTSTATUS audio_release(void *arguments)
{
    AudioStreamArguments *request = arguments;
    if (!request)
        return STATUS_INVALID_PARAMETER;
    RuntimeContext *runtime = wine_bridge_active_runtime();
    WineAudioBuffer *buffer = audio_buffer(request->stream);
    request->result = AUDIO_DEVICE_INVALIDATED;
    if (runtime && buffer) {
        RuntimeStatus close_status = buffer->stream ? audio_stream_close(runtime, buffer->stream) : RUNTIME_STATUS_OK;
        buffer->stream = AUDIO_STREAM_INVALID;
        void *address = buffer;
        SIZE_T size = 0;
        NTSTATUS release_status = NtFreeVirtualMemory(NtCurrentProcess(), &address, &size, MEM_RELEASE);
        request->result = release_status == STATUS_SUCCESS ? audio_client_status(close_status) : HRESULT_FROM_NT(release_status);
    }
    return STATUS_SUCCESS;
}

static void signal_render_event(void *context)
{
    SynchronizationEventRequest request = {.object = context, .operation = SYNCHRONIZATION_SET_EVENT};
    bool previous;
    (void)synchronization_operate_event(&request, &previous);
}

static void release_render_event(void *context)
{
    server_object_release(context);
}

HRESULT audio_bind_event(WineAudioStream stream, uint32_t guest_event)
{
    WineAudioBuffer *buffer = audio_buffer(stream);
    RuntimeContext *runtime = wine_bridge_active_runtime();
    WineBridgeConnection *connection = wine_bridge_current_connection();
    if (!buffer || !runtime || !connection || buffer->owner != wine_bridge_current_process())
        return AUDIO_DEVICE_INVALIDATED;
    if (!(buffer->flags & AUDIO_EVENT_CALLBACK))
        return AUDIO_EVENT_NOT_EXPECTED;
    WireFrame frame = {.connection = connection};
    ServerObject *event = NULL;
    RuntimeStatus status = wire_object_reference_waitable(&frame, guest_event, EVENT_MODIFY_STATE, &event);
    if (status != RUNTIME_STATUS_OK)
        return status == RUNTIME_STATUS_PERMISSION_DENIED ? E_ACCESSDENIED : E_HANDLE;
    SynchronizationObjectRequest query = {.object = event};
    ServerRequest call = {.opcode = SYNCHRONIZATION_QUERY_EVENT, .data = &query, .size = sizeof(query)};
    SynchronizationEventState state;
    ServerReply reply = {.data = &state, .capacity = sizeof(state)};
    if (wine_bridge_server_call(connection, &call, &reply) != WINE_BRIDGE_STATUS_SUCCESS) {
        server_object_release(event);
        return E_HANDLE;
    }
    status = audio_stream_set_event(runtime, buffer->stream, signal_render_event, release_render_event, event);
    if (status != RUNTIME_STATUS_OK)
        server_object_release(event);
    return status == RUNTIME_STATUS_ALREADY_EXISTS ? HRESULT_FROM_WIN32(ERROR_INVALID_NAME) : audio_client_status(status);
}

NTSTATUS audio_start(void *arguments)
{
    AudioStreamArguments *request = arguments;
    if (!request)
        return STATUS_INVALID_PARAMETER;
    WineAudioBuffer *buffer = audio_buffer(request->stream);
    RuntimeContext *runtime = wine_bridge_active_runtime();
    request->result = AUDIO_DEVICE_INVALIDATED;
    if (runtime && buffer) {
        RuntimeStatus status = audio_stream_start(runtime, buffer->stream);
        if (status == RUNTIME_STATUS_INVALID_ARGUMENT && (buffer->flags & AUDIO_EVENT_CALLBACK)) {
            request->result = AUDIO_EVENT_NOT_SET;
            return STATUS_SUCCESS;
        }
        if (status == RUNTIME_STATUS_OK) {
            status = audio_pump(runtime);
            if (status != RUNTIME_STATUS_OK) {
                RuntimeStatus stop_status = audio_stream_stop(runtime, buffer->stream);
                if (stop_status != RUNTIME_STATUS_OK)
                    status = stop_status;
            }
        }
        request->result = audio_client_status(status);
    }
    return STATUS_SUCCESS;
}

NTSTATUS audio_stop(void *arguments)
{
    AudioStreamArguments *request = arguments;
    if (!request)
        return STATUS_INVALID_PARAMETER;
    WineAudioBuffer *buffer = audio_buffer(request->stream);
    RuntimeContext *runtime = wine_bridge_active_runtime();
    request->result = AUDIO_DEVICE_INVALIDATED;
    if (runtime && buffer) {
        AudioStreamState state;
        RuntimeStatus status = audio_stream_get_state(runtime, buffer->stream, &state);
        if (status == RUNTIME_STATUS_OK && state.running)
            status = audio_stream_stop(runtime, buffer->stream);
        request->result = status == RUNTIME_STATUS_OK && !state.running ? S_FALSE : audio_client_status(status);
    }
    return STATUS_SUCCESS;
}

NTSTATUS audio_reset(void *arguments)
{
    AudioStreamArguments *request = arguments;
    if (!request)
        return STATUS_INVALID_PARAMETER;
    WineAudioBuffer *buffer = audio_buffer(request->stream);
    RuntimeContext *runtime = wine_bridge_active_runtime();
    request->result = AUDIO_DEVICE_INVALIDATED;
    if (runtime && buffer)
        request->result = buffer->reserved_frames ? AUDIO_BUFFER_PENDING :
                          audio_client_status(audio_stream_reset(runtime, buffer->stream));
    return STATUS_SUCCESS;
}

static HRESULT audio_reserve_samples(WineAudioStream stream, uint32_t frames, BYTE **samples)
{
    if (!samples)
        return E_INVALIDARG;
    *samples = NULL;
    WineAudioBuffer *buffer = audio_buffer(stream);
    RuntimeContext *runtime = wine_bridge_active_runtime();
    if (!runtime || !buffer)
        return AUDIO_DEVICE_INVALIDATED;
    if (buffer->reserved_frames)
        return AUDIO_OUT_OF_ORDER;
    AudioStreamState state;
    RuntimeStatus status = audio_refresh_state(runtime, buffer, &state);
    if (status != RUNTIME_STATUS_OK)
        return audio_client_status(status);
    if (frames > state.source_available_frames)
        return AUDIO_BUFFER_TOO_LARGE;
    buffer->reserved_frames = frames;
    *samples = frames ? buffer->samples : NULL;
    return S_OK;
}

NTSTATUS audio_get_render_buffer(void *arguments)
{
    AudioRenderArguments *request = arguments;
    if (!request)
        return STATUS_INVALID_PARAMETER;
    request->result = audio_reserve_samples(request->stream, request->frames, request->data);
    return STATUS_SUCCESS;
}

NTSTATUS audio_get_render_buffer32(void *arguments)
{
    AudioRenderArguments32 *request = arguments;
    if (!request)
        return STATUS_INVALID_PARAMETER;
    BYTE *data = NULL;
    uint32_t *output = GUEST_POINTER(request->data);
    request->result = output ? audio_reserve_samples(request->stream, request->frames, &data) : E_INVALIDARG;
    if (output)
        *output = (uint32_t)(uintptr_t)data;
    return STATUS_SUCCESS;
}

static HRESULT audio_submit_samples(const AudioReleaseRenderArguments *request)
{
    WineAudioBuffer *buffer = audio_buffer(request->stream);
    RuntimeContext *runtime = wine_bridge_active_runtime();
    if (!runtime || !buffer)
        return AUDIO_DEVICE_INVALIDATED;
    if (request->flags & ~AUDIO_BUFFER_SILENT)
        return E_INVALIDARG;
    if (request->frames && !buffer->reserved_frames)
        return AUDIO_OUT_OF_ORDER;
    if (request->frames > buffer->reserved_frames)
        return AUDIO_INVALID_SIZE;
    if (request->frames) {
        const BYTE *samples = request->flags & AUDIO_BUFFER_SILENT ? NULL : buffer->samples;
        RuntimeStatus status = audio_stream_write(runtime, buffer->stream, samples, request->frames);
        if (status != RUNTIME_STATUS_OK)
            return audio_client_status(status);
    }
    buffer->reserved_frames = 0;
    return audio_client_status(audio_pump(runtime));
}

NTSTATUS audio_release_render_buffer(void *arguments)
{
    AudioReleaseRenderArguments *request = arguments;
    if (!request)
        return STATUS_INVALID_PARAMETER;
    request->result = audio_submit_samples(request);
    return STATUS_SUCCESS;
}

NTSTATUS audio_get_capture_buffer(void *arguments)
{
    AudioCaptureArguments *request = arguments;
    if (!request)
        return STATUS_INVALID_PARAMETER;
    request->result = AUDIO_WRONG_ENDPOINT;
    return STATUS_SUCCESS;
}

NTSTATUS audio_get_capture_buffer32(void *arguments)
{
    AudioCaptureArguments32 *request = arguments;
    if (!request)
        return STATUS_INVALID_PARAMETER;
    request->result = AUDIO_WRONG_ENDPOINT;
    if (request->data)
        *(uint32_t *)GUEST_POINTER(request->data) = 0;
    return STATUS_SUCCESS;
}

NTSTATUS audio_release_capture_buffer(void *arguments)
{
    AudioReleaseCaptureArguments *request = arguments;
    if (!request)
        return STATUS_INVALID_PARAMETER;
    request->result = AUDIO_WRONG_ENDPOINT;
    return STATUS_SUCCESS;
}
