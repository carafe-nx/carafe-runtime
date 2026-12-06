#define __WINESRC__
#include "unix_calls_media_internal.h"
#include "processes.h"
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include "../wmadmod/native_unixlib.h"
#undef UNIX_CALL
#define unix_funcs winedmo_unix_funcs
#include "../winedmo/unixlib.h"
#undef unix_funcs

enum { WINEDMO_SLOT_COUNT = 9, WMA_SLOT_COUNT = 6 };

const GUID audio_major = {MEDIA_FOURCC('a', 'u', 'd', 's'), 0, 0x10,
                                {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};
const GUID video_major = {MEDIA_FOURCC('v', 'i', 'd', 's'), 0, 0x10,
                                {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};

GUID media_subtype(uint32_t tag)
{
    GUID subtype = audio_major;
    subtype.Data1 = tag;
    return subtype;
}

bool media_subtype_matches(const GUID *subtype, uint32_t tag)
{
    const GUID standard = media_subtype(tag);
    return memcmp(subtype, &standard, sizeof(standard)) == 0;
}

NTSTATUS media_status(RuntimeStatus status)
{
    switch (status) {
    case RUNTIME_STATUS_NOT_SUPPORTED: return STATUS_NOT_SUPPORTED;
    case RUNTIME_STATUS_LIMIT_REACHED: return STATUS_BUFFER_TOO_SMALL;
    case RUNTIME_STATUS_BUSY: return STATUS_DEVICE_BUSY;
    default: return wine_bridge_runtime_to_ntstatus(status);
    }
}

HRESULT media_result(RuntimeStatus status)
{
    switch (status) {
    case RUNTIME_STATUS_OK: return S_OK;
    case RUNTIME_STATUS_OUT_OF_MEMORY: return E_OUTOFMEMORY;
    case RUNTIME_STATUS_INVALID_ARGUMENT: return E_INVALIDARG;
    case RUNTIME_STATUS_LIMIT_REACHED: return MF_E_BUFFERTOOSMALL;
    case RUNTIME_STATUS_BUSY: return MF_E_NOTACCEPTING;
    case RUNTIME_STATUS_NOT_SUPPORTED: return MF_E_INVALIDMEDIATYPE;
    default: return MF_E_INVALID_STREAM_DATA;
    }
}

static uint32_t wave_codec(uint32_t tag)
{
    switch (tag) {
    case WAVE_FORMAT_MSAUDIO1: return MEDIA_CODEC_WMA_V1;
    case WAVE_FORMAT_WMAUDIO2: return MEDIA_CODEC_WMA_V2;
    case WAVE_FORMAT_WMAUDIO3: return MEDIA_CODEC_WMA_PRO;
    case WAVE_FORMAT_WMAUDIO_LOSSLESS: return MEDIA_CODEC_WMA_LOSSLESS;
    case WAVE_FORMAT_MPEG_HEAAC:
    case WAVE_FORMAT_RAW_AAC1:
    case WAVE_FORMAT_MPEG_ADTS_AAC: return MEDIA_CODEC_AAC;
    case WAVE_FORMAT_MPEGLAYER3: return MEDIA_CODEC_MP3;
    case WAVE_FORMAT_PCM:
    case WAVE_FORMAT_IEEE_FLOAT: return MEDIA_CODEC_PCM;
    default: return 0;
    }
}

static AudioSampleFormat wave_sample_format(uint32_t tag, uint32_t bits)
{
    if (tag == WAVE_FORMAT_IEEE_FLOAT)
        return bits == 32 ? AUDIO_SAMPLE_F32 : 0;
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

bool decode_wave_type(const WAVEFORMATEX *wave, uint32_t size, MediaFormat *format,
                             const void **codec_data, uint32_t *codec_size)
{
    if (!wave || size < sizeof(*wave) || wave->cbSize > size - sizeof(*wave) ||
        !wave->nChannels || wave->nChannels > AUDIO_MAX_CHANNELS || !wave->nSamplesPerSec ||
        wave->nSamplesPerSec > AUDIO_MAX_SAMPLE_RATE)
        return false;
    uint32_t header_size = sizeof(*wave), tag = wave->wFormatTag, mask = 0;
    if (tag == WAVE_FORMAT_EXTENSIBLE) {
        const WAVEFORMATEXTENSIBLE *extended = (const void *)wave;
        header_size = sizeof(*extended);
        if (sizeof(*wave) + wave->cbSize < header_size ||
            !media_subtype_matches(&extended->SubFormat, extended->SubFormat.Data1))
            return false;
        tag = extended->SubFormat.Data1;
        mask = extended->dwChannelMask;
    }
    if (tag == WAVE_FORMAT_MPEG_HEAAC) {
        const HEAACWAVEINFO *aac = (const void *)wave;
        header_size = sizeof(*aac);
        if (sizeof(*wave) + wave->cbSize < header_size || aac->wPayloadType > 1)
            return false;
    }
    *format = (MediaFormat){
        .codec = wave_codec(tag),
        .audio = {wave->nSamplesPerSec, wave->nChannels, wave_sample_format(tag, wave->wBitsPerSample), mask},
        .block_alignment = wave->nBlockAlign, .coded_bits_per_sample = wave->wBitsPerSample,
        .bit_rate = (uint64_t)wave->nAvgBytesPerSec * MEDIA_BITS_PER_BYTE
    };
    if (codec_data && codec_size) {
        *codec_data = (const BYTE *)wave + header_size;
        *codec_size = sizeof(*wave) + wave->cbSize - header_size;
    }
    return format->codec && (format->codec != MEDIA_CODEC_PCM || format->audio.sample_format);
}

static NTSTATUS wma_open(void *arguments)
{
    struct wma_create_params *request = arguments;
    if (!request)
        return E_INVALIDARG;
    request->handle = 0;
    MediaDecoderConfig config = {0};
    if (!decode_wave_type(GUEST_POINTER(request->input), request->input_size, &config.input,
                          &config.codec_data, &config.codec_data_size) ||
        config.input.codec < MEDIA_CODEC_WMA_V1 || config.input.codec > MEDIA_CODEC_WMA_LOSSLESS ||
        !decode_wave_type(GUEST_POINTER(request->output), request->output_size, &config.output, NULL, NULL) ||
        config.output.codec != MEDIA_CODEC_PCM)
        return MF_E_INVALIDMEDIATYPE;
    if (!media_decoder_codec_available(config.input.codec))
        return MF_E_TOPO_CODEC_NOT_FOUND;
    MediaDecoder *decoder;
    RuntimeStatus status = media_decoder_open_builtin(&config, &decoder);
    if (status != RUNTIME_STATUS_OK)
        return status == RUNTIME_STATUS_OUT_OF_MEMORY ? E_OUTOFMEMORY : MF_E_INVALIDMEDIATYPE;
    request->handle = (uintptr_t)decoder;
    return S_OK;
}

static NTSTATUS wma_close(void *arguments)
{
    if (!arguments)
        return E_INVALIDARG;
    media_decoder_close(GUEST_POINTER(*(UINT64 *)arguments));
    return S_OK;
}

static NTSTATUS wma_push_data(void *arguments)
{
    struct wma_buffer_params *request = arguments;
    if (!request)
        return E_INVALIDARG;
    MediaPacket packet = {
        .data = GUEST_POINTER(request->data), .size = request->size,
        .flags = request->has_time ? MEDIA_SAMPLE_HAS_PTS : 0, .presentation_time = request->time
    };
    return media_result(media_decoder_push(GUEST_POINTER(request->handle), &packet));
}

static NTSTATUS wma_read_data(void *arguments)
{
    struct wma_buffer_params *request = arguments;
    if (!request)
        return E_INVALIDARG;
    MediaSample sample = {.data = GUEST_POINTER(request->data), .capacity = request->size};
    request->size = 0;
    MediaReadResult result;
    RuntimeStatus status = media_decoder_read(GUEST_POINTER(request->handle), &sample, &result);
    if (status != RUNTIME_STATUS_OK)
        return media_result(status);
    if (result != MEDIA_READ_SAMPLE)
        return MF_E_TRANSFORM_NEED_MORE_INPUT;
    request->size = sample.size;
    request->has_time = (sample.flags & MEDIA_SAMPLE_HAS_PTS) != 0;
    request->time = sample.presentation_time;
    request->duration = (INT64)sample.duration;
    return S_OK;
}

static NTSTATUS wma_flush_data(void *arguments)
{
    return arguments ? media_result(media_decoder_flush(GUEST_POINTER(*(UINT64 *)arguments))) : E_INVALIDARG;
}

static NTSTATUS wma_drain_data(void *arguments)
{
    return arguments ? media_result(media_decoder_drain(GUEST_POINTER(*(UINT64 *)arguments))) : E_INVALIDARG;
}

bool media_is_wma(uint32_t codec)
{
    return codec >= MEDIA_CODEC_WMA_V1 && codec <= MEDIA_CODEC_WMA_LOSSLESS;
}

uint32_t wave_tag_for_codec(const MediaFormat *format)
{
    switch (format->codec) {
    case MEDIA_CODEC_WMA_V1: return WAVE_FORMAT_MSAUDIO1;
    case MEDIA_CODEC_WMA_V2: return WAVE_FORMAT_WMAUDIO2;
    case MEDIA_CODEC_WMA_PRO: return WAVE_FORMAT_WMAUDIO3;
    case MEDIA_CODEC_WMA_LOSSLESS: return WAVE_FORMAT_WMAUDIO_LOSSLESS;
    case MEDIA_CODEC_AAC: return WAVE_FORMAT_RAW_AAC1;
    case MEDIA_CODEC_MP3: return WAVE_FORMAT_MPEGLAYER3;
    case MEDIA_CODEC_PCM: return format->audio.sample_format == AUDIO_SAMPLE_F32 ?
                                 WAVE_FORMAT_IEEE_FLOAT : WAVE_FORMAT_PCM;
    default: return 0;
    }
}

static uint32_t video_tag_for_codec(uint32_t codec)
{
    switch (codec) {
    case MEDIA_CODEC_H264: return MEDIA_FOURCC('H', '2', '6', '4');
    case MEDIA_CODEC_WMV1: return MEDIA_FOURCC('W', 'M', 'V', '1');
    case MEDIA_CODEC_WMV2: return MEDIA_FOURCC('W', 'M', 'V', '2');
    case MEDIA_CODEC_WMV3: return MEDIA_FOURCC('W', 'M', 'V', '3');
    case MEDIA_CODEC_VC1: return MEDIA_FOURCC('W', 'V', 'C', '1');
    case MEDIA_CODEC_MPEG4: return MEDIA_FOURCC('M', 'P', '4', 'V');
    case MEDIA_CODEC_MPEG1_VIDEO: return MEDIA_FOURCC('M', 'P', 'G', '1');
    case MEDIA_CODEC_MPEG2_VIDEO: return MEDIA_FOURCC('M', 'P', 'G', '2');
    default: return 0;
    }
}

typedef struct DmoCallbacks {
    uint32_t process_id;
    UINT64 seek, read;
} DmoCallbacks;

typedef struct WineDmoDemuxer {
    struct stream_context *context;
    DmoCallbacks callbacks;
    MediaDemuxer *demuxer;
    uint64_t cached_offset, next_offset;
    bool cached;
} WineDmoDemuxer;

enum { DMO_CALLBACK_SLOTS = 64 };
static pthread_mutex_t dmo_attach_lock = PTHREAD_MUTEX_INITIALIZER;
static DmoCallbacks dmo_callbacks[DMO_CALLBACK_SLOTS];

static NTSTATUS dmo_attach(void *arguments)
{
    const struct process_attach_params *request = arguments;
    RuntimeContext *runtime = wine_bridge_active_runtime();
    GuestProcess *process = wine_bridge_current_process();
    if (!request || !request->seek_callback || !request->read_callback || !runtime || !process)
        return STATUS_INVALID_PARAMETER;
    uint32_t process_id = processes_guest_process_id(process);
    if (pthread_mutex_lock(&dmo_attach_lock))
        return STATUS_UNSUCCESSFUL;
    DmoCallbacks *available = NULL;
    for (size_t index = 0; index < ENTRY_COUNT(dmo_callbacks); ++index) {
        DmoCallbacks *slot = &dmo_callbacks[index];
        if (slot->process_id == process_id) {
            available = slot;
            break;
        }
        bool exiting = false;
        if (!available && (!slot->process_id ||
            processes_guest_process_is_exiting(runtime, slot->process_id, &exiting, NULL) == RUNTIME_STATUS_NOT_FOUND ||
            exiting))
            available = slot;
    }
    if (available)
        *available = (DmoCallbacks){process_id, request->seek_callback, request->read_callback};
    pthread_mutex_unlock(&dmo_attach_lock);
    return available ? STATUS_SUCCESS : STATUS_NO_MEMORY;
}

static DmoCallbacks dmo_find_callbacks(void)
{
    GuestProcess *process = wine_bridge_current_process();
    DmoCallbacks callbacks = {0};
    if (!process || pthread_mutex_lock(&dmo_attach_lock))
        return callbacks;
    uint32_t process_id = processes_guest_process_id(process);
    for (size_t index = 0; index < ENTRY_COUNT(dmo_callbacks); ++index) {
        if (dmo_callbacks[index].process_id == process_id) {
            callbacks = dmo_callbacks[index];
            break;
        }
    }
    pthread_mutex_unlock(&dmo_attach_lock);
    return callbacks;
}

static RuntimeStatus dmo_load_chunk(WineDmoDemuxer *source, uint64_t offset)
{
    struct stream_context *context = source->context;
    void *result;
    ULONG length;
    if (offset != source->next_offset) {
        struct seek_callback_params seek = {
            .dispatch = {.callback = source->callbacks.seek}, .context = (uintptr_t)context, .offset = (int64_t)offset
        };
        if (KeUserDispatchCallback(&seek.dispatch, sizeof(seek), &result, &length) != STATUS_SUCCESS ||
            !result || length != sizeof(UINT64) || *(const UINT64 *)result != offset)
            return RUNTIME_STATUS_IO_ERROR;
    }
    struct read_callback_params read = {
        .dispatch = {.callback = source->callbacks.read}, .context = (uintptr_t)context, .size = (int32_t)context->capacity
    };
    context->size = 0;
    NTSTATUS status = KeUserDispatchCallback(&read.dispatch, sizeof(read), &result, &length);
    if (status != STATUS_END_OF_FILE) {
        if (status != STATUS_SUCCESS || !result || length != sizeof(ULONG) ||
            *(const ULONG *)result > context->capacity)
            return RUNTIME_STATUS_IO_ERROR;
        context->size = *(const ULONG *)result;
    }
    source->cached_offset = offset;
    source->next_offset = offset + context->size;
    source->cached = true;
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus dmo_read_at(void *opaque, uint64_t offset, void *data, uint32_t capacity, uint32_t *out_size)
{
    WineDmoDemuxer *source = opaque;
    struct stream_context *context = source->context;
    *out_size = 0;
    if (offset >= context->length)
        return RUNTIME_STATUS_OK;
    uint64_t block = offset - offset % context->capacity;
    if (!source->cached || source->cached_offset != block) {
        RuntimeStatus status = dmo_load_chunk(source, block);
        if (status != RUNTIME_STATUS_OK)
            return status;
    }
    uint32_t start = (uint32_t)(offset - block);
    if (start >= context->size)
        return RUNTIME_STATUS_OK;
    uint32_t length = context->size - start;
    if (length > capacity)
        length = capacity;
    memcpy(data, context->buffer + start, length);
    context->position = offset + length;
    *out_size = length;
    return RUNTIME_STATUS_OK;
}

static NTSTATUS dmo_check(void *arguments)
{
    const struct demuxer_check_params *request = arguments;
    if (!request || !memchr(request->mime_type, '\0', sizeof(request->mime_type)))
        return STATUS_INVALID_PARAMETER;
    return media_status(media_demuxer_supports_mime(request->mime_type));
}

static NTSTATUS dmo_open(void *arguments)
{
    struct demuxer_create_params *request = arguments;
    if (!request)
        return STATUS_INVALID_PARAMETER;
    request->demuxer.handle = 0;
    if (!request->context || !request->context->capacity || request->context->capacity > INT32_MAX)
        return STATUS_INVALID_PARAMETER;
    DmoCallbacks callbacks = dmo_find_callbacks();
    if (!callbacks.read || !callbacks.seek)
        return STATUS_PROCEDURE_NOT_FOUND;
    WineDmoDemuxer *source = calloc(1, sizeof(*source));
    if (!source)
        return STATUS_NO_MEMORY;
    source->context = request->context;
    source->callbacks = callbacks;
    const MediaByteStream stream = {.context = source, .length = source->context->length, .read_at = dmo_read_at};
    MediaDemuxerInfo info;
    RuntimeStatus status = media_demuxer_open_builtin(&stream, request->url, &info, &source->demuxer);
    if (status != RUNTIME_STATUS_OK) {
        free(source);
        return media_status(status);
    }
    request->demuxer.handle = (uintptr_t)source;
    request->stream_count = info.stream_count;
    request->duration = info.duration <= INT64_MAX ? (INT64)info.duration : INT64_MAX;
    memcpy(request->mime_type, info.mime_type, sizeof(request->mime_type));
    return STATUS_SUCCESS;
}

static NTSTATUS dmo_close(void *arguments)
{
    struct demuxer_destroy_params *request = arguments;
    WineDmoDemuxer *source = request ? GUEST_POINTER(request->demuxer.handle) : NULL;
    if (!source)
        return STATUS_INVALID_PARAMETER;
    request->context = source->context;
    media_demuxer_close(source->demuxer);
    free(source);
    return STATUS_SUCCESS;
}

static NTSTATUS dmo_read(void *arguments)
{
    struct demuxer_read_params *request = arguments;
    WineDmoDemuxer *source = request ? GUEST_POINTER(request->demuxer.handle) : NULL;
    if (!source || request->sample.size > UINT32_MAX)
        return STATUS_INVALID_PARAMETER;
    MediaSample sample = {.data = GUEST_POINTER(request->sample.data), .capacity = (uint32_t)request->sample.size};
    MediaReadResult result;
    RuntimeStatus status = media_demuxer_read(source->demuxer, MEDIA_DEMUX_ANY_STREAM, &sample, &result);
    request->sample.size = sample.size;
    if (status != RUNTIME_STATUS_OK)
        return media_status(status);
    if (result != MEDIA_READ_SAMPLE)
        return result == MEDIA_READ_END ? STATUS_END_OF_FILE : STATUS_PENDING;
    request->stream = sample.stream_index;
    request->sample.flags = (sample.flags & MEDIA_SAMPLE_SYNC_POINT) ? SAMPLE_FLAG_SYNC_POINT : 0;
    request->sample.pts = (sample.flags & MEDIA_SAMPLE_HAS_PTS) ? sample.presentation_time : INT64_MIN;
    request->sample.dts = (sample.flags & MEDIA_SAMPLE_HAS_DTS) ? sample.decoding_time : INT64_MIN;
    request->sample.duration = sample.duration;
    return STATUS_SUCCESS;
}

static NTSTATUS dmo_seek(void *arguments)
{
    const struct demuxer_seek_params *request = arguments;
    WineDmoDemuxer *source = request ? GUEST_POINTER(request->demuxer.handle) : NULL;
    return source ? media_status(media_demuxer_seek(source->demuxer, request->timestamp)) : STATUS_INVALID_PARAMETER;
}

static RuntimeStatus dmo_track_info(struct winedmo_demuxer demuxer, uint32_t stream, MediaTrackInfo *info,
                                   uint32_t *codec_size)
{
    WineDmoDemuxer *source = GUEST_POINTER(demuxer.handle);
    if (!source)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    RuntimeStatus status = media_demuxer_get_track(source->demuxer, stream, info, NULL, 0, codec_size);
    return status == RUNTIME_STATUS_LIMIT_REACHED ? RUNTIME_STATUS_OK : status;
}

static NTSTATUS dmo_language(void *arguments)
{
    struct demuxer_stream_lang_params *request = arguments;
    if (!request)
        return STATUS_INVALID_PARAMETER;
    MediaTrackInfo info;
    uint32_t codec_size;
    RuntimeStatus status = dmo_track_info(request->demuxer, request->stream, &info, &codec_size);
    if (status != RUNTIME_STATUS_OK)
        return media_status(status);
    memcpy(request->buffer, info.language, sizeof(request->buffer));
    return *request->buffer ? STATUS_SUCCESS : STATUS_NOT_FOUND;
}

static NTSTATUS dmo_name(void *arguments)
{
    struct demuxer_stream_name_params *request = arguments;
    if (!request)
        return STATUS_INVALID_PARAMETER;
    MediaTrackInfo info;
    uint32_t codec_size;
    RuntimeStatus status = dmo_track_info(request->demuxer, request->stream, &info, &codec_size);
    if (status != RUNTIME_STATUS_OK)
        return media_status(status);
    memcpy(request->buffer, info.name, sizeof(request->buffer));
    return *request->buffer ? STATUS_SUCCESS : STATUS_NOT_FOUND;
}

static void dmo_wave_type(WAVEFORMATEX *wave, uint32_t tag, const MediaFormat *format, uint32_t codec_size)
{
    uint16_t bits = (uint16_t)format->coded_bits_per_sample;
    uint16_t alignment = (uint16_t)format->block_alignment;
    if (format->codec == MEDIA_CODEC_PCM && !bits) {
        static const uint16_t sample_bits[] = {0, 8, 16, 24, 32, 32};
        bits = sample_bits[format->audio.sample_format];
    }
    if (format->codec == MEDIA_CODEC_PCM && !alignment)
        alignment = (uint16_t)(format->audio.channels * (bits / MEDIA_BITS_PER_BYTE));
    uint64_t bytes_per_second = format->bit_rate / MEDIA_BITS_PER_BYTE;
    if (!bytes_per_second && format->codec == MEDIA_CODEC_PCM)
        bytes_per_second = (uint64_t)alignment * format->audio.sample_rate;
    *wave = (WAVEFORMATEX){
        (uint16_t)tag, (uint16_t)format->audio.channels, format->audio.sample_rate,
        bytes_per_second <= UINT32_MAX ? (uint32_t)bytes_per_second : 0, alignment, bits, (uint16_t)codec_size
    };
}

static void dmo_video_type(MFVIDEOFORMAT *video, uint32_t tag, const MediaFormat *format, uint32_t codec_size)
{
    *video = (MFVIDEOFORMAT){0};
    video->dwSize = sizeof(*video) + codec_size;
    video->guidFormat = media_subtype(tag);
    video->videoInfo.dwWidth = format->width;
    video->videoInfo.dwHeight = format->height;
    video->videoInfo.FramesPerSecond.Numerator = format->frame_rate_numerator;
    video->videoInfo.FramesPerSecond.Denominator = format->frame_rate_denominator ? format->frame_rate_denominator : 1;
    video->videoInfo.PixelAspectRatio.Numerator = video->videoInfo.PixelAspectRatio.Denominator = 1;
    video->compressedInfo.AvgBitrate = format->bit_rate;
}

static NTSTATUS dmo_type(void *arguments)
{
    struct demuxer_stream_type_params *request = arguments;
    if (!request)
        return STATUS_INVALID_PARAMETER;
    MediaTrackInfo info;
    uint32_t codec_size;
    RuntimeStatus status = dmo_track_info(request->demuxer, request->stream, &info, &codec_size);
    if (status != RUNTIME_STATUS_OK)
        return media_status(status);
    uint32_t wave_tag = wave_tag_for_codec(&info.format);
    uint32_t video_tag = video_tag_for_codec(info.format.codec);
    if ((!wave_tag && !video_tag) || codec_size > UINT16_MAX)
        return STATUS_NOT_SUPPORTED;
    uint32_t header = wave_tag ? sizeof(WAVEFORMATEX) : sizeof(MFVIDEOFORMAT);
    uint32_t capacity = request->media_type.format_size;
    request->media_type.format_size = header + codec_size;
    request->media_type.major = wave_tag ? audio_major : video_major;
    if (!request->media_type.format || capacity < request->media_type.format_size)
        return STATUS_BUFFER_TOO_SMALL;
    WineDmoDemuxer *source = GUEST_POINTER(request->demuxer.handle);
    BYTE *format = request->media_type.format;
    status = media_demuxer_get_track(source->demuxer, request->stream, &info, format + header, codec_size, &codec_size);
    if (status != RUNTIME_STATUS_OK)
        return media_status(status);
    if (wave_tag)
        dmo_wave_type(request->media_type.audio, wave_tag, &info.format, codec_size);
    else
        dmo_video_type(request->media_type.video, video_tag, &info.format, codec_size);
    return STATUS_SUCCESS;
}

static NTSTATUS dmo_open32(void *arguments)
{
    struct {
        UINT32 url, context;
        struct winedmo_demuxer demuxer;
        char mime_type[256];
        UINT32 stream_count;
        INT64 duration;
    } *request = arguments;
    if (!request)
        return STATUS_INVALID_PARAMETER;
    struct demuxer_create_params native = {.url = GUEST_POINTER(request->url), .context = GUEST_POINTER(request->context)};
    NTSTATUS status = dmo_open(&native);
    request->demuxer = native.demuxer;
    if (status == STATUS_SUCCESS) {
        memcpy(request->mime_type, native.mime_type, sizeof(request->mime_type));
        request->stream_count = native.stream_count;
        request->duration = native.duration;
    }
    return status;
}

static NTSTATUS dmo_close32(void *arguments)
{
    struct { struct winedmo_demuxer demuxer; UINT32 context; } *request = arguments;
    if (!request)
        return STATUS_INVALID_PARAMETER;
    struct demuxer_destroy_params native = {.demuxer = request->demuxer};
    NTSTATUS status = dmo_close(&native);
    if (status == STATUS_SUCCESS)
        request->context = (uint32_t)(uintptr_t)native.context;
    return status;
}

#define WINEDMO_ENTRIES(open, close) \
    [unix_process_attach] = dmo_attach, [unix_demuxer_check] = dmo_check, [unix_demuxer_create] = open, \
    [unix_demuxer_destroy] = close, [unix_demuxer_read] = dmo_read, [unix_demuxer_seek] = dmo_seek, \
    [unix_demuxer_stream_lang] = dmo_language, [unix_demuxer_stream_name] = dmo_name, [unix_demuxer_stream_type] = dmo_type

const unixlib_entry_t wine_nx_winedmo_unix_funcs[] = { WINEDMO_ENTRIES(dmo_open, dmo_close) };
const unixlib_entry_t wine_nx_winedmo_wow64_unix_funcs[] = { WINEDMO_ENTRIES(dmo_open32, dmo_close32) };
_Static_assert(ENTRY_COUNT(wine_nx_winedmo_unix_funcs) == WINEDMO_SLOT_COUNT &&
               ENTRY_COUNT(wine_nx_winedmo_wow64_unix_funcs) == WINEDMO_SLOT_COUNT &&
               (unsigned)unix_funcs_count == WINEDMO_SLOT_COUNT, "Pinned WineDMO slots");
const unsigned int wine_nx_winedmo_unix_count = ENTRY_COUNT(wine_nx_winedmo_unix_funcs);

const unixlib_entry_t wine_nx_wma_unix_funcs[] = {
    wma_open, wma_close, wma_push_data, wma_read_data, wma_flush_data, wma_drain_data
};

_Static_assert(ENTRY_COUNT(wine_nx_wma_unix_funcs) == WMA_SLOT_COUNT &&
               (unsigned)wma_call_count == WMA_SLOT_COUNT, "Pinned WMA slots");
const unsigned int wine_nx_wma_unix_count = ENTRY_COUNT(wine_nx_wma_unix_funcs);
