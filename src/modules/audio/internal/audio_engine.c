#define _POSIX_C_SOURCE 200809L
#include "audio_engine.h"
#include "resampler.h"
#include "switch_backend.h"

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#include <windows.h>
#else
#include <errno.h>
#include <pthread.h>
#include <time.h>
#endif

enum {
    AUDIO_MAX_STREAMS = 64,
    AUDIO_PUMP_INTERVAL_MS = 5,
    AUDIO_NANOSECONDS_PER_MILLISECOND = 1000000,
    AUDIO_NANOSECONDS_PER_SECOND = 1000000000
};

typedef struct AudioStream {
    struct AudioStream *next;
    GuestProcess *owner;
    AudioStreamHandle handle;
    AudioResampler resampler;
    AudioOutputFrame *ring;
    uint32_t source_capacity;
    uint32_t output_capacity;
    uint32_t output_read_index;
    uint32_t output_pending;
    uint32_t output_submitted;
    uint32_t period_frames[AUDIO_OUTPUT_PERIOD_COUNT];
    uint64_t source_written;
    uint64_t output_played;
    uint64_t underruns;
    uint64_t overruns;
    void (*signal_ready)(void *);
    void (*release_event)(void *);
    void *event;
    bool event_driven;
    bool running;
    bool fed_since_underrun;
} AudioStream;

typedef struct AudioEngine {
    struct AudioEngine *next;
    RuntimeContext *runtime;
    AudioStream *streams;
    AudioBackendOps backend;
    void *backend_context;
    void *device;
    uint32_t stream_count;
    uint32_t running_count;
    uint32_t period_head;
    uint32_t period_count;
    uint32_t period_frames[AUDIO_OUTPUT_PERIOD_COUNT];
    uint64_t device_played_frames;
    bool worker_started;
    bool worker_stopping;
#ifdef _WIN32
    HANDLE worker;
    CONDITION_VARIABLE wake_worker;
#else
    pthread_t worker;
    pthread_cond_t wake_worker;
#endif
} AudioEngine;

static AudioEngine *engines;
static AudioStreamHandle next_stream_handle = 1;

#if defined(_WIN32)
static SRWLOCK audio_lock = SRWLOCK_INIT;

static RuntimeStatus lock_audio(void)
{
    AcquireSRWLockExclusive(&audio_lock);
    return RUNTIME_STATUS_OK;
}

static void unlock_audio(void)
{
    ReleaseSRWLockExclusive(&audio_lock);
}
#else
static pthread_mutex_t audio_lock = PTHREAD_MUTEX_INITIALIZER;

static RuntimeStatus lock_audio(void)
{
    return pthread_mutex_lock(&audio_lock) == 0 ? RUNTIME_STATUS_OK : RUNTIME_STATUS_INTERNAL_ERROR;
}

static void unlock_audio(void)
{
    pthread_mutex_unlock(&audio_lock);
}
#endif

static RuntimeStatus pump_output(AudioEngine *engine);
static uint64_t played_source_frames(const AudioStream *stream);

static void wake_audio_worker(AudioEngine *engine)
{
#ifdef _WIN32
    WakeConditionVariable(&engine->wake_worker);
#else
    if (pthread_cond_signal(&engine->wake_worker))
        abort();
#endif
}

static void wait_for_start(AudioEngine *engine)
{
#ifdef _WIN32
    if (!SleepConditionVariableSRW(&engine->wake_worker, &audio_lock, INFINITE, 0))
        abort();
#else
    if (pthread_cond_wait(&engine->wake_worker, &audio_lock))
        abort();
#endif
}

static void wait_for_cadence(AudioEngine *engine)
{
#ifdef _WIN32
    if (!SleepConditionVariableSRW(&engine->wake_worker, &audio_lock, AUDIO_PUMP_INTERVAL_MS, 0) &&
        GetLastError() != ERROR_TIMEOUT)
        abort();
#else
    struct timespec deadline;
    if (clock_gettime(CLOCK_REALTIME, &deadline))
        abort();
    deadline.tv_nsec += AUDIO_PUMP_INTERVAL_MS * AUDIO_NANOSECONDS_PER_MILLISECOND;
    if (deadline.tv_nsec >= AUDIO_NANOSECONDS_PER_SECOND) {
        deadline.tv_nsec -= AUDIO_NANOSECONDS_PER_SECOND;
        ++deadline.tv_sec;
    }
    int status;
    do {
        status = pthread_cond_timedwait(&engine->wake_worker, &audio_lock, &deadline);
    } while (!status && engine->running_count && !engine->worker_stopping);
    if (status && status != ETIMEDOUT)
        abort();
#endif
}

static void run_audio_worker(AudioEngine *engine)
{
    if (lock_audio() != RUNTIME_STATUS_OK)
        abort();
    while (!engine->worker_stopping) {
        if (!engine->running_count) {
            wait_for_start(engine);
            continue;
        }
        if (pump_output(engine) == RUNTIME_STATUS_OK) {
            for (AudioStream *stream = engine->streams; stream; stream = stream->next) {
                if (stream->running && stream->signal_ready &&
                    stream->source_written - played_source_frames(stream) < stream->source_capacity)
                    stream->signal_ready(stream->event);
            }
        }
        wait_for_cadence(engine);
    }
    unlock_audio();
}

#ifdef _WIN32
static DWORD WINAPI audio_worker_entry(void *context)
{
    run_audio_worker(context);
    return 0;
}
#else
static void *audio_worker_entry(void *context)
{
    run_audio_worker(context);
    return NULL;
}
#endif

static RuntimeStatus start_audio_worker(AudioEngine *engine)
{
    if (!engine->worker_started) {
#ifdef _WIN32
        engine->worker = CreateThread(NULL, 0, audio_worker_entry, engine, 0, NULL);
        if (!engine->worker)
            return RUNTIME_STATUS_INTERNAL_ERROR;
#else
        if (pthread_create(&engine->worker, NULL, audio_worker_entry, engine))
            return RUNTIME_STATUS_INTERNAL_ERROR;
#endif
        engine->worker_started = true;
    }
    return RUNTIME_STATUS_OK;
}

static AudioEngine **find_engine_link(RuntimeContext *runtime)
{
    AudioEngine **link = &engines;
    while (*link && (*link)->runtime != runtime) {
        link = &(*link)->next;
    }
    return link;
}

static RuntimeStatus lock_engine(RuntimeContext *runtime, AudioEngine **out_engine)
{
    if (!runtime) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    RuntimeStatus status = lock_audio();
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    *out_engine = *find_engine_link(runtime);
    if (!*out_engine) {
        unlock_audio();
        return RUNTIME_STATUS_NOT_FOUND;
    }
    return RUNTIME_STATUS_OK;
}

static AudioStream **find_stream_link(AudioEngine *engine, AudioStreamHandle handle)
{
    AudioStream **link = &engine->streams;
    while (*link && (*link)->handle != handle) {
        link = &(*link)->next;
    }
    return link;
}

static RuntimeStatus lock_stream(RuntimeContext *runtime, AudioStreamHandle handle,
                                 AudioEngine **out_engine, AudioStream **out_stream)
{
    if (handle == AUDIO_STREAM_INVALID) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    RuntimeStatus status = lock_engine(runtime, out_engine);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    *out_stream = *find_stream_link(*out_engine, handle);
    if (!*out_stream) {
        unlock_audio();
        return RUNTIME_STATUS_NOT_FOUND;
    }
    return RUNTIME_STATUS_OK;
}

RuntimeStatus audio_engine_initialize(RuntimeContext *runtime)
{
    if (!runtime) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    AudioEngine *engine = calloc(1, sizeof(*engine));
    if (!engine) {
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    }
    engine->runtime = runtime;
    engine->backend = audio_switch_backend;
    RuntimeStatus status = lock_audio();
    if (status != RUNTIME_STATUS_OK) {
        free(engine);
        return status;
    }
    if (*find_engine_link(runtime)) {
        unlock_audio();
        free(engine);
        return RUNTIME_STATUS_ALREADY_EXISTS;
    }
#ifdef _WIN32
    InitializeConditionVariable(&engine->wake_worker);
#else
    if (pthread_cond_init(&engine->wake_worker, NULL)) {
        unlock_audio();
        free(engine);
        return RUNTIME_STATUS_INTERNAL_ERROR;
    }
#endif
    engine->next = engines;
    engines = engine;
    unlock_audio();
    return RUNTIME_STATUS_OK;
}

static void free_stream(AudioStream *stream)
{
    if (stream->release_event)
        stream->release_event(stream->event);
    audio_resampler_destroy(&stream->resampler);
    free(stream->ring);
    free(stream);
}

static void unlink_stream(AudioEngine *engine, AudioStream **link)
{
    AudioStream *stream = *link;
    *link = stream->next;
    if (stream->running) {
        --engine->running_count;
    }
    --engine->stream_count;
    free_stream(stream);
}

static void reclaim_period(AudioEngine *engine)
{
    uint32_t head = engine->period_head;
    engine->device_played_frames += engine->period_frames[head];
    for (AudioStream *stream = engine->streams; stream; stream = stream->next) {
        uint32_t finished = stream->period_frames[head];
        if (!finished) {
            continue;
        }
        stream->period_frames[head] = 0;
        stream->output_read_index = (stream->output_read_index + finished) % stream->output_capacity;
        stream->output_pending -= finished;
        stream->output_submitted -= finished;
        stream->output_played += finished;
    }
    engine->period_head = (head + 1) % AUDIO_OUTPUT_PERIOD_COUNT;
    --engine->period_count;
}

static RuntimeStatus reclaim_output(AudioEngine *engine)
{
    uint32_t completed_periods = 0;
    RuntimeStatus status = engine->backend.reclaim(engine->device, &completed_periods);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    if (completed_periods > engine->period_count) {
        return RUNTIME_STATUS_IO_ERROR;
    }
    for (uint32_t period = 0; period < completed_periods; ++period) {
        reclaim_period(engine);
    }
    return RUNTIME_STATUS_OK;
}

static void close_output(AudioEngine *engine)
{
    engine->backend.close(engine->device);
    engine->device = NULL;
    engine->period_head = 0;
    engine->period_count = 0;
    for (AudioStream *stream = engine->streams; stream; stream = stream->next) {
        stream->output_submitted = 0;
        memset(stream->period_frames, 0, sizeof(stream->period_frames));
    }
}

static RuntimeStatus settle_idle_output(AudioEngine *engine)
{
    if (!engine->running_count && engine->worker_started)
        wake_audio_worker(engine);
    if (!engine->device || engine->running_count) {
        return RUNTIME_STATUS_OK;
    }
    return reclaim_output(engine);
}

void audio_engine_process_exited(RuntimeContext *runtime, GuestProcess *process)
{
    AudioEngine *engine;
    if (!process || lock_engine(runtime, &engine) != RUNTIME_STATUS_OK) {
        return;
    }
    AudioStream **link = &engine->streams;
    while (*link) {
        if ((*link)->owner == process) {
            unlink_stream(engine, link);
        } else {
            link = &(*link)->next;
        }
    }
    settle_idle_output(engine);
    unlock_audio();
}

void audio_engine_shutdown(RuntimeContext *runtime)
{
    if (lock_audio() != RUNTIME_STATUS_OK) {
        return;
    }
    AudioEngine **link = find_engine_link(runtime);
    AudioEngine *engine = *link;
    if (engine) {
        engine->worker_stopping = true;
        if (engine->worker_started)
            wake_audio_worker(engine);
        if (engine->device) {
            close_output(engine);
        }
        while (engine->streams) {
            unlink_stream(engine, &engine->streams);
        }
        *link = engine->next;
    }
    unlock_audio();
    if (!engine)
        return;
#ifdef _WIN32
    if (engine->worker_started) {
        if (WaitForSingleObject(engine->worker, INFINITE) != WAIT_OBJECT_0 || !CloseHandle(engine->worker))
            abort();
    }
#else
    if ((engine->worker_started && pthread_join(engine->worker, NULL)) || pthread_cond_destroy(&engine->wake_worker))
        abort();
#endif
    free(engine);
}

RuntimeStatus audio_set_backend(RuntimeContext *runtime, const AudioBackendOps *operations,
                                void *backend_context)
{
    if (operations && (!operations->open || !operations->start || !operations->submit ||
                       !operations->reclaim || !operations->close)) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    AudioEngine *engine;
    RuntimeStatus status = lock_engine(runtime, &engine);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    if (engine->stream_count || engine->device) {
        unlock_audio();
        return RUNTIME_STATUS_BUSY;
    }
    engine->backend = operations ? *operations : audio_switch_backend;
    engine->backend_context = operations ? backend_context : NULL;
    unlock_audio();
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus validate_stream_config(const AudioStreamConfig *config)
{
    if (!config || !config->source_capacity_frames ||
        (config->resampling_quality != AUDIO_RESAMPLING_LINEAR &&
         config->resampling_quality != AUDIO_RESAMPLING_SINC)) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    RuntimeStatus status = audio_validate_format(&config->format);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    if (config->source_capacity_frames > config->format.sample_rate * AUDIO_MAX_BUFFER_SECONDS) {
        return RUNTIME_STATUS_LIMIT_REACHED;
    }
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus create_stream(AudioEngine *engine, GuestProcess *owner,
                                   const AudioStreamConfig *config, AudioStreamHandle *out_stream)
{
    if (engine->stream_count == AUDIO_MAX_STREAMS || next_stream_handle == AUDIO_STREAM_INVALID) {
        return RUNTIME_STATUS_LIMIT_REACHED;
    }
    AudioStream *stream = calloc(1, sizeof(*stream));
    if (!stream) {
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    }
    RuntimeStatus status = audio_resampler_initialize(&stream->resampler, config);
    if (status != RUNTIME_STATUS_OK) {
        free_stream(stream);
        return status;
    }
    stream->source_capacity = config->source_capacity_frames;
    stream->event_driven = config->event_driven != 0;
    stream->output_capacity = (uint32_t)audio_resampler_output_count(&stream->resampler, stream->source_capacity) + 1;
    stream->ring = malloc(stream->output_capacity * sizeof(*stream->ring));
    if (!stream->ring) {
        free_stream(stream);
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    }
    stream->owner = owner;
    stream->handle = next_stream_handle++;
    stream->next = engine->streams;
    engine->streams = stream;
    ++engine->stream_count;
    *out_stream = stream->handle;
    return RUNTIME_STATUS_OK;
}

RuntimeStatus audio_stream_open(RuntimeContext *runtime, GuestProcess *owner,
                                const AudioStreamConfig *config, AudioStreamHandle *out_stream)
{
    if (!out_stream) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    *out_stream = AUDIO_STREAM_INVALID;
    RuntimeStatus status = validate_stream_config(config);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    AudioEngine *engine;
    status = lock_engine(runtime, &engine);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    status = create_stream(engine, owner, config, out_stream);
    unlock_audio();
    return status;
}

RuntimeStatus audio_stream_set_volumes(RuntimeContext *runtime, AudioStreamHandle handle, float master_volume,
                                       const float *stream_volumes, const float *session_volumes)
{
    if (!stream_volumes || !session_volumes)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    AudioEngine *engine;
    AudioStream *stream;
    RuntimeStatus status = lock_stream(runtime, handle, &engine, &stream);
    if (status != RUNTIME_STATUS_OK)
        return status;
    audio_resampler_set_volumes(&stream->resampler, master_volume, stream_volumes, session_volumes);
    unlock_audio();
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus start_output(AudioEngine *engine)
{
    if (engine->device) {
        return RUNTIME_STATUS_OK;
    }
    void *device = NULL;
    RuntimeStatus status = engine->backend.open(engine->backend_context, &device);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    if (!device) {
        return RUNTIME_STATUS_INTERNAL_ERROR;
    }
    status = engine->backend.start(device);
    if (status != RUNTIME_STATUS_OK) {
        engine->backend.close(device);
        return status;
    }
    engine->device = device;
    return RUNTIME_STATUS_OK;
}

RuntimeStatus audio_stream_set_event(RuntimeContext *runtime, AudioStreamHandle handle,
                                    void (*signal_ready)(void *), void (*release_event)(void *), void *event)
{
    if (!signal_ready || !release_event || !event)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    AudioEngine *engine;
    AudioStream *stream;
    RuntimeStatus status = lock_stream(runtime, handle, &engine, &stream);
    if (status != RUNTIME_STATUS_OK)
        return status;
    if (!stream->event_driven)
        status = RUNTIME_STATUS_NOT_SUPPORTED;
    else if (stream->event)
        status = RUNTIME_STATUS_ALREADY_EXISTS;
    else {
        stream->signal_ready = signal_ready;
        stream->release_event = release_event;
        stream->event = event;
    }
    unlock_audio();
    return status;
}

RuntimeStatus audio_stream_start(RuntimeContext *runtime, AudioStreamHandle handle)
{
    AudioEngine *engine;
    AudioStream *stream;
    RuntimeStatus status = lock_stream(runtime, handle, &engine, &stream);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    if (stream->running)
        status = RUNTIME_STATUS_ALREADY_EXISTS;
    else if (stream->event_driven && !stream->event)
        status = RUNTIME_STATUS_INVALID_ARGUMENT;
    if (status == RUNTIME_STATUS_OK) {
#ifdef __SWITCH__
        status = start_audio_worker(engine);
#else
        if (stream->event_driven)
            status = start_audio_worker(engine);
#endif
    }
    if (status == RUNTIME_STATUS_OK)
        status = start_output(engine);
    if (status == RUNTIME_STATUS_OK) {
        stream->running = true;
        stream->fed_since_underrun = false;
        ++engine->running_count;
        if (engine->worker_started && engine->running_count == 1)
            wake_audio_worker(engine);
    }
    unlock_audio();
    return status;
}

RuntimeStatus audio_stream_stop(RuntimeContext *runtime, AudioStreamHandle handle)
{
    AudioEngine *engine;
    AudioStream *stream;
    RuntimeStatus status = lock_stream(runtime, handle, &engine, &stream);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    if (stream->running) {
        stream->running = false;
        --engine->running_count;
        status = settle_idle_output(engine);
    }
    unlock_audio();
    return status;
}

RuntimeStatus audio_stream_reset(RuntimeContext *runtime, AudioStreamHandle handle)
{
    AudioEngine *engine;
    AudioStream *stream;
    RuntimeStatus status = lock_stream(runtime, handle, &engine, &stream);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    if (stream->running) {
        unlock_audio();
        return RUNTIME_STATUS_BUSY;
    }
    stream->output_read_index = 0;
    stream->output_pending = 0;
    stream->output_submitted = 0;
    stream->source_written = 0;
    stream->output_played = 0;
    stream->underruns = 0;
    stream->overruns = 0;
    stream->fed_since_underrun = false;
    memset(stream->period_frames, 0, sizeof(stream->period_frames));
    audio_resampler_reset(&stream->resampler);
    unlock_audio();
    return RUNTIME_STATUS_OK;
}

RuntimeStatus audio_stream_close(RuntimeContext *runtime, AudioStreamHandle handle)
{
    if (handle == AUDIO_STREAM_INVALID) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    AudioEngine *engine;
    RuntimeStatus status = lock_engine(runtime, &engine);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    AudioStream **link = find_stream_link(engine, handle);
    if (!*link) {
        unlock_audio();
        return RUNTIME_STATUS_NOT_FOUND;
    }
    unlink_stream(engine, link);
    status = settle_idle_output(engine);
    unlock_audio();
    return status;
}

static uint64_t played_source_frames(const AudioStream *stream)
{
    if (!stream->output_pending) {
        return stream->source_written;
    }
    uint64_t whole_seconds = stream->output_played / AUDIO_OUTPUT_RATE;
    uint64_t remaining_frames = stream->output_played % AUDIO_OUTPUT_RATE;
    uint32_t source_rate = stream->resampler.source.sample_rate;
    uint64_t played = whole_seconds * source_rate + remaining_frames * source_rate / AUDIO_OUTPUT_RATE;
    return played < stream->source_written ? played : stream->source_written;
}

static RuntimeStatus write_source_frames(AudioStream *stream, const void *samples, uint32_t source_frames)
{
    uint64_t source_pending = stream->source_written - played_source_frames(stream);
    uint64_t output_frames = audio_resampler_output_count(&stream->resampler, source_frames);
    if (source_frames > stream->source_capacity - source_pending ||
        output_frames > stream->output_capacity - stream->output_pending) {
        ++stream->overruns;
        return RUNTIME_STATUS_LIMIT_REACHED;
    }
    if (source_frames > UINT64_MAX - stream->source_written ||
        output_frames > UINT64_MAX - stream->output_played - stream->output_pending) {
        return RUNTIME_STATUS_LIMIT_REACHED;
    }
    uint32_t write_index = (stream->output_read_index + stream->output_pending) % stream->output_capacity;
    stream->output_pending += audio_resampler_write(&stream->resampler, samples, source_frames,
                                                    stream->ring, stream->output_capacity, write_index);
    stream->source_written += source_frames;
    return RUNTIME_STATUS_OK;
}

RuntimeStatus audio_stream_write(RuntimeContext *runtime, AudioStreamHandle handle,
                                 const void *samples, uint32_t source_frames)
{
    AudioEngine *engine;
    AudioStream *stream;
    RuntimeStatus status = lock_stream(runtime, handle, &engine, &stream);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    status = write_source_frames(stream, samples, source_frames);
    unlock_audio();
    return status;
}

RuntimeStatus audio_stream_get_state(RuntimeContext *runtime, AudioStreamHandle handle,
                                     AudioStreamState *out_state)
{
    if (!out_state) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    AudioEngine *engine;
    AudioStream *stream;
    RuntimeStatus status = lock_stream(runtime, handle, &engine, &stream);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    uint64_t source_played = played_source_frames(stream);
    uint32_t source_pending = (uint32_t)(stream->source_written - source_played);
    *out_state = (AudioStreamState){
        .running = stream->running,
        .source_capacity_frames = stream->source_capacity,
        .source_pending_frames = source_pending,
        .source_available_frames = stream->source_capacity - source_pending,
        .source_written_frames = stream->source_written,
        .source_played_frames = source_played,
        .output_pending_frames = stream->output_pending,
        .output_submitted_frames = stream->output_submitted,
        .output_played_frames = stream->output_played,
        .device_played_frames = engine->device_played_frames,
        .underruns = stream->underruns,
        .overruns = stream->overruns
    };
    unlock_audio();
    return RUNTIME_STATUS_OK;
}

static uint32_t pending_period_frames(const AudioStream *stream)
{
    if (!stream->running) {
        return 0;
    }
    uint32_t available = stream->output_pending - stream->output_submitted;
    return available < AUDIO_OUTPUT_PERIOD_FRAMES ? available : AUDIO_OUTPUT_PERIOD_FRAMES;
}

typedef struct AudioMixedFrame {
    int32_t left;
    int32_t right;
} AudioMixedFrame;

static void mix_stream(const AudioStream *stream, AudioMixedFrame *mix, uint32_t frames)
{
    uint32_t read_index = (stream->output_read_index + stream->output_submitted) % stream->output_capacity;
    for (uint32_t frame = 0; frame < frames; ++frame) {
        mix[frame].left += stream->ring[read_index].left;
        mix[frame].right += stream->ring[read_index].right;
        read_index = (read_index + 1) % stream->output_capacity;
    }
}

static uint32_t mix_period(AudioEngine *engine, uint32_t slot, AudioOutputFrame *output)
{
    AudioMixedFrame mix[AUDIO_OUTPUT_PERIOD_FRAMES] = {0};
    uint32_t period_frames = 0;
    for (AudioStream *stream = engine->streams; stream; stream = stream->next) {
        uint32_t frames = pending_period_frames(stream);
        stream->period_frames[slot] = frames;
        if (frames > period_frames) {
            period_frames = frames;
        }
        if (frames) {
            mix_stream(stream, mix, frames);
        }
    }
    for (uint32_t frame = 0; frame < period_frames; ++frame) {
        output[frame] = (AudioOutputFrame){audio_clamp_output_sample(mix[frame].left),
                                          audio_clamp_output_sample(mix[frame].right)};
    }
    return period_frames;
}

static RuntimeStatus submit_pending_output(AudioEngine *engine)
{
    AudioOutputFrame output[AUDIO_OUTPUT_PERIOD_FRAMES];
    while (engine->period_count < AUDIO_OUTPUT_PERIOD_COUNT) {
        uint32_t slot = (engine->period_head + engine->period_count) % AUDIO_OUTPUT_PERIOD_COUNT;
        uint32_t frames = mix_period(engine, slot, output);
        if (!frames) {
            return RUNTIME_STATUS_OK;
        }
        RuntimeStatus status = engine->backend.submit(engine->device, output, frames);
        if (status != RUNTIME_STATUS_OK) {
            return status;
        }
        engine->period_frames[slot] = frames;
        ++engine->period_count;
        for (AudioStream *stream = engine->streams; stream; stream = stream->next) {
            uint32_t submitted = stream->period_frames[slot];
            stream->output_submitted += submitted;
            stream->fed_since_underrun |= submitted != 0;
        }
    }
    return RUNTIME_STATUS_OK;
}

static void record_underruns(AudioEngine *engine)
{
    for (AudioStream *stream = engine->streams; stream; stream = stream->next) {
        if (stream->running && stream->fed_since_underrun &&
            (!stream->output_pending || !engine->period_count)) {
            ++stream->underruns;
            stream->fed_since_underrun = false;
        }
    }
}

static RuntimeStatus pump_output(AudioEngine *engine)
{
    RuntimeStatus status = RUNTIME_STATUS_OK;
    if (engine->running_count) {
        status = start_output(engine);
    }
    if (status == RUNTIME_STATUS_OK && engine->device) {
        status = reclaim_output(engine);
        if (status == RUNTIME_STATUS_OK) {
            record_underruns(engine);
            status = submit_pending_output(engine);
        } else {
            close_output(engine);
        }
    }
    return status;
}

RuntimeStatus audio_pump(RuntimeContext *runtime)
{
    AudioEngine *engine;
    RuntimeStatus status = lock_engine(runtime, &engine);
    if (status == RUNTIME_STATUS_OK) {
        status = pump_output(engine);
        unlock_audio();
    }
    return status;
}
