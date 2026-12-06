#define __WINESRC__
#include "unix_calls_media_internal.h"
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

enum { MEDIA_SLOT_COUNT = 37 };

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

void reset_parser_track(WineParserTrack *track)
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
