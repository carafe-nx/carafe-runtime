#ifndef CARAFE_UNIX_CALL_AUDIO_INTERNAL_H
#define CARAFE_UNIX_CALL_AUDIO_INTERNAL_H

#include "unix_call_abi_internal.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>

#include "winerror.h"
#include "wingdi.h"
#include "mmreg.h"
#include "mmsystem.h"
#include "mmddk.h"

#include "audio.h"
#include "../audio_endpoint.h"

#define AUDIO_CLIENT_ERROR(code) ((HRESULT)(UINT32_C(0x88890000) | (code)))
#define AUDIO_UNSUPPORTED_FORMAT AUDIO_CLIENT_ERROR(0x08)
#define AUDIO_DEVICE_INVALIDATED AUDIO_CLIENT_ERROR(0x04)
enum {
    AUDIO_SHARED_MODE = 0,
    AUDIO_REFERENCE_UNITS_PER_SECOND = 10000000,
    AUDIO_MIN_BUFFER_PERIODS = 2 * AUDIO_OUTPUT_PERIOD_COUNT,
    AUDIO_MIX_CHANNELS = 2,
    AUDIO_MIX_BITS = 32,
    AUDIO_BUFFER_SILENT = 2,
    AUDIO_EVENT_CALLBACK = 0x00040000,
    AUDIO_RATE_ADJUST = 0x00100000,
    AUDIO_DRIVER_UNAVAILABLE = 0,
    AUDIO_DRIVER_PREFERRED = 3,
    AUDIO_SLOT_COUNT = 37
};

#define AUDIO_EXCLUSIVE_NOT_ALLOWED AUDIO_CLIENT_ERROR(0x0e)
#define AUDIO_BUFFER_TOO_LARGE AUDIO_CLIENT_ERROR(0x06)
typedef uint64_t WineAudioStream;

typedef struct WineAudioBuffer {
    struct WineAudioBuffer *next;
    RuntimeContext *runtime;
    GuestProcess *owner;
    AudioStreamHandle stream;
    BYTE *scratch;
    uint32_t source_rate;
    uint32_t flags;
    uint32_t reserved_frames;
} WineAudioBuffer;

typedef struct AudioStreamArguments {
    WineAudioStream stream;
    HRESULT result;
} AudioStreamArguments;

__attribute__((visibility("hidden")))
HRESULT audio_client_status(RuntimeStatus status);
__attribute__((visibility("hidden")))
bool decode_audio_format(const WAVEFORMATEX *wave, AudioFormat *format);
__attribute__((visibility("hidden")))
NTSTATUS audio_create(void *arguments);
__attribute__((visibility("hidden")))
NTSTATUS audio_create32(void *arguments);
__attribute__((visibility("hidden")))
WineAudioBuffer *audio_lock_buffer(WineAudioStream stream);
__attribute__((visibility("hidden")))
void audio_unlock_buffers(void);
__attribute__((visibility("hidden")))
RuntimeStatus audio_refresh_state(const WineAudioBuffer *buffer, AudioStreamState *state);
__attribute__((visibility("hidden")))
NTSTATUS audio_release(void *arguments);
__attribute__((visibility("hidden")))
NTSTATUS audio_start(void *arguments);
__attribute__((visibility("hidden")))
HRESULT audio_bind_event(WineAudioStream stream, uint32_t guest_event);
__attribute__((visibility("hidden")))
NTSTATUS audio_stop(void *arguments);
__attribute__((visibility("hidden")))
NTSTATUS audio_reset(void *arguments);
__attribute__((visibility("hidden")))
NTSTATUS audio_get_render_buffer(void *arguments);
__attribute__((visibility("hidden")))
NTSTATUS audio_get_render_buffer32(void *arguments);
__attribute__((visibility("hidden")))
NTSTATUS audio_release_render_buffer(void *arguments);
__attribute__((visibility("hidden")))
NTSTATUS audio_get_capture_buffer(void *arguments);
__attribute__((visibility("hidden")))
NTSTATUS audio_get_capture_buffer32(void *arguments);
__attribute__((visibility("hidden")))
NTSTATUS audio_release_capture_buffer(void *arguments);

__attribute__((visibility("hidden")))
NTSTATUS midi_get_driver(void *arguments);
__attribute__((visibility("hidden")))
NTSTATUS midi_init(void *arguments);
__attribute__((visibility("hidden")))
NTSTATUS midi_init32(void *arguments);
__attribute__((visibility("hidden")))
NTSTATUS midi_out_message(void *arguments);
__attribute__((visibility("hidden")))
NTSTATUS midi_in_message(void *arguments);
__attribute__((visibility("hidden")))
NTSTATUS midi_message32(void *arguments);
__attribute__((visibility("hidden")))
NTSTATUS midi_wait(void *arguments);
__attribute__((visibility("hidden")))
NTSTATUS midi_wait32(void *arguments);
__attribute__((visibility("hidden")))
NTSTATUS aux_message(void *arguments);
__attribute__((visibility("hidden")))
NTSTATUS aux_message32(void *arguments);

#endif
