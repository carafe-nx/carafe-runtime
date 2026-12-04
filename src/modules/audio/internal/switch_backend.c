#include "switch_backend.h"

#include <stddef.h>

#if defined(__SWITCH__)

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <switch.h>

enum { AUDIO_OUT_PAGE_BYTES = 0x1000 };

_Static_assert(sizeof(AudioOutputFrame) == 2 * sizeof(int16_t), "Stereo frame layout");
_Static_assert(AUDIO_OUTPUT_PERIOD_FRAMES * sizeof(AudioOutputFrame) <= AUDIO_OUT_PAGE_BYTES, "Audio period size");

typedef struct SwitchAudioOutput {
    AudioOutBuffer buffers[AUDIO_OUTPUT_PERIOD_COUNT];
    void *sample_pages;
    uint32_t head;
    uint32_t queued_periods;
} SwitchAudioOutput;

static bool audio_out_open;

static RuntimeStatus switch_output_open(void *context, void **out_device)
{
    (void)context;
    if (audio_out_open) {
        return RUNTIME_STATUS_BUSY;
    }
    SwitchAudioOutput *device = calloc(1, sizeof(*device));
    if (!device) {
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    }
    device->sample_pages = aligned_alloc(AUDIO_OUT_PAGE_BYTES, AUDIO_OUTPUT_PERIOD_COUNT * AUDIO_OUT_PAGE_BYTES);
    if (!device->sample_pages) {
        free(device);
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    }
    if (R_FAILED(audoutInitialize())) {
        free(device->sample_pages);
        free(device);
        return RUNTIME_STATUS_IO_ERROR;
    }
    if (audoutGetSampleRate() != AUDIO_OUTPUT_RATE || audoutGetChannelCount() != 2 ||
        audoutGetPcmFormat() != PcmFormat_Int16) {
        audoutExit();
        free(device->sample_pages);
        free(device);
        return RUNTIME_STATUS_NOT_SUPPORTED;
    }
    for (uint32_t slot = 0; slot < AUDIO_OUTPUT_PERIOD_COUNT; ++slot) {
        device->buffers[slot].buffer = (uint8_t *)device->sample_pages + slot * AUDIO_OUT_PAGE_BYTES;
        device->buffers[slot].buffer_size = AUDIO_OUT_PAGE_BYTES;
    }
    audio_out_open = true;
    *out_device = device;
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus switch_output_start(void *device)
{
    (void)device;
    return R_SUCCEEDED(audoutStartAudioOut()) ? RUNTIME_STATUS_OK : RUNTIME_STATUS_IO_ERROR;
}

static RuntimeStatus switch_output_submit(void *state, const AudioOutputFrame *frames, uint32_t frame_count)
{
    SwitchAudioOutput *device = state;
    if (!frame_count || frame_count > AUDIO_OUTPUT_PERIOD_FRAMES) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    if (device->queued_periods == AUDIO_OUTPUT_PERIOD_COUNT) {
        return RUNTIME_STATUS_BUSY;
    }
    uint32_t slot = (device->head + device->queued_periods) % AUDIO_OUTPUT_PERIOD_COUNT;
    AudioOutBuffer *buffer = &device->buffers[slot];
    buffer->data_size = frame_count * sizeof(*frames);
    memcpy(buffer->buffer, frames, buffer->data_size);
    armDCacheFlush(buffer->buffer, buffer->data_size);
    if (R_FAILED(audoutAppendAudioOutBuffer(buffer))) {
        return RUNTIME_STATUS_IO_ERROR;
    }
    ++device->queued_periods;
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus switch_output_reclaim(void *state, uint32_t *out_periods)
{
    SwitchAudioOutput *device = state;
    *out_periods = 0;
    while (device->queued_periods) {
        AudioOutBuffer *released = NULL;
        uint32_t released_count = 0;
        if (R_FAILED(audoutGetReleasedAudioOutBuffer(&released, &released_count))) {
            return *out_periods ? RUNTIME_STATUS_OK : RUNTIME_STATUS_IO_ERROR;
        }
        if (!released_count) {
            break;
        }
        if (released != &device->buffers[device->head]) {
            return RUNTIME_STATUS_IO_ERROR;
        }
        device->head = (device->head + 1) % AUDIO_OUTPUT_PERIOD_COUNT;
        --device->queued_periods;
        ++*out_periods;
    }
    return RUNTIME_STATUS_OK;
}

static void switch_output_close(void *state)
{
    SwitchAudioOutput *device = state;
    audoutStopAudioOut();
    audoutExit();
    free(device->sample_pages);
    free(device);
    audio_out_open = false;
}

#else

static RuntimeStatus switch_output_open(void *context, void **out_device)
{
    (void)context;
    *out_device = NULL;
    return RUNTIME_STATUS_NOT_SUPPORTED;
}

static RuntimeStatus switch_output_start(void *device)
{
    (void)device;
    return RUNTIME_STATUS_NOT_SUPPORTED;
}

static RuntimeStatus switch_output_submit(void *device, const AudioOutputFrame *frames, uint32_t frame_count)
{
    (void)device;
    (void)frames;
    (void)frame_count;
    return RUNTIME_STATUS_NOT_SUPPORTED;
}

static RuntimeStatus switch_output_reclaim(void *device, uint32_t *out_periods)
{
    (void)device;
    *out_periods = 0;
    return RUNTIME_STATUS_NOT_SUPPORTED;
}

static void switch_output_close(void *device)
{
    (void)device;
}

#endif

const AudioBackendOps audio_switch_backend = {
    .open = switch_output_open,
    .start = switch_output_start,
    .submit = switch_output_submit,
    .reclaim = switch_output_reclaim,
    .close = switch_output_close
};
