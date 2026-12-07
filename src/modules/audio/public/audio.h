#ifndef CARAFE_MODULE_AUDIO_H
#define CARAFE_MODULE_AUDIO_H

#include <stdint.h>

#include "module.h"

#ifdef __cplusplus
extern "C" {
#endif

extern const RuntimeModule audio_module;

enum {
    AUDIO_OUTPUT_RATE = 48000,
    AUDIO_OUTPUT_PERIOD_FRAMES = AUDIO_OUTPUT_RATE / 100,
    AUDIO_OUTPUT_PERIOD_COUNT = 4,
    AUDIO_MAX_CHANNELS = 8,
    AUDIO_MAX_SAMPLE_RATE = 192000,
    AUDIO_MAX_BUFFER_SECONDS = 2,
    AUDIO_STREAM_INVALID = 0
};

typedef uint64_t AudioStreamHandle;

typedef enum AudioSampleFormat {
    AUDIO_SAMPLE_U8 = 1,
    AUDIO_SAMPLE_S16,
    AUDIO_SAMPLE_S24,
    AUDIO_SAMPLE_S32,
    AUDIO_SAMPLE_F32
} AudioSampleFormat;

typedef struct AudioFormat {
    uint32_t sample_rate;
    uint32_t channels;
    AudioSampleFormat sample_format;
    uint32_t channel_mask;
} AudioFormat;

typedef struct AudioOutputFrame {
    int16_t left;
    int16_t right;
} AudioOutputFrame;

typedef enum AudioResamplingQuality {
    AUDIO_RESAMPLING_LINEAR = 0,
    AUDIO_RESAMPLING_SINC
} AudioResamplingQuality;

typedef struct AudioStreamConfig {
    AudioFormat format;
    uint32_t source_capacity_frames;
    AudioResamplingQuality resampling_quality;
    uint32_t event_driven;
} AudioStreamConfig;

typedef struct AudioStreamState {
    uint32_t running;
    uint32_t source_capacity_frames;
    uint32_t source_pending_frames;
    uint32_t source_available_frames;
    uint64_t source_written_frames;
    uint64_t source_played_frames;
    uint32_t output_pending_frames;
    uint32_t output_submitted_frames;
    uint64_t output_played_frames;
    uint64_t device_played_frames;
    uint64_t underruns;
    uint64_t overruns;
} AudioStreamState;

/* Callbacks are synchronous and must not reenter audio. Open yields an owned device.
 * Submit copies up to one stereo S16 period before returning. Reclaim reports completed
 * submissions in FIFO order since the previous reclaim. A failed submit changes no queue.
 * Close discards outstanding submissions and releases the device.
 */
typedef struct AudioBackendOps {
    RuntimeStatus (*open)(void *backend_context, void **out_device);
    RuntimeStatus (*start)(void *device);
    RuntimeStatus (*submit)(void *device, const AudioOutputFrame *frames, uint32_t frame_count);
    RuntimeStatus (*reclaim)(void *device, uint32_t *out_periods);
    void (*close)(void *device);
} AudioBackendOps;

/* Selects the output backend before any streams exist. Copies ops, borrows backend_context.
 * NULL ops restore the platform backend, which is unsupported on hosts.
 */
RuntimeStatus audio_set_backend(RuntimeContext *runtime, const AudioBackendOps *operations,
                                void *backend_context);

/* Accepts packed interleaved little-endian PCM or IEEE float. Channel mask uses Windows speaker
 * bits in increasing order. Zero selects the default mono or stereo layout.
 */
RuntimeStatus audio_validate_format(const AudioFormat *format);

/* Opens a stopped output stream. A non-NULL owner is borrowed until close or process exit.
 * Handles belong to the runtime and cease to be valid on close, owner exit or shutdown.
 */
RuntimeStatus audio_stream_open(RuntimeContext *runtime, GuestProcess *owner,
                                const AudioStreamConfig *config, AudioStreamHandle *out_stream);

/* Applies the product of master, stream and session volumes to subsequently written frames.
 * Both arrays contain one value per source channel and are borrowed only during the call.
 */
RuntimeStatus audio_stream_set_volumes(RuntimeContext *runtime, AudioStreamHandle handle, float master_volume,
                                       const float *stream_volumes, const float *session_volumes);

/* Registers one event for an event-driven stream and takes ownership on success.
 * The cadence callback and release must not reenter audio. Close and stop serialize with notification.
 */
RuntimeStatus audio_stream_set_event(RuntimeContext *runtime, AudioStreamHandle stream,
                                    void (*signal_ready)(void *), void (*release_event)(void *), void *event);

/* Returns INVALID_ARGUMENT if an event-driven stream has no registered event. */
RuntimeStatus audio_stream_start(RuntimeContext *runtime, AudioStreamHandle stream);

/* Stops new submissions. Already mixed periods may complete while other streams run.
 * Stopping the last running stream drops unplayed device periods but preserves stream data.
 */
RuntimeStatus audio_stream_stop(RuntimeContext *runtime, AudioStreamHandle stream);

/* Clears counters, phase and queued data. Returns BUSY if the stream runs.
 * Already mixed device periods cannot be withdrawn from other running streams.
 */
RuntimeStatus audio_stream_reset(RuntimeContext *runtime, AudioStreamHandle stream);
RuntimeStatus audio_stream_close(RuntimeContext *runtime, AudioStreamHandle stream);

/* Copies all requested source frames or returns LIMIT_REACHED without accepting any.
 * NULL samples supply silent source frames. Writes are allowed before start and while stopped.
 */
RuntimeStatus audio_stream_write(RuntimeContext *runtime, AudioStreamHandle stream,
                                 const void *samples, uint32_t source_frames);

/* Returns counts as of the most recent pump. Source counts use the source rate.
 * The device count uses AUDIO_OUTPUT_RATE and is shared by all streams.
 */
RuntimeStatus audio_stream_get_state(RuntimeContext *runtime, AudioStreamHandle stream,
                                     AudioStreamState *out_state);

/* Reclaims played periods and submits pending mix without waiting for playback. Safe to call
 * concurrently with stream operations. Drive regularly while playback is active.
 */
RuntimeStatus audio_pump(RuntimeContext *runtime);

typedef struct MediaDecoder MediaDecoder;
typedef struct MediaDemuxer MediaDemuxer;

typedef enum MediaCodec {
    MEDIA_CODEC_PCM = 1,
    MEDIA_CODEC_WMA_V1,
    MEDIA_CODEC_WMA_V2,
    MEDIA_CODEC_WMA_PRO,
    MEDIA_CODEC_WMA_LOSSLESS,
    MEDIA_CODEC_AAC,
    MEDIA_CODEC_H264,
    MEDIA_CODEC_RAW_VIDEO,
    MEDIA_CODEC_MP3,
    MEDIA_CODEC_WMV1,
    MEDIA_CODEC_WMV2,
    MEDIA_CODEC_WMV3,
    MEDIA_CODEC_VC1,
    MEDIA_CODEC_MPEG4,
    MEDIA_CODEC_MPEG2_VIDEO,
    MEDIA_CODEC_MPEG1_VIDEO
} MediaCodec;

typedef enum MediaPixelFormat {
    MEDIA_PIXEL_NV12 = 1,
    MEDIA_PIXEL_I420,
    MEDIA_PIXEL_YV12,
    MEDIA_PIXEL_YUY2,
    MEDIA_PIXEL_BGRA,
    MEDIA_PIXEL_BGR24,
    MEDIA_PIXEL_UYVY
} MediaPixelFormat;

typedef struct MediaFormat {
    uint32_t codec;
    AudioFormat audio;
    uint32_t block_alignment;
    uint32_t coded_bits_per_sample;
    uint64_t bit_rate;
    uint32_t width;
    uint32_t height;
    MediaPixelFormat pixel_format;
    uint32_t frame_rate_numerator;
    uint32_t frame_rate_denominator;
} MediaFormat;

typedef struct MediaDecoderConfig {
    MediaFormat input;
    MediaFormat output;
    const void *codec_data;
    uint32_t codec_data_size;
    uint32_t input_queue_capacity;
    uint32_t output_plane_alignment;
} MediaDecoderConfig;

typedef enum MediaSampleFlags {
    MEDIA_SAMPLE_HAS_PTS = 1u << 0,
    MEDIA_SAMPLE_HAS_DTS = 1u << 1,
    MEDIA_SAMPLE_HAS_DURATION = 1u << 2,
    MEDIA_SAMPLE_SYNC_POINT = 1u << 3,
    MEDIA_SAMPLE_INCOMPLETE = 1u << 4,
    MEDIA_SAMPLE_DISCONTINUITY = 1u << 5,
    MEDIA_SAMPLE_PRESERVE_TIMESTAMPS = 1u << 6
} MediaSampleFlags;

/* Encoded packet framing. Times and durations are in 100 ns units when flagged. */
typedef struct MediaPacket {
    const void *data;
    uint32_t size;
    uint32_t flags;
    int64_t presentation_time;
    int64_t decoding_time;
    uint64_t duration;
} MediaPacket;

/* Caller-owned destination. The provider fills size and timing; stride is zero for default. */
typedef struct MediaSample {
    void *data;
    uint32_t capacity;
    uint32_t stride;
    uint32_t size;
    uint32_t flags;
    uint32_t stream_index;
    int64_t presentation_time;
    int64_t decoding_time;
    uint64_t duration;
} MediaSample;

typedef enum MediaReadResult {
    MEDIA_READ_SAMPLE = 0,
    MEDIA_READ_NEED_INPUT,
    MEDIA_READ_END,
    MEDIA_READ_FORMAT_CHANGED
} MediaReadResult;

/* Ops return RuntimeStatus and may not retain config, packet or sample storage. The session
 * owns the codec returned by open. On BUSY input was not accepted. Read reports need-input,
 * end and format changes separately from errors and does not consume output on LIMIT_REACHED.
 */
typedef struct MediaDecoderOps {
    RuntimeStatus (*open)(void *provider, const MediaDecoderConfig *config, void **out_codec);
    void (*close)(void *codec);
    RuntimeStatus (*push)(void *codec, const MediaPacket *packet);
    RuntimeStatus (*read)(void *codec, MediaSample *sample, MediaReadResult *out_result);
    RuntimeStatus (*flush)(void *codec);
    RuntimeStatus (*drain)(void *codec);
    RuntimeStatus (*get_output_format)(void *codec, MediaFormat *out_format);
    RuntimeStatus (*set_output_format)(void *codec, const MediaFormat *format);
    RuntimeStatus (*accepts_input)(void *codec, uint32_t *out_accepts_input);
} MediaDecoderOps;

/* Copies ops and creates an owned session. Callers serialize all operations on a session. */
RuntimeStatus media_decoder_open(const MediaDecoderOps *operations, void *provider,
                                 const MediaDecoderConfig *config, MediaDecoder **out_decoder);
RuntimeStatus media_decoder_open_builtin(const MediaDecoderConfig *config, MediaDecoder **out_decoder);
int media_decoder_codec_available(uint32_t codec);
void media_decoder_close(MediaDecoder *decoder);

/* A WMA packet must be a nonempty multiple of the configured coded block size. */
RuntimeStatus media_decoder_push(MediaDecoder *decoder, const MediaPacket *packet);

/* PCM reads return complete frames. A format change requires querying the new output format. */
RuntimeStatus media_decoder_read(MediaDecoder *decoder, MediaSample *sample, MediaReadResult *out_result);
RuntimeStatus media_decoder_get_output_format(MediaDecoder *decoder, MediaFormat *out_format);
RuntimeStatus media_decoder_set_output_format(MediaDecoder *decoder, const MediaFormat *format);
RuntimeStatus media_decoder_accepts_input(MediaDecoder *decoder, uint32_t *out_accepts_input);

/* Drain prohibits further input until flush. Flush clears queued data and restores input. */
RuntimeStatus media_decoder_drain(MediaDecoder *decoder);
RuntimeStatus media_decoder_flush(MediaDecoder *decoder);

/* Absolute-offset read over a borrowed stream. A short read is allowed and zero bytes signal EOF. */
typedef struct MediaByteStream {
    void *context;
    uint64_t length;
    RuntimeStatus (*read_at)(void *context, uint64_t offset, void *destination,
                             uint32_t capacity, uint32_t *out_size);
} MediaByteStream;

typedef struct MediaDemuxerInfo {
    uint32_t stream_count;
    uint64_t duration;
    int64_t start_time;
    char mime_type[256];
} MediaDemuxerInfo;

typedef struct MediaTrackInfo {
    MediaFormat format;
    uint64_t duration;
    char language[32];
    char name[256];
} MediaTrackInfo;

/* The provider borrows the byte stream until close. Other parameters are borrowed for the call.
 * Read returns encoded samples from the specified stream index. Track format data
 * reports the required size on LIMIT_REACHED without writing past capacity.
 */
typedef struct MediaDemuxerOps {
    RuntimeStatus (*supports_mime_type)(void *provider, const char *mime_type);
    RuntimeStatus (*open)(void *provider, const MediaByteStream *source, const char *url,
                          MediaDemuxerInfo *out_info, void **out_demuxer);
    void (*close)(void *demuxer);
    RuntimeStatus (*read)(void *demuxer, uint32_t stream, MediaSample *sample, MediaReadResult *out_result);
    RuntimeStatus (*seek)(void *demuxer, int64_t timestamp);
    RuntimeStatus (*get_track)(void *demuxer, uint32_t stream, MediaTrackInfo *out_track,
                               void *codec_data, uint32_t capacity, uint32_t *out_codec_data_size);
    RuntimeStatus (*enable_track)(void *demuxer, uint32_t stream, int enabled);
} MediaDemuxerOps;

#define MEDIA_DEMUX_ANY_STREAM UINT32_MAX

/* The demuxer copies ops and source, borrows the source context and owns the returned session.
 * Callers serialize operations on a session. Times are in 100 ns units.
 */
RuntimeStatus media_demuxer_open(const MediaDemuxerOps *operations, void *provider,
                                 const MediaByteStream *source, const char *url,
                                 MediaDemuxerInfo *out_info, MediaDemuxer **out_demuxer);
RuntimeStatus media_demuxer_open_builtin(const MediaByteStream *source, const char *url,
                                        MediaDemuxerInfo *out_info, MediaDemuxer **out_demuxer);
RuntimeStatus media_demuxer_supports_mime(const char *mime_type);
void media_demuxer_close(MediaDemuxer *demuxer);
RuntimeStatus media_demuxer_read(MediaDemuxer *demuxer, uint32_t stream,
                                 MediaSample *sample, MediaReadResult *out_result);
RuntimeStatus media_demuxer_seek(MediaDemuxer *demuxer, int64_t timestamp);
RuntimeStatus media_demuxer_enable_track(MediaDemuxer *demuxer, uint32_t stream, int enabled);
RuntimeStatus media_demuxer_get_track(MediaDemuxer *demuxer, uint32_t stream, MediaTrackInfo *out_track,
                                      void *codec_data, uint32_t capacity, uint32_t *out_codec_data_size);

#ifdef __cplusplus
}
#endif

#endif
