#include "audio.h"
#include "ffmpeg_provider.h"
#include "resampler.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>

enum {
    MEDIA_MAX_PACKET_BYTES = 64 * 1024 * 1024,
    MEDIA_MAX_VIDEO_DIMENSION = 8192,
    MEDIA_MAX_PLANE_ALIGNMENT = 256,
    MEDIA_INPUT_PACKET_LIMIT = 16
};

struct MediaDecoder {
    MediaDecoderOps operations;
    void *codec;
    uint32_t wma_block_alignment;
    uint32_t output_frame_bytes;
    uint32_t wma_rate;
    uint32_t wma_channels;
    bool draining;
    bool output_changed;
};

struct MediaDemuxer {
    MediaDemuxerOps operations;
    MediaByteStream source;
    void *provider_session;
    uint32_t stream_count;
};

static bool is_wma(uint32_t codec)
{
    return codec == MEDIA_CODEC_WMA_V1 || codec == MEDIA_CODEC_WMA_V2 ||
           codec == MEDIA_CODEC_WMA_PRO || codec == MEDIA_CODEC_WMA_LOSSLESS;
}

static RuntimeStatus normalize_pcm_format(MediaFormat *format)
{
    if (format->audio.sample_format != AUDIO_SAMPLE_S16 && format->audio.sample_format != AUDIO_SAMPLE_F32) {
        return RUNTIME_STATUS_NOT_SUPPORTED;
    }
    RuntimeStatus status = audio_validate_format(&format->audio);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    uint32_t frame_bytes = format->audio.channels * audio_sample_size(format->audio.sample_format);
    if (format->block_alignment && format->block_alignment != frame_bytes) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    format->block_alignment = frame_bytes;
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus normalize_output_format(MediaFormat *format, uint32_t wma_rate, uint32_t wma_channels)
{
    if (wma_rate && (format->codec != MEDIA_CODEC_PCM || format->audio.sample_rate != wma_rate ||
                     format->audio.channels != wma_channels)) {
        return RUNTIME_STATUS_NOT_SUPPORTED;
    }
    if (format->codec == MEDIA_CODEC_PCM) {
        return normalize_pcm_format(format);
    }
    if (format->codec != MEDIA_CODEC_RAW_VIDEO || format->pixel_format < MEDIA_PIXEL_NV12 ||
        format->pixel_format > MEDIA_PIXEL_UYVY || !format->width || !format->height ||
        format->width > MEDIA_MAX_VIDEO_DIMENSION || format->height > MEDIA_MAX_VIDEO_DIMENSION) {
        return RUNTIME_STATUS_NOT_SUPPORTED;
    }
    return RUNTIME_STATUS_OK;
}

RuntimeStatus media_decoder_open_builtin(const MediaDecoderConfig *config, MediaDecoder **out_decoder)
{
#ifdef CARAFE_HAS_FFMPEG
    return media_decoder_open(&ffmpeg_decoder_ops, NULL, config, out_decoder);
#else
    if (!out_decoder || !config)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    *out_decoder = NULL;
    return RUNTIME_STATUS_NOT_SUPPORTED;
#endif
}

RuntimeStatus media_demuxer_open_builtin(const MediaByteStream *source, const char *url,
                                        MediaDemuxerInfo *out_info, MediaDemuxer **out_demuxer)
{
#ifdef CARAFE_HAS_FFMPEG
    return media_demuxer_open(&ffmpeg_demuxer_ops, NULL, source, url, out_info, out_demuxer);
#else
    (void)url;
    if (!out_demuxer || !source || !out_info)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    *out_demuxer = NULL;
    return RUNTIME_STATUS_NOT_SUPPORTED;
#endif
}

RuntimeStatus media_demuxer_supports_mime(const char *mime_type)
{
    if (!mime_type || !*mime_type)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
#ifdef CARAFE_HAS_FFMPEG
    return ffmpeg_demuxer_ops.supports_mime_type(NULL, mime_type);
#else
    return RUNTIME_STATUS_NOT_SUPPORTED;
#endif
}

static bool valid_decoder_ops(const MediaDecoderOps *operations)
{
    return operations && operations->open && operations->close && operations->push && operations->read &&
           operations->flush && operations->drain && operations->get_output_format &&
           operations->set_output_format && operations->accepts_input;
}

static bool valid_decoder_config(const MediaDecoderConfig *config)
{
    if (!config || !config->input.codec || (!config->codec_data && config->codec_data_size) ||
        config->codec_data_size > MEDIA_MAX_PACKET_BYTES || config->input_queue_capacity > MEDIA_INPUT_PACKET_LIMIT) {
        return false;
    }
    uint32_t alignment = config->output_plane_alignment;
    return alignment <= MEDIA_MAX_PLANE_ALIGNMENT && (!alignment || !(alignment & (alignment - 1)));
}

RuntimeStatus media_decoder_open(const MediaDecoderOps *operations, void *provider,
                                 const MediaDecoderConfig *config, MediaDecoder **out_decoder)
{
    if (!out_decoder) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    *out_decoder = NULL;
    if (!valid_decoder_ops(operations) || !valid_decoder_config(config)) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    MediaDecoderConfig normalized = *config;
    bool wma = is_wma(config->input.codec);
    uint32_t wma_rate = wma ? config->input.audio.sample_rate : 0;
    uint32_t wma_channels = wma ? config->input.audio.channels : 0;
    if (wma && (!config->input.block_alignment || !wma_rate || !wma_channels)) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    RuntimeStatus status = normalize_output_format(&normalized.output, wma_rate, wma_channels);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    MediaDecoder *decoder = calloc(1, sizeof(*decoder));
    if (!decoder) {
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    }
    decoder->operations = *operations;
    decoder->wma_block_alignment = wma ? config->input.block_alignment : 0;
    decoder->wma_rate = wma_rate;
    decoder->wma_channels = wma_channels;
    decoder->output_frame_bytes = normalized.output.codec == MEDIA_CODEC_PCM ? normalized.output.block_alignment : 0;
    status = decoder->operations.open(provider, &normalized, &decoder->codec);
    if (status != RUNTIME_STATUS_OK || !decoder->codec) {
        free(decoder);
        return status == RUNTIME_STATUS_OK ? RUNTIME_STATUS_INTERNAL_ERROR : status;
    }
    *out_decoder = decoder;
    return RUNTIME_STATUS_OK;
}

void media_decoder_close(MediaDecoder *decoder)
{
    if (decoder) {
        decoder->operations.close(decoder->codec);
        free(decoder);
    }
}

RuntimeStatus media_decoder_push(MediaDecoder *decoder, const MediaPacket *packet)
{
    if (!decoder || !packet || !packet->data || !packet->size || packet->size > MEDIA_MAX_PACKET_BYTES) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    if (decoder->wma_block_alignment && packet->size % decoder->wma_block_alignment) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    if (decoder->draining) {
        return RUNTIME_STATUS_BUSY;
    }
    return decoder->operations.push(decoder->codec, packet);
}

static bool valid_read_result(const MediaSample *destination, MediaReadResult result, uint32_t capacity,
                              uint32_t frame_bytes)
{
    if (result == MEDIA_READ_NEED_INPUT || result == MEDIA_READ_END || result == MEDIA_READ_FORMAT_CHANGED) {
        return destination->size == 0;
    }
    return result == MEDIA_READ_SAMPLE && destination->size && destination->size <= capacity &&
           (!frame_bytes || !(destination->size % frame_bytes));
}

static MediaSample prepare_destination(MediaSample *sample, uint32_t frame_bytes)
{
    uint32_t capacity = sample->capacity;
    if (frame_bytes) {
        capacity -= capacity % frame_bytes;
    }
    sample->size = 0;
    sample->flags = 0;
    sample->presentation_time = 0;
    sample->decoding_time = 0;
    sample->duration = 0;
    return (MediaSample){.data = sample->data, .capacity = capacity, .stride = sample->stride};
}

static void copy_sample_metadata(MediaSample *destination, const MediaSample *result)
{
    destination->size = result->size;
    destination->flags = result->flags;
    destination->presentation_time = result->presentation_time;
    destination->decoding_time = result->decoding_time;
    destination->duration = result->duration;
}

RuntimeStatus media_decoder_read(MediaDecoder *decoder, MediaSample *sample, MediaReadResult *out_result)
{
    if (!decoder || !sample || !sample->data || !out_result) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    MediaSample destination = prepare_destination(sample, decoder->output_frame_bytes);
    if (decoder->output_changed) {
        *out_result = MEDIA_READ_FORMAT_CHANGED;
        return RUNTIME_STATUS_OK;
    }
    if (!destination.capacity) {
        return RUNTIME_STATUS_LIMIT_REACHED;
    }
    uint32_t original_capacity = destination.capacity;
    MediaReadResult result = (MediaReadResult)-1;
    RuntimeStatus status = decoder->operations.read(decoder->codec, &destination, &result);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    if (!valid_read_result(&destination, result, original_capacity, decoder->output_frame_bytes)) {
        return RUNTIME_STATUS_IO_ERROR;
    }
    decoder->output_changed = result == MEDIA_READ_FORMAT_CHANGED;
    *out_result = result;
    copy_sample_metadata(sample, &destination);
    return RUNTIME_STATUS_OK;
}

RuntimeStatus media_decoder_get_output_format(MediaDecoder *decoder, MediaFormat *out_format)
{
    if (!decoder || !out_format) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    MediaFormat format = {0};
    RuntimeStatus status = decoder->operations.get_output_format(decoder->codec, &format);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    status = normalize_output_format(&format, decoder->wma_rate, decoder->wma_channels);
    if (status == RUNTIME_STATUS_OK) {
        *out_format = format;
        decoder->output_frame_bytes = format.codec == MEDIA_CODEC_PCM ? format.block_alignment : 0;
        decoder->output_changed = false;
    }
    return status;
}

RuntimeStatus media_decoder_set_output_format(MediaDecoder *decoder, const MediaFormat *format)
{
    if (!decoder || !format) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    MediaFormat normalized = *format;
    RuntimeStatus status = normalize_output_format(&normalized, decoder->wma_rate, decoder->wma_channels);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    status = decoder->operations.set_output_format(decoder->codec, &normalized);
    if (status == RUNTIME_STATUS_OK) {
        decoder->output_frame_bytes = normalized.codec == MEDIA_CODEC_PCM ? normalized.block_alignment : 0;
        decoder->output_changed = false;
    }
    return status;
}

RuntimeStatus media_decoder_accepts_input(MediaDecoder *decoder, uint32_t *out_accepts_input)
{
    if (!decoder || !out_accepts_input) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    *out_accepts_input = 0;
    if (decoder->draining) {
        return RUNTIME_STATUS_OK;
    }
    return decoder->operations.accepts_input(decoder->codec, out_accepts_input);
}

RuntimeStatus media_decoder_drain(MediaDecoder *decoder)
{
    if (!decoder) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    if (decoder->draining) {
        return RUNTIME_STATUS_OK;
    }
    RuntimeStatus status = decoder->operations.drain(decoder->codec);
    if (status == RUNTIME_STATUS_OK) {
        decoder->draining = true;
    }
    return status;
}

RuntimeStatus media_decoder_flush(MediaDecoder *decoder)
{
    if (!decoder) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    RuntimeStatus status = decoder->operations.flush(decoder->codec);
    if (status == RUNTIME_STATUS_OK) {
        decoder->draining = false;
    }
    return status;
}

RuntimeStatus media_demuxer_open(const MediaDemuxerOps *operations, void *provider,
                                 const MediaByteStream *source, const char *url,
                                 MediaDemuxerInfo *out_info, MediaDemuxer **out_demuxer)
{
    if (!out_demuxer) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    *out_demuxer = NULL;
    if (!operations || !operations->open || !operations->close || !operations->read ||
        !operations->seek || !operations->get_track || !source || !source->read_at || !out_info) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    MediaDemuxer *demuxer = calloc(1, sizeof(*demuxer));
    if (!demuxer) {
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    }
    demuxer->operations = *operations;
    demuxer->source = *source;
    *out_info = (MediaDemuxerInfo){0};
    RuntimeStatus status = operations->open(provider, &demuxer->source, url, out_info, &demuxer->provider_session);
    if (status != RUNTIME_STATUS_OK || !demuxer->provider_session) {
        free(demuxer);
        return status == RUNTIME_STATUS_OK ? RUNTIME_STATUS_INTERNAL_ERROR : status;
    }
    demuxer->stream_count = out_info->stream_count;
    out_info->mime_type[sizeof(out_info->mime_type) - 1] = '\0';
    *out_demuxer = demuxer;
    return RUNTIME_STATUS_OK;
}

void media_demuxer_close(MediaDemuxer *demuxer)
{
    if (demuxer) {
        demuxer->operations.close(demuxer->provider_session);
        free(demuxer);
    }
}

RuntimeStatus media_demuxer_read(MediaDemuxer *demuxer, uint32_t stream,
                                 MediaSample *sample, MediaReadResult *out_result)
{
    if (!demuxer || !sample || (!sample->data && sample->capacity) || !out_result ||
        (stream != MEDIA_DEMUX_ANY_STREAM && stream >= demuxer->stream_count)) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    MediaSample destination = prepare_destination(sample, 0);
    MediaReadResult result = (MediaReadResult)-1;
    RuntimeStatus status = demuxer->operations.read(demuxer->provider_session, stream, &destination, &result);
    if (status != RUNTIME_STATUS_OK) {
        if (status == RUNTIME_STATUS_LIMIT_REACHED)
            sample->size = destination.size;
        return status;
    }
    if (!valid_read_result(&destination, result, sample->capacity, 0)) {
        return RUNTIME_STATUS_IO_ERROR;
    }
    *out_result = result;
    copy_sample_metadata(sample, &destination);
    sample->stream_index = destination.stream_index;
    return RUNTIME_STATUS_OK;
}

RuntimeStatus media_demuxer_seek(MediaDemuxer *demuxer, int64_t timestamp)
{
    if (!demuxer) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    return demuxer->operations.seek(demuxer->provider_session, timestamp);
}

RuntimeStatus media_demuxer_enable_track(MediaDemuxer *demuxer, uint32_t stream, int enabled)
{
    if (!demuxer || stream >= demuxer->stream_count)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    return demuxer->operations.enable_track ?
           demuxer->operations.enable_track(demuxer->provider_session, stream, enabled) : RUNTIME_STATUS_NOT_SUPPORTED;
}

RuntimeStatus media_demuxer_get_track(MediaDemuxer *demuxer, uint32_t stream, MediaTrackInfo *out_track,
                                      void *codec_data, uint32_t capacity, uint32_t *out_codec_data_size)
{
    if (!demuxer || stream >= demuxer->stream_count || !out_track || !out_codec_data_size ||
        (capacity && !codec_data)) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    *out_track = (MediaTrackInfo){0};
    *out_codec_data_size = 0;
    RuntimeStatus status = demuxer->operations.get_track(demuxer->provider_session, stream, out_track,
                                                        codec_data, capacity, out_codec_data_size);
    if (status == RUNTIME_STATUS_OK && *out_codec_data_size > capacity) {
        return RUNTIME_STATUS_IO_ERROR;
    }
    out_track->language[sizeof(out_track->language) - 1] = '\0';
    out_track->name[sizeof(out_track->name) - 1] = '\0';
    return status;
}
