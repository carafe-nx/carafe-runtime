#ifndef CARAFE_AUDIO_RESAMPLER_H
#define CARAFE_AUDIO_RESAMPLER_H

#include "audio.h"

enum { AUDIO_SINC_TAPS = 16, AUDIO_SINC_PHASES = 64 };

typedef struct AudioFloatFrame {
    float left;
    float right;
} AudioFloatFrame;

typedef struct AudioSincTable AudioSincTable;

typedef struct AudioResampler {
    AudioFormat source;
    uint32_t source_stride;
    uint32_t next_output_offset;
    uint32_t latest_sample;
    uint32_t has_history;
    AudioFloatFrame nominal_channel_weights[AUDIO_MAX_CHANNELS];
    AudioFloatFrame channel_weights[AUDIO_MAX_CHANNELS];
    AudioFloatFrame history[AUDIO_SINC_TAPS];
    AudioSincTable *sinc_table;
} AudioResampler;

uint32_t audio_sample_size(AudioSampleFormat format);
RuntimeStatus audio_resampler_initialize(AudioResampler *resampler, const AudioStreamConfig *config);
void audio_resampler_set_volumes(AudioResampler *resampler, float master_volume,
                                 const float *stream_volumes, const float *session_volumes);
void audio_resampler_destroy(AudioResampler *resampler);
void audio_resampler_reset(AudioResampler *resampler);
uint64_t audio_resampler_output_count(const AudioResampler *resampler, uint32_t source_frames);
uint32_t audio_resampler_write(AudioResampler *resampler, const uint8_t *input, uint32_t source_frames,
                               AudioOutputFrame *output, uint32_t output_capacity, uint32_t write_index);
int16_t audio_clamp_output_sample(int32_t sample);

#endif
