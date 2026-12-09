#define _DEFAULT_SOURCE
#include "unix_calls_audio_internal.h"
#include "memory.h"

#include <stdio.h>
#include <sys/mman.h>

#define CHECK(condition) do { \
    if (!(condition)) { \
        fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition); \
        exit(EXIT_FAILURE); \
    } \
} while (0)

enum {
    CREATE_STREAM = 5, RELEASE_STREAM = 6, START_STREAM = 7,
    GET_RENDER_BUFFER = 10, RELEASE_RENDER_BUFFER = 11, GET_FREQUENCY = 22, GET_POSITION = 23,
    TEST_SOURCE_RATE = 24000, TEST_CHANNELS = 2, TEST_FRAME_BYTES = TEST_CHANNELS * sizeof(int16_t),
    PLAYED_FRAMES = 4, TEST_COUNTER = 371
};

typedef struct CreateAudio {
    const WCHAR *name;
    const char *device;
    uint32_t flow, share, flags;
    int64_t duration, period;
    const WAVEFORMATEX *format;
    HRESULT result;
    uint32_t *channels;
    WineAudioStream *stream;
} CreateAudio;

typedef struct CreateAudio32 {
    uint32_t name, device, flow, share, flags;
    int64_t duration, period;
    uint32_t format;
    HRESULT result;
    uint32_t channels, stream;
} CreateAudio32;

typedef struct RenderBuffer {
    WineAudioStream stream;
    uint32_t frames;
    HRESULT result;
    BYTE **data;
} RenderBuffer;

typedef struct RenderBuffer32 {
    WineAudioStream stream;
    uint32_t frames;
    HRESULT result;
    uint32_t data;
} RenderBuffer32;

typedef struct ReleaseBuffer {
    WineAudioStream stream;
    uint32_t frames, flags;
    HRESULT result;
} ReleaseBuffer;

typedef struct Frequency {
    WineAudioStream stream;
    HRESULT result;
    uint64_t *value;
} Frequency;

typedef struct Frequency32 {
    WineAudioStream stream;
    HRESULT result;
    uint32_t value;
} Frequency32;

typedef struct Position {
    WineAudioStream stream;
    BOOL device;
    HRESULT result;
    uint64_t *frames, *counter;
} Position;

typedef struct Position32 {
    WineAudioStream stream;
    BOOL device;
    HRESULT result;
    uint32_t frames, counter;
} Position32;

typedef struct GuestAudioArguments {
    WAVEFORMATEX format;
    uint32_t channels, scratch;
    WineAudioStream stream;
    uint64_t frequency, position, counter;
} GuestAudioArguments;

extern const unixlib_entry_t test_audio_unix_funcs[];
extern const unixlib_entry_t test_audio_wow64_unix_funcs[];

static void *scratch_mapping;
static SIZE_T scratch_bytes;
static ULONG_PTR last_zero_bits;
static uint32_t queued_periods;
static RuntimeStatus forced_write_status = RUNTIME_STATUS_OK;

RuntimeStatus __real_audio_stream_write(RuntimeContext *runtime, AudioStreamHandle handle,
                                        const void *samples, uint32_t source_frames);

RuntimeStatus __wrap_audio_stream_write(RuntimeContext *runtime, AudioStreamHandle handle,
                                        const void *samples, uint32_t source_frames)
{
    if (forced_write_status != RUNTIME_STATUS_OK) {
        RuntimeStatus status = forced_write_status;
        forced_write_status = RUNTIME_STATUS_OK;
        return status;
    }
    return __real_audio_stream_write(runtime, handle, samples, source_frames);
}

NTSTATUS WINAPI NtAllocateVirtualMemory(HANDLE process, void **address, ULONG_PTR zero_bits, SIZE_T *size,
                                       ULONG allocation_type, ULONG protection)
{
    CHECK(process == NtCurrentProcess() && !*address && !scratch_mapping);
    CHECK(allocation_type == (MEM_RESERVE | MEM_COMMIT) && protection == PAGE_READWRITE);
    uintptr_t hint = zero_bits == INT32_MAX ? UINT32_C(0x60000000) : UINT32_C(0x70000000);
    last_zero_bits = zero_bits;
    const uint32_t capacity_frames = AUDIO_MIN_BUFFER_PERIODS * AUDIO_OUTPUT_PERIOD_FRAMES / 2;
    CHECK(*size == capacity_frames * TEST_FRAME_BYTES);
    *size = (*size + MEMORY_PAGE_SIZE - 1) & ~(MEMORY_PAGE_SIZE - 1);
    void *mapping = mmap((void *)hint, *size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(mapping != MAP_FAILED);
    scratch_mapping = *address = mapping;
    scratch_bytes = *size;
    return STATUS_SUCCESS;
}

NTSTATUS WINAPI NtFreeVirtualMemory(HANDLE process, void **address, SIZE_T *size, ULONG free_type)
{
    CHECK(process == NtCurrentProcess() && *address == scratch_mapping && !*size && free_type == MEM_RELEASE);
    CHECK(munmap(scratch_mapping, scratch_bytes) == 0);
    scratch_mapping = NULL;
    scratch_bytes = 0;
    return STATUS_SUCCESS;
}

NTSTATUS WINAPI NtQueryPerformanceCounter(LARGE_INTEGER *counter, LARGE_INTEGER *frequency)
{
    CHECK(!frequency);
    counter->QuadPart = TEST_COUNTER;
    return STATUS_SUCCESS;
}

NTSTATUS wine_bridge_unix_success(void *arguments)
{
    (void)arguments;
    return STATUS_SUCCESS;
}

NTSTATUS wine_bridge_unix_not_implemented(void *arguments)
{
    (void)arguments;
    return STATUS_NOT_IMPLEMENTED;
}

static RuntimeStatus open_output(void *context, void **device)
{
    *device = context;
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus start_output(void *device)
{
    CHECK(device == &queued_periods);
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus submit_output(void *device, const AudioOutputFrame *frames, uint32_t count)
{
    CHECK(device == &queued_periods && frames && count == 2 * PLAYED_FRAMES);
    ++queued_periods;
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus reclaim_output(void *device, uint32_t *completed)
{
    CHECK(device == &queued_periods);
    *completed = queued_periods;
    queued_periods = 0;
    return RUNTIME_STATUS_OK;
}

static void close_output(void *device)
{
    CHECK(device == &queued_periods);
    queued_periods = 0;
}

static void verify_clock(const unixlib_entry_t *calls, GuestAudioArguments *guest, bool wow64)
{
    Frequency frequency = {.stream = guest->stream, .value = &guest->frequency};
    Frequency32 frequency32 = {.stream = guest->stream, .value = (uint32_t)(uintptr_t)&guest->frequency};
    CHECK(calls[GET_FREQUENCY](wow64 ? (void *)&frequency32 : &frequency) == STATUS_SUCCESS);
    CHECK((wow64 ? frequency32.result : frequency.result) == S_OK && guest->frequency == TEST_SOURCE_RATE);

    Position position = {.stream = guest->stream, .frames = &guest->position, .counter = &guest->counter};
    Position32 position32 = {.stream = guest->stream, .frames = (uint32_t)(uintptr_t)&guest->position,
                              .counter = (uint32_t)(uintptr_t)&guest->counter};
    void *request = wow64 ? (void *)&position32 : &position;
    CHECK(calls[GET_POSITION](request) == STATUS_SUCCESS);
    CHECK((wow64 ? position32.result : position.result) == S_OK);
    CHECK(guest->position == PLAYED_FRAMES && guest->counter == TEST_COUNTER);
    position.device = position32.device = TRUE;
    guest->position = guest->counter = UINT64_MAX;
    CHECK(calls[GET_POSITION](request) == STATUS_SUCCESS);
    CHECK((wow64 ? position32.result : position.result) == E_NOTIMPL);
    CHECK(guest->position == UINT64_MAX && guest->counter == UINT64_MAX);
}

static void verify_audio_stream(GuestAudioArguments *guest, bool wow64)
{
    const unixlib_entry_t *calls = wow64 ? test_audio_wow64_unix_funcs : test_audio_unix_funcs;
    CreateAudio create = {.format = &guest->format, .channels = &guest->channels, .stream = &guest->stream};
    CreateAudio32 create32 = {.format = (uint32_t)(uintptr_t)&guest->format,
                             .channels = (uint32_t)(uintptr_t)&guest->channels,
                             .stream = (uint32_t)(uintptr_t)&guest->stream};
    CHECK(calls[CREATE_STREAM](wow64 ? (void *)&create32 : &create) == STATUS_SUCCESS);
    CHECK((wow64 ? create32.result : create.result) == S_OK);
    CHECK(guest->channels == TEST_CHANNELS && guest->stream);
    CHECK(last_zero_bits == (wow64 ? INT32_MAX : MEMORY_WIDE_BASE - 1));

    BYTE *scratch = NULL;
    RenderBuffer render = {.stream = guest->stream, .frames = PLAYED_FRAMES, .data = &scratch};
    RenderBuffer32 render32 = {.stream = guest->stream, .frames = PLAYED_FRAMES,
                               .data = (uint32_t)(uintptr_t)&guest->scratch};
    CHECK(calls[GET_RENDER_BUFFER](wow64 ? (void *)&render32 : &render) == STATUS_SUCCESS);
    CHECK((wow64 ? render32.result : render.result) == S_OK);
    if (wow64)
        scratch = (void *)(uintptr_t)guest->scratch;
    CHECK(scratch && scratch == scratch_mapping && !((uintptr_t)scratch % MEMORY_PAGE_SIZE));
    CHECK((uintptr_t)scratch + scratch_bytes - 1 <= last_zero_bits);
    memset(scratch, 0x7f, scratch_bytes);

    ReleaseBuffer submit = {.stream = guest->stream, .frames = PLAYED_FRAMES};
    forced_write_status = RUNTIME_STATUS_LIMIT_REACHED;
    CHECK(calls[RELEASE_RENDER_BUFFER](&submit) == STATUS_SUCCESS && submit.result == AUDIO_BUFFER_TOO_LARGE);
    CHECK(calls[GET_RENDER_BUFFER](wow64 ? (void *)&render32 : &render) == STATUS_SUCCESS);
    CHECK((wow64 ? render32.result : render.result) == S_OK);
    if (wow64)
        scratch = (void *)(uintptr_t)guest->scratch;
    memset(scratch, 0x7f, scratch_bytes);
    CHECK(calls[RELEASE_RENDER_BUFFER](&submit) == STATUS_SUCCESS && submit.result == S_OK);
    AudioStreamArguments command = {.stream = guest->stream};
    CHECK(calls[START_STREAM](&command) == STATUS_SUCCESS && command.result == S_OK);
    verify_clock(calls, guest, wow64);
    CHECK(calls[RELEASE_STREAM](&command) == STATUS_SUCCESS && command.result == S_OK);
    CHECK(!scratch_mapping);
    CHECK(calls[RELEASE_STREAM](&command) == STATUS_SUCCESS && command.result == AUDIO_DEVICE_INVALIDATED);
}

void test_audio_abi(RuntimeContext *runtime)
{
    const AudioBackendOps backend = {
        .open = open_output, .start = start_output, .submit = submit_output, .reclaim = reclaim_output,
        .close = close_output
    };
    CHECK(audio_set_backend(runtime, &backend, &queued_periods) == RUNTIME_STATUS_OK);
    void *hint = (void *)(uintptr_t)UINT32_C(0x50000000);
    GuestAudioArguments *guest = mmap(hint, MEMORY_PAGE_SIZE, PROT_READ | PROT_WRITE,
                                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(guest != MAP_FAILED && (uintptr_t)guest + MEMORY_PAGE_SIZE - 1 <= INT32_MAX);
    *guest = (GuestAudioArguments){
        .format = {.wFormatTag = WAVE_FORMAT_PCM, .nChannels = TEST_CHANNELS, .nSamplesPerSec = TEST_SOURCE_RATE,
                   .nAvgBytesPerSec = TEST_SOURCE_RATE * TEST_FRAME_BYTES, .nBlockAlign = TEST_FRAME_BYTES,
                   .wBitsPerSample = 16}
    };
    verify_audio_stream(guest, false);
    verify_audio_stream(guest, true);
    CHECK(munmap(guest, MEMORY_PAGE_SIZE) == 0);
}
