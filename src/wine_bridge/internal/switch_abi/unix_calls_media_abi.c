#define __WINESRC__
#include "unix_calls_media_internal.h"
#include <limits.h>
#include <stdlib.h>
#include <string.h>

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

NTSTATUS transform_open(void *arguments)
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

NTSTATUS transform_close(void *arguments)
{
    WineTransform *transform = arguments ? GUEST_POINTER(*(wg_transform_t *)arguments) : NULL;
    if (!transform)
        return STATUS_INVALID_PARAMETER;
    media_decoder_close(transform->decoder);
    pthread_mutex_destroy(&transform->lock);
    free(transform);
    return STATUS_SUCCESS;
}

NTSTATUS transform_get_type(void *arguments)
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

NTSTATUS transform_set_type(void *arguments)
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

NTSTATUS transform_push(void *arguments)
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

NTSTATUS transform_read(void *arguments)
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

NTSTATUS transform_status(void *arguments)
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

NTSTATUS transform_drain(void *arguments)
{
    return transform_transition(arguments, true);
}

NTSTATUS transform_flush(void *arguments)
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

NTSTATUS transform_open32(void *arguments)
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

NTSTATUS transform_get_type32(void *arguments)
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

NTSTATUS transform_set_type32(void *arguments)
{
    struct { wg_transform_t transform; WineMediaType32 type; } *request = arguments;
    if (!request)
        return STATUS_INVALID_PARAMETER;
    struct wg_transform_set_output_type_params native = {request->transform, media_type32(request->type)};
    return transform_set_type(&native);
}

NTSTATUS transform_push32(void *arguments)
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

NTSTATUS transform_read32(void *arguments)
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

NTSTATUS parser_get_buffer(void *arguments)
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

NTSTATUS parser_copy_buffer(void *arguments)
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

NTSTATUS parser_release_buffer(void *arguments)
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

NTSTATUS parser_duration(void *arguments)
{
    struct wg_parser_stream_get_duration_params *request = arguments;
    WineParserTrack *track = request ? GUEST_POINTER(request->stream) : NULL;
    if (!track)
        return STATUS_INVALID_PARAMETER;
    request->duration = track->info.duration ? track->info.duration : track->parser->info.duration;
    return STATUS_SUCCESS;
}

NTSTATUS parser_tag(void *arguments)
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

NTSTATUS parser_seek(void *arguments)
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
