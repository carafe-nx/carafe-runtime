#include "audio.h"
#include "audio_endpoint.h"
#include "runtime.h"

#include <stdbool.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <threads.h>
#endif

#define CHECK(condition) do { \
    if (!(condition)) { \
        fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition); \
        exit(EXIT_FAILURE); \
    } \
} while (0)

#define CHECK_OK(expression) CHECK((expression) == RUNTIME_STATUS_OK)

enum {
    CAPTURE_CAPACITY = 3 * AUDIO_OUTPUT_PERIOD_COUNT * AUDIO_OUTPUT_PERIOD_FRAMES,
    TEST_SOURCE_FRAMES = 1001
};

struct GuestProcess {
    uint32_t identity;
};

typedef struct MockOutput {
    AudioOutputFrame capture[CAPTURE_CAPACITY];
    uint32_t written;
    uint32_t queued_periods;
    uint32_t completed_periods;
    uint32_t opens;
    uint32_t starts;
    uint32_t closes;
    RuntimeStatus start_status;
    RuntimeStatus submit_status;
    atomic_bool release_background_periods;
} MockOutput;

typedef struct AudioFixture {
    RuntimeContext *runtime;
    MockOutput output;
} AudioFixture;

static RuntimeStatus mock_open(void *context, void **out_device)
{
    MockOutput *output = context;
    ++output->opens;
    *out_device = output;
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus mock_start(void *device)
{
    MockOutput *output = device;
    ++output->starts;
    return output->start_status;
}

static RuntimeStatus mock_submit(void *device, const AudioOutputFrame *frames, uint32_t frame_count)
{
    MockOutput *output = device;
    CHECK(frame_count && frame_count <= AUDIO_OUTPUT_PERIOD_FRAMES);
    CHECK(output->queued_periods < AUDIO_OUTPUT_PERIOD_COUNT);
    CHECK(output->written + frame_count <= CAPTURE_CAPACITY);
    if (output->submit_status != RUNTIME_STATUS_OK) {
        return output->submit_status;
    }
    memcpy(output->capture + output->written, frames, frame_count * sizeof(*frames));
    output->written += frame_count;
    ++output->queued_periods;
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus mock_reclaim(void *device, uint32_t *out_periods)
{
    MockOutput *output = device;
    if (atomic_load(&output->release_background_periods))
        output->completed_periods = output->queued_periods;
    CHECK(output->completed_periods <= output->queued_periods);
    *out_periods = output->completed_periods;
    output->queued_periods -= output->completed_periods;
    output->completed_periods = 0;
    return RUNTIME_STATUS_OK;
}

static void mock_close(void *device)
{
    MockOutput *output = device;
    ++output->closes;
    output->queued_periods = 0;
    output->completed_periods = 0;
}

static const AudioBackendOps mock_backend = {
    .open = mock_open,
    .start = mock_start,
    .submit = mock_submit,
    .reclaim = mock_reclaim,
    .close = mock_close
};

static const RuntimeModule synchronization_dependency = {.name = "synchronization"};

static void initialize_audio_fixture(AudioFixture *fixture)
{
    CHECK_OK(runtime_create(&fixture->runtime));
    CHECK_OK(runtime_register_module(fixture->runtime, &audio_module));
    CHECK_OK(runtime_register_module(fixture->runtime, &synchronization_dependency));
    CHECK_OK(runtime_initialize(fixture->runtime));
    CHECK_OK(audio_set_backend(fixture->runtime, &mock_backend, &fixture->output));
}

static AudioStreamHandle open_mono_stream(AudioFixture *fixture, GuestProcess *owner, uint32_t rate,
                                          uint32_t capacity, AudioResamplingQuality quality)
{
    AudioStreamConfig config = {
        .format = {.sample_rate = rate, .channels = 1, .sample_format = AUDIO_SAMPLE_S16},
        .source_capacity_frames = capacity,
        .resampling_quality = quality
    };
    AudioStreamHandle stream;
    CHECK_OK(audio_stream_open(fixture->runtime, owner, &config, &stream));
    CHECK(stream != AUDIO_STREAM_INVALID);
    return stream;
}

static AudioStreamState stream_state(const AudioFixture *fixture, AudioStreamHandle stream)
{
    AudioStreamState state;
    CHECK_OK(audio_stream_get_state(fixture->runtime, stream, &state));
    return state;
}

static void complete_periods(AudioFixture *fixture, uint32_t period_count)
{
    fixture->output.completed_periods = period_count;
    CHECK_OK(audio_pump(fixture->runtime));
}

static void drain_audio(AudioFixture *fixture)
{
    CHECK_OK(audio_pump(fixture->runtime));
    uint32_t completion_batches = 0;
    while (fixture->output.queued_periods) {
        CHECK(++completion_batches <= CAPTURE_CAPACITY);
        complete_periods(fixture, fixture->output.queued_periods);
    }
}

static void test_lifecycle_and_retry(void)
{
    AudioFixture fixture = {0};
    initialize_audio_fixture(&fixture);
    AudioStreamHandle stream = open_mono_stream(&fixture, NULL, AUDIO_OUTPUT_RATE, 8, AUDIO_RESAMPLING_LINEAR);
    CHECK(stream_state(&fixture, stream).source_available_frames == 8);
    CHECK(audio_set_backend(fixture.runtime, NULL, NULL) == RUNTIME_STATUS_BUSY);

    const int16_t samples[] = {INT16_MIN, 0, INT16_MAX};
    CHECK_OK(audio_stream_write(fixture.runtime, stream, samples, 3));
    CHECK_OK(audio_pump(fixture.runtime));
    CHECK(fixture.output.written == 0);

    fixture.output.start_status = RUNTIME_STATUS_IO_ERROR;
    CHECK(audio_stream_start(fixture.runtime, stream) == RUNTIME_STATUS_IO_ERROR);
    CHECK(!stream_state(&fixture, stream).running && fixture.output.closes == 1);
    fixture.output.start_status = RUNTIME_STATUS_OK;
    CHECK_OK(audio_stream_start(fixture.runtime, stream));
    CHECK(audio_stream_start(fixture.runtime, stream) == RUNTIME_STATUS_ALREADY_EXISTS);
    CHECK(audio_stream_reset(fixture.runtime, stream) == RUNTIME_STATUS_BUSY);
    CHECK(fixture.output.opens == 2 && fixture.output.starts == 2);

    fixture.output.submit_status = RUNTIME_STATUS_IO_ERROR;
    CHECK(audio_pump(fixture.runtime) == RUNTIME_STATUS_IO_ERROR);
    CHECK(stream_state(&fixture, stream).output_submitted_frames == 0);
    fixture.output.submit_status = RUNTIME_STATUS_OK;
    CHECK_OK(audio_pump(fixture.runtime));
    CHECK(stream_state(&fixture, stream).output_submitted_frames == 3);
    CHECK(stream_state(&fixture, stream).source_played_frames == 0);
    CHECK_OK(audio_stream_stop(fixture.runtime, stream));
    CHECK_OK(audio_stream_stop(fixture.runtime, stream));
    CHECK(stream_state(&fixture, stream).source_pending_frames == 3);
    CHECK(stream_state(&fixture, stream).output_submitted_frames == 3);
    CHECK(fixture.output.closes == 1);

    CHECK_OK(audio_stream_start(fixture.runtime, stream));
    drain_audio(&fixture);
    CHECK(stream_state(&fixture, stream).source_played_frames == 3);
    CHECK(fixture.output.opens == 2 && fixture.output.starts == 2 && fixture.output.written == 3);
    for (uint32_t frame = 0; frame < 3; ++frame) {
        CHECK(fixture.output.capture[frame].left == samples[frame]);
        CHECK(fixture.output.capture[frame].right == samples[frame]);
    }

    CHECK_OK(audio_stream_stop(fixture.runtime, stream));
    CHECK_OK(audio_stream_reset(fixture.runtime, stream));
    AudioStreamState reset = stream_state(&fixture, stream);
    CHECK(!reset.running && !reset.source_written_frames && !reset.source_played_frames && !reset.output_played_frames);
    CHECK(!reset.output_pending_frames && !reset.underruns && !reset.overruns && reset.source_available_frames == 8);
    CHECK_OK(audio_stream_close(fixture.runtime, stream));
    CHECK(audio_stream_start(fixture.runtime, stream) == RUNTIME_STATUS_NOT_FOUND);
    CHECK(audio_stream_close(fixture.runtime, stream) == RUNTIME_STATUS_NOT_FOUND);
    CHECK(fixture.output.closes == 1);
    CHECK(audio_set_backend(fixture.runtime, NULL, NULL) == RUNTIME_STATUS_BUSY);
    stream = open_mono_stream(&fixture, NULL, AUDIO_OUTPUT_RATE, 8, AUDIO_RESAMPLING_LINEAR);
    CHECK_OK(audio_stream_start(fixture.runtime, stream));
    CHECK(fixture.output.opens == 2 && fixture.output.starts == 2);
    CHECK_OK(runtime_destroy(fixture.runtime));
    CHECK(fixture.output.closes == 2);
}

static void test_channel_volume(void)
{
    AudioFixture fixture = {0};
    initialize_audio_fixture(&fixture);
    const AudioStreamConfig config = {
        .format = {.sample_rate = AUDIO_OUTPUT_RATE, .channels = 2, .sample_format = AUDIO_SAMPLE_S16},
        .source_capacity_frames = 8
    };
    AudioStreamHandle stream;
    CHECK_OK(audio_stream_open(fixture.runtime, NULL, &config, &stream));
    const int16_t samples[] = {12000, -12000};
    const float stream_volumes[] = {1.0f, 0.5f};
    const float session_volumes[] = {0.5f, 0.25f};
    CHECK_OK(audio_stream_write(fixture.runtime, stream, samples, 1));
    CHECK_OK(audio_stream_set_volumes(fixture.runtime, stream, 0.5f, stream_volumes, session_volumes));
    CHECK_OK(audio_stream_write(fixture.runtime, stream, samples, 1));
    CHECK_OK(audio_stream_set_volumes(fixture.runtime, stream, 0.0f, stream_volumes, session_volumes));
    CHECK_OK(audio_stream_write(fixture.runtime, stream, samples, 1));
    CHECK_OK(audio_stream_start(fixture.runtime, stream));
    drain_audio(&fixture);
    CHECK(fixture.output.written == 3);
    CHECK(fixture.output.capture[0].left == 12000 && fixture.output.capture[0].right == -12000);
    CHECK(fixture.output.capture[1].left == 3000 && fixture.output.capture[1].right == -750);
    CHECK(!fixture.output.capture[2].left && !fixture.output.capture[2].right);
    CHECK_OK(runtime_destroy(fixture.runtime));
}

typedef struct RenderEvent {
    atomic_uint signals;
    atomic_uint releases;
} RenderEvent;

static void signal_render_ready(void *context)
{
    RenderEvent *event = context;
    atomic_fetch_add(&event->signals, 1);
}

static void release_render_event(void *context)
{
    RenderEvent *event = context;
    atomic_fetch_add(&event->releases, 1);
}

static void wait_for_render_cadence(void)
{
#ifdef _WIN32
    Sleep(5);
#else
    const struct timespec delay = {.tv_nsec = 5000000};
    thrd_sleep(&delay, NULL);
#endif
}

static void test_event_driven_render(void)
{
    AudioFixture fixture = {0};
    initialize_audio_fixture(&fixture);
    GuestProcess owner = {1};
    CHECK_OK(runtime_notify_process_created(fixture.runtime, &owner));
    const AudioStreamConfig config = {
        .format = {.sample_rate = AUDIO_OUTPUT_RATE, .channels = 1, .sample_format = AUDIO_SAMPLE_S16},
        .source_capacity_frames = 2 * AUDIO_OUTPUT_PERIOD_FRAMES, .event_driven = 1
    };
    AudioStreamHandle stream;
    RenderEvent event = {0};
    CHECK_OK(audio_stream_open(fixture.runtime, &owner, &config, &stream));
    CHECK(audio_stream_start(fixture.runtime, stream) == RUNTIME_STATUS_INVALID_ARGUMENT);
    CHECK_OK(audio_stream_set_event(fixture.runtime, stream, signal_render_ready, release_render_event, &event));
    CHECK(audio_stream_set_event(fixture.runtime, stream, signal_render_ready, release_render_event, &event) ==
          RUNTIME_STATUS_ALREADY_EXISTS);
    CHECK_OK(audio_stream_write(fixture.runtime, stream, NULL, config.source_capacity_frames));
    CHECK_OK(audio_stream_start(fixture.runtime, stream));
    for (unsigned attempt = 0; attempt < 400 && !stream_state(&fixture, stream).output_submitted_frames; ++attempt)
        wait_for_render_cadence();
    CHECK(stream_state(&fixture, stream).output_submitted_frames == config.source_capacity_frames);
    CHECK(!atomic_load(&event.signals));
    atomic_store(&fixture.output.release_background_periods, true);
    for (unsigned attempt = 0; attempt < 400 && !atomic_load(&event.signals); ++attempt)
        wait_for_render_cadence();
    CHECK(atomic_load(&event.signals) != 0);
    CHECK(stream_state(&fixture, stream).source_available_frames == config.source_capacity_frames);
    CHECK_OK(audio_stream_stop(fixture.runtime, stream));
    unsigned signals = atomic_load(&event.signals);
    wait_for_render_cadence();
    wait_for_render_cadence();
    CHECK(atomic_load(&event.signals) == signals);
    CHECK(!atomic_load(&event.releases));
    CHECK_OK(audio_stream_start(fixture.runtime, stream));
    CHECK_OK(runtime_notify_process_exited(fixture.runtime, &owner));
    CHECK(atomic_load(&event.releases) == 1);
    CHECK(audio_stream_start(fixture.runtime, stream) == RUNTIME_STATUS_NOT_FOUND);
    CHECK_OK(runtime_destroy(fixture.runtime));
    CHECK(atomic_load(&event.releases) == 1);
}

static uint32_t expected_output_frames(uint32_t source_frames, uint32_t rate)
{
    return (uint32_t)(((uint64_t)source_frames * AUDIO_OUTPUT_RATE + rate - 1) / rate);
}

static void test_downsampling_small_writes(void)
{
    AudioFixture fixture = {0};
    initialize_audio_fixture(&fixture);
    AudioStreamHandle stream = open_mono_stream(&fixture, NULL, AUDIO_MAX_SAMPLE_RATE, 1, AUDIO_RESAMPLING_SINC);
    CHECK_OK(audio_stream_start(fixture.runtime, stream));
    const int16_t constant = -4000;
    for (uint32_t frame = 1; frame <= 17; ++frame) {
        CHECK_OK(audio_stream_write(fixture.runtime, stream, &constant, 1));
        drain_audio(&fixture);
        AudioStreamState state = stream_state(&fixture, stream);
        CHECK(state.source_played_frames == frame && state.source_available_frames == 1);
        CHECK(state.output_played_frames == expected_output_frames(frame, AUDIO_MAX_SAMPLE_RATE));
    }
    for (uint32_t frame = 0; frame < fixture.output.written; ++frame) {
        CHECK(fixture.output.capture[frame].left >= constant - 1);
        CHECK(fixture.output.capture[frame].left <= constant + 1);
    }
    CHECK_OK(runtime_destroy(fixture.runtime));
}

static void test_pcm_formats(void)
{
    AudioFixture fixture = {0};
    initialize_audio_fixture(&fixture);
    AudioStreamConfig config = {
        .format = {AUDIO_OUTPUT_RATE, 2, AUDIO_SAMPLE_F32, 0},
        .source_capacity_frames = 2,
        .resampling_quality = AUDIO_RESAMPLING_LINEAR
    };
    AudioStreamHandle stream;
    CHECK_OK(audio_stream_open(fixture.runtime, NULL, &config, &stream));
    const uint32_t float_samples[] = {
        UINT32_C(0x7fc00000), UINT32_C(0x40000000), UINT32_C(0xff800000), UINT32_C(0x3f000000)
    };
    CHECK_OK(audio_stream_write(fixture.runtime, stream, float_samples, 2));
    CHECK_OK(audio_stream_start(fixture.runtime, stream));
    drain_audio(&fixture);
    CHECK(fixture.output.capture[0].left == 0 && fixture.output.capture[0].right == INT16_MAX);
    CHECK(fixture.output.capture[1].left == INT16_MIN && fixture.output.capture[1].right == INT16_MAX / 2 + 1);
    CHECK_OK(audio_stream_close(fixture.runtime, stream));

    config.format = (AudioFormat){AUDIO_OUTPUT_RATE, 1, AUDIO_SAMPLE_S24, 0};
    const uint8_t packed_samples[] = {0, 0, 0x80, 0, 0, 0x40};
    CHECK_OK(audio_stream_open(fixture.runtime, NULL, &config, &stream));
    CHECK_OK(audio_stream_write(fixture.runtime, stream, packed_samples, 2));
    CHECK_OK(audio_stream_start(fixture.runtime, stream));
    drain_audio(&fixture);
    CHECK(fixture.output.capture[2].left == INT16_MIN && fixture.output.capture[2].right == INT16_MIN);
    CHECK(fixture.output.capture[3].left == INT16_MAX / 2 + 1);
    CHECK_OK(runtime_destroy(fixture.runtime));
}

typedef struct MockDecoder {
    MediaFormat output;
    uint32_t pending_bytes;
    uint32_t drain_count;
    uint32_t close_count;
    int64_t timestamp;
    bool changed;
} MockDecoder;

static RuntimeStatus mock_decoder_open(void *provider, const MediaDecoderConfig *config, void **out_codec)
{
    MockDecoder *decoder = provider;
    CHECK(config->output.block_alignment == 4);
    decoder->output = config->output;
    *out_codec = decoder;
    return RUNTIME_STATUS_OK;
}

static void mock_decoder_close(void *codec)
{
    MockDecoder *decoder = codec;
    ++decoder->close_count;
}

static RuntimeStatus mock_decoder_push(void *codec, const MediaPacket *packet)
{
    MockDecoder *decoder = codec;
    if (decoder->pending_bytes) {
        return RUNTIME_STATUS_BUSY;
    }
    decoder->pending_bytes = packet->size;
    decoder->timestamp = packet->presentation_time;
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus mock_decoder_read(void *codec, MediaSample *sample, MediaReadResult *out_result)
{
    MockDecoder *decoder = codec;
    CHECK(sample->capacity % decoder->output.block_alignment == 0);
    if (decoder->changed) {
        decoder->changed = false;
        *out_result = MEDIA_READ_FORMAT_CHANGED;
        return RUNTIME_STATUS_OK;
    }
    if (!decoder->pending_bytes) {
        *out_result = decoder->drain_count ? MEDIA_READ_END : MEDIA_READ_NEED_INPUT;
        return RUNTIME_STATUS_OK;
    }
    sample->size = sample->capacity < decoder->pending_bytes ? sample->capacity : decoder->pending_bytes;
    memset(sample->data, 0x55, sample->size);
    decoder->pending_bytes -= sample->size;
    sample->flags = MEDIA_SAMPLE_HAS_PTS | (decoder->pending_bytes ? MEDIA_SAMPLE_INCOMPLETE : 0);
    sample->presentation_time = decoder->timestamp;
    *out_result = MEDIA_READ_SAMPLE;
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus mock_decoder_flush(void *codec)
{
    MockDecoder *decoder = codec;
    decoder->drain_count = 0;
    decoder->pending_bytes = 0;
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus mock_decoder_drain(void *codec)
{
    MockDecoder *decoder = codec;
    ++decoder->drain_count;
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus mock_decoder_get_format(void *codec, MediaFormat *out_format)
{
    MockDecoder *decoder = codec;
    *out_format = decoder->output;
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus mock_decoder_set_format(void *codec, const MediaFormat *format)
{
    MockDecoder *decoder = codec;
    decoder->output = *format;
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus mock_decoder_accepts_input(void *codec, uint32_t *out_accepts)
{
    MockDecoder *decoder = codec;
    *out_accepts = decoder->pending_bytes == 0;
    return RUNTIME_STATUS_OK;
}

static void test_decoder_framing(void)
{
    const MediaDecoderOps operations = {
        mock_decoder_open, mock_decoder_close, mock_decoder_push, mock_decoder_read, mock_decoder_flush,
        mock_decoder_drain, mock_decoder_get_format, mock_decoder_set_format, mock_decoder_accepts_input
    };
    const MediaDecoderConfig config = {
        .input = {.codec = MEDIA_CODEC_WMA_V2, .audio = {44100, 2, 0, 0}, .block_alignment = 4},
        .output = {.codec = MEDIA_CODEC_PCM, .audio = {44100, 2, AUDIO_SAMPLE_S16, 0}}
    };
    MediaDecoder *decoder;
    MockDecoder provider = {0};
    CHECK_OK(media_decoder_open(&operations, &provider, &config, &decoder));

    uint8_t payload[8] = {0};
    MediaPacket packet = {.data = payload, .size = 7, .flags = MEDIA_SAMPLE_HAS_PTS, .presentation_time = 125};
    CHECK(media_decoder_push(decoder, &packet) == RUNTIME_STATUS_INVALID_ARGUMENT);
    packet.size = sizeof(payload);
    CHECK_OK(media_decoder_push(decoder, &packet));
    CHECK(media_decoder_push(decoder, &packet) == RUNTIME_STATUS_BUSY);
    uint32_t accepts_input;
    CHECK_OK(media_decoder_accepts_input(decoder, &accepts_input));
    CHECK(!accepts_input);

    uint8_t destination[7] = {0};
    MediaSample sample = {.data = destination, .capacity = 3};
    MediaReadResult result;
    CHECK(media_decoder_read(decoder, &sample, &result) == RUNTIME_STATUS_LIMIT_REACHED);
    sample.capacity = sizeof(destination);
    CHECK_OK(media_decoder_read(decoder, &sample, &result));
    CHECK(result == MEDIA_READ_SAMPLE && sample.size == 4 && destination[4] == 0);
    CHECK((sample.flags & MEDIA_SAMPLE_INCOMPLETE) && sample.presentation_time == 125);

    provider.changed = true;
    CHECK_OK(media_decoder_read(decoder, &sample, &result));
    CHECK(result == MEDIA_READ_FORMAT_CHANGED && sample.size == 0);
    CHECK_OK(media_decoder_read(decoder, &sample, &result));
    CHECK(result == MEDIA_READ_FORMAT_CHANGED && provider.pending_bytes == 4);
    MediaFormat format;
    CHECK_OK(media_decoder_get_output_format(decoder, &format));
    CHECK(format.block_alignment == 4);
    format.audio.sample_rate = 48000;
    CHECK(media_decoder_set_output_format(decoder, &format) == RUNTIME_STATUS_NOT_SUPPORTED);

    CHECK_OK(media_decoder_drain(decoder));
    CHECK_OK(media_decoder_drain(decoder));
    CHECK(provider.drain_count == 1);
    CHECK(media_decoder_push(decoder, &packet) == RUNTIME_STATUS_BUSY);
    CHECK_OK(media_decoder_read(decoder, &sample, &result));
    CHECK(result == MEDIA_READ_SAMPLE && sample.size == 4 && !(sample.flags & MEDIA_SAMPLE_INCOMPLETE));
    CHECK_OK(media_decoder_read(decoder, &sample, &result));
    CHECK(result == MEDIA_READ_END && sample.size == 0);

    CHECK_OK(media_decoder_flush(decoder));
    CHECK_OK(media_decoder_accepts_input(decoder, &accepts_input));
    CHECK(accepts_input);
    CHECK_OK(media_decoder_read(decoder, &sample, &result));
    CHECK(result == MEDIA_READ_NEED_INPUT);
    media_decoder_close(decoder);
    CHECK(provider.close_count == 1);
}

static void write_test_signal(AudioFixture *fixture, AudioStreamHandle stream, uint32_t rate, uint32_t write_size)
{
    int16_t signal[TEST_SOURCE_FRAMES];
    for (uint32_t frame = 0; frame < TEST_SOURCE_FRAMES; ++frame) {
        signal[frame] = frame % 2 ? INT16_MAX : INT16_MIN;
    }
    uint32_t written = 0;
    while (written < TEST_SOURCE_FRAMES) {
        uint32_t remaining = TEST_SOURCE_FRAMES - written;
        uint32_t frames = remaining < write_size ? remaining : write_size;
        CHECK_OK(audio_stream_write(fixture->runtime, stream, signal + written, frames));
        written += frames;
        AudioStreamState state = stream_state(fixture, stream);
        CHECK(state.source_pending_frames == written);
        CHECK(state.source_available_frames == TEST_SOURCE_FRAMES - written);
        CHECK(state.output_pending_frames == expected_output_frames(written, rate));
    }
}

static void test_resampling(uint32_t rate, AudioResamplingQuality quality)
{
    AudioFixture fragmented = {0};
    AudioFixture contiguous = {0};
    initialize_audio_fixture(&fragmented);
    initialize_audio_fixture(&contiguous);
    AudioStreamHandle fragmented_stream = open_mono_stream(&fragmented, NULL, rate, TEST_SOURCE_FRAMES, quality);
    AudioStreamHandle contiguous_stream = open_mono_stream(&contiguous, NULL, rate, TEST_SOURCE_FRAMES, quality);
    write_test_signal(&fragmented, fragmented_stream, rate, 1);
    write_test_signal(&contiguous, contiguous_stream, rate, TEST_SOURCE_FRAMES);

    CHECK_OK(audio_stream_start(fragmented.runtime, fragmented_stream));
    CHECK_OK(audio_stream_start(contiguous.runtime, contiguous_stream));
    CHECK_OK(audio_pump(fragmented.runtime));
    complete_periods(&fragmented, 1);
    AudioStreamState partial = stream_state(&fragmented, fragmented_stream);
    CHECK(partial.output_played_frames == AUDIO_OUTPUT_PERIOD_FRAMES);
    CHECK(partial.source_played_frames == (uint64_t)AUDIO_OUTPUT_PERIOD_FRAMES * rate / AUDIO_OUTPUT_RATE);
    CHECK(partial.source_played_frames + partial.source_pending_frames == TEST_SOURCE_FRAMES);
    CHECK(partial.source_pending_frames + partial.source_available_frames == TEST_SOURCE_FRAMES);
    drain_audio(&fragmented);
    drain_audio(&contiguous);

    uint32_t expected = expected_output_frames(TEST_SOURCE_FRAMES, rate);
    CHECK(fragmented.output.written == expected && contiguous.output.written == expected);
    CHECK(memcmp(fragmented.output.capture, contiguous.output.capture, expected * sizeof(AudioOutputFrame)) == 0);
    CHECK(fragmented.output.capture[0].left <= INT16_MIN + 1);
    bool intermediate_found = false;
    for (uint32_t frame = 0; frame < expected; ++frame) {
        AudioOutputFrame sample = fragmented.output.capture[frame];
        CHECK(sample.left == sample.right);
        intermediate_found |= sample.left > INT16_MIN + 1 && sample.left < INT16_MAX - 1;
    }
    CHECK(intermediate_found == (rate != AUDIO_OUTPUT_RATE));

    AudioStreamState state = stream_state(&fragmented, fragmented_stream);
    CHECK(state.source_written_frames == TEST_SOURCE_FRAMES);
    CHECK(state.source_played_frames == TEST_SOURCE_FRAMES);
    CHECK(!state.source_pending_frames && state.source_available_frames == TEST_SOURCE_FRAMES);
    CHECK(state.output_played_frames == expected && !state.output_submitted_frames && !state.output_pending_frames);
    if (rate == 44100) {
        CHECK_OK(audio_stream_stop(fragmented.runtime, fragmented_stream));
        CHECK_OK(audio_stream_reset(fragmented.runtime, fragmented_stream));
        CHECK_OK(audio_stream_write(fragmented.runtime, fragmented_stream, NULL, 1));
        CHECK(stream_state(&fragmented, fragmented_stream).output_pending_frames == 2);
    }
    CHECK_OK(runtime_destroy(fragmented.runtime));
    CHECK_OK(runtime_destroy(contiguous.runtime));
}

static void test_ring_wrap_and_underrun(void)
{
    enum { RING_CAPACITY = 2 * AUDIO_OUTPUT_PERIOD_FRAMES + 13 };
    AudioFixture fixture = {0};
    initialize_audio_fixture(&fixture);
    AudioStreamHandle stream = open_mono_stream(&fixture, NULL, AUDIO_OUTPUT_RATE, RING_CAPACITY,
                                               AUDIO_RESAMPLING_LINEAR);
    int16_t samples[RING_CAPACITY];
    for (uint32_t frame = 0; frame < RING_CAPACITY; ++frame) {
        samples[frame] = (int16_t)(frame + 1);
    }
    CHECK_OK(audio_stream_write(fixture.runtime, stream, samples, RING_CAPACITY));
    CHECK(audio_stream_write(fixture.runtime, stream, samples, 1) == RUNTIME_STATUS_LIMIT_REACHED);
    CHECK(stream_state(&fixture, stream).overruns == 1);
    CHECK_OK(audio_stream_start(fixture.runtime, stream));
    CHECK_OK(audio_pump(fixture.runtime));
    complete_periods(&fixture, 1);
    CHECK(stream_state(&fixture, stream).source_available_frames == AUDIO_OUTPUT_PERIOD_FRAMES);
    CHECK_OK(audio_stream_write(fixture.runtime, stream, samples, AUDIO_OUTPUT_PERIOD_FRAMES));
    drain_audio(&fixture);
    CHECK(fixture.output.written == RING_CAPACITY + AUDIO_OUTPUT_PERIOD_FRAMES);
    for (uint32_t frame = 0; frame < fixture.output.written; ++frame) {
        CHECK(fixture.output.capture[frame].left == samples[frame % RING_CAPACITY]);
    }
    CHECK(stream_state(&fixture, stream).underruns == 1);
    CHECK_OK(audio_pump(fixture.runtime));
    CHECK(stream_state(&fixture, stream).underruns == 1);
    CHECK_OK(audio_stream_write(fixture.runtime, stream, NULL, 1));
    drain_audio(&fixture);
    CHECK(fixture.output.capture[fixture.output.written - 1].left == 0);
    CHECK(stream_state(&fixture, stream).underruns == 2);
    CHECK_OK(runtime_destroy(fixture.runtime));
}

static void test_shared_output_and_process_exit(void)
{
    AudioFixture fixture = {0};
    initialize_audio_fixture(&fixture);
    GuestProcess first = {1};
    GuestProcess second = {2};
    CHECK_OK(runtime_notify_process_created(fixture.runtime, &first));
    CHECK_OK(runtime_notify_process_created(fixture.runtime, &second));
    AudioStreamHandle first_stream = open_mono_stream(&fixture, &first, AUDIO_OUTPUT_RATE, 4,
                                                     AUDIO_RESAMPLING_LINEAR);
    AudioStreamHandle first_stopped = open_mono_stream(&fixture, &first, 44100, 4, AUDIO_RESAMPLING_SINC);
    AudioStreamHandle second_stream = open_mono_stream(&fixture, &second, AUDIO_OUTPUT_RATE, 4,
                                                      AUDIO_RESAMPLING_LINEAR);
    const int16_t first_samples[] = {INT16_MAX, INT16_MIN, 800};
    const int16_t second_samples[] = {INT16_MAX, INT16_MIN, -1300};
    CHECK_OK(audio_stream_write(fixture.runtime, first_stream, first_samples, 3));
    CHECK_OK(audio_stream_write(fixture.runtime, second_stream, second_samples, 3));
    CHECK_OK(audio_stream_start(fixture.runtime, first_stream));
    CHECK_OK(audio_stream_start(fixture.runtime, second_stream));
    CHECK_OK(audio_pump(fixture.runtime));
    CHECK(fixture.output.opens == 1 && fixture.output.queued_periods == 1);
    CHECK(fixture.output.capture[0].left == INT16_MAX && fixture.output.capture[1].left == INT16_MIN);
    CHECK(fixture.output.capture[2].left == -500);

    CHECK_OK(audio_stream_stop(fixture.runtime, first_stream));
    CHECK_OK(audio_stream_reset(fixture.runtime, first_stream));
    CHECK_OK(audio_stream_write(fixture.runtime, first_stream, first_samples, 1));
    complete_periods(&fixture, 1);
    CHECK(stream_state(&fixture, first_stream).source_pending_frames == 1);
    CHECK(stream_state(&fixture, first_stream).source_played_frames == 0);
    CHECK(stream_state(&fixture, second_stream).source_played_frames == 3);

    CHECK_OK(runtime_notify_process_exited(fixture.runtime, &first));
    AudioStreamState unused;
    CHECK(audio_stream_get_state(fixture.runtime, first_stream, &unused) == RUNTIME_STATUS_NOT_FOUND);
    CHECK(audio_stream_get_state(fixture.runtime, first_stopped, &unused) == RUNTIME_STATUS_NOT_FOUND);
    CHECK(stream_state(&fixture, second_stream).running && fixture.output.closes == 0);
    CHECK_OK(audio_stream_write(fixture.runtime, second_stream, second_samples + 2, 1));
    drain_audio(&fixture);
    CHECK(fixture.output.capture[3].left == -1300 && fixture.output.written == 4);
    CHECK_OK(runtime_notify_process_exited(fixture.runtime, &second));
    CHECK(audio_stream_get_state(fixture.runtime, second_stream, &unused) == RUNTIME_STATUS_NOT_FOUND);
    CHECK(fixture.output.closes == 0);
    CHECK_OK(runtime_destroy(fixture.runtime));
    CHECK(fixture.output.closes == 1);
}


typedef struct MockDemuxer {
    const MediaByteStream *source;
    uint64_t position;
    bool closed;
} MockDemuxer;

static RuntimeStatus mock_read_source(void *context, uint64_t offset, void *destination, uint32_t capacity,
                                      uint32_t *out_size)
{
    const char *input = context;
    uint64_t length = strlen(input);
    uint64_t remaining = offset < length ? length - offset : 0;
    *out_size = remaining < capacity ? (uint32_t)remaining : capacity;
    if (*out_size) {
        memcpy(destination, input + offset, *out_size);
    }
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus mock_demuxer_open(void *provider, const MediaByteStream *source, const char *url,
                                       MediaDemuxerInfo *out_info, void **out_demuxer)
{
    MockDemuxer *demuxer = provider;
    CHECK(strcmp(url, "test.wma") == 0);
    demuxer->source = source;
    out_info->stream_count = 1;
    memcpy(out_info->mime_type, "audio/x-ms-wma", sizeof("audio/x-ms-wma"));
    *out_demuxer = demuxer;
    return RUNTIME_STATUS_OK;
}

static void mock_demuxer_close(void *session)
{
    MockDemuxer *demuxer = session;
    demuxer->closed = true;
}

static RuntimeStatus mock_demuxer_read(void *session, uint32_t stream, MediaSample *sample, MediaReadResult *out_result)
{
    MockDemuxer *demuxer = session;
    CHECK(stream == 0);
    RuntimeStatus status = demuxer->source->read_at(demuxer->source->context, demuxer->position,
                                                    sample->data, sample->capacity, &sample->size);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    *out_result = sample->size ? MEDIA_READ_SAMPLE : MEDIA_READ_END;
    demuxer->position += sample->size;
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus mock_demuxer_seek(void *session, int64_t timestamp)
{
    MockDemuxer *demuxer = session;
    if (timestamp < 0 || (uint64_t)timestamp > demuxer->source->length) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    demuxer->position = (uint64_t)timestamp;
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus mock_demuxer_get_track(void *session, uint32_t stream, MediaTrackInfo *out_track,
                                            void *codec_data, uint32_t capacity, uint32_t *out_codec_data_size)
{
    (void)session;
    CHECK(stream == 0);
    *out_codec_data_size = 1;
    out_track->format.codec = MEDIA_CODEC_WMA_V2;
    if (capacity < *out_codec_data_size) {
        return RUNTIME_STATUS_LIMIT_REACHED;
    }
    *(uint8_t *)codec_data = 0x42;
    return RUNTIME_STATUS_OK;
}

static void test_demuxer_stream(void)
{
    const MediaDemuxerOps operations = {
        .open = mock_demuxer_open,
        .close = mock_demuxer_close,
        .read = mock_demuxer_read,
        .seek = mock_demuxer_seek,
        .get_track = mock_demuxer_get_track
    };
    char content[] = "packets";
    MediaByteStream source = {.context = content, .length = sizeof(content) - 1, .read_at = mock_read_source};
    MockDemuxer provider = {0};
    MediaDemuxerInfo info;
    MediaDemuxer *demuxer;
    CHECK_OK(media_demuxer_open(&operations, &provider, &source, "test.wma", &info, &demuxer));
    CHECK(info.stream_count == 1 && strcmp(info.mime_type, "audio/x-ms-wma") == 0);
    CHECK(provider.source != &source);
    MediaTrackInfo track;
    uint32_t codec_data_size;
    CHECK(media_demuxer_get_track(demuxer, 0, &track, NULL, 0, &codec_data_size) == RUNTIME_STATUS_LIMIT_REACHED);
    uint8_t codec_data;
    CHECK(codec_data_size == 1);
    CHECK_OK(media_demuxer_get_track(demuxer, 0, &track, &codec_data, sizeof(codec_data), &codec_data_size));
    CHECK(codec_data == 0x42 && track.format.codec == MEDIA_CODEC_WMA_V2);

    char destination[sizeof(content)] = {0};
    MediaSample sample = {.data = destination, .capacity = sizeof(destination)};
    MediaReadResult result;
    CHECK(media_demuxer_read(demuxer, 1, &sample, &result) == RUNTIME_STATUS_INVALID_ARGUMENT);
    CHECK_OK(media_demuxer_seek(demuxer, 3));
    CHECK_OK(media_demuxer_read(demuxer, 0, &sample, &result));
    CHECK(result == MEDIA_READ_SAMPLE && sample.size == 4 && strcmp(destination, "kets") == 0);
    CHECK_OK(media_demuxer_read(demuxer, 0, &sample, &result));
    CHECK(result == MEDIA_READ_END && sample.size == 0);
    media_demuxer_close(demuxer);
    CHECK(provider.closed);
}

static const uint8_t wave_fixture[] = {
    'R', 'I', 'F', 'F', 44, 0, 0, 0, 'W', 'A', 'V', 'E',
    'f', 'm', 't', ' ', 16, 0, 0, 0, 1, 0, 1, 0,
    0x80, 0xbb, 0, 0, 0, 0x77, 1, 0, 2, 0, 16, 0,
    'd', 'a', 't', 'a', 8, 0, 0, 0,
    0x10, 0x27, 0xf0, 0xd8, 0xff, 0x7f, 0, 0x80
};

static RuntimeStatus read_wave_fixture(void *context, uint64_t offset, void *data, uint32_t capacity,
                                       uint32_t *out_size)
{
    (void)context;
    if (offset > sizeof(wave_fixture))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    uint32_t remaining = (uint32_t)(sizeof(wave_fixture) - offset);
    *out_size = remaining < capacity ? remaining : capacity;
    memcpy(data, wave_fixture + offset, *out_size);
    return RUNTIME_STATUS_OK;
}

static void test_builtin_media_provider(void)
{
    const MediaByteStream source = {.length = sizeof(wave_fixture), .read_at = read_wave_fixture};
    const MediaFormat pcm = {
        .codec = MEDIA_CODEC_PCM, .audio = {AUDIO_OUTPUT_RATE, 1, AUDIO_SAMPLE_S16, 0}, .block_alignment = 2
    };
    const MediaDecoderConfig config = {.input = pcm, .output = pcm};
    MediaDecoder *decoder = NULL;
    MediaDemuxer *demuxer = NULL;
    MediaDemuxerInfo info;
    RuntimeStatus status = media_decoder_open_builtin(&config, &decoder);
    if (!media_decoder_codec_available(MEDIA_CODEC_PCM)) {
        CHECK(status == RUNTIME_STATUS_NOT_SUPPORTED && !decoder);
        CHECK(media_demuxer_open_builtin(&source, "fixture.wav", &info, &demuxer) == RUNTIME_STATUS_NOT_SUPPORTED);
        CHECK(!demuxer);
        return;
    }
    CHECK(status == RUNTIME_STATUS_OK && decoder);
    CHECK(media_decoder_codec_available(MEDIA_CODEC_WMA_V1));
    CHECK(media_decoder_codec_available(MEDIA_CODEC_WMA_V2));
    CHECK(media_decoder_codec_available(MEDIA_CODEC_WMA_PRO));
    CHECK(media_decoder_codec_available(MEDIA_CODEC_WMA_LOSSLESS));
    CHECK_OK(media_demuxer_open_builtin(&source, "fixture.wav", &info, &demuxer));
    CHECK(info.stream_count == 1 && info.duration > 0);
    MediaTrackInfo track;
    uint32_t codec_size;
    CHECK_OK(media_demuxer_get_track(demuxer, 0, &track, NULL, 0, &codec_size));
    CHECK(track.format.codec == MEDIA_CODEC_PCM && track.format.audio.sample_rate == AUDIO_OUTPUT_RATE);

    uint8_t packet_bytes[8];
    MediaSample coded = {.data = packet_bytes, .capacity = 1};
    MediaReadResult result;
    CHECK(media_demuxer_read(demuxer, MEDIA_DEMUX_ANY_STREAM, &coded, &result) == RUNTIME_STATUS_LIMIT_REACHED);
    CHECK(coded.size == sizeof(packet_bytes));
    coded.capacity = sizeof(packet_bytes);
    CHECK_OK(media_demuxer_read(demuxer, MEDIA_DEMUX_ANY_STREAM, &coded, &result));
    CHECK(result == MEDIA_READ_SAMPLE && coded.size == sizeof(packet_bytes) && coded.stream_index == 0);
    CHECK_OK(media_demuxer_read(demuxer, 0, &coded, &result));
    CHECK(result == MEDIA_READ_END);
    CHECK_OK(media_demuxer_seek(demuxer, 0));
    CHECK_OK(media_demuxer_enable_track(demuxer, 0, 0));
    CHECK_OK(media_demuxer_read(demuxer, 0, &coded, &result));
    CHECK(result == MEDIA_READ_END);
    CHECK_OK(media_demuxer_enable_track(demuxer, 0, 1));
    CHECK_OK(media_demuxer_read(demuxer, 0, &coded, &result));
    CHECK(result == MEDIA_READ_SAMPLE);

    MediaPacket packet = {.data = coded.data, .size = coded.size, .flags = MEDIA_SAMPLE_HAS_PTS,
                          .presentation_time = 125};
    uint32_t accepts_input;
    CHECK_OK(media_decoder_accepts_input(decoder, &accepts_input));
    CHECK(accepts_input);
    CHECK_OK(media_decoder_push(decoder, &packet));
    CHECK(media_decoder_push(decoder, &packet) == RUNTIME_STATUS_BUSY);
    CHECK_OK(media_decoder_drain(decoder));
    uint8_t output[8];
    MediaSample decoded = {.data = output, .capacity = 4};
    CHECK_OK(media_decoder_read(decoder, &decoded, &result));
    CHECK(result == MEDIA_READ_SAMPLE && decoded.size == 4 && decoded.presentation_time == 125);
    CHECK(decoded.flags & MEDIA_SAMPLE_INCOMPLETE);
    CHECK_OK(media_decoder_read(decoder, &decoded, &result));
    CHECK(result == MEDIA_READ_SAMPLE && decoded.size == 4 && !memcmp(output, packet_bytes + 4, 4));
    CHECK_OK(media_decoder_read(decoder, &decoded, &result));
    CHECK(result == MEDIA_READ_END);
    CHECK_OK(media_decoder_flush(decoder));
    CHECK_OK(media_decoder_push(decoder, &packet));
    CHECK_OK(media_decoder_read(decoder, &decoded, &result));
    CHECK(result == MEDIA_READ_SAMPLE && !memcmp(output, packet_bytes, 4));
    media_decoder_close(decoder);
    media_demuxer_close(demuxer);
}

static void test_device_clock(void)
{
    AudioFixture fixture = {0};
    initialize_audio_fixture(&fixture);
    AudioStreamHandle first = open_mono_stream(&fixture, NULL, 24000, 8, AUDIO_RESAMPLING_LINEAR);
    AudioStreamHandle second = open_mono_stream(&fixture, NULL, 32000, 8, AUDIO_RESAMPLING_LINEAR);
    CHECK_OK(audio_stream_write(fixture.runtime, first, NULL, 3));
    CHECK_OK(audio_stream_write(fixture.runtime, second, NULL, 5));
    CHECK_OK(audio_stream_start(fixture.runtime, first));
    CHECK_OK(audio_stream_start(fixture.runtime, second));
    AudioStreamState before = stream_state(&fixture, first);
    CHECK(!wine_audio_clock_position(&before, true));
    drain_audio(&fixture);
    AudioStreamState first_state = stream_state(&fixture, first);
    AudioStreamState second_state = stream_state(&fixture, second);
    CHECK(wine_audio_clock_position(&first_state, true) == fixture.output.written);
    CHECK(wine_audio_clock_position(&second_state, true) == fixture.output.written);
    CHECK(first_state.output_played_frames > 3 && second_state.output_played_frames > 5);
    CHECK(wine_audio_clock_position(&first_state, false) == 3);
    CHECK(wine_audio_clock_position(&second_state, false) == 5);
    CHECK_OK(audio_stream_stop(fixture.runtime, first));
    CHECK_OK(audio_stream_reset(fixture.runtime, first));
    AudioStreamState reset = stream_state(&fixture, first);
    CHECK(wine_audio_clock_position(&reset, true) == fixture.output.written);
    CHECK(!wine_audio_clock_position(&reset, false));
    CHECK_OK(runtime_destroy(fixture.runtime));
}

static void test_resampling_rounding_and_clamping(void)
{
    enum { LOW_RATE = 11025, CAPACITY_FRAMES = 220, INITIAL_FRAMES = 111 };
    AudioFixture fixture = {0};
    initialize_audio_fixture(&fixture);
    AudioStreamHandle stream = open_mono_stream(&fixture, NULL, LOW_RATE, CAPACITY_FRAMES,
                                                AUDIO_RESAMPLING_LINEAR);
    CHECK_OK(audio_stream_write(fixture.runtime, stream, NULL, INITIAL_FRAMES));
    CHECK_OK(audio_stream_start(fixture.runtime, stream));
    CHECK_OK(audio_pump(fixture.runtime));
    complete_periods(&fixture, 1);
    AudioStreamState partial = stream_state(&fixture, stream);
    CHECK(partial.source_played_frames <= partial.source_written_frames);
    CHECK(partial.source_available_frames > 0);
    CHECK_OK(audio_stream_write(fixture.runtime, stream, NULL, partial.source_available_frames));
    drain_audio(&fixture);
    AudioStreamState drained = stream_state(&fixture, stream);
    CHECK(drained.source_played_frames == drained.source_written_frames);
    CHECK_OK(runtime_destroy(fixture.runtime));
}

static void test_endpoint_properties(void)
{
    WineAudioPropertyKey endpoint = {0x1da5d803, 0xd492, 0x4edd,
        {0x8c, 0x23, 0xe0, 0xc0, 0xff, 0xee, 0x7f, 0x0e}, 3};
    WineAudioPropertyValue value;
    WineAudioPropertyValue32 value32;
    const char *device = wine_audio_render_device;
    CHECK_OK(wine_audio_endpoint_property(device, AUDIO_RENDER_FLOW, &endpoint, &value, NULL, NULL));
    CHECK(value.type == WINE_AUDIO_PROPERTY_UINT32 && value.value.number == 3);
    wine_audio_endpoint_property_to_32(&value, 0, &value32);
    CHECK(value32.type == WINE_AUDIO_PROPERTY_UINT32 && value32.value.number == 3);
    endpoint.property_id = 0;
    CHECK_OK(wine_audio_endpoint_property(device, AUDIO_RENDER_FLOW, &endpoint, &value, NULL, NULL));
    CHECK(value.type == WINE_AUDIO_PROPERTY_UINT32 && value.value.number == 1);
    endpoint.property_id = 999;
    CHECK(wine_audio_endpoint_property(device, AUDIO_RENDER_FLOW, &endpoint, &value, NULL, NULL) ==
          RUNTIME_STATUS_NOT_FOUND);
    CHECK(value.type == WINE_AUDIO_PROPERTY_EMPTY);
    CHECK(wine_audio_endpoint_property("missing", AUDIO_RENDER_FLOW, &endpoint, &value, NULL, NULL) ==
          RUNTIME_STATUS_NOT_FOUND);
    CHECK(wine_audio_endpoint_property(device, AUDIO_RENDER_FLOW, NULL, &value, NULL, NULL) ==
          RUNTIME_STATUS_INVALID_ARGUMENT);

    const WineAudioPropertyKey friendly_name = {0xa45c254e, 0xdf1c, 0x4efd,
        {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}, 14};
    uint16_t name[WINE_AUDIO_ENDPOINT_NAME_UNITS] = {0};
    uint32_t size = sizeof(name) - 1;
    CHECK(wine_audio_endpoint_property(device, AUDIO_RENDER_FLOW, &friendly_name, &value, name, &size) ==
          RUNTIME_STATUS_LIMIT_REACHED);
    CHECK(size == sizeof(name) && value.type == WINE_AUDIO_PROPERTY_EMPTY && !name[0]);
    CHECK_OK(wine_audio_endpoint_property(device, AUDIO_RENDER_FLOW, &friendly_name, &value, name, &size));
    CHECK(value.type == WINE_AUDIO_PROPERTY_STRING && value.value.string == name);
    CHECK(memcmp(name, wine_audio_render_name, sizeof(name)) == 0 && !name[WINE_AUDIO_ENDPOINT_NAME_UNITS - 1]);
    const uint32_t guest_buffer = UINT32_C(0xb1230000);
    wine_audio_endpoint_property_to_32(&value, guest_buffer, &value32);
    CHECK(value32.type == WINE_AUDIO_PROPERTY_STRING && value32.value.string == guest_buffer);
    CHECK(!value32.reserved[0] && !value32.reserved[1] && !value32.reserved[2]);
}

int main(void)
{
    test_lifecycle_and_retry();
    test_channel_volume();
    test_event_driven_render();
    test_resampling(44100, AUDIO_RESAMPLING_LINEAR);
    test_resampling(48000, AUDIO_RESAMPLING_LINEAR);
    test_resampling(22050, AUDIO_RESAMPLING_LINEAR);
    test_resampling(44100, AUDIO_RESAMPLING_SINC);
    test_resampling(22050, AUDIO_RESAMPLING_SINC);
    test_ring_wrap_and_underrun();
    test_downsampling_small_writes();
    test_pcm_formats();
    test_shared_output_and_process_exit();
    test_device_clock();
    test_resampling_rounding_and_clamping();
    test_endpoint_properties();
    test_decoder_framing();
    test_demuxer_stream();
    test_builtin_media_provider();
    return EXIT_SUCCESS;
}
