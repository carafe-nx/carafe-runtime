#include <wchar.h>

#define __WINESRC__
#include "unix_call_abi_internal.h"

#include "audio.h"
#include "processes.h"

#include <limits.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "winerror.h"
#include "mferror.h"
#include "mfapi.h"
#include "../wmadmod/native_unixlib.h"
#include "../winegstreamer/unixlib.h"
#undef UNIX_CALL
#define unix_funcs winedmo_unix_funcs
#include "../winedmo/unixlib.h"
#undef unix_funcs

enum {
    MEDIA_SLOT_COUNT = 37,
    WINEDMO_SLOT_COUNT = 9,
    WMA_SLOT_COUNT = 6,
    MEDIA_BITS_PER_BYTE = 8,
    MEDIA_MAX_OUTPUT_ALIGNMENT_MASK = 255,
    MEDIA_TIME_UNITS_PER_SECOND = 10000000
};

#define MEDIA_FOURCC(a, b, c, d) \
    ((uint32_t)(a) | ((uint32_t)(b) << 8) | ((uint32_t)(c) << 16) | ((uint32_t)(d) << 24))

static const GUID audio_major = {MEDIA_FOURCC('a', 'u', 'd', 's'), 0, 0x10,
                                {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};
static const GUID video_major = {MEDIA_FOURCC('v', 'i', 'd', 's'), 0, 0x10,
                                {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};

static GUID media_subtype(uint32_t tag)
{
    GUID subtype = audio_major;
    subtype.Data1 = tag;
    return subtype;
}

static bool media_subtype_matches(const GUID *subtype, uint32_t tag)
{
    const GUID standard = media_subtype(tag);
    return memcmp(subtype, &standard, sizeof(standard)) == 0;
}

static NTSTATUS media_status(RuntimeStatus status)
{
    switch (status) {
    case RUNTIME_STATUS_NOT_SUPPORTED: return STATUS_NOT_SUPPORTED;
    case RUNTIME_STATUS_LIMIT_REACHED: return STATUS_BUFFER_TOO_SMALL;
    case RUNTIME_STATUS_BUSY: return STATUS_DEVICE_BUSY;
    default: return wine_bridge_runtime_to_ntstatus(status);
    }
}

static HRESULT media_result(RuntimeStatus status)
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

static bool decode_wave_type(const WAVEFORMATEX *wave, uint32_t size, MediaFormat *format,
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

static uint32_t video_codec(const GUID *subtype)
{
    static const GUID h264_elementary = {0x3f40f4f0, 0x5622, 0x4ff8,
                                        {0xb6, 0xd8, 0xa1, 0x7a, 0x58, 0x4b, 0xee, 0x5e}};
    if (memcmp(subtype, &h264_elementary, sizeof(*subtype)) == 0)
        return MEDIA_CODEC_H264;
    if (!media_subtype_matches(subtype, subtype->Data1))
        return 0;
    switch (subtype->Data1) {
    case MEDIA_FOURCC('H', '2', '6', '4'): return MEDIA_CODEC_H264;
    case MEDIA_FOURCC('W', 'M', 'V', '1'): return MEDIA_CODEC_WMV1;
    case MEDIA_FOURCC('W', 'M', 'V', '2'): return MEDIA_CODEC_WMV2;
    case MEDIA_FOURCC('W', 'M', 'V', '3'): return MEDIA_CODEC_WMV3;
    case MEDIA_FOURCC('W', 'V', 'C', '1'): return MEDIA_CODEC_VC1;
    case MEDIA_FOURCC('M', 'P', '4', 'V'): return MEDIA_CODEC_MPEG4;
    default: return 0;
    }
}

static MediaPixelFormat mf_pixel_format(const GUID *subtype)
{
    if (!media_subtype_matches(subtype, subtype->Data1))
        return 0;
    switch (subtype->Data1) {
    case MEDIA_FOURCC('N', 'V', '1', '2'): return MEDIA_PIXEL_NV12;
    case MEDIA_FOURCC('I', '4', '2', '0'):
    case MEDIA_FOURCC('I', 'Y', 'U', 'V'): return MEDIA_PIXEL_I420;
    case MEDIA_FOURCC('Y', 'V', '1', '2'): return MEDIA_PIXEL_YV12;
    case MEDIA_FOURCC('Y', 'U', 'Y', '2'): return MEDIA_PIXEL_YUY2;
    case MEDIA_FOURCC('U', 'Y', 'V', 'Y'): return MEDIA_PIXEL_UYVY;
    case 20: return MEDIA_PIXEL_BGR24;
    case 21:
    case 22: return MEDIA_PIXEL_BGRA;
    default: return 0;
    }
}

static bool decode_transform_type(const struct wg_media_type *type, MediaFormat *format,
                                  const void **codec_data, uint32_t *codec_size)
{
    if (memcmp(&type->major, &audio_major, sizeof(GUID)) == 0)
        return decode_wave_type(type->u.audio, type->format_size, format, codec_data, codec_size);
    if (memcmp(&type->major, &video_major, sizeof(GUID)) != 0 ||
        !type->u.video || type->format_size < sizeof(*type->u.video))
        return false;
    const MFVIDEOFORMAT *video = type->u.video;
    *format = (MediaFormat){
        .codec = video_codec(&video->guidFormat), .pixel_format = mf_pixel_format(&video->guidFormat),
        .width = video->videoInfo.dwWidth, .height = video->videoInfo.dwHeight,
        .frame_rate_numerator = video->videoInfo.FramesPerSecond.Numerator,
        .frame_rate_denominator = video->videoInfo.FramesPerSecond.Denominator
    };
    if (!format->codec && format->pixel_format)
        format->codec = MEDIA_CODEC_RAW_VIDEO;
    if (codec_data && codec_size) {
        *codec_data = video + 1;
        *codec_size = type->format_size - sizeof(*video);
    }
    return format->codec != 0;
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

typedef union TransformOutput {
    WAVEFORMATEXTENSIBLE audio;
    MFVIDEOFORMAT video;
} TransformOutput;

typedef struct WineTransform {
    pthread_mutex_t lock;
    MediaDecoder *decoder;
    TransformOutput output;
    bool video;
} WineTransform;

static WAVEFORMATEXTENSIBLE pcm_wave_format(const MediaFormat *format)
{
    uint16_t bits = format->audio.sample_format == AUDIO_SAMPLE_F32 ? 32 : 16;
    uint16_t frame_bytes = (uint16_t)(format->audio.channels * (bits / MEDIA_BITS_PER_BYTE));
    return (WAVEFORMATEXTENSIBLE){
        .Format = {WAVE_FORMAT_EXTENSIBLE, (uint16_t)format->audio.channels, format->audio.sample_rate,
                   format->audio.sample_rate * frame_bytes, frame_bytes, bits,
                   sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX)},
        .Samples = {.wValidBitsPerSample = bits}, .dwChannelMask = format->audio.channel_mask,
        .SubFormat = media_subtype(format->audio.sample_format == AUDIO_SAMPLE_F32 ?
                                   WAVE_FORMAT_IEEE_FLOAT : WAVE_FORMAT_PCM)
    };
}

static void store_transform_output(WineTransform *transform, const struct wg_media_type *type,
                                   const MediaFormat *format)
{
    transform->video = format->codec == MEDIA_CODEC_RAW_VIDEO;
    if (transform->video) {
        transform->output.video = *type->u.video;
        transform->output.video.dwSize = sizeof(transform->output.video);
    } else {
        transform->output.audio = pcm_wave_format(format);
    }
}

static NTSTATUS transform_open(void *arguments)
{
    struct wg_transform_create_params *request = arguments;
    if (!request)
        return STATUS_INVALID_PARAMETER;
    request->transform = 0;
    uint32_t alignment = request->attrs.output_plane_align;
    if (alignment > MEDIA_MAX_OUTPUT_ALIGNMENT_MASK || (alignment & (alignment + 1)))
        return STATUS_INVALID_PARAMETER;
    MediaDecoderConfig config = {.output_plane_alignment = alignment + 1};
    if (!decode_transform_type(&request->input_type, &config.input, &config.codec_data, &config.codec_data_size) ||
        !decode_transform_type(&request->output_type, &config.output, NULL, NULL))
        return STATUS_NOT_SUPPORTED;
    WineTransform *transform = calloc(1, sizeof(*transform));
    if (!transform)
        return STATUS_NO_MEMORY;
    if (pthread_mutex_init(&transform->lock, NULL)) {
        free(transform);
        return STATUS_NO_MEMORY;
    }
    RuntimeStatus status = media_decoder_open_builtin(&config, &transform->decoder);
    if (status != RUNTIME_STATUS_OK) {
        pthread_mutex_destroy(&transform->lock);
        free(transform);
        return media_status(status);
    }
    store_transform_output(transform, &request->output_type, &config.output);
    request->transform = (uintptr_t)transform;
    return STATUS_SUCCESS;
}

static NTSTATUS transform_close(void *arguments)
{
    WineTransform *transform = arguments ? GUEST_POINTER(*(wg_transform_t *)arguments) : NULL;
    if (!transform)
        return STATUS_INVALID_PARAMETER;
    media_decoder_close(transform->decoder);
    pthread_mutex_destroy(&transform->lock);
    free(transform);
    return STATUS_SUCCESS;
}

static NTSTATUS transform_get_type(void *arguments)
{
    struct wg_transform_get_output_type_params *request = arguments;
    WineTransform *transform = request ? GUEST_POINTER(request->transform) : NULL;
    if (!transform)
        return STATUS_INVALID_PARAMETER;
    if (pthread_mutex_lock(&transform->lock))
        return STATUS_UNSUCCESSFUL;
    UINT32 capacity = request->media_type.format_size;
    request->media_type.major = transform->video ? video_major : audio_major;
    request->media_type.format_size = transform->video ? sizeof(transform->output.video) : sizeof(transform->output.audio);
    NTSTATUS status = STATUS_BUFFER_TOO_SMALL;
    if (capacity >= request->media_type.format_size && request->media_type.u.format) {
        memcpy(request->media_type.u.format, &transform->output, request->media_type.format_size);
        status = STATUS_SUCCESS;
    }
    pthread_mutex_unlock(&transform->lock);
    return status;
}

static NTSTATUS transform_set_type(void *arguments)
{
    struct wg_transform_set_output_type_params *request = arguments;
    WineTransform *transform = request ? GUEST_POINTER(request->transform) : NULL;
    if (!transform)
        return STATUS_INVALID_PARAMETER;
    MediaFormat format;
    if (!decode_transform_type(&request->media_type, &format, NULL, NULL))
        return STATUS_NOT_SUPPORTED;
    if (pthread_mutex_lock(&transform->lock))
        return STATUS_UNSUCCESSFUL;
    RuntimeStatus status = media_decoder_set_output_format(transform->decoder, &format);
    if (status == RUNTIME_STATUS_OK)
        store_transform_output(transform, &request->media_type, &format);
    pthread_mutex_unlock(&transform->lock);
    return media_status(status);
}

static MediaPacket transform_packet(const struct wg_sample *sample)
{
    return (MediaPacket){
        .data = GUEST_POINTER(sample->data), .size = sample->size,
        .presentation_time = sample->pts, .duration = sample->duration,
        .flags = ((sample->flags & WG_SAMPLE_FLAG_HAS_PTS) ? MEDIA_SAMPLE_HAS_PTS : 0) |
                 ((sample->flags & WG_SAMPLE_FLAG_HAS_DURATION) ? MEDIA_SAMPLE_HAS_DURATION : 0) |
                 ((sample->flags & WG_SAMPLE_FLAG_SYNC_POINT) ? MEDIA_SAMPLE_SYNC_POINT : 0) |
                 ((sample->flags & WG_SAMPLE_FLAG_DISCONTINUITY) ? MEDIA_SAMPLE_DISCONTINUITY : 0)
    };
}

static NTSTATUS transform_push(void *arguments)
{
    struct wg_transform_push_data_params *request = arguments;
    WineTransform *transform = request ? GUEST_POINTER(request->transform) : NULL;
    if (!transform || !request->sample)
        return STATUS_INVALID_PARAMETER;
    if (pthread_mutex_lock(&transform->lock))
        return STATUS_UNSUCCESSFUL;
    MediaPacket packet = transform_packet(request->sample);
    request->result = media_result(media_decoder_push(transform->decoder, &packet));
    pthread_mutex_unlock(&transform->lock);
    return STATUS_SUCCESS;
}

static void copy_transform_sample(struct wg_sample *destination, const MediaSample *sample)
{
    destination->size = sample->size;
    destination->pts = sample->presentation_time;
    destination->duration = sample->duration;
    destination->flags = ((sample->flags & MEDIA_SAMPLE_HAS_PTS) ? WG_SAMPLE_FLAG_HAS_PTS : 0) |
                         ((sample->flags & MEDIA_SAMPLE_HAS_DURATION) ? WG_SAMPLE_FLAG_HAS_DURATION : 0) |
                         ((sample->flags & MEDIA_SAMPLE_SYNC_POINT) ? WG_SAMPLE_FLAG_SYNC_POINT : 0) |
                         ((sample->flags & MEDIA_SAMPLE_INCOMPLETE) ? WG_SAMPLE_FLAG_INCOMPLETE : 0) |
                         ((sample->flags & MEDIA_SAMPLE_DISCONTINUITY) ? WG_SAMPLE_FLAG_DISCONTINUITY : 0);
}

static NTSTATUS transform_read(void *arguments)
{
    struct wg_transform_read_data_params *request = arguments;
    WineTransform *transform = request ? GUEST_POINTER(request->transform) : NULL;
    if (!transform || !request->sample)
        return STATUS_INVALID_PARAMETER;
    if (pthread_mutex_lock(&transform->lock))
        return STATUS_UNSUCCESSFUL;
    MediaSample sample = {
        .data = GUEST_POINTER(request->sample->data), .capacity = request->sample->max_size,
        .stride = request->sample->stride > 0 ? (uint32_t)request->sample->stride : 0
    };
    MediaReadResult result;
    RuntimeStatus status = media_decoder_read(transform->decoder, &sample, &result);
    request->sample->size = 0;
    if (status != RUNTIME_STATUS_OK)
        request->result = media_result(status);
    else if (result == MEDIA_READ_SAMPLE) {
        copy_transform_sample(request->sample, &sample);
        request->result = S_OK;
    } else {
        request->result = result == MEDIA_READ_FORMAT_CHANGED ? MF_E_TRANSFORM_STREAM_CHANGE :
                                                               MF_E_TRANSFORM_NEED_MORE_INPUT;
    }
    pthread_mutex_unlock(&transform->lock);
    return STATUS_SUCCESS;
}

static NTSTATUS transform_status(void *arguments)
{
    struct wg_transform_get_status_params *request = arguments;
    WineTransform *transform = request ? GUEST_POINTER(request->transform) : NULL;
    if (!transform)
        return STATUS_INVALID_PARAMETER;
    if (pthread_mutex_lock(&transform->lock))
        return STATUS_UNSUCCESSFUL;
    RuntimeStatus status = media_decoder_accepts_input(transform->decoder, &request->accepts_input);
    pthread_mutex_unlock(&transform->lock);
    return media_status(status);
}

static NTSTATUS transform_transition(void *arguments, bool drain)
{
    WineTransform *transform = arguments ? GUEST_POINTER(*(wg_transform_t *)arguments) : NULL;
    if (!transform)
        return STATUS_INVALID_PARAMETER;
    if (pthread_mutex_lock(&transform->lock))
        return STATUS_UNSUCCESSFUL;
    RuntimeStatus status = drain ? media_decoder_drain(transform->decoder) : media_decoder_flush(transform->decoder);
    pthread_mutex_unlock(&transform->lock);
    return media_status(status);
}

static NTSTATUS transform_drain(void *arguments)
{
    return transform_transition(arguments, true);
}

static NTSTATUS transform_flush(void *arguments)
{
    return transform_transition(arguments, false);
}

typedef struct WineMediaType32 {
    GUID major;
    UINT32 format_size, format;
} WineMediaType32;

static struct wg_media_type media_type32(WineMediaType32 type)
{
    return (struct wg_media_type){.major = type.major, .format_size = type.format_size,
                                  .u.format = GUEST_POINTER(type.format)};
}

static NTSTATUS transform_open32(void *arguments)
{
    struct {
        wg_transform_t transform;
        WineMediaType32 input, output;
        struct wg_transform_attrs attrs;
    } *request = arguments;
    if (!request)
        return STATUS_INVALID_PARAMETER;
    struct wg_transform_create_params native = {
        .input_type = media_type32(request->input), .output_type = media_type32(request->output), .attrs = request->attrs
    };
    NTSTATUS result = transform_open(&native);
    request->transform = native.transform;
    return result;
}

static NTSTATUS transform_get_type32(void *arguments)
{
    struct { wg_transform_t transform; WineMediaType32 type; } *request = arguments;
    if (!request)
        return STATUS_INVALID_PARAMETER;
    struct wg_transform_get_output_type_params native = {request->transform, media_type32(request->type)};
    NTSTATUS result = transform_get_type(&native);
    request->type.major = native.media_type.major;
    request->type.format_size = native.media_type.format_size;
    return result;
}

static NTSTATUS transform_set_type32(void *arguments)
{
    struct { wg_transform_t transform; WineMediaType32 type; } *request = arguments;
    if (!request)
        return STATUS_INVALID_PARAMETER;
    struct wg_transform_set_output_type_params native = {request->transform, media_type32(request->type)};
    return transform_set_type(&native);
}

static NTSTATUS transform_push32(void *arguments)
{
    struct { wg_transform_t transform; UINT32 sample; HRESULT result; } *request = arguments;
    if (!request)
        return STATUS_INVALID_PARAMETER;
    struct wg_transform_push_data_params native = {
        .transform = request->transform, .sample = GUEST_POINTER(request->sample)
    };
    NTSTATUS result = transform_push(&native);
    request->result = native.result;
    return result;
}

static NTSTATUS transform_read32(void *arguments)
{
    struct { wg_transform_t transform; UINT32 sample; HRESULT result; } *request = arguments;
    if (!request)
        return STATUS_INVALID_PARAMETER;
    struct wg_transform_read_data_params native = {
        .transform = request->transform, .sample = GUEST_POINTER(request->sample)
    };
    NTSTATUS result = transform_read(&native);
    request->result = native.result;
    return result;
}

enum {
    PARSER_MAX_CODEC_DATA = 64 * 1024,
    PARSER_INITIAL_BUFFER = 32 * 1024,
    PARSER_BUFFER_LIMIT = 64 * 1024 * 1024,
    PARSER_MAX_DIMENSION = 8192
};

typedef struct WineParser WineParser;

typedef struct WineParserTrack {
    WineParser *parser;
    uint32_t index;
    MediaTrackInfo info;
    struct wg_format current, coded;
    MediaFormat output;
    MediaDecoder *decoder;
    BYTE *codec_data, *buffer;
    uint32_t codec_size, capacity;
    struct wg_parser_buffer sample;
    bool enabled, ready, returned, draining, ended, discontinuity;
} WineParserTrack;

struct WineParser {
    pthread_mutex_t lock, io_lock;
    pthread_cond_t io_changed;
    MediaDemuxer *demuxer;
    MediaDemuxerInfo info;
    WineParserTrack *tracks;
    BYTE *packet;
    uint32_t packet_capacity;
    uint64_t io_offset, stop_time, discard_before;
    uint32_t io_capacity, io_size, io_waiters;
    void *io_destination;
    bool compressed, rebased, stopped, io_requested, io_done, io_error, fresh;
};

static bool media_is_wma(uint32_t codec)
{
    return codec >= MEDIA_CODEC_WMA_V1 && codec <= MEDIA_CODEC_WMA_LOSSLESS;
}

static uint32_t wave_tag_for_codec(const MediaFormat *format)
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

static wg_video_format wg_pixel_format(MediaPixelFormat pixel)
{
    switch (pixel) {
    case MEDIA_PIXEL_NV12: return WG_VIDEO_FORMAT_NV12;
    case MEDIA_PIXEL_I420: return WG_VIDEO_FORMAT_I420;
    case MEDIA_PIXEL_YV12: return WG_VIDEO_FORMAT_YV12;
    case MEDIA_PIXEL_YUY2: return WG_VIDEO_FORMAT_YUY2;
    case MEDIA_PIXEL_UYVY: return WG_VIDEO_FORMAT_UYVY;
    case MEDIA_PIXEL_BGRA: return WG_VIDEO_FORMAT_BGRA;
    case MEDIA_PIXEL_BGR24: return WG_VIDEO_FORMAT_BGR;
    default: return WG_VIDEO_FORMAT_UNKNOWN;
    }
}

static MediaPixelFormat decode_wg_pixel(wg_video_format pixel)
{
    switch (pixel) {
    case WG_VIDEO_FORMAT_NV12: return MEDIA_PIXEL_NV12;
    case WG_VIDEO_FORMAT_I420: return MEDIA_PIXEL_I420;
    case WG_VIDEO_FORMAT_YV12: return MEDIA_PIXEL_YV12;
    case WG_VIDEO_FORMAT_YUY2: return MEDIA_PIXEL_YUY2;
    case WG_VIDEO_FORMAT_UYVY: return MEDIA_PIXEL_UYVY;
    case WG_VIDEO_FORMAT_BGRA:
    case WG_VIDEO_FORMAT_BGRx: return MEDIA_PIXEL_BGRA;
    case WG_VIDEO_FORMAT_BGR: return MEDIA_PIXEL_BGR24;
    default: return 0;
    }
}

static wg_audio_format wg_pcm_format(AudioSampleFormat format)
{
    switch (format) {
    case AUDIO_SAMPLE_U8: return WG_AUDIO_FORMAT_U8;
    case AUDIO_SAMPLE_S16: return WG_AUDIO_FORMAT_S16LE;
    case AUDIO_SAMPLE_S24: return WG_AUDIO_FORMAT_S24LE;
    case AUDIO_SAMPLE_S32: return WG_AUDIO_FORMAT_S32LE;
    case AUDIO_SAMPLE_F32: return WG_AUDIO_FORMAT_F32LE;
    default: return WG_AUDIO_FORMAT_UNKNOWN;
    }
}

static struct wg_format encode_wg_format(const MediaFormat *format, const BYTE *codec_data, uint32_t codec_size)
{
    struct wg_format native = {0};
    if (wave_tag_for_codec(format)) {
        native.major_type = WG_MAJOR_TYPE_AUDIO;
        if (media_is_wma(format->codec)) {
            native.major_type = WG_MAJOR_TYPE_AUDIO_WMA;
            native.u.audio.version = format->codec - MEDIA_CODEC_WMA_V1 + 1;
        } else if (format->codec == MEDIA_CODEC_AAC) {
            native.major_type = WG_MAJOR_TYPE_AUDIO_MPEG4;
        } else if (format->codec == MEDIA_CODEC_MP3) {
            native.major_type = WG_MAJOR_TYPE_AUDIO_MPEG1;
            native.u.audio.layer = 3;
        }
        native.u.audio.format = wg_pcm_format(format->audio.sample_format);
        native.u.audio.channels = format->audio.channels;
        native.u.audio.rate = format->audio.sample_rate;
        native.u.audio.channel_mask = format->audio.channel_mask;
        native.u.audio.bitrate = format->bit_rate <= UINT32_MAX ? (uint32_t)format->bit_rate : 0;
        native.u.audio.depth = format->coded_bits_per_sample;
        native.u.audio.block_align = format->block_alignment;
        if (codec_size && codec_size <= sizeof(native.u.audio.codec_data)) {
            native.u.audio.codec_data_len = codec_size;
            memcpy(native.u.audio.codec_data, codec_data, codec_size);
        }
        return native;
    }
    native.major_type = WG_MAJOR_TYPE_VIDEO;
    native.u.video.format = wg_pixel_format(format->pixel_format);
    switch (format->codec) {
    case MEDIA_CODEC_H264: native.major_type = WG_MAJOR_TYPE_VIDEO_H264; break;
    case MEDIA_CODEC_WMV1:
    case MEDIA_CODEC_WMV2:
    case MEDIA_CODEC_WMV3:
    case MEDIA_CODEC_VC1:
        native.major_type = WG_MAJOR_TYPE_VIDEO_WMV;
        native.u.video.format = format->codec == MEDIA_CODEC_VC1 ? WG_VIDEO_FORMAT_WVC1 :
                                WG_VIDEO_FORMAT_WMV1 + (format->codec - MEDIA_CODEC_WMV1);
        break;
    case MEDIA_CODEC_MPEG1_VIDEO: native.major_type = WG_MAJOR_TYPE_VIDEO_MPEG1; break;
    default: break;
    }
    native.u.video.width = (int32_t)format->width;
    native.u.video.height = (int32_t)format->height;
    native.u.video.fps_n = format->frame_rate_numerator;
    native.u.video.fps_d = format->frame_rate_denominator ? format->frame_rate_denominator : 1;
    if (codec_size && codec_size <= sizeof(native.u.video.codec_data)) {
        native.u.video.codec_data_len = codec_size;
        memcpy(native.u.video.codec_data, codec_data, codec_size);
    }
    return native;
}

static MediaFormat default_track_output(const MediaFormat *coded)
{
    if (wave_tag_for_codec(coded))
        return (MediaFormat){.codec = MEDIA_CODEC_PCM,
                             .audio = {coded->audio.sample_rate, coded->audio.channels, AUDIO_SAMPLE_S16,
                                       coded->audio.channel_mask}};
    return (MediaFormat){
        .codec = MEDIA_CODEC_RAW_VIDEO, .width = coded->width, .height = coded->height,
        .pixel_format = MEDIA_PIXEL_NV12, .frame_rate_numerator = coded->frame_rate_numerator,
        .frame_rate_denominator = coded->frame_rate_denominator
    };
}

static RuntimeStatus parser_read_at(void *context, uint64_t offset, void *data, uint32_t capacity, uint32_t *out_size)
{
    WineParser *parser = context;
    *out_size = 0;
    if (pthread_mutex_lock(&parser->io_lock))
        return RUNTIME_STATUS_INTERNAL_ERROR;
    RuntimeStatus status = RUNTIME_STATUS_IO_ERROR;
    if (!parser->stopped) {
        parser->io_offset = offset;
        parser->io_capacity = capacity;
        parser->io_destination = data;
        parser->io_done = parser->io_error = false;
        parser->io_requested = true;
        pthread_cond_broadcast(&parser->io_changed);
        while (!parser->stopped && !parser->io_done) {
            if (pthread_cond_wait(&parser->io_changed, &parser->io_lock))
                break;
        }
        if (!parser->stopped && parser->io_done && !parser->io_error) {
            *out_size = parser->io_size;
            status = RUNTIME_STATUS_OK;
        }
        parser->io_requested = false;
        parser->io_destination = NULL;
    }
    pthread_mutex_unlock(&parser->io_lock);
    return status;
}

static void parser_stop_io(WineParser *parser)
{
    if (pthread_mutex_lock(&parser->io_lock))
        abort();
    parser->stopped = true;
    pthread_cond_broadcast(&parser->io_changed);
    pthread_mutex_unlock(&parser->io_lock);
}

static RuntimeStatus configure_parser_track(WineParser *parser, WineParserTrack *track, uint32_t index)
{
    track->parser = parser;
    track->index = index;
    RuntimeStatus status = media_demuxer_get_track(parser->demuxer, index, &track->info, NULL, 0, &track->codec_size);
    if (status == RUNTIME_STATUS_LIMIT_REACHED && track->codec_size <= PARSER_MAX_CODEC_DATA) {
        track->codec_data = malloc(track->codec_size);
        if (!track->codec_data)
            return RUNTIME_STATUS_OUT_OF_MEMORY;
        status = media_demuxer_get_track(parser->demuxer, index, &track->info, track->codec_data,
                                          track->codec_size, &track->codec_size);
    }
    if (status != RUNTIME_STATUS_OK)
        return status;
    track->coded = encode_wg_format(&track->info.format, track->codec_data, track->codec_size);
    track->output = default_track_output(&track->info.format);
    track->current = parser->compressed ? track->coded : encode_wg_format(&track->output, NULL, 0);
    track->enabled = false;
    track->discontinuity = true;
    return media_demuxer_enable_track(parser->demuxer, index, 0);
}

static void close_parser_streams(WineParser *parser)
{
    if (parser->tracks) {
        for (uint32_t index = 0; index < parser->info.stream_count; ++index) {
            WineParserTrack *track = &parser->tracks[index];
            media_decoder_close(track->decoder);
            free(track->codec_data);
            free(track->buffer);
        }
    }
    free(parser->tracks);
    free(parser->packet);
    media_demuxer_close(parser->demuxer);
    parser->demuxer = NULL;
    parser->tracks = NULL;
    parser->packet = NULL;
    parser->packet_capacity = 0;
    parser->info = (MediaDemuxerInfo){0};
}

static NTSTATUS parser_open(void *arguments)
{
    struct wg_parser_create_params *request = arguments;
    if (!request)
        return STATUS_INVALID_PARAMETER;
    request->parser = 0;
    WineParser *parser = calloc(1, sizeof(*parser));
    if (!parser)
        return STATUS_NO_MEMORY;
    if (pthread_mutex_init(&parser->lock, NULL)) {
        free(parser);
        return STATUS_NO_MEMORY;
    }
    if (pthread_mutex_init(&parser->io_lock, NULL)) {
        pthread_mutex_destroy(&parser->lock);
        free(parser);
        return STATUS_NO_MEMORY;
    }
    if (pthread_cond_init(&parser->io_changed, NULL)) {
        pthread_mutex_destroy(&parser->io_lock);
        pthread_mutex_destroy(&parser->lock);
        free(parser);
        return STATUS_NO_MEMORY;
    }
    parser->compressed = (request->flags & WG_PARSER_CREATE_FLAG_OUTPUT_COMPRESSED) != 0;
    parser->rebased = (request->flags & WG_PARSER_CREATE_FLAG_PTS_REBASED) != 0;
    request->parser = (uintptr_t)parser;
    return STATUS_SUCCESS;
}

static NTSTATUS parser_connect(void *arguments)
{
    const struct wg_parser_connect_params *request = arguments;
    WineParser *parser = request ? GUEST_POINTER(request->parser) : NULL;
    if (!parser || !request->file_size)
        return STATUS_INVALID_PARAMETER;
    if (pthread_mutex_lock(&parser->lock))
        return STATUS_UNSUCCESSFUL;
    if (parser->demuxer) {
        pthread_mutex_unlock(&parser->lock);
        return VFW_E_WRONG_STATE;
    }
    if (pthread_mutex_lock(&parser->io_lock))
        abort();
    parser->stopped = false;
    pthread_mutex_unlock(&parser->io_lock);
    const MediaByteStream source = {.context = parser, .length = request->file_size, .read_at = parser_read_at};
    RuntimeStatus status = media_demuxer_open_builtin(&source, NULL, &parser->info, &parser->demuxer);
    if (status == RUNTIME_STATUS_OK) {
        parser->tracks = calloc(parser->info.stream_count, sizeof(*parser->tracks));
        if (!parser->tracks)
            status = RUNTIME_STATUS_OUT_OF_MEMORY;
    }
    for (uint32_t index = 0; status == RUNTIME_STATUS_OK && index < parser->info.stream_count; ++index)
        status = configure_parser_track(parser, &parser->tracks[index], index);
    if (status != RUNTIME_STATUS_OK) {
        parser_stop_io(parser);
        close_parser_streams(parser);
    } else {
        parser->stop_time = UINT64_MAX;
        parser->discard_before = 0;
        parser->fresh = true;
    }
    pthread_mutex_unlock(&parser->lock);
    return media_status(status);
}

static NTSTATUS parser_disconnect(void *arguments)
{
    WineParser *parser = arguments ? GUEST_POINTER(*(wg_parser_t *)arguments) : NULL;
    if (!parser)
        return STATUS_INVALID_PARAMETER;
    parser_stop_io(parser);
    if (pthread_mutex_lock(&parser->lock))
        return STATUS_UNSUCCESSFUL;
    close_parser_streams(parser);
    pthread_mutex_unlock(&parser->lock);
    return STATUS_SUCCESS;
}

static NTSTATUS parser_close(void *arguments)
{
    NTSTATUS status = parser_disconnect(arguments);
    if (status != STATUS_SUCCESS)
        return status;
    WineParser *parser = GUEST_POINTER(*(wg_parser_t *)arguments);
    if (pthread_mutex_lock(&parser->io_lock))
        abort();
    while (parser->io_waiters) {
        if (pthread_cond_wait(&parser->io_changed, &parser->io_lock))
            abort();
    }
    pthread_mutex_unlock(&parser->io_lock);
    pthread_cond_destroy(&parser->io_changed);
    pthread_mutex_destroy(&parser->io_lock);
    pthread_mutex_destroy(&parser->lock);
    free(parser);
    return STATUS_SUCCESS;
}

static NTSTATUS parser_read_request(void *arguments)
{
    struct wg_parser_get_next_read_offset_params *request = arguments;
    WineParser *parser = request ? GUEST_POINTER(request->parser) : NULL;
    if (!parser)
        return STATUS_INVALID_PARAMETER;
    if (pthread_mutex_lock(&parser->io_lock))
        return STATUS_UNSUCCESSFUL;
    NTSTATUS status = VFW_E_WRONG_STATE;
    ++parser->io_waiters;
    while (!parser->stopped && !parser->io_requested) {
        if (pthread_cond_wait(&parser->io_changed, &parser->io_lock)) {
            status = STATUS_UNSUCCESSFUL;
            break;
        }
    }
    if (!parser->stopped && parser->io_requested) {
        request->offset = parser->io_offset;
        request->size = parser->io_capacity;
        parser->io_requested = false;
        status = STATUS_SUCCESS;
    }
    if (!--parser->io_waiters && parser->stopped)
        pthread_cond_broadcast(&parser->io_changed);
    pthread_mutex_unlock(&parser->io_lock);
    return status;
}

static NTSTATUS parser_submit_read(void *arguments)
{
    const struct wg_parser_push_data_params *request = arguments;
    WineParser *parser = request ? GUEST_POINTER(request->parser) : NULL;
    if (!parser)
        return STATUS_INVALID_PARAMETER;
    if (pthread_mutex_lock(&parser->io_lock))
        return STATUS_UNSUCCESSFUL;
    if (parser->io_destination && !parser->io_done && !parser->stopped) {
        parser->io_error = !request->data || request->size > parser->io_capacity;
        if (!parser->io_error && request->size)
            memcpy(parser->io_destination, request->data, request->size);
        parser->io_size = parser->io_error ? 0 : request->size;
        parser->io_done = true;
        pthread_cond_broadcast(&parser->io_changed);
    }
    pthread_mutex_unlock(&parser->io_lock);
    return STATUS_SUCCESS;
}

static NTSTATUS parser_stream_count(void *arguments)
{
    struct wg_parser_get_stream_count_params *request = arguments;
    WineParser *parser = request ? GUEST_POINTER(request->parser) : NULL;
    if (!parser)
        return STATUS_INVALID_PARAMETER;
    if (pthread_mutex_lock(&parser->lock))
        return STATUS_UNSUCCESSFUL;
    request->count = parser->info.stream_count;
    pthread_mutex_unlock(&parser->lock);
    return STATUS_SUCCESS;
}

static NTSTATUS parser_stream(void *arguments)
{
    struct wg_parser_get_stream_params *request = arguments;
    WineParser *parser = request ? GUEST_POINTER(request->parser) : NULL;
    if (!parser)
        return STATUS_INVALID_PARAMETER;
    if (pthread_mutex_lock(&parser->lock))
        return STATUS_UNSUCCESSFUL;
    request->stream = request->index < parser->info.stream_count ? (uintptr_t)&parser->tracks[request->index] : 0;
    pthread_mutex_unlock(&parser->lock);
    return STATUS_SUCCESS;
}

static NTSTATUS parser_current_format(void *arguments)
{
    const struct wg_parser_stream_get_current_format_params *request = arguments;
    WineParserTrack *track = request ? GUEST_POINTER(request->stream) : NULL;
    if (!track || !request->format)
        return STATUS_INVALID_PARAMETER;
    if (pthread_mutex_lock(&track->parser->lock))
        return STATUS_UNSUCCESSFUL;
    *request->format = track->current;
    pthread_mutex_unlock(&track->parser->lock);
    return STATUS_SUCCESS;
}

static NTSTATUS parser_coded_format(void *arguments)
{
    const struct wg_parser_stream_get_codec_format_params *request = arguments;
    WineParserTrack *track = request ? GUEST_POINTER(request->stream) : NULL;
    if (!track || !request->format)
        return STATUS_INVALID_PARAMETER;
    *request->format = track->coded;
    return STATUS_SUCCESS;
}

static bool parser_output_format(const WineParserTrack *track, const struct wg_format *native, MediaFormat *out_format)
{
    *out_format = track->output;
    if (out_format->codec == MEDIA_CODEC_PCM && native->major_type == WG_MAJOR_TYPE_AUDIO) {
        switch (native->u.audio.format) {
        case WG_AUDIO_FORMAT_S16LE: out_format->audio.sample_format = AUDIO_SAMPLE_S16; break;
        case WG_AUDIO_FORMAT_F32LE: out_format->audio.sample_format = AUDIO_SAMPLE_F32; break;
        default: return false;
        }
        out_format->audio.channels = native->u.audio.channels;
        out_format->audio.sample_rate = native->u.audio.rate;
        out_format->audio.channel_mask = native->u.audio.channel_mask;
        return true;
    }
    if (out_format->codec != MEDIA_CODEC_RAW_VIDEO || native->major_type != WG_MAJOR_TYPE_VIDEO ||
        native->u.video.width < 0 || native->u.video.height == INT32_MIN)
        return false;
    out_format->pixel_format = decode_wg_pixel(native->u.video.format);
    if (native->u.video.width)
        out_format->width = (uint32_t)native->u.video.width;
    if (native->u.video.height)
        out_format->height = (uint32_t)abs(native->u.video.height);
    return out_format->pixel_format != 0;
}

static void reset_parser_track(WineParserTrack *track)
{
    track->ready = track->returned = track->draining = track->ended = false;
    track->discontinuity = true;
}

static NTSTATUS parser_enable(void *arguments)
{
    const struct wg_parser_stream_enable_params *request = arguments;
    WineParserTrack *track = request ? GUEST_POINTER(request->stream) : NULL;
    if (!track || !request->format)
        return STATUS_INVALID_PARAMETER;
    WineParser *parser = track->parser;
    if (pthread_mutex_lock(&parser->lock))
        return STATUS_UNSUCCESSFUL;
    RuntimeStatus status = RUNTIME_STATUS_OK;
    MediaDecoder *decoder = NULL;
    MediaFormat output;
    if (!parser->compressed) {
        if (parser_output_format(track, request->format, &output)) {
            const MediaDecoderConfig config = {
                .input = track->info.format, .output = output, .codec_data = track->codec_data,
                .codec_data_size = track->codec_size, .output_plane_alignment = 4
            };
            status = media_decoder_open_builtin(&config, &decoder);
        } else {
            status = RUNTIME_STATUS_NOT_SUPPORTED;
        }
    }
    if (status == RUNTIME_STATUS_OK)
        status = media_demuxer_enable_track(parser->demuxer, track->index, 1);
    if (status == RUNTIME_STATUS_OK) {
        media_decoder_close(track->decoder);
        track->decoder = decoder;
        if (!parser->compressed) {
            track->output = output;
            track->current = *request->format;
        }
        track->enabled = true;
        reset_parser_track(track);
    } else {
        media_decoder_close(decoder);
    }
    pthread_mutex_unlock(&parser->lock);
    return media_status(status);
}

static NTSTATUS parser_disable(void *arguments)
{
    WineParserTrack *track = arguments ? GUEST_POINTER(*(wg_parser_stream_t *)arguments) : NULL;
    if (!track)
        return STATUS_INVALID_PARAMETER;
    WineParser *parser = track->parser;
    if (pthread_mutex_lock(&parser->lock))
        return STATUS_UNSUCCESSFUL;
    RuntimeStatus status = media_demuxer_enable_track(parser->demuxer, track->index, 0);
    if (status == RUNTIME_STATUS_OK) {
        track->enabled = false;
        media_decoder_close(track->decoder);
        track->decoder = NULL;
        reset_parser_track(track);
    }
    pthread_mutex_unlock(&parser->lock);
    return media_status(status);
}

static RuntimeStatus reserve_parser_buffer(BYTE **data, uint32_t *capacity, uint32_t minimum)
{
    if (minimum <= *capacity)
        return RUNTIME_STATUS_OK;
    if (minimum > PARSER_BUFFER_LIMIT)
        return RUNTIME_STATUS_LIMIT_REACHED;
    uint32_t grown = *capacity ? *capacity : PARSER_INITIAL_BUFFER;
    while (grown < minimum)
        grown *= 2;
    BYTE *buffer = realloc(*data, grown);
    if (!buffer)
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    *data = buffer;
    *capacity = grown;
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus read_parser_packet(WineParserTrack *track, BYTE **buffer, uint32_t *capacity,
                                        MediaSample *sample, MediaReadResult *result)
{
    RuntimeStatus status = reserve_parser_buffer(buffer, capacity, PARSER_INITIAL_BUFFER);
    while (status == RUNTIME_STATUS_OK) {
        *sample = (MediaSample){.data = *buffer, .capacity = *capacity};
        status = media_demuxer_read(track->parser->demuxer, track->index, sample, result);
        if (status != RUNTIME_STATUS_LIMIT_REACHED || sample->size <= *capacity)
            break;
        status = reserve_parser_buffer(buffer, capacity, sample->size);
    }
    return status;
}

static bool parser_accept_sample(WineParserTrack *track, const MediaSample *sample)
{
    WineParser *parser = track->parser;
    uint64_t time = 0;
    if (sample->flags & MEDIA_SAMPLE_HAS_PTS) {
        int64_t pts = sample->presentation_time;
        int64_t base = parser->rebased ? parser->info.start_time : 0;
        if (pts > base)
            time = (uint64_t)pts - (uint64_t)base;
        if (time >= parser->stop_time) {
            track->ended = true;
            return false;
        }
        if (!parser->compressed && time < parser->discard_before &&
            sample->duration <= parser->discard_before - time)
            return false;
    }
    track->sample = (struct wg_parser_buffer){
        .pts = time, .duration = sample->duration, .size = sample->size, .stream = track->index,
        .discontinuity = track->discontinuity, .delta = !(sample->flags & MEDIA_SAMPLE_SYNC_POINT),
        .has_pts = (sample->flags & MEDIA_SAMPLE_HAS_PTS) != 0,
        .has_duration = (sample->flags & MEDIA_SAMPLE_HAS_DURATION) != 0
    };
    track->ready = true;
    track->discontinuity = false;
    parser->fresh = false;
    return true;
}

static RuntimeStatus fill_compressed_track(WineParserTrack *track)
{
    while (!track->ended) {
        MediaSample sample;
        MediaReadResult result;
        RuntimeStatus status = read_parser_packet(track, &track->buffer, &track->capacity, &sample, &result);
        if (status != RUNTIME_STATUS_OK)
            return status;
        if (result != MEDIA_READ_SAMPLE) {
            track->ended = result == MEDIA_READ_END;
            break;
        }
        if (parser_accept_sample(track, &sample))
            break;
    }
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus fill_decoded_track(WineParserTrack *track)
{
    const MediaFormat *output = &track->output;
    uint32_t minimum = PARSER_INITIAL_BUFFER;
    if (output->codec == MEDIA_CODEC_RAW_VIDEO) {
        if (output->width > PARSER_MAX_DIMENSION || output->height > PARSER_MAX_DIMENSION)
            return RUNTIME_STATUS_LIMIT_REACHED;
        uint32_t bytes_per_pixel = output->pixel_format == MEDIA_PIXEL_BGRA ? 4 :
                                   output->pixel_format == MEDIA_PIXEL_BGR24 ? 3 : 2;
        minimum = ((output->width * bytes_per_pixel + 3) & ~3u) * ((output->height + 1) & ~1u);
    }
    RuntimeStatus status = reserve_parser_buffer(&track->buffer, &track->capacity, minimum);
    while (status == RUNTIME_STATUS_OK && !track->ended) {
        MediaSample sample = {.data = track->buffer, .capacity = track->capacity};
        MediaReadResult result;
        status = media_decoder_read(track->decoder, &sample, &result);
        if (status != RUNTIME_STATUS_OK)
            break;
        if (result == MEDIA_READ_SAMPLE) {
            if (parser_accept_sample(track, &sample))
                break;
        } else if (result == MEDIA_READ_END) {
            track->ended = true;
        } else if (result == MEDIA_READ_NEED_INPUT && !track->draining) {
            WineParser *parser = track->parser;
            status = read_parser_packet(track, &parser->packet, &parser->packet_capacity, &sample, &result);
            if (status != RUNTIME_STATUS_OK)
                break;
            if (result == MEDIA_READ_SAMPLE) {
                MediaPacket packet = {
                    .data = sample.data, .size = sample.size, .flags = sample.flags,
                    .presentation_time = sample.presentation_time, .decoding_time = sample.decoding_time,
                    .duration = sample.duration
                };
                status = media_decoder_push(track->decoder, &packet);
            } else if (result == MEDIA_READ_END) {
                status = media_decoder_drain(track->decoder);
                track->draining = status == RUNTIME_STATUS_OK;
            } else {
                break;
            }
        } else {
            break;
        }
    }
    return status;
}

static NTSTATUS parser_get_buffer(void *arguments)
{
    const struct wg_parser_stream_get_buffer_params *request = arguments;
    WineParser *parser = request ? GUEST_POINTER(request->parser) : NULL;
    WineParserTrack *requested = request ? GUEST_POINTER(request->stream) : NULL;
    if (!parser || !request->buffer || (requested && requested->parser != parser))
        return STATUS_INVALID_PARAMETER;
    if (pthread_mutex_lock(&parser->lock))
        return STATUS_UNSUCCESSFUL;
    WineParserTrack *selected = NULL;
    RuntimeStatus failure = RUNTIME_STATUS_OK;
    uint32_t first = requested ? requested->index : 0;
    uint32_t end = requested ? first + 1 : parser->info.stream_count;
    for (uint32_t index = first; index < end; ++index) {
        WineParserTrack *track = &parser->tracks[index];
        if (!track->enabled || track->ended || track->returned)
            continue;
        if (!track->ready) {
            RuntimeStatus status = track->decoder ? fill_decoded_track(track) : fill_compressed_track(track);
            if (status != RUNTIME_STATUS_OK && status != RUNTIME_STATUS_BUSY)
                failure = status;
        }
        if (track->ready && (!selected || (track->sample.has_pts &&
            (!selected->sample.has_pts || track->sample.pts < selected->sample.pts))))
            selected = track;
    }
    if (selected) {
        *request->buffer = selected->sample;
        selected->returned = true;
    }
    pthread_mutex_unlock(&parser->lock);
    return selected ? S_OK : failure == RUNTIME_STATUS_OK ? S_FALSE : media_status(failure);
}

static NTSTATUS parser_copy_buffer(void *arguments)
{
    const struct wg_parser_stream_copy_buffer_params *request = arguments;
    WineParserTrack *track = request ? GUEST_POINTER(request->stream) : NULL;
    if (!track || (!request->data && request->size))
        return STATUS_INVALID_PARAMETER;
    if (pthread_mutex_lock(&track->parser->lock))
        return STATUS_UNSUCCESSFUL;
    NTSTATUS status = VFW_E_WRONG_STATE;
    if (track->ready && track->returned) {
        status = STATUS_INVALID_PARAMETER;
        if (request->offset <= track->sample.size && request->size <= track->sample.size - request->offset) {
            if (request->size)
                memcpy(request->data, track->buffer + request->offset, request->size);
            status = STATUS_SUCCESS;
        }
    }
    pthread_mutex_unlock(&track->parser->lock);
    return status;
}

static NTSTATUS parser_release_buffer(void *arguments)
{
    WineParserTrack *track = arguments ? GUEST_POINTER(*(wg_parser_stream_t *)arguments) : NULL;
    if (!track)
        return STATUS_INVALID_PARAMETER;
    if (pthread_mutex_lock(&track->parser->lock))
        return STATUS_UNSUCCESSFUL;
    track->ready = track->returned = false;
    pthread_mutex_unlock(&track->parser->lock);
    return STATUS_SUCCESS;
}

static NTSTATUS parser_duration(void *arguments)
{
    struct wg_parser_stream_get_duration_params *request = arguments;
    WineParserTrack *track = request ? GUEST_POINTER(request->stream) : NULL;
    if (!track)
        return STATUS_INVALID_PARAMETER;
    request->duration = track->info.duration ? track->info.duration : track->parser->info.duration;
    return STATUS_SUCCESS;
}

static NTSTATUS parser_tag(void *arguments)
{
    const struct wg_parser_stream_get_tag_params *request = arguments;
    WineParserTrack *track = request ? GUEST_POINTER(request->stream) : NULL;
    if (!track || !request->size || request->tag >= WG_PARSER_TAG_COUNT)
        return STATUS_INVALID_PARAMETER;
    const char *tag = request->tag == WG_PARSER_TAG_LANGUAGE ? track->info.language : track->info.name;
    if (!*tag)
        return STATUS_NOT_FOUND;
    uint32_t required = (uint32_t)strlen(tag) + 1;
    uint32_t capacity = *request->size;
    *request->size = required;
    if (!request->buffer || capacity < required)
        return STATUS_BUFFER_TOO_SMALL;
    memcpy(request->buffer, tag, required);
    return STATUS_SUCCESS;
}

static NTSTATUS parser_seek(void *arguments)
{
    const struct wg_parser_stream_seek_params *request = arguments;
    WineParserTrack *track = request ? GUEST_POINTER(request->stream) : NULL;
    if (!track || request->start_pos > INT64_MAX)
        return STATUS_INVALID_PARAMETER;
    WineParser *parser = track->parser;
    if (pthread_mutex_lock(&parser->lock))
        return STATUS_UNSUCCESSFUL;
    RuntimeStatus status = RUNTIME_STATUS_OK;
    if (request->start_flags & AM_SEEKING_PositioningBitsMask) {
        int64_t start = (int64_t)request->start_pos;
        int64_t base = parser->rebased ? parser->info.start_time : 0;
        if (base > INT64_MAX - start)
            status = RUNTIME_STATUS_LIMIT_REACHED;
        else if (!parser->fresh || start)
            status = media_demuxer_seek(parser->demuxer, base + start);
        if (status == RUNTIME_STATUS_OK) {
            parser->discard_before = request->start_flags & AM_SEEKING_SeekToKeyFrame ? 0 : request->start_pos;
            for (uint32_t index = 0; index < parser->info.stream_count && status == RUNTIME_STATUS_OK; ++index) {
                WineParserTrack *reset = &parser->tracks[index];
                reset_parser_track(reset);
                if (reset->decoder)
                    status = media_decoder_flush(reset->decoder);
            }
        }
    }
    if (status == RUNTIME_STATUS_OK && (request->stop_flags & AM_SEEKING_PositioningBitsMask))
        parser->stop_time = request->stop_pos;
    pthread_mutex_unlock(&parser->lock);
    return media_status(status);
}

static NTSTATUS parser_connect32(void *arguments)
{
    const struct { wg_parser_t parser; UINT32 uri; UINT64 file_size; } *request = arguments;
    if (!request)
        return STATUS_INVALID_PARAMETER;
    const struct wg_parser_connect_params native = {request->parser, GUEST_POINTER(request->uri), request->file_size};
    return parser_connect((void *)&native);
}

static NTSTATUS parser_submit_read32(void *arguments)
{
    const struct { wg_parser_t parser; UINT32 data, size; } *request = arguments;
    if (!request)
        return STATUS_INVALID_PARAMETER;
    struct wg_parser_push_data_params native = {request->parser, GUEST_POINTER(request->data), request->size};
    return parser_submit_read(&native);
}

typedef struct WineParserStreamPointer32 {
    wg_parser_stream_t stream;
    UINT32 pointer;
} WineParserStreamPointer32;

static NTSTATUS parser_current_format32(void *arguments)
{
    const WineParserStreamPointer32 *request = arguments;
    if (!request)
        return STATUS_INVALID_PARAMETER;
    struct wg_parser_stream_get_current_format_params native = {request->stream, GUEST_POINTER(request->pointer)};
    return parser_current_format(&native);
}

static NTSTATUS parser_coded_format32(void *arguments)
{
    const WineParserStreamPointer32 *request = arguments;
    if (!request)
        return STATUS_INVALID_PARAMETER;
    struct wg_parser_stream_get_codec_format_params native = {request->stream, GUEST_POINTER(request->pointer)};
    return parser_coded_format(&native);
}

static NTSTATUS parser_enable32(void *arguments)
{
    const WineParserStreamPointer32 *request = arguments;
    if (!request)
        return STATUS_INVALID_PARAMETER;
    struct wg_parser_stream_enable_params native = {request->stream, GUEST_POINTER(request->pointer)};
    return parser_enable(&native);
}

static NTSTATUS parser_get_buffer32(void *arguments)
{
    const struct { wg_parser_t parser; wg_parser_stream_t stream; UINT32 buffer; } *request = arguments;
    if (!request)
        return STATUS_INVALID_PARAMETER;
    struct wg_parser_stream_get_buffer_params native = {
        request->parser, request->stream, GUEST_POINTER(request->buffer)
    };
    return parser_get_buffer(&native);
}

static NTSTATUS parser_copy_buffer32(void *arguments)
{
    const struct { wg_parser_stream_t stream; UINT32 data, offset, size; } *request = arguments;
    if (!request)
        return STATUS_INVALID_PARAMETER;
    struct wg_parser_stream_copy_buffer_params native = {
        request->stream, GUEST_POINTER(request->data), request->offset, request->size
    };
    return parser_copy_buffer(&native);
}

static NTSTATUS parser_tag32(void *arguments)
{
    const struct { wg_parser_stream_t stream; wg_parser_tag tag; UINT32 buffer, size; } *request = arguments;
    if (!request)
        return STATUS_INVALID_PARAMETER;
    struct wg_parser_stream_get_tag_params native = {
        request->stream, request->tag, GUEST_POINTER(request->buffer), GUEST_POINTER(request->size)
    };
    return parser_tag(&native);
}

#define TRANSFORM_ENTRIES(open, get_type, set_type, push, read) \
    [unix_wg_transform_create] = open, [unix_wg_transform_destroy] = transform_close, \
    [unix_wg_transform_get_output_type] = get_type, [unix_wg_transform_set_output_type] = set_type, \
    [unix_wg_transform_push_data] = push, [unix_wg_transform_read_data] = read, \
    [unix_wg_transform_get_status] = transform_status, [unix_wg_transform_drain] = transform_drain, \
    [unix_wg_transform_flush] = transform_flush, [unix_wg_transform_notify_qos] = wine_bridge_unix_success

#define PARSER_ENTRIES(connect, push, current, coded, enable, get_buffer, copy_buffer, tag) \
    [unix_wg_init_gstreamer] = wine_bridge_unix_success, \
    [unix_wg_parser_create] = parser_open, [unix_wg_parser_destroy] = parser_close, \
    [unix_wg_parser_connect] = connect, [unix_wg_parser_disconnect] = parser_disconnect, \
    [unix_wg_parser_get_next_read_offset] = parser_read_request, [unix_wg_parser_push_data] = push, \
    [unix_wg_parser_get_stream_count] = parser_stream_count, [unix_wg_parser_get_stream] = parser_stream, \
    [unix_wg_parser_stream_get_current_format] = current, [unix_wg_parser_stream_get_codec_format] = coded, \
    [unix_wg_parser_stream_enable] = enable, [unix_wg_parser_stream_disable] = parser_disable, \
    [unix_wg_parser_stream_get_buffer] = get_buffer, [unix_wg_parser_stream_copy_buffer] = copy_buffer, \
    [unix_wg_parser_stream_release_buffer] = parser_release_buffer, \
    [unix_wg_parser_stream_notify_qos] = wine_bridge_unix_success, \
    [unix_wg_parser_stream_get_duration] = parser_duration, [unix_wg_parser_stream_get_tag] = tag, \
    [unix_wg_parser_stream_seek] = parser_seek

#define MUXER_ENTRIES \
    [unix_wg_muxer_create] = wine_bridge_unix_not_supported, \
    [unix_wg_muxer_destroy] = wine_bridge_unix_not_supported, \
    [unix_wg_muxer_add_stream] = wine_bridge_unix_not_supported, \
    [unix_wg_muxer_start] = wine_bridge_unix_not_supported, \
    [unix_wg_muxer_push_sample] = wine_bridge_unix_not_supported, \
    [unix_wg_muxer_read_data] = wine_bridge_unix_not_supported, \
    [unix_wg_muxer_finalize] = wine_bridge_unix_not_supported

const unixlib_entry_t wine_nx_media_unix_funcs[] = {
    PARSER_ENTRIES(parser_connect, parser_submit_read, parser_current_format, parser_coded_format,
                   parser_enable, parser_get_buffer, parser_copy_buffer, parser_tag),
    TRANSFORM_ENTRIES(transform_open, transform_get_type, transform_set_type, transform_push, transform_read),
    MUXER_ENTRIES
};

const unixlib_entry_t wine_nx_media_wow64_unix_funcs[] = {
    PARSER_ENTRIES(parser_connect32, parser_submit_read32, parser_current_format32, parser_coded_format32,
                   parser_enable32, parser_get_buffer32, parser_copy_buffer32, parser_tag32),
    TRANSFORM_ENTRIES(transform_open32, transform_get_type32, transform_set_type32, transform_push32, transform_read32),
    MUXER_ENTRIES
};

_Static_assert(ENTRY_COUNT(wine_nx_media_unix_funcs) == MEDIA_SLOT_COUNT &&
               ENTRY_COUNT(wine_nx_media_wow64_unix_funcs) == MEDIA_SLOT_COUNT &&
               (unsigned)unix_wg_funcs_count == MEDIA_SLOT_COUNT, "Pinned WineGStreamer slots");
const unsigned int wine_nx_media_unix_count = ENTRY_COUNT(wine_nx_media_unix_funcs);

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
