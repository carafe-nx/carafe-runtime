#ifndef CARAFE_WINE_AUDIO_ENDPOINT_H
#define CARAFE_WINE_AUDIO_ENDPOINT_H

#include <stdbool.h>

#include "audio.h"

typedef struct WineAudioPropertyKey {
    uint32_t data1;
    uint16_t data2, data3;
    uint8_t data4[8];
    uint32_t property_id;
} WineAudioPropertyKey;

typedef enum WineAudioPropertyType {
    WINE_AUDIO_PROPERTY_EMPTY = 0,
    WINE_AUDIO_PROPERTY_UINT32 = 19,
    WINE_AUDIO_PROPERTY_STRING = 31
} WineAudioPropertyType;

typedef struct WineAudioPropertyValue {
    uint16_t type;
    uint16_t reserved[3];
    union {
        uint32_t number;
        const uint16_t *string;
        uint64_t storage[2];
    } value;
} WineAudioPropertyValue;

typedef struct WineAudioPropertyValue32 {
    uint16_t type;
    uint16_t reserved[3];
    union {
        uint32_t number;
        uint32_t string;
        uint64_t storage;
    } value;
} WineAudioPropertyValue32;

enum { AUDIO_RENDER_FLOW = 0, WINE_AUDIO_STEREO_SPEAKERS = 3, WINE_AUDIO_ENDPOINT_NAME_UNITS = 16 };

extern const char wine_audio_render_device[];
extern const uint16_t wine_audio_render_name[WINE_AUDIO_ENDPOINT_NAME_UNITS];

RuntimeStatus wine_audio_endpoint_property(const char *device, uint32_t flow, const WineAudioPropertyKey *key,
                                           WineAudioPropertyValue *out, void *buffer, uint32_t *buffer_size);
void wine_audio_endpoint_property_to_32(const WineAudioPropertyValue *value, uint32_t buffer,
                                       WineAudioPropertyValue32 *out);
uint64_t wine_audio_clock_position(const AudioStreamState *state, bool device);

#endif
