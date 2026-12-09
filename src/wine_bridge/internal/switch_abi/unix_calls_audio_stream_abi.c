#include "unix_calls_audio_internal.h"
#include "../protocol_objects_internal.h"

#include <pthread.h>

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

static pthread_mutex_t audio_buffers_lock = PTHREAD_MUTEX_INITIALIZER;
static WineAudioBuffer *audio_buffers;

static void lock_audio_buffers(void)
{
    if (pthread_mutex_lock(&audio_buffers_lock))
        abort();
}

void audio_unlock_buffers(void)
{
    if (pthread_mutex_unlock(&audio_buffers_lock))
        abort();
}

static WineAudioBuffer **find_audio_buffer(RuntimeContext *runtime, GuestProcess *owner, WineAudioStream stream)
{
    WineAudioBuffer **link = &audio_buffers;
    while (*link && ((*link)->runtime != runtime || (*link)->owner != owner || (*link)->stream != stream))
        link = &(*link)->next;
    return link;
}

WineAudioBuffer *audio_lock_buffer(WineAudioStream stream)
{
    RuntimeContext *runtime = wine_bridge_active_runtime();
    GuestProcess *owner = wine_bridge_current_process();
    if (!runtime || !owner || stream == AUDIO_STREAM_INVALID)
        return NULL;
    lock_audio_buffers();
    WineAudioBuffer *buffer = *find_audio_buffer(runtime, owner, stream);
    if (!buffer)
        audio_unlock_buffers();
    return buffer;
}

static void retire_audio_buffers(RuntimeContext *runtime, GuestProcess *owner)
{
    lock_audio_buffers();
    WineAudioBuffer **link = &audio_buffers;
    while (*link) {
        WineAudioBuffer *buffer = *link;
        if (buffer->runtime == runtime && (!owner || buffer->owner == owner)) {
            *link = buffer->next;
            free(buffer);
        } else {
            link = &buffer->next;
        }
    }
    audio_unlock_buffers();
}

static void shutdown_audio_buffers(RuntimeContext *runtime)
{
    retire_audio_buffers(runtime, NULL);
}

static const char *const audio_buffer_dependencies[] = {"wine_bridge", "audio", NULL};
static const RuntimeModule audio_buffer_module = {
    .name = "wine_bridge_audio_buffers", .dependencies = audio_buffer_dependencies,
    .on_process_exited = retire_audio_buffers, .shutdown = shutdown_audio_buffers
};
CARAFE_REGISTER_MODULE(audio_buffer_module);

static NTSTATUS free_audio_scratch(void *scratch)
{
    SIZE_T size = 0;
    return NtFreeVirtualMemory(NtCurrentProcess(), &scratch, &size, MEM_RELEASE);
}

static NTSTATUS allocate_audio_scratch(WineAudioBuffer *buffer, SIZE_T size, bool wow64)
{
    ULONG_PTR limit = wow64 ? INT32_MAX : MEMORY_WIDE_BASE - 1;
    void *address = NULL;
    NTSTATUS status = NtAllocateVirtualMemory(NtCurrentProcess(), &address, limit, &size,
                                              MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (status != STATUS_SUCCESS)
        return status;
    uintptr_t base = (uintptr_t)address;
    if (!base || base % MEMORY_PAGE_SIZE || base > limit || !size || size - 1 > limit - base) {
        status = free_audio_scratch(address);
        return status == STATUS_SUCCESS ? STATUS_NO_MEMORY : status;
    }
    buffer->scratch = address;
    return STATUS_SUCCESS;
}

static HRESULT create_audio_buffer(AudioCreateArguments *request, const AudioStreamConfig *config, bool wow64)
{
    RuntimeContext *runtime = wine_bridge_active_runtime();
    GuestProcess *owner = wine_bridge_current_process();
    if (!runtime || !owner)
        return AUDIO_DEVICE_INVALIDATED;
    WineAudioBuffer *buffer = calloc(1, sizeof(*buffer));
    if (!buffer)
        return E_OUTOFMEMORY;
    buffer->runtime = runtime;
    buffer->owner = owner;
    buffer->source_rate = config->format.sample_rate;
    buffer->flags = request->flags;
    lock_audio_buffers();
    RuntimeStatus status = audio_stream_open(runtime, owner, config, &buffer->stream);
    HRESULT result = audio_client_status(status);
    if (status == RUNTIME_STATUS_OK) {
        SIZE_T size = (SIZE_T)config->source_capacity_frames * request->format->nBlockAlign;
        NTSTATUS allocation_status = allocate_audio_scratch(buffer, size, wow64);
        if (allocation_status == STATUS_SUCCESS) {
            buffer->next = audio_buffers;
            audio_buffers = buffer;
            *request->stream = buffer->stream;
            *request->channels = config->format.channels;
        } else {
            status = audio_stream_close(runtime, buffer->stream);
            result = status == RUNTIME_STATUS_OK ? HRESULT_FROM_NT(allocation_status) : audio_client_status(status);
        }
    }
    audio_unlock_buffers();
    if (result != S_OK)
        free(buffer);
    return result;
}

static HRESULT audio_open_stream(AudioCreateArguments *request, bool wow64)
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
    return create_audio_buffer(request, &config, wow64);
}

NTSTATUS audio_create(void *arguments)
{
    AudioCreateArguments *request = arguments;
    if (!request)
        return STATUS_INVALID_PARAMETER;
    request->result = audio_open_stream(request, false);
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
    request->result = audio_open_stream(&native, true);
    return STATUS_SUCCESS;
}

RuntimeStatus audio_refresh_state(const WineAudioBuffer *buffer, AudioStreamState *state)
{
    RuntimeStatus status = audio_pump(buffer->runtime);
    if (status == RUNTIME_STATUS_OK)
        status = audio_stream_get_state(buffer->runtime, buffer->stream, state);
    return status;
}

NTSTATUS audio_release(void *arguments)
{
    AudioStreamArguments *request = arguments;
    if (!request)
        return STATUS_INVALID_PARAMETER;
    RuntimeContext *runtime = wine_bridge_active_runtime();
    GuestProcess *owner = wine_bridge_current_process();
    request->result = AUDIO_DEVICE_INVALIDATED;
    if (runtime && owner) {
        lock_audio_buffers();
        WineAudioBuffer **link = find_audio_buffer(runtime, owner, request->stream);
        WineAudioBuffer *buffer = *link;
        if (buffer) {
            *link = buffer->next;
            RuntimeStatus close_status = audio_stream_close(runtime, buffer->stream);
            NTSTATUS release_status = free_audio_scratch(buffer->scratch);
            free(buffer);
            request->result = release_status == STATUS_SUCCESS ? audio_client_status(close_status) :
                              HRESULT_FROM_NT(release_status);
        }
        audio_unlock_buffers();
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

static HRESULT bind_render_event(const WineAudioBuffer *buffer, uint32_t guest_event)
{
    WineBridgeConnection *connection = wine_bridge_current_connection();
    if (!connection)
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
    status = audio_stream_set_event(buffer->runtime, buffer->stream, signal_render_event, release_render_event, event);
    if (status != RUNTIME_STATUS_OK)
        server_object_release(event);
    return status == RUNTIME_STATUS_ALREADY_EXISTS ? HRESULT_FROM_WIN32(ERROR_INVALID_NAME) : audio_client_status(status);
}

HRESULT audio_bind_event(WineAudioStream stream, uint32_t guest_event)
{
    WineAudioBuffer *buffer = audio_lock_buffer(stream);
    if (!buffer)
        return AUDIO_DEVICE_INVALIDATED;
    HRESULT result = bind_render_event(buffer, guest_event);
    audio_unlock_buffers();
    return result;
}

NTSTATUS audio_start(void *arguments)
{
    AudioStreamArguments *request = arguments;
    if (!request)
        return STATUS_INVALID_PARAMETER;
    WineAudioBuffer *buffer = audio_lock_buffer(request->stream);
    request->result = AUDIO_DEVICE_INVALIDATED;
    if (buffer) {
        RuntimeStatus status = audio_stream_start(buffer->runtime, buffer->stream);
        if (status == RUNTIME_STATUS_INVALID_ARGUMENT && (buffer->flags & AUDIO_EVENT_CALLBACK)) {
            request->result = AUDIO_EVENT_NOT_SET;
        } else {
            if (status == RUNTIME_STATUS_OK) {
                status = audio_pump(buffer->runtime);
                if (status != RUNTIME_STATUS_OK) {
                    RuntimeStatus stop_status = audio_stream_stop(buffer->runtime, buffer->stream);
                    if (stop_status != RUNTIME_STATUS_OK)
                        status = stop_status;
                }
            }
            request->result = audio_client_status(status);
        }
        audio_unlock_buffers();
    }
    return STATUS_SUCCESS;
}

NTSTATUS audio_stop(void *arguments)
{
    AudioStreamArguments *request = arguments;
    if (!request)
        return STATUS_INVALID_PARAMETER;
    WineAudioBuffer *buffer = audio_lock_buffer(request->stream);
    request->result = AUDIO_DEVICE_INVALIDATED;
    if (buffer) {
        AudioStreamState state;
        RuntimeStatus status = audio_stream_get_state(buffer->runtime, buffer->stream, &state);
        if (status == RUNTIME_STATUS_OK && state.running)
            status = audio_stream_stop(buffer->runtime, buffer->stream);
        request->result = status == RUNTIME_STATUS_OK && !state.running ? S_FALSE : audio_client_status(status);
        audio_unlock_buffers();
    }
    return STATUS_SUCCESS;
}

NTSTATUS audio_reset(void *arguments)
{
    AudioStreamArguments *request = arguments;
    if (!request)
        return STATUS_INVALID_PARAMETER;
    WineAudioBuffer *buffer = audio_lock_buffer(request->stream);
    request->result = AUDIO_DEVICE_INVALIDATED;
    if (buffer) {
        request->result = buffer->reserved_frames ? AUDIO_BUFFER_PENDING :
                          audio_client_status(audio_stream_reset(buffer->runtime, buffer->stream));
        audio_unlock_buffers();
    }
    return STATUS_SUCCESS;
}

static HRESULT reserve_render_samples(WineAudioBuffer *buffer, uint32_t frames, BYTE **samples)
{
    if (buffer->reserved_frames)
        return AUDIO_OUT_OF_ORDER;
    AudioStreamState state;
    RuntimeStatus status = audio_refresh_state(buffer, &state);
    if (status != RUNTIME_STATUS_OK)
        return audio_client_status(status);
    if (frames > state.source_available_frames)
        return AUDIO_BUFFER_TOO_LARGE;
    buffer->reserved_frames = frames;
    *samples = frames ? buffer->scratch : NULL;
    return S_OK;
}

static HRESULT audio_reserve_samples(WineAudioStream stream, uint32_t frames, BYTE **samples)
{
    if (!samples)
        return E_INVALIDARG;
    *samples = NULL;
    WineAudioBuffer *buffer = audio_lock_buffer(stream);
    if (!buffer)
        return AUDIO_DEVICE_INVALIDATED;
    HRESULT result = reserve_render_samples(buffer, frames, samples);
    audio_unlock_buffers();
    return result;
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

static HRESULT submit_render_samples(WineAudioBuffer *buffer, const AudioReleaseRenderArguments *request)
{
    if (request->flags & ~AUDIO_BUFFER_SILENT)
        return E_INVALIDARG;
    if (request->frames && !buffer->reserved_frames)
        return AUDIO_OUT_OF_ORDER;
    if (request->frames > buffer->reserved_frames)
        return AUDIO_INVALID_SIZE;
    RuntimeStatus status = RUNTIME_STATUS_OK;
    if (request->frames) {
        const BYTE *samples = request->flags & AUDIO_BUFFER_SILENT ? NULL : buffer->scratch;
        status = audio_stream_write(buffer->runtime, buffer->stream, samples, request->frames);
    }
    buffer->reserved_frames = 0;
    if (status != RUNTIME_STATUS_OK)
        return audio_client_status(status);
    return audio_client_status(audio_pump(buffer->runtime));
}

NTSTATUS audio_release_render_buffer(void *arguments)
{
    AudioReleaseRenderArguments *request = arguments;
    if (!request)
        return STATUS_INVALID_PARAMETER;
    WineAudioBuffer *buffer = audio_lock_buffer(request->stream);
    request->result = AUDIO_DEVICE_INVALIDATED;
    if (buffer) {
        request->result = submit_render_samples(buffer, request);
        audio_unlock_buffers();
    }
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
