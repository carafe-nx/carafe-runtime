#include "ffmpeg_provider.h"

#ifdef CARAFE_HAS_FFMPEG
#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include <libavutil/imgutils.h>
#include <libavutil/mem.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>

const AVRational ffmpeg_media_time_base = {1, 10000000};

typedef struct FfmpegDecoder {
    AVCodecContext *context;
    AVPacket *pending;
    AVFrame *frame;
    SwrContext *resampler;
    struct SwsContext *scaler;
    AVChannelLayout resampler_layout;
    int resampler_format, resampler_rate;
    MediaFormat output;
    uint8_t *pcm;
    unsigned pcm_capacity, pcm_size, pcm_offset;
    unsigned packet_offset, coded_block_size, alignment;
    int64_t next_pts, pcm_pts;
    bool draining, drain_sent, frame_ready;
} FfmpegDecoder;

enum AVCodecID ffmpeg_codec_id(uint32_t codec, AudioSampleFormat format)
{
    switch (codec) {
    case MEDIA_CODEC_WMA_V1: return AV_CODEC_ID_WMAV1;
    case MEDIA_CODEC_WMA_V2: return AV_CODEC_ID_WMAV2;
    case MEDIA_CODEC_WMA_PRO: return AV_CODEC_ID_WMAPRO;
    case MEDIA_CODEC_WMA_LOSSLESS: return AV_CODEC_ID_WMALOSSLESS;
    case MEDIA_CODEC_AAC: return AV_CODEC_ID_AAC;
    case MEDIA_CODEC_H264: return AV_CODEC_ID_H264;
    case MEDIA_CODEC_MP3: return AV_CODEC_ID_MP3;
    case MEDIA_CODEC_WMV1: return AV_CODEC_ID_WMV1;
    case MEDIA_CODEC_WMV2: return AV_CODEC_ID_WMV2;
    case MEDIA_CODEC_WMV3: return AV_CODEC_ID_WMV3;
    case MEDIA_CODEC_VC1: return AV_CODEC_ID_VC1;
    case MEDIA_CODEC_MPEG4: return AV_CODEC_ID_MPEG4;
    case MEDIA_CODEC_MPEG2_VIDEO: return AV_CODEC_ID_MPEG2VIDEO;
    case MEDIA_CODEC_MPEG1_VIDEO: return AV_CODEC_ID_MPEG1VIDEO;
    case MEDIA_CODEC_PCM:
        switch (format) {
        case AUDIO_SAMPLE_U8: return AV_CODEC_ID_PCM_U8;
        case AUDIO_SAMPLE_S16: return AV_CODEC_ID_PCM_S16LE;
        case AUDIO_SAMPLE_S24: return AV_CODEC_ID_PCM_S24LE;
        case AUDIO_SAMPLE_S32: return AV_CODEC_ID_PCM_S32LE;
        case AUDIO_SAMPLE_F32: return AV_CODEC_ID_PCM_F32LE;
        default: break;
        }
        break;
    default: break;
    }
    return AV_CODEC_ID_NONE;
}

RuntimeStatus ffmpeg_status(int result)
{
    switch (result) {
    case AVERROR(ENOMEM): return RUNTIME_STATUS_OUT_OF_MEMORY;
    case AVERROR(EINVAL): return RUNTIME_STATUS_INVALID_ARGUMENT;
    case AVERROR_DECODER_NOT_FOUND:
    case AVERROR(ENOSYS): return RUNTIME_STATUS_NOT_SUPPORTED;
    default: return result < 0 ? RUNTIME_STATUS_IO_ERROR : RUNTIME_STATUS_OK;
    }
}

static void reset_resampler(FfmpegDecoder *decoder)
{
    swr_free(&decoder->resampler);
    av_channel_layout_uninit(&decoder->resampler_layout);
}

static void close_decoder(void *session)
{
    FfmpegDecoder *decoder = session;
    reset_resampler(decoder);
    sws_freeContext(decoder->scaler);
    av_free(decoder->pcm);
    av_frame_free(&decoder->frame);
    av_packet_free(&decoder->pending);
    avcodec_free_context(&decoder->context);
    free(decoder);
}

static bool supported_output(const AVCodec *codec, const MediaFormat *output)
{
    return (codec->type == AVMEDIA_TYPE_AUDIO && output->codec == MEDIA_CODEC_PCM) ||
           (codec->type == AVMEDIA_TYPE_VIDEO && output->codec == MEDIA_CODEC_RAW_VIDEO);
}

static void set_coded_format(AVCodecContext *context, const MediaFormat *input)
{
    context->pkt_timebase = ffmpeg_media_time_base;
    context->thread_count = 1;
    context->block_align = (int)input->block_alignment;
    context->bits_per_coded_sample = (int)input->coded_bits_per_sample;
    context->bit_rate = (int64_t)input->bit_rate;
    context->sample_rate = (int)input->audio.sample_rate;
    if (input->audio.channel_mask)
        av_channel_layout_from_mask(&context->ch_layout, input->audio.channel_mask);
    else if (input->audio.channels)
        av_channel_layout_default(&context->ch_layout, (int)input->audio.channels);
    context->width = (int)input->width;
    context->height = (int)input->height;
}

static RuntimeStatus open_decoder(void *provider, const MediaDecoderConfig *config, void **out_session)
{
    (void)provider;
    const MediaFormat *input = &config->input;
    const AVCodec *codec = avcodec_find_decoder(ffmpeg_codec_id(input->codec, input->audio.sample_format));
    if (!codec || !supported_output(codec, &config->output))
        return RUNTIME_STATUS_NOT_SUPPORTED;
    if (input->width > 8192 || input->height > 8192 || input->audio.channels > AUDIO_MAX_CHANNELS ||
        input->audio.sample_rate > AUDIO_MAX_SAMPLE_RATE || input->block_alignment > INT_MAX ||
        input->coded_bits_per_sample > INT_MAX || input->bit_rate > INT64_MAX)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    FfmpegDecoder *decoder = calloc(1, sizeof(*decoder));
    if (!decoder)
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    decoder->context = avcodec_alloc_context3(codec);
    decoder->pending = av_packet_alloc();
    decoder->frame = av_frame_alloc();
    if (!decoder->context || !decoder->pending || !decoder->frame) {
        close_decoder(decoder);
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    }
    set_coded_format(decoder->context, input);
    if (config->codec_data_size) {
        decoder->context->extradata = av_mallocz(config->codec_data_size + AV_INPUT_BUFFER_PADDING_SIZE);
        if (!decoder->context->extradata) {
            close_decoder(decoder);
            return RUNTIME_STATUS_OUT_OF_MEMORY;
        }
        memcpy(decoder->context->extradata, config->codec_data, config->codec_data_size);
        decoder->context->extradata_size = (int)config->codec_data_size;
    }
    int result = avcodec_open2(decoder->context, codec, NULL);
    if (result < 0) {
        close_decoder(decoder);
        return result == AVERROR(ENOMEM) ? RUNTIME_STATUS_OUT_OF_MEMORY : RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    decoder->output = config->output;
    decoder->alignment = config->output_plane_alignment ? config->output_plane_alignment : 1;
    decoder->next_pts = AV_NOPTS_VALUE;
    if (input->codec >= MEDIA_CODEC_WMA_V1 && input->codec <= MEDIA_CODEC_WMA_LOSSLESS)
        decoder->coded_block_size = input->block_alignment;
    *out_session = decoder;
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus push_packet(void *session, const MediaPacket *packet)
{
    FfmpegDecoder *decoder = session;
    if (decoder->pending->size || decoder->frame_ready || decoder->pcm_size || decoder->draining)
        return RUNTIME_STATUS_BUSY;
    int result = av_new_packet(decoder->pending, (int)packet->size);
    if (result < 0)
        return ffmpeg_status(result);
    memcpy(decoder->pending->data, packet->data, packet->size);
    decoder->pending->pts = packet->flags & MEDIA_SAMPLE_HAS_PTS ? packet->presentation_time : AV_NOPTS_VALUE;
    decoder->pending->dts = packet->flags & MEDIA_SAMPLE_HAS_DTS ? packet->decoding_time : AV_NOPTS_VALUE;
    decoder->pending->duration = (packet->flags & MEDIA_SAMPLE_HAS_DURATION) && packet->duration <= INT64_MAX ?
                                 (int64_t)packet->duration : 0;
    if (packet->flags & MEDIA_SAMPLE_SYNC_POINT)
        decoder->pending->flags |= AV_PKT_FLAG_KEY;
    decoder->packet_offset = 0;
    return RUNTIME_STATUS_OK;
}

static int send_pending(FfmpegDecoder *decoder)
{
    AVPacket *packet = decoder->pending;
    if (!decoder->coded_block_size || (unsigned)packet->size == decoder->coded_block_size) {
        int result = avcodec_send_packet(decoder->context, packet);
        if (result >= 0)
            av_packet_unref(packet);
        return result;
    }
    AVPacket *block = av_packet_alloc();
    if (!block)
        return AVERROR(ENOMEM);
    int result = av_new_packet(block, (int)decoder->coded_block_size);
    if (result >= 0) {
        memcpy(block->data, packet->data + decoder->packet_offset, decoder->coded_block_size);
        if (!decoder->packet_offset) {
            block->pts = packet->pts;
            block->dts = packet->dts;
            block->flags = packet->flags;
        }
        result = avcodec_send_packet(decoder->context, block);
        if (result >= 0) {
            decoder->packet_offset += decoder->coded_block_size;
            if (decoder->packet_offset == (unsigned)packet->size)
                av_packet_unref(packet);
        }
    }
    av_packet_free(&block);
    return result;
}

static int receive_frame(FfmpegDecoder *decoder)
{
    if (decoder->frame_ready)
        return 0;
    for (;;) {
        int result = avcodec_receive_frame(decoder->context, decoder->frame);
        if (result != AVERROR(EAGAIN)) {
            decoder->frame_ready = result >= 0;
            return result;
        }
        if (decoder->pending->size) {
            int64_t pts = decoder->pending->pts;
            bool first_block = decoder->packet_offset == 0;
            result = send_pending(decoder);
            if (result >= 0 && first_block && decoder->coded_block_size && pts != AV_NOPTS_VALUE)
                decoder->next_pts = pts;
        } else if (decoder->draining && !decoder->drain_sent) {
            result = avcodec_send_packet(decoder->context, NULL);
            if (result >= 0 || result == AVERROR_EOF)
                decoder->drain_sent = true;
        } else {
            return decoder->drain_sent ? AVERROR_EOF : result;
        }
        if (result < 0) {
            av_packet_unref(decoder->pending);
            return result == AVERROR(EAGAIN) ? AVERROR_INVALIDDATA : result;
        }
    }
}

static int configure_resampler(FfmpegDecoder *decoder, AVFrame *frame)
{
    if (decoder->resampler && frame->format == decoder->resampler_format &&
        frame->sample_rate == decoder->resampler_rate &&
        av_channel_layout_compare(&frame->ch_layout, &decoder->resampler_layout) == 0)
        return 0;
    reset_resampler(decoder);
    AVChannelLayout output_layout;
    if (decoder->output.audio.channel_mask)
        av_channel_layout_from_mask(&output_layout, decoder->output.audio.channel_mask);
    else
        av_channel_layout_default(&output_layout, (int)decoder->output.audio.channels);
    enum AVSampleFormat format = decoder->output.audio.sample_format == AUDIO_SAMPLE_F32 ?
                                 AV_SAMPLE_FMT_FLT : AV_SAMPLE_FMT_S16;
    int result = swr_alloc_set_opts2(&decoder->resampler, &output_layout, format, (int)decoder->output.audio.sample_rate,
                                    &frame->ch_layout, frame->format, frame->sample_rate, 0, NULL);
    av_channel_layout_uninit(&output_layout);
    if (result >= 0)
        result = swr_init(decoder->resampler);
    if (result >= 0)
        result = av_channel_layout_copy(&decoder->resampler_layout, &frame->ch_layout);
    if (result < 0)
        reset_resampler(decoder);
    decoder->resampler_format = frame->format;
    decoder->resampler_rate = frame->sample_rate;
    return result;
}

static int64_t pcm_time(const FfmpegDecoder *decoder, unsigned bytes)
{
    return av_rescale_q(bytes / decoder->output.block_alignment,
                        (AVRational){1, (int)decoder->output.audio.sample_rate}, ffmpeg_media_time_base);
}

static int convert_pcm(FfmpegDecoder *decoder, AVFrame *frame)
{
    int result = frame ? configure_resampler(decoder, frame) : 0;
    if (result < 0 || !decoder->resampler)
        return result;
    int frames = frame ? frame->nb_samples : 0;
    int maximum = swr_get_out_samples(decoder->resampler, frames);
    if (maximum <= 0)
        return maximum;
    uint32_t frame_bytes = decoder->output.block_alignment;
    if ((unsigned)maximum > INT_MAX / frame_bytes)
        return AVERROR(ENOMEM);
    av_fast_malloc(&decoder->pcm, &decoder->pcm_capacity, (unsigned)maximum * frame_bytes);
    if (!decoder->pcm)
        return AVERROR(ENOMEM);
    result = swr_convert(decoder->resampler, &decoder->pcm, maximum,
                         frame ? (const uint8_t **)frame->extended_data : NULL, frames);
    if (result <= 0)
        return result;
    decoder->pcm_size = (unsigned)result * frame_bytes;
    decoder->pcm_offset = 0;
    decoder->pcm_pts = frame && frame->best_effort_timestamp != AV_NOPTS_VALUE ?
                       frame->best_effort_timestamp : decoder->next_pts;
    decoder->next_pts = decoder->pcm_pts == AV_NOPTS_VALUE ? AV_NOPTS_VALUE :
                        av_sat_add64(decoder->pcm_pts, pcm_time(decoder, decoder->pcm_size));
    return result;
}

static RuntimeStatus read_pcm(FfmpegDecoder *decoder, MediaSample *sample, MediaReadResult *out_result)
{
    while (!decoder->pcm_size) {
        int result = receive_frame(decoder);
        if (result == AVERROR(EAGAIN)) {
            *out_result = MEDIA_READ_NEED_INPUT;
            return RUNTIME_STATUS_OK;
        }
        if (result == AVERROR_EOF) {
            result = convert_pcm(decoder, NULL);
            if (!result) {
                *out_result = MEDIA_READ_END;
                return RUNTIME_STATUS_OK;
            }
        } else if (result >= 0) {
            result = convert_pcm(decoder, decoder->frame);
            av_frame_unref(decoder->frame);
            decoder->frame_ready = false;
        }
        if (result < 0)
            return ffmpeg_status(result);
    }
    unsigned remaining = decoder->pcm_size - decoder->pcm_offset;
    sample->size = remaining < sample->capacity ? remaining : sample->capacity;
    memcpy(sample->data, decoder->pcm + decoder->pcm_offset, sample->size);
    int64_t start = pcm_time(decoder, decoder->pcm_offset);
    decoder->pcm_offset += sample->size;
    sample->duration = (uint64_t)(pcm_time(decoder, decoder->pcm_offset) - start);
    sample->flags = MEDIA_SAMPLE_HAS_DURATION | MEDIA_SAMPLE_SYNC_POINT;
    if (decoder->pcm_pts != AV_NOPTS_VALUE) {
        sample->presentation_time = av_sat_add64(decoder->pcm_pts, start);
        sample->flags |= MEDIA_SAMPLE_HAS_PTS;
    }
    if (decoder->pcm_offset == decoder->pcm_size)
        decoder->pcm_size = 0;
    else
        sample->flags |= MEDIA_SAMPLE_INCOMPLETE;
    *out_result = MEDIA_READ_SAMPLE;
    return RUNTIME_STATUS_OK;
}

static enum AVPixelFormat pixel_format(MediaPixelFormat format)
{
    switch (format) {
    case MEDIA_PIXEL_NV12: return AV_PIX_FMT_NV12;
    case MEDIA_PIXEL_I420:
    case MEDIA_PIXEL_YV12: return AV_PIX_FMT_YUV420P;
    case MEDIA_PIXEL_YUY2: return AV_PIX_FMT_YUYV422;
    case MEDIA_PIXEL_BGRA: return AV_PIX_FMT_BGRA;
    case MEDIA_PIXEL_BGR24: return AV_PIX_FMT_BGR24;
    case MEDIA_PIXEL_UYVY: return AV_PIX_FMT_UYVY422;
    default: return AV_PIX_FMT_NONE;
    }
}

static RuntimeStatus read_video(FfmpegDecoder *decoder, MediaSample *sample, MediaReadResult *out_result)
{
    int result = receive_frame(decoder);
    if (result == AVERROR(EAGAIN) || result == AVERROR_EOF) {
        *out_result = result == AVERROR(EAGAIN) ? MEDIA_READ_NEED_INPUT : MEDIA_READ_END;
        return RUNTIME_STATUS_OK;
    }
    if (result < 0)
        return ffmpeg_status(result);
    AVFrame *frame = decoder->frame;
    int width = (int)decoder->output.width, height = (int)decoder->output.height;
    enum AVPixelFormat format = pixel_format(decoder->output.pixel_format);
    result = av_image_get_buffer_size(format, width, height, (int)decoder->alignment);
    if (result < 0)
        return ffmpeg_status(result);
    if ((uint32_t)result > sample->capacity)
        return RUNTIME_STATUS_LIMIT_REACHED;
    uint8_t *planes[4];
    int strides[4];
    result = av_image_fill_arrays(planes, strides, sample->data, format, width, height, (int)decoder->alignment);
    if (result < 0)
        return ffmpeg_status(result);
    if (decoder->output.pixel_format == MEDIA_PIXEL_YV12) {
        uint8_t *chroma = planes[1];
        planes[1] = planes[2];
        planes[2] = chroma;
    }
    decoder->scaler = sws_getCachedContext(decoder->scaler, frame->width, frame->height, frame->format,
                                          width, height, format, SWS_BILINEAR, NULL, NULL, NULL);
    if (!decoder->scaler)
        return RUNTIME_STATUS_NOT_SUPPORTED;
    if (sws_scale(decoder->scaler, (const uint8_t *const *)frame->data, frame->linesize, 0, frame->height,
                  planes, strides) != height)
        return RUNTIME_STATUS_IO_ERROR;
    sample->size = (uint32_t)result;
    if (frame->best_effort_timestamp != AV_NOPTS_VALUE) {
        sample->presentation_time = frame->best_effort_timestamp;
        sample->flags |= MEDIA_SAMPLE_HAS_PTS;
    }
#if LIBAVUTIL_VERSION_MAJOR >= 58
    int64_t duration = frame->duration;
    bool key = (frame->flags & AV_FRAME_FLAG_KEY) != 0;
#else
    int64_t duration = frame->pkt_duration;
    bool key = frame->key_frame;
#endif
    if (duration > 0) {
        sample->duration = (uint64_t)duration;
        sample->flags |= MEDIA_SAMPLE_HAS_DURATION;
    }
    if (key)
        sample->flags |= MEDIA_SAMPLE_SYNC_POINT;
    av_frame_unref(frame);
    decoder->frame_ready = false;
    *out_result = MEDIA_READ_SAMPLE;
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus read_sample(void *session, MediaSample *sample, MediaReadResult *out_result)
{
    FfmpegDecoder *decoder = session;
    return decoder->output.codec == MEDIA_CODEC_PCM ? read_pcm(decoder, sample, out_result) :
                                                    read_video(decoder, sample, out_result);
}

static RuntimeStatus flush_decoder(void *session)
{
    FfmpegDecoder *decoder = session;
    avcodec_flush_buffers(decoder->context);
    av_packet_unref(decoder->pending);
    av_frame_unref(decoder->frame);
    reset_resampler(decoder);
    decoder->pcm_size = decoder->pcm_offset = decoder->packet_offset = 0;
    decoder->next_pts = AV_NOPTS_VALUE;
    decoder->draining = decoder->drain_sent = decoder->frame_ready = false;
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus drain_decoder(void *session)
{
    FfmpegDecoder *decoder = session;
    decoder->draining = true;
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus get_output(void *session, MediaFormat *out_format)
{
    FfmpegDecoder *decoder = session;
    *out_format = decoder->output;
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus set_output(void *session, const MediaFormat *format)
{
    FfmpegDecoder *decoder = session;
    if (!supported_output(decoder->context->codec, format))
        return RUNTIME_STATUS_NOT_SUPPORTED;
    if (decoder->pcm_size)
        return RUNTIME_STATUS_BUSY;
    reset_resampler(decoder);
    decoder->output = *format;
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus accepts_input(void *session, uint32_t *out_accepts)
{
    FfmpegDecoder *decoder = session;
    *out_accepts = !decoder->draining && !decoder->pending->size && !decoder->frame_ready && !decoder->pcm_size;
    return RUNTIME_STATUS_OK;
}

const MediaDecoderOps ffmpeg_decoder_ops = {
    .open = open_decoder, .close = close_decoder, .push = push_packet, .read = read_sample,
    .flush = flush_decoder, .drain = drain_decoder, .get_output_format = get_output,
    .set_output_format = set_output, .accepts_input = accepts_input
};
#endif

int media_decoder_codec_available(uint32_t codec)
{
#ifdef CARAFE_HAS_FFMPEG
    return avcodec_find_decoder(ffmpeg_codec_id(codec, AUDIO_SAMPLE_S16)) != NULL;
#else
    (void)codec;
    return 0;
#endif
}
