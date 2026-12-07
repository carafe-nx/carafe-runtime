#include "unix_calls_audio_internal.h"

#include "propidl.h"
#include "propkeydef.h"

#define AUDIO_NOT_STOPPED AUDIO_CLIENT_ERROR(0x05)

typedef struct AudioEndpoint {
    uint32_t name, device;
} AudioEndpoint;

typedef struct AudioEndpointArguments {
    uint32_t flow;
    AudioEndpoint *endpoints;
    uint32_t size;
    HRESULT result;
    uint32_t count, default_index;
} AudioEndpointArguments;

typedef struct AudioEndpointArguments32 {
    uint32_t flow, endpoints, size;
    HRESULT result;
    uint32_t count, default_index;
} AudioEndpointArguments32;

typedef struct AudioFormatArguments {
    const char *device;
    uint32_t flow, share;
    const WAVEFORMATEX *format;
    HRESULT result;
} AudioFormatArguments;

typedef struct AudioFormatArguments32 {
    uint32_t device, flow, share, format;
    HRESULT result;
} AudioFormatArguments32;

typedef struct AudioMixFormatArguments {
    const char *device;
    uint32_t flow;
    WAVEFORMATEXTENSIBLE *format;
    HRESULT result;
} AudioMixFormatArguments;

typedef struct AudioMixFormatArguments32 {
    uint32_t device, flow, format;
    HRESULT result;
} AudioMixFormatArguments32;

typedef struct AudioPeriodArguments {
    const char *device;
    uint32_t flow;
    HRESULT result;
    int64_t *default_period, *minimum_period;
} AudioPeriodArguments;

typedef struct AudioPeriodArguments32 {
    uint32_t device, flow;
    HRESULT result;
    uint32_t default_period, minimum_period;
} AudioPeriodArguments32;

typedef struct AudioQueryArguments {
    WineAudioStream stream;
    HRESULT result;
    void *value;
} AudioQueryArguments;

typedef struct AudioQueryArguments32 {
    WineAudioStream stream;
    HRESULT result;
    uint32_t value;
} AudioQueryArguments32;

typedef struct AudioPositionArguments {
    WineAudioStream stream;
    BOOL device;
    HRESULT result;
    uint64_t *position, *counter;
} AudioPositionArguments;

typedef struct AudioPositionArguments32 {
    WineAudioStream stream;
    BOOL device;
    HRESULT result;
    uint32_t position, counter;
} AudioPositionArguments32;

typedef struct AudioVolumeArguments {
    WineAudioStream stream;
    float master_volume;
    const float *stream_volumes, *session_volumes;
} AudioVolumeArguments;

typedef struct AudioVolumeArguments32 {
    WineAudioStream stream;
    float master_volume;
    uint32_t stream_volumes, session_volumes;
} AudioVolumeArguments32;

typedef struct AudioEventArguments {
    WineAudioStream stream;
    HANDLE event;
    HRESULT result;
} AudioEventArguments;

typedef struct AudioEventArguments32 {
    WineAudioStream stream;
    uint32_t event;
    HRESULT result;
} AudioEventArguments32;

typedef struct AudioTestConnectArguments {
    const WCHAR *name;
    uint32_t priority;
} AudioTestConnectArguments;

typedef struct AudioTestConnectArguments32 {
    uint32_t name, priority;
} AudioTestConnectArguments32;

typedef struct AudioPropertyArguments {
    const char *device;
    uint32_t flow;
    const GUID *guid;
    const void *property;
    HRESULT result;
    void *value, *buffer;
    uint32_t *size;
} AudioPropertyArguments;

typedef struct AudioPropertyArguments32 {
    uint32_t device, flow, guid, property;
    HRESULT result;
    uint32_t value, buffer, size;
} AudioPropertyArguments32;

_Static_assert(sizeof(WAVEFORMATEX) == 18 && sizeof(WAVEFORMATEXTENSIBLE) == 40, "Wine wave format layout");
_Static_assert(offsetof(AudioQueryArguments, value) == 16 && offsetof(AudioQueryArguments32, value) == 12 &&
               offsetof(AudioEventArguments, result) == 16 && offsetof(AudioEventArguments32, result) == 12,
               "Pinned Wine audio query and event offsets");
_Static_assert(offsetof(AudioPropertyArguments, value) == 40 && offsetof(AudioPropertyArguments32, value) == 20,
               "Pinned Wine audio property argument offsets");
_Static_assert(offsetof(AudioVolumeArguments, stream_volumes) == 16 && sizeof(AudioVolumeArguments) == 32 &&
               offsetof(AudioVolumeArguments32, stream_volumes) == 12 && sizeof(AudioVolumeArguments32) == 24,
               "Pinned Wine audio volume argument layouts");
_Static_assert(sizeof(WineAudioPropertyKey) == sizeof(PROPERTYKEY) &&
               offsetof(WineAudioPropertyKey, property_id) == offsetof(PROPERTYKEY, pid) &&
               sizeof(WineAudioPropertyValue) == sizeof(PROPVARIANT) &&
               offsetof(WineAudioPropertyValue, value) == offsetof(PROPVARIANT, ulVal) &&
               sizeof(WineAudioPropertyValue32) == 16 && offsetof(WineAudioPropertyValue32, value) == 8,
               "Wine property key and native/WoW64 variant layouts");
_Static_assert((int)WINE_AUDIO_PROPERTY_UINT32 == VT_UI4 && (int)WINE_AUDIO_PROPERTY_STRING == VT_LPWSTR,
               "Wine property variant types");

static const GUID pcm_subformat = {1, 0, 0x10, {0x80, 0, 0, 0xaa, 0, 0x38, 0x9b, 0x71}};
static const GUID float_subformat = {3, 0, 0x10, {0x80, 0, 0, 0xaa, 0, 0x38, 0x9b, 0x71}};

HRESULT audio_client_status(RuntimeStatus status)
{
    switch (status) {
    case RUNTIME_STATUS_OK: return S_OK;
    case RUNTIME_STATUS_INVALID_ARGUMENT: return E_INVALIDARG;
    case RUNTIME_STATUS_OUT_OF_MEMORY: return E_OUTOFMEMORY;
    case RUNTIME_STATUS_LIMIT_REACHED: return AUDIO_BUFFER_TOO_LARGE;
    case RUNTIME_STATUS_BUSY:
    case RUNTIME_STATUS_ALREADY_EXISTS: return AUDIO_NOT_STOPPED;
    default: return AUDIO_DEVICE_INVALIDATED;
    }
}

static AudioSampleFormat audio_sample_format(unsigned int tag, unsigned int bits)
{
    if (tag == WAVE_FORMAT_IEEE_FLOAT)
        return bits == AUDIO_MIX_BITS ? AUDIO_SAMPLE_F32 : 0;
    if (tag != WAVE_FORMAT_PCM)
        return 0;
    switch (bits) {
    case 8: return AUDIO_SAMPLE_U8;
    case 16: return AUDIO_SAMPLE_S16;
    case 24: return AUDIO_SAMPLE_S24;
    case 32: return AUDIO_SAMPLE_S32;
    default: return 0;
    }
}

bool decode_audio_format(const WAVEFORMATEX *wave, AudioFormat *format)
{
    if (!wave || !wave->nChannels || wave->nChannels > AUDIO_MAX_CHANNELS ||
        !wave->nSamplesPerSec || wave->nSamplesPerSec > AUDIO_MAX_SAMPLE_RATE)
        return false;
    unsigned int tag = wave->wFormatTag;
    uint32_t mask = 0;
    if (tag == WAVE_FORMAT_EXTENSIBLE) {
        if (wave->cbSize < sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX))
            return false;
        const WAVEFORMATEXTENSIBLE *extended = (const void *)wave;
        if (!memcmp(&extended->SubFormat, &pcm_subformat, sizeof(GUID)))
            tag = WAVE_FORMAT_PCM;
        else if (!memcmp(&extended->SubFormat, &float_subformat, sizeof(GUID)))
            tag = WAVE_FORMAT_IEEE_FLOAT;
        mask = extended->dwChannelMask;
    }
    AudioSampleFormat sample_format = audio_sample_format(tag, wave->wBitsPerSample);
    if (!sample_format || wave->nBlockAlign != wave->nChannels * (wave->wBitsPerSample / CHAR_BIT) ||
        wave->nAvgBytesPerSec != wave->nSamplesPerSec * wave->nBlockAlign)
        return false;
    *format = (AudioFormat){wave->nSamplesPerSec, wave->nChannels, sample_format, mask};
    return audio_validate_format(format) == RUNTIME_STATUS_OK;
}

static NTSTATUS audio_endpoints(void *arguments)
{
    AudioEndpointArguments *request = arguments;
    if (!request)
        return STATUS_INVALID_PARAMETER;
    const uint32_t name_size = sizeof(wine_audio_render_name);
    const uint32_t device_size = strlen(wine_audio_render_device) + 1;
    const uint32_t required = sizeof(AudioEndpoint) + name_size + device_size;
    request->default_index = 0;
    request->count = request->flow == AUDIO_RENDER_FLOW;
    if (!request->count) {
        request->size = 0;
        request->result = S_OK;
        return STATUS_SUCCESS;
    }
    if (!request->endpoints || request->size < required) {
        request->result = HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER);
    } else {
        *request->endpoints = (AudioEndpoint){sizeof(AudioEndpoint), sizeof(AudioEndpoint) + name_size};
        BYTE *output = (void *)request->endpoints;
        memcpy(output + request->endpoints->name, wine_audio_render_name, name_size);
        memcpy(output + request->endpoints->device, wine_audio_render_device, device_size);
        request->result = S_OK;
    }
    request->size = required;
    return STATUS_SUCCESS;
}

static NTSTATUS audio_endpoints32(void *arguments)
{
    AudioEndpointArguments32 *request = arguments;
    if (!request)
        return STATUS_INVALID_PARAMETER;
    AudioEndpointArguments native = {.flow = request->flow, .endpoints = GUEST_POINTER(request->endpoints),
                                     .size = request->size};
    NTSTATUS status = audio_endpoints(&native);
    request->size = native.size;
    request->result = native.result;
    request->count = native.count;
    request->default_index = native.default_index;
    return status;
}

static HRESULT audio_client_format(uint32_t flow, uint32_t share, const WAVEFORMATEX *wave)
{
    AudioFormat format;
    if (share != AUDIO_SHARED_MODE)
        return AUDIO_EXCLUSIVE_NOT_ALLOWED;
    return flow == AUDIO_RENDER_FLOW && decode_audio_format(wave, &format) ? S_OK : AUDIO_UNSUPPORTED_FORMAT;
}

static NTSTATUS audio_is_format_supported(void *arguments)
{
    AudioFormatArguments *request = arguments;
    if (!request)
        return STATUS_INVALID_PARAMETER;
    request->result = audio_client_format(request->flow, request->share, request->format);
    return STATUS_SUCCESS;
}

static NTSTATUS audio_is_format_supported32(void *arguments)
{
    AudioFormatArguments32 *request = arguments;
    if (!request)
        return STATUS_INVALID_PARAMETER;
    request->result = audio_client_format(request->flow, request->share, GUEST_POINTER(request->format));
    return STATUS_SUCCESS;
}

static HRESULT audio_mix_format(uint32_t flow, WAVEFORMATEXTENSIBLE *format)
{
    if (!format)
        return E_INVALIDARG;
    enum { MIX_FRAME_BYTES = AUDIO_MIX_CHANNELS * AUDIO_MIX_BITS / CHAR_BIT };
    *format = (WAVEFORMATEXTENSIBLE){
        .Format = {
            .wFormatTag = WAVE_FORMAT_EXTENSIBLE,
            .nChannels = AUDIO_MIX_CHANNELS,
            .nSamplesPerSec = AUDIO_OUTPUT_RATE,
            .nAvgBytesPerSec = AUDIO_OUTPUT_RATE * MIX_FRAME_BYTES,
            .nBlockAlign = MIX_FRAME_BYTES,
            .wBitsPerSample = AUDIO_MIX_BITS,
            .cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX)
        },
        .Samples.wValidBitsPerSample = AUDIO_MIX_BITS,
        .dwChannelMask = SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT,
        .SubFormat = float_subformat
    };
    return flow == AUDIO_RENDER_FLOW ? S_OK : AUDIO_UNSUPPORTED_FORMAT;
}

static NTSTATUS audio_get_mix_format(void *arguments)
{
    AudioMixFormatArguments *request = arguments;
    if (!request)
        return STATUS_INVALID_PARAMETER;
    request->result = audio_mix_format(request->flow, request->format);
    return STATUS_SUCCESS;
}

static NTSTATUS audio_get_mix_format32(void *arguments)
{
    AudioMixFormatArguments32 *request = arguments;
    if (!request)
        return STATUS_INVALID_PARAMETER;
    request->result = audio_mix_format(request->flow, GUEST_POINTER(request->format));
    return STATUS_SUCCESS;
}

static int64_t audio_period(void)
{
    return (int64_t)AUDIO_OUTPUT_PERIOD_FRAMES * AUDIO_REFERENCE_UNITS_PER_SECOND / AUDIO_OUTPUT_RATE;
}

static HRESULT audio_device_period(int64_t *default_period, int64_t *minimum_period)
{
    if (default_period)
        *default_period = audio_period();
    if (minimum_period)
        *minimum_period = audio_period();
    return S_OK;
}

static NTSTATUS audio_get_device_period(void *arguments)
{
    AudioPeriodArguments *request = arguments;
    if (!request)
        return STATUS_INVALID_PARAMETER;
    request->result = audio_device_period(request->default_period, request->minimum_period);
    return STATUS_SUCCESS;
}

static NTSTATUS audio_get_device_period32(void *arguments)
{
    AudioPeriodArguments32 *request = arguments;
    if (!request)
        return STATUS_INVALID_PARAMETER;
    request->result = audio_device_period(GUEST_POINTER(request->default_period), GUEST_POINTER(request->minimum_period));
    return STATUS_SUCCESS;
}

typedef enum AudioQuery {
    AUDIO_QUERY_BUFFER_SIZE,
    AUDIO_QUERY_LATENCY,
    AUDIO_QUERY_PADDING,
    AUDIO_QUERY_PACKET_SIZE,
    AUDIO_QUERY_FREQUENCY
} AudioQuery;

static HRESULT audio_query_value(WineAudioStream stream, void *value, AudioQuery query)
{
    if (!value)
        return E_INVALIDARG;
    RuntimeContext *runtime = wine_bridge_active_runtime();
    const WineAudioBuffer *buffer = audio_buffer(stream);
    if (!runtime || !buffer)
        return AUDIO_DEVICE_INVALIDATED;
    AudioStreamState state;
    RuntimeStatus status = audio_refresh_state(runtime, buffer, &state);
    if (status != RUNTIME_STATUS_OK)
        return audio_client_status(status);
    switch (query) {
    case AUDIO_QUERY_BUFFER_SIZE:
        *(uint32_t *)value = state.source_capacity_frames;
        break;
    case AUDIO_QUERY_LATENCY:
        *(int64_t *)value = AUDIO_OUTPUT_PERIOD_COUNT * audio_period();
        break;
    case AUDIO_QUERY_PADDING:
        *(uint32_t *)value = state.source_pending_frames;
        break;
    case AUDIO_QUERY_PACKET_SIZE:
        *(uint32_t *)value = 0;
        break;
    case AUDIO_QUERY_FREQUENCY:
        *(uint64_t *)value = AUDIO_OUTPUT_RATE * sizeof(AudioOutputFrame);
        break;
    }
    return S_OK;
}

#define AUDIO_QUERY_ENTRY(name, query) \
    static NTSTATUS name(void *arguments) \
    { \
        AudioQueryArguments *request = arguments; \
        if (!request) \
            return STATUS_INVALID_PARAMETER; \
        request->result = audio_query_value(request->stream, request->value, query); \
        return STATUS_SUCCESS; \
    } \
    static NTSTATUS name##32(void *arguments) \
    { \
        AudioQueryArguments32 *request = arguments; \
        if (!request) \
            return STATUS_INVALID_PARAMETER; \
        request->result = audio_query_value(request->stream, GUEST_POINTER(request->value), query); \
        return STATUS_SUCCESS; \
    }

AUDIO_QUERY_ENTRY(audio_get_buffer_size, AUDIO_QUERY_BUFFER_SIZE)
AUDIO_QUERY_ENTRY(audio_get_latency, AUDIO_QUERY_LATENCY)
AUDIO_QUERY_ENTRY(audio_get_padding, AUDIO_QUERY_PADDING)
AUDIO_QUERY_ENTRY(audio_get_packet_size, AUDIO_QUERY_PACKET_SIZE)
AUDIO_QUERY_ENTRY(audio_get_frequency, AUDIO_QUERY_FREQUENCY)

#undef AUDIO_QUERY_ENTRY

static HRESULT audio_position(WineAudioStream stream, BOOL device, uint64_t *position, uint64_t *counter)
{
    if (!position)
        return E_INVALIDARG;
    RuntimeContext *runtime = wine_bridge_active_runtime();
    const WineAudioBuffer *buffer = audio_buffer(stream);
    if (!runtime || !buffer)
        return AUDIO_DEVICE_INVALIDATED;
    AudioStreamState state;
    RuntimeStatus status = audio_refresh_state(runtime, buffer, &state);
    if (status != RUNTIME_STATUS_OK)
        return audio_client_status(status);
    if (counter) {
        LARGE_INTEGER now;
        if (NtQueryPerformanceCounter(&now, NULL) != STATUS_SUCCESS)
            return E_FAIL;
        *counter = now.QuadPart;
    }
    *position = wine_audio_clock_position(&state, device != FALSE);
    return S_OK;
}

static NTSTATUS audio_get_position(void *arguments)
{
    AudioPositionArguments *request = arguments;
    if (!request)
        return STATUS_INVALID_PARAMETER;
    request->result = audio_position(request->stream, request->device, request->position, request->counter);
    return STATUS_SUCCESS;
}

static NTSTATUS audio_get_position32(void *arguments)
{
    AudioPositionArguments32 *request = arguments;
    if (!request)
        return STATUS_INVALID_PARAMETER;
    request->result = audio_position(request->stream, request->device, GUEST_POINTER(request->position),
                                     GUEST_POINTER(request->counter));
    return STATUS_SUCCESS;
}

static NTSTATUS set_stream_volumes(WineAudioStream stream, float master_volume, const float *stream_volumes,
                                  const float *session_volumes)
{
    RuntimeContext *runtime = wine_bridge_active_runtime();
    const WineAudioBuffer *buffer = audio_buffer(stream);
    if (!runtime || !buffer)
        return STATUS_INVALID_HANDLE;
    const RuntimeStatus status = audio_stream_set_volumes(runtime, buffer->stream, master_volume,
                                                          stream_volumes, session_volumes);
    switch (status) {
    case RUNTIME_STATUS_OK: return STATUS_SUCCESS;
    case RUNTIME_STATUS_INVALID_ARGUMENT: return STATUS_INVALID_PARAMETER;
    case RUNTIME_STATUS_NOT_FOUND: return STATUS_INVALID_HANDLE;
    default: return STATUS_UNSUCCESSFUL;
    }
}

static NTSTATUS audio_set_volumes(void *arguments)
{
    const AudioVolumeArguments *request = arguments;
    if (!request)
        return STATUS_INVALID_PARAMETER;
    return set_stream_volumes(request->stream, request->master_volume, request->stream_volumes,
                              request->session_volumes);
}

static NTSTATUS audio_set_volumes32(void *arguments)
{
    const AudioVolumeArguments32 *request = arguments;
    if (!request)
        return STATUS_INVALID_PARAMETER;
    return set_stream_volumes(request->stream, request->master_volume, GUEST_POINTER(request->stream_volumes),
                              GUEST_POINTER(request->session_volumes));
}

static NTSTATUS audio_set_event(void *arguments)
{
    AudioEventArguments *request = arguments;
    if (!request)
        return STATUS_INVALID_PARAMETER;
    request->result = (uintptr_t)request->event > UINT32_MAX ? E_HANDLE :
                      audio_bind_event(request->stream, (uint32_t)(uintptr_t)request->event);
    return STATUS_SUCCESS;
}

static NTSTATUS audio_set_event32(void *arguments)
{
    AudioEventArguments32 *request = arguments;
    if (!request)
        return STATUS_INVALID_PARAMETER;
    request->result = audio_bind_event(request->stream, request->event);
    return STATUS_SUCCESS;
}

static uint32_t audio_priority(void)
{
    return wine_bridge_active_runtime() ? AUDIO_DRIVER_PREFERRED : AUDIO_DRIVER_UNAVAILABLE;
}

static NTSTATUS audio_test_connect(void *arguments)
{
    AudioTestConnectArguments *request = arguments;
    if (!request)
        return STATUS_INVALID_PARAMETER;
    request->priority = audio_priority();
    return STATUS_SUCCESS;
}

static NTSTATUS audio_test_connect32(void *arguments)
{
    AudioTestConnectArguments32 *request = arguments;
    if (!request)
        return STATUS_INVALID_PARAMETER;
    request->priority = audio_priority();
    return STATUS_SUCCESS;
}

static NTSTATUS audio_is_started(void *arguments)
{
    AudioStreamArguments *request = arguments;
    if (!request)
        return STATUS_INVALID_PARAMETER;
    RuntimeContext *runtime = wine_bridge_active_runtime();
    const WineAudioBuffer *buffer = audio_buffer(request->stream);
    request->result = AUDIO_DEVICE_INVALIDATED;
    if (runtime && buffer) {
        AudioStreamState state;
        RuntimeStatus status = audio_stream_get_state(runtime, buffer->stream, &state);
        request->result = status == RUNTIME_STATUS_OK && !state.running ? S_FALSE : audio_client_status(status);
    }
    return STATUS_SUCCESS;
}

static HRESULT query_endpoint_property(const char *device, uint32_t flow, const void *property,
                                       WineAudioPropertyValue *out, void *buffer, uint32_t *size)
{
    WineAudioPropertyKey key;
    if (property)
        memcpy(&key, property, sizeof(key));
    RuntimeStatus status = wine_audio_endpoint_property(device, flow, property ? &key : NULL, out, buffer, size);
    switch (status) {
    case RUNTIME_STATUS_OK: return S_OK;
    case RUNTIME_STATUS_NOT_FOUND: return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
    case RUNTIME_STATUS_LIMIT_REACHED: return HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER);
    default: return E_INVALIDARG;
    }
}

static NTSTATUS audio_get_property(void *arguments)
{
    AudioPropertyArguments *request = arguments;
    if (!request)
        return STATUS_INVALID_PARAMETER;
    WineAudioPropertyValue value;
    request->result = query_endpoint_property(request->device, request->flow, request->property,
                                              request->value ? &value : NULL, request->buffer, request->size);
    if (request->value)
        memcpy(request->value, &value, sizeof(value));
    return STATUS_SUCCESS;
}

static NTSTATUS audio_get_property32(void *arguments)
{
    AudioPropertyArguments32 *request = arguments;
    if (!request)
        return STATUS_INVALID_PARAMETER;
    WineAudioPropertyValue value;
    request->result = query_endpoint_property(GUEST_POINTER(request->device), request->flow,
                                              GUEST_POINTER(request->property), request->value ? &value : NULL,
                                              GUEST_POINTER(request->buffer), GUEST_POINTER(request->size));
    if (request->value) {
        WineAudioPropertyValue32 value32;
        wine_audio_endpoint_property_to_32(&value, request->buffer, &value32);
        memcpy(GUEST_POINTER(request->value), &value32, sizeof(value32));
    }
    return STATUS_SUCCESS;
}

const unixlib_entry_t wine_nx_audio_unix_funcs[] = {
    wine_bridge_unix_success, wine_bridge_unix_not_implemented, wine_bridge_unix_success, wine_bridge_unix_success, audio_endpoints,
    audio_create, audio_release, audio_start, audio_stop, audio_reset,
    audio_get_render_buffer, audio_release_render_buffer, audio_get_capture_buffer, audio_release_capture_buffer,
    audio_is_format_supported, wine_bridge_unix_not_implemented, audio_get_mix_format, audio_get_device_period,
    audio_get_buffer_size, audio_get_latency, audio_get_padding, audio_get_packet_size, audio_get_frequency,
    audio_get_position, audio_set_volumes, audio_set_event, wine_bridge_unix_not_implemented,
    audio_test_connect, audio_is_started, audio_get_property,
    midi_get_driver, midi_init, wine_bridge_unix_success, midi_out_message, midi_in_message, midi_wait, aux_message
};

const unixlib_entry_t wine_nx_audio_wow64_unix_funcs[] = {
    wine_bridge_unix_success, wine_bridge_unix_not_implemented, wine_bridge_unix_success, wine_bridge_unix_success, audio_endpoints32,
    audio_create32, audio_release, audio_start, audio_stop, audio_reset,
    audio_get_render_buffer32, audio_release_render_buffer, audio_get_capture_buffer32, audio_release_capture_buffer,
    audio_is_format_supported32, wine_bridge_unix_not_implemented, audio_get_mix_format32, audio_get_device_period32,
    audio_get_buffer_size32, audio_get_latency32, audio_get_padding32, audio_get_packet_size32, audio_get_frequency32,
    audio_get_position32, audio_set_volumes32, audio_set_event32, wine_bridge_unix_not_implemented,
    audio_test_connect32, audio_is_started, audio_get_property32,
    midi_get_driver, midi_init32, wine_bridge_unix_success, midi_message32, midi_message32, midi_wait32, aux_message32
};

_Static_assert(ENTRY_COUNT(wine_nx_audio_unix_funcs) == AUDIO_SLOT_COUNT &&
               ENTRY_COUNT(wine_nx_audio_wow64_unix_funcs) == AUDIO_SLOT_COUNT, "Pinned Wine audio slot count");
const unsigned int wine_nx_audio_unix_count = ENTRY_COUNT(wine_nx_audio_unix_funcs);
const unsigned int wine_nx_audio_wow64_unix_count = ENTRY_COUNT(wine_nx_audio_wow64_unix_funcs);
