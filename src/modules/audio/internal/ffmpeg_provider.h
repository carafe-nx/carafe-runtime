#ifndef CARAFE_AUDIO_FFMPEG_PROVIDER_H
#define CARAFE_AUDIO_FFMPEG_PROVIDER_H

#include "audio.h"

#ifdef CARAFE_HAS_FFMPEG
#include <libavcodec/avcodec.h>

extern const MediaDecoderOps ffmpeg_decoder_ops;
extern const MediaDemuxerOps ffmpeg_demuxer_ops;
extern const AVRational ffmpeg_media_time_base;
enum AVCodecID ffmpeg_codec_id(uint32_t codec, AudioSampleFormat format);
RuntimeStatus ffmpeg_status(int result);
#endif

#endif
