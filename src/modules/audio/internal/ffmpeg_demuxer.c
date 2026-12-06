#include "ffmpeg_provider.h"

#ifdef CARAFE_HAS_FFMPEG
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <libavformat/avformat.h>
#include <libavutil/mem.h>

enum {
    MEDIA_DEMUX_IO_BYTES = 64 * 1024,
    MEDIA_DEMUX_BUFFER_BYTES = 16 * 1024 * 1024,
    MEDIA_DEMUX_PACKET_LIMIT = 1024,
    MEDIA_DEMUX_TRACK_LIMIT = 64
};

typedef struct FfmpegPacket {
    struct FfmpegPacket *next;
    AVPacket *packet;
    uint64_t sequence;
} FfmpegPacket;

typedef struct FfmpegTrack {
    AVStream *stream;
    FfmpegPacket *head, *tail;
    MediaFormat format;
    bool enabled;
} FfmpegTrack;

typedef struct FfmpegDemuxer {
    MediaByteStream source;
    AVFormatContext *format;
    AVIOContext *io;
    AVPacket *pending;
    FfmpegTrack *tracks;
    uint64_t offset;
    uint64_t next_sequence;
    uint32_t track_count, queued_bytes, queued_packets;
} FfmpegDemuxer;

static int read_source(void *context, uint8_t *destination, int capacity)
{
    FfmpegDemuxer *demuxer = context;
    if (capacity <= 0)
        return AVERROR(EINVAL);
    if (demuxer->offset >= demuxer->source.length)
        return AVERROR_EOF;
    uint64_t remaining = demuxer->source.length - demuxer->offset;
    uint32_t length = remaining < (uint64_t)capacity ? (uint32_t)remaining : (uint32_t)capacity;
    uint32_t read = 0;
    RuntimeStatus status = demuxer->source.read_at(demuxer->source.context, demuxer->offset, destination, length, &read);
    if (status != RUNTIME_STATUS_OK || read > length)
        return AVERROR(EIO);
    demuxer->offset += read;
    return read ? (int)read : AVERROR_EOF;
}

static int64_t seek_source(void *context, int64_t distance, int origin)
{
    FfmpegDemuxer *demuxer = context;
    int64_t position;
    switch (origin & ~AVSEEK_FORCE) {
    case AVSEEK_SIZE: return (int64_t)demuxer->source.length;
    case SEEK_SET: position = 0; break;
    case SEEK_CUR: position = (int64_t)demuxer->offset; break;
    case SEEK_END: position = (int64_t)demuxer->source.length; break;
    default: return AVERROR(EINVAL);
    }
    if (distance < -position || distance > (int64_t)demuxer->source.length - position)
        return AVERROR(EINVAL);
    demuxer->offset = (uint64_t)(position + distance);
    return (int64_t)demuxer->offset;
}

static void pop_packet(FfmpegDemuxer *demuxer, FfmpegTrack *track)
{
    FfmpegPacket *packet = track->head;
    if (!(track->head = packet->next))
        track->tail = NULL;
    demuxer->queued_bytes -= (uint32_t)packet->packet->size;
    --demuxer->queued_packets;
    av_packet_free(&packet->packet);
    free(packet);
}

static void clear_track(FfmpegDemuxer *demuxer, FfmpegTrack *track)
{
    while (track->head)
        pop_packet(demuxer, track);
}

static void close_demuxer(void *session)
{
    FfmpegDemuxer *demuxer = session;
    for (uint32_t index = 0; index < demuxer->track_count; ++index)
        clear_track(demuxer, &demuxer->tracks[index]);
    free(demuxer->tracks);
    av_packet_free(&demuxer->pending);
    avformat_close_input(&demuxer->format);
    if (demuxer->io) {
        av_freep(&demuxer->io->buffer);
        avio_context_free(&demuxer->io);
    }
    free(demuxer);
}

static uint32_t track_codec(const AVCodecParameters *parameters, AudioSampleFormat *audio_format)
{
    switch (parameters->codec_id) {
    case AV_CODEC_ID_PCM_U8: *audio_format = AUDIO_SAMPLE_U8; return MEDIA_CODEC_PCM;
    case AV_CODEC_ID_PCM_S16LE: *audio_format = AUDIO_SAMPLE_S16; return MEDIA_CODEC_PCM;
    case AV_CODEC_ID_PCM_S24LE: *audio_format = AUDIO_SAMPLE_S24; return MEDIA_CODEC_PCM;
    case AV_CODEC_ID_PCM_S32LE: *audio_format = AUDIO_SAMPLE_S32; return MEDIA_CODEC_PCM;
    case AV_CODEC_ID_PCM_F32LE: *audio_format = AUDIO_SAMPLE_F32; return MEDIA_CODEC_PCM;
    default: break;
    }
    for (uint32_t codec = MEDIA_CODEC_WMA_V1; codec <= MEDIA_CODEC_MPEG1_VIDEO; ++codec)
        if (ffmpeg_codec_id(codec, 0) == parameters->codec_id)
            return codec;
    return 0;
}

static MediaFormat read_codec_format(const AVStream *stream)
{
    const AVCodecParameters *parameters = stream->codecpar;
    MediaFormat format = {0};
    format.codec = track_codec(parameters, &format.audio.sample_format);
    if (parameters->codec_type == AVMEDIA_TYPE_AUDIO) {
        format.audio.sample_rate = (uint32_t)parameters->sample_rate;
        format.audio.channels = (uint32_t)parameters->ch_layout.nb_channels;
        if (parameters->ch_layout.order == AV_CHANNEL_ORDER_NATIVE && parameters->ch_layout.u.mask <= UINT32_MAX)
            format.audio.channel_mask = (uint32_t)parameters->ch_layout.u.mask;
        format.block_alignment = (uint32_t)parameters->block_align;
        format.coded_bits_per_sample = (uint32_t)parameters->bits_per_coded_sample;
    } else {
        format.width = (uint32_t)parameters->width;
        format.height = (uint32_t)parameters->height;
        format.frame_rate_numerator = (uint32_t)stream->avg_frame_rate.num;
        format.frame_rate_denominator = (uint32_t)stream->avg_frame_rate.den;
    }
    if (parameters->bit_rate > 0)
        format.bit_rate = (uint64_t)parameters->bit_rate;
    return format;
}

static RuntimeStatus discover_tracks(FfmpegDemuxer *demuxer, MediaDemuxerInfo *info)
{
    AVFormatContext *format = demuxer->format;
    if (!format->nb_streams || format->nb_streams > MEDIA_DEMUX_TRACK_LIMIT)
        return RUNTIME_STATUS_NOT_SUPPORTED;
    demuxer->tracks = calloc(format->nb_streams, sizeof(*demuxer->tracks));
    if (!demuxer->tracks)
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    for (unsigned index = 0; index < format->nb_streams; ++index) {
        AVStream *stream = format->streams[index];
        MediaFormat codec = read_codec_format(stream);
        if (!codec.codec || !avcodec_find_decoder(stream->codecpar->codec_id))
            continue;
        demuxer->tracks[demuxer->track_count++] = (FfmpegTrack){.stream = stream, .format = codec, .enabled = true};
    }
    info->stream_count = demuxer->track_count;
    info->duration = format->duration > 0 ? (uint64_t)av_rescale_q(format->duration, AV_TIME_BASE_Q,
                                                                  ffmpeg_media_time_base) : 0;
    info->start_time = format->start_time == AV_NOPTS_VALUE ? 0 :
                       av_rescale_q(format->start_time, AV_TIME_BASE_Q, ffmpeg_media_time_base);
    if (!strcmp(format->iformat->name, "asf"))
        snprintf(info->mime_type, sizeof(info->mime_type), "%s", "video/x-ms-asf");
    else if (format->iformat->mime_type) {
        const char *mime = format->iformat->mime_type;
        snprintf(info->mime_type, sizeof(info->mime_type), "%.*s", (int)strcspn(mime, ","), mime);
    }
    return demuxer->track_count ? RUNTIME_STATUS_OK : RUNTIME_STATUS_NOT_SUPPORTED;
}

static RuntimeStatus open_demuxer(void *provider, const MediaByteStream *source, const char *url,
                                  MediaDemuxerInfo *info, void **out_session)
{
    (void)provider;
    if (source->length > INT64_MAX)
        return RUNTIME_STATUS_LIMIT_REACHED;
    FfmpegDemuxer *demuxer = calloc(1, sizeof(*demuxer));
    if (!demuxer)
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    demuxer->source = *source;
    demuxer->format = avformat_alloc_context();
    demuxer->pending = av_packet_alloc();
    uint8_t *buffer = av_malloc(MEDIA_DEMUX_IO_BYTES);
    if (buffer)
        demuxer->io = avio_alloc_context(buffer, MEDIA_DEMUX_IO_BYTES, 0, demuxer, read_source, NULL, seek_source);
    if (!demuxer->io)
        av_free(buffer);
    if (!demuxer->format || !demuxer->pending || !demuxer->io) {
        close_demuxer(demuxer);
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    }
    demuxer->format->pb = demuxer->io;
    demuxer->format->flags |= AVFMT_FLAG_CUSTOM_IO;
    demuxer->format->max_streams = MEDIA_DEMUX_TRACK_LIMIT;
    demuxer->format->protocol_whitelist = av_strdup("");
    if (!demuxer->format->protocol_whitelist) {
        close_demuxer(demuxer);
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    }
    int result = avformat_open_input(&demuxer->format, url ? url : "", NULL, NULL);
    if (result >= 0)
        result = avformat_find_stream_info(demuxer->format, NULL);
    RuntimeStatus status = result < 0 ? ffmpeg_status(result) : discover_tracks(demuxer, info);
    if (status != RUNTIME_STATUS_OK) {
        close_demuxer(demuxer);
        return status;
    }
    *out_session = demuxer;
    return RUNTIME_STATUS_OK;
}

static FfmpegTrack *find_track(FfmpegDemuxer *demuxer, int stream_index)
{
    for (uint32_t index = 0; index < demuxer->track_count; ++index) {
        FfmpegTrack *track = &demuxer->tracks[index];
        if (track->enabled && track->stream->index == stream_index)
            return track;
    }
    return NULL;
}

static RuntimeStatus queue_pending(FfmpegDemuxer *demuxer, FfmpegTrack *track)
{
    AVPacket *pending = demuxer->pending;
    if ((uint32_t)pending->size > MEDIA_DEMUX_BUFFER_BYTES)
        return RUNTIME_STATUS_LIMIT_REACHED;
    if ((uint32_t)pending->size > MEDIA_DEMUX_BUFFER_BYTES - demuxer->queued_bytes ||
        demuxer->queued_packets == MEDIA_DEMUX_PACKET_LIMIT)
        return RUNTIME_STATUS_BUSY;
    FfmpegPacket *packet = calloc(1, sizeof(*packet));
    if (!packet)
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    packet->packet = av_packet_alloc();
    if (!packet->packet) {
        free(packet);
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    }
    demuxer->queued_bytes += (uint32_t)pending->size;
    ++demuxer->queued_packets;
    packet->sequence = demuxer->next_sequence++;
    av_packet_move_ref(packet->packet, pending);
    if (track->tail)
        track->tail->next = packet;
    else
        track->head = packet;
    track->tail = packet;
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus copy_packet(const AVPacket *packet, const AVStream *stream, MediaSample *sample)
{
    sample->size = (uint32_t)packet->size;
    if (sample->size > sample->capacity)
        return RUNTIME_STATUS_LIMIT_REACHED;
    memcpy(sample->data, packet->data, sample->size);
    if (packet->pts != AV_NOPTS_VALUE) {
        sample->presentation_time = av_rescale_q(packet->pts, stream->time_base, ffmpeg_media_time_base);
        sample->flags |= MEDIA_SAMPLE_HAS_PTS;
    }
    if (packet->dts != AV_NOPTS_VALUE) {
        sample->decoding_time = av_rescale_q(packet->dts, stream->time_base, ffmpeg_media_time_base);
        sample->flags |= MEDIA_SAMPLE_HAS_DTS;
    }
    if (packet->duration > 0) {
        sample->duration = (uint64_t)av_rescale_q(packet->duration, stream->time_base, ffmpeg_media_time_base);
        sample->flags |= MEDIA_SAMPLE_HAS_DURATION;
    }
    if (packet->flags & AV_PKT_FLAG_KEY)
        sample->flags |= MEDIA_SAMPLE_SYNC_POINT;
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus read_demuxed(void *session, uint32_t stream, MediaSample *sample, MediaReadResult *out_result)
{
    FfmpegDemuxer *demuxer = session;
    FfmpegTrack *requested = NULL;
    if (stream == MEDIA_DEMUX_ANY_STREAM) {
        for (uint32_t index = 0; index < demuxer->track_count; ++index) {
            FfmpegTrack *track = &demuxer->tracks[index];
            if (track->head && (!requested || track->head->sequence < requested->head->sequence))
                requested = track;
        }
    } else {
        requested = &demuxer->tracks[stream];
    }
    if (requested && !requested->enabled) {
        *out_result = MEDIA_READ_END;
        return RUNTIME_STATUS_OK;
    }
    if (requested && requested->head) {
        RuntimeStatus status = copy_packet(requested->head->packet, requested->stream, sample);
        if (status == RUNTIME_STATUS_OK) {
            pop_packet(demuxer, requested);
            *out_result = MEDIA_READ_SAMPLE;
            sample->stream_index = (uint32_t)(requested - demuxer->tracks);
        }
        return status;
    }
    AVPacket *pending = demuxer->pending;
    for (;;) {
        if (!pending->size) {
            int result = av_read_frame(demuxer->format, pending);
            if (result == AVERROR_EOF || result == AVERROR(EAGAIN)) {
                *out_result = result == AVERROR_EOF ? MEDIA_READ_END : MEDIA_READ_NEED_INPUT;
                return RUNTIME_STATUS_OK;
            }
            if (result < 0)
                return ffmpeg_status(result);
        }
        FfmpegTrack *track = find_track(demuxer, pending->stream_index);
        if (!track || pending->size <= 0) {
            av_packet_unref(pending);
        } else if (!requested || track == requested) {
            RuntimeStatus status = copy_packet(pending, track->stream, sample);
            if (status == RUNTIME_STATUS_OK) {
                av_packet_unref(pending);
                *out_result = MEDIA_READ_SAMPLE;
                sample->stream_index = (uint32_t)(track - demuxer->tracks);
            }
            return status;
        } else {
            RuntimeStatus status = queue_pending(demuxer, track);
            if (status != RUNTIME_STATUS_OK)
                return status;
        }
    }
}

static RuntimeStatus seek_demuxer(void *session, int64_t timestamp)
{
    FfmpegDemuxer *demuxer = session;
    int64_t time = av_rescale_q(timestamp, ffmpeg_media_time_base, AV_TIME_BASE_Q);
    int result = av_seek_frame(demuxer->format, -1, time, AVSEEK_FLAG_BACKWARD);
    if (result < 0)
        return ffmpeg_status(result);
    av_packet_unref(demuxer->pending);
    for (uint32_t index = 0; index < demuxer->track_count; ++index)
        clear_track(demuxer, &demuxer->tracks[index]);
    return RUNTIME_STATUS_OK;
}

static void copy_track_tag(const AVStream *stream, const char *tag, char *out, size_t capacity)
{
    const AVDictionaryEntry *entry = av_dict_get(stream->metadata, tag, NULL, 0);
    if (entry)
        snprintf(out, capacity, "%s", entry->value);
}

static RuntimeStatus get_track(void *session, uint32_t stream, MediaTrackInfo *info, void *codec_data,
                               uint32_t capacity, uint32_t *out_size)
{
    FfmpegDemuxer *demuxer = session;
    const FfmpegTrack *track = &demuxer->tracks[stream];
    const AVCodecParameters *parameters = track->stream->codecpar;
    *out_size = (uint32_t)parameters->extradata_size;
    info->format = track->format;
    if (track->stream->duration > 0)
        info->duration = (uint64_t)av_rescale_q(track->stream->duration, track->stream->time_base,
                                               ffmpeg_media_time_base);
    copy_track_tag(track->stream, "language", info->language, sizeof(info->language));
    copy_track_tag(track->stream, "title", info->name, sizeof(info->name));
    if (*out_size > capacity)
        return RUNTIME_STATUS_LIMIT_REACHED;
    if (*out_size)
        memcpy(codec_data, parameters->extradata, *out_size);
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus enable_track(void *session, uint32_t stream, int enabled)
{
    FfmpegDemuxer *demuxer = session;
    FfmpegTrack *track = &demuxer->tracks[stream];
    track->enabled = enabled != 0;
    if (!enabled)
        clear_track(demuxer, track);
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus supports_mime(void *provider, const char *mime_type)
{
    (void)provider;
    if (!strcmp(mime_type, "video/x-ms-asf") || !strcmp(mime_type, "audio/x-ms-wma") ||
        !strcmp(mime_type, "video/x-ms-wmv"))
        return av_find_input_format("asf") ? RUNTIME_STATUS_OK : RUNTIME_STATUS_NOT_SUPPORTED;
    void *iterator = NULL;
    const AVInputFormat *format;
    size_t length = strlen(mime_type);
    while ((format = av_demuxer_iterate(&iterator))) {
        const char *mime = format->mime_type;
        while (mime && *mime) {
            size_t candidate_length = strcspn(mime, ",");
            if (length == candidate_length && !memcmp(mime, mime_type, length))
                return RUNTIME_STATUS_OK;
            mime += candidate_length;
            if (*mime)
                ++mime;
        }
    }
    return RUNTIME_STATUS_NOT_SUPPORTED;
}

const MediaDemuxerOps ffmpeg_demuxer_ops = {
    .supports_mime_type = supports_mime,
    .open = open_demuxer, .close = close_demuxer, .read = read_demuxed, .seek = seek_demuxer,
    .get_track = get_track, .enable_track = enable_track
};
#endif
