#include "audio_endpoint.h"

#include <stddef.h>
#include <string.h>

const char wine_audio_render_device[] = "audout";
const uint16_t wine_audio_render_name[] = {'N','i','n','t','e','n','d','o',' ','S','w','i','t','c','h',0};

enum {
    AUDIO_ENDPOINT_FORM_FACTOR = 0,
    AUDIO_ENDPOINT_PHYSICAL_SPEAKERS = 3,
    AUDIO_ENDPOINT_FULL_RANGE_SPEAKERS = 6,
    AUDIO_ENDPOINT_EVENT_DRIVEN = 7,
    AUDIO_FORM_FACTOR_SPEAKERS = 1
};

static const WineAudioPropertyKey endpoint_property_format =
    {0x1da5d803, 0xd492, 0x4edd, {0x8c, 0x23, 0xe0, 0xc0, 0xff, 0xee, 0x7f, 0x0e}, 0};
static const WineAudioPropertyKey device_friendly_name =
    {0xa45c254e, 0xdf1c, 0x4efd, {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}, 14};
static const WineAudioPropertyKey device_interface_friendly_name =
    {0x026e516e, 0xb814, 0x414b, {0x83, 0xcd, 0x85, 0x6d, 0x6f, 0xef, 0x48, 0x22}, 2};

static RuntimeStatus set_endpoint_number(uint32_t property_id, WineAudioPropertyValue *out)
{
    uint32_t number;
    switch (property_id) {
    case AUDIO_ENDPOINT_FORM_FACTOR: number = AUDIO_FORM_FACTOR_SPEAKERS; break;
    case AUDIO_ENDPOINT_PHYSICAL_SPEAKERS:
    case AUDIO_ENDPOINT_FULL_RANGE_SPEAKERS: number = WINE_AUDIO_STEREO_SPEAKERS; break;
    case AUDIO_ENDPOINT_EVENT_DRIVEN: number = 1; break;
    default: return RUNTIME_STATUS_NOT_FOUND;
    }
    out->type = WINE_AUDIO_PROPERTY_UINT32;
    out->value.number = number;
    return RUNTIME_STATUS_OK;
}

RuntimeStatus wine_audio_endpoint_property(const char *device, uint32_t flow, const WineAudioPropertyKey *key,
                                           WineAudioPropertyValue *out, void *buffer, uint32_t *buffer_size)
{
    if (!out)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    *out = (WineAudioPropertyValue){0};
    if (!device || !key)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    if (flow != AUDIO_RENDER_FLOW || strcmp(device, wine_audio_render_device))
        return RUNTIME_STATUS_NOT_FOUND;
    if (!memcmp(key, &endpoint_property_format, offsetof(WineAudioPropertyKey, property_id)))
        return set_endpoint_number(key->property_id, out);
    if (memcmp(key, &device_friendly_name, sizeof(*key)) && memcmp(key, &device_interface_friendly_name, sizeof(*key)))
        return RUNTIME_STATUS_NOT_FOUND;
    if (!buffer_size)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    uint32_t available = *buffer_size;
    *buffer_size = sizeof(wine_audio_render_name);
    if (!buffer || available < *buffer_size)
        return RUNTIME_STATUS_LIMIT_REACHED;
    memcpy(buffer, wine_audio_render_name, *buffer_size);
    out->type = WINE_AUDIO_PROPERTY_STRING;
    out->value.string = buffer;
    return RUNTIME_STATUS_OK;
}

void wine_audio_endpoint_property_to_32(const WineAudioPropertyValue *value, uint32_t buffer,
                                       WineAudioPropertyValue32 *out)
{
    *out = (WineAudioPropertyValue32){.type = value->type};
    if (value->type == WINE_AUDIO_PROPERTY_STRING)
        out->value.string = buffer;
    else if (value->type == WINE_AUDIO_PROPERTY_UINT32)
        out->value.number = value->value.number;
}

uint64_t wine_audio_clock_position(const AudioStreamState *state, bool device)
{
    return device ? state->device_played_frames : state->output_played_frames * sizeof(AudioOutputFrame);
}
