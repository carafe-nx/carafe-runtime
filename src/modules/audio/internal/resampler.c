#include "resampler.h"

#include <math.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

enum {
    SPEAKER_FRONT_LEFT = 1u << 0,
    SPEAKER_FRONT_RIGHT = 1u << 1,
    SPEAKER_FRONT_CENTER = 1u << 2,
    SPEAKER_COUNT = 18,
    SPEAKER_VALID_MASK = (1u << SPEAKER_COUNT) - 1
};

struct AudioSincTable {
    float coefficients[AUDIO_SINC_PHASES][AUDIO_SINC_TAPS];
};

static uint32_t resolve_channel_mask(const AudioFormat *format)
{
    if (format->channel_mask != 0) {
        return format->channel_mask;
    }
    if (format->channels == 1) {
        return SPEAKER_FRONT_CENTER;
    }
    if (format->channels == 2) {
        return SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT;
    }
    return 0;
}

uint32_t audio_sample_size(AudioSampleFormat format)
{
    switch (format) {
        case AUDIO_SAMPLE_U8: return 1;
        case AUDIO_SAMPLE_S16: return 2;
        case AUDIO_SAMPLE_S24: return 3;
        case AUDIO_SAMPLE_S32:
        case AUDIO_SAMPLE_F32: return 4;
        default: return 0;
    }
}

RuntimeStatus audio_validate_format(const AudioFormat *format)
{
    if (!format) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    if (!format->sample_rate || format->sample_rate > AUDIO_MAX_SAMPLE_RATE ||
        !format->channels || format->channels > AUDIO_MAX_CHANNELS || !audio_sample_size(format->sample_format)) {
        return RUNTIME_STATUS_NOT_SUPPORTED;
    }
    uint32_t channel_mask = resolve_channel_mask(format);
    if (channel_mask & ~((uint32_t)SPEAKER_VALID_MASK)) {
        return RUNTIME_STATUS_NOT_SUPPORTED;
    }
    uint32_t speaker_count = 0;
    for (; channel_mask; channel_mask &= channel_mask - 1) {
        ++speaker_count;
    }
    return speaker_count == format->channels ? RUNTIME_STATUS_OK : RUNTIME_STATUS_NOT_SUPPORTED;
}

static void initialize_channel_weights(AudioResampler *resampler)
{
    static const AudioFloatFrame surround_weights[SPEAKER_COUNT] = {
        {1, 0}, {0, 1}, {0.70710678f, 0.70710678f}, {0.5f, 0.5f},
        {0.70710678f, 0}, {0, 0.70710678f}, {0.70710678f, 0}, {0, 0.70710678f},
        {0.5f, 0.5f}, {0.70710678f, 0}, {0, 0.70710678f}, {0.5f, 0.5f},
        {0.70710678f, 0}, {0.5f, 0.5f}, {0, 0.70710678f},
        {0.70710678f, 0}, {0.5f, 0.5f}, {0, 0.70710678f}
    };
    uint32_t channel_mask = resolve_channel_mask(&resampler->source);
    if (channel_mask == SPEAKER_FRONT_CENTER) {
        resampler->nominal_channel_weights[0] = (AudioFloatFrame){1, 1};
        return;
    }
    float left_total = 0;
    float right_total = 0;
    uint32_t channel = 0;
    for (uint32_t speaker = 0; speaker < SPEAKER_COUNT; ++speaker) {
        if (channel_mask & (1u << speaker)) {
            AudioFloatFrame weight = surround_weights[speaker];
            resampler->nominal_channel_weights[channel++] = weight;
            left_total += weight.left;
            right_total += weight.right;
        }
    }
    float scale = fmaxf(1, fmaxf(left_total, right_total));
    for (channel = 0; channel < resampler->source.channels; ++channel) {
        resampler->nominal_channel_weights[channel].left /= scale;
        resampler->nominal_channel_weights[channel].right /= scale;
    }
}

void audio_resampler_set_volumes(AudioResampler *resampler, float master_volume,
                                 const float *stream_volumes, const float *session_volumes)
{
    for (uint32_t channel = 0; channel < resampler->source.channels; ++channel) {
        float volume = master_volume * stream_volumes[channel] * session_volumes[channel];
        if (!(volume >= 0.0f && volume <= 1.0f))
            volume = 0.0f;
        const AudioFloatFrame nominal = resampler->nominal_channel_weights[channel];
        resampler->channel_weights[channel] = (AudioFloatFrame){nominal.left * volume, nominal.right * volume};
    }
}

static void initialize_sinc_phase(float *coefficients, double cutoff, double fraction)
{
    const double pi = 3.14159265358979323846;
    const double radius = AUDIO_SINC_TAPS / 2.0;
    const double center = radius - fraction;
    double sum = 0;
    for (uint32_t tap = 0; tap < AUDIO_SINC_TAPS; ++tap) {
        double distance = tap - center;
        double angle = pi * cutoff * distance;
        double sinc = angle == 0 ? 1 : sin(angle) / angle;
        double window = fabs(distance) < radius ? (1 + cos(pi * distance / radius)) / 2 : 0;
        coefficients[tap] = (float)(cutoff * sinc * window);
        sum += coefficients[tap];
    }
    for (uint32_t tap = 0; tap < AUDIO_SINC_TAPS; ++tap) {
        coefficients[tap] = (float)(coefficients[tap] / sum);
    }
}

RuntimeStatus audio_resampler_initialize(AudioResampler *resampler, const AudioStreamConfig *config)
{
    resampler->source = config->format;
    resampler->source_stride = config->format.channels * audio_sample_size(config->format.sample_format);
    initialize_channel_weights(resampler);
    memcpy(resampler->channel_weights, resampler->nominal_channel_weights,
           sizeof(resampler->channel_weights));
    if (config->resampling_quality != AUDIO_RESAMPLING_SINC || resampler->source.sample_rate == AUDIO_OUTPUT_RATE) {
        return RUNTIME_STATUS_OK;
    }
    resampler->sinc_table = malloc(sizeof(*resampler->sinc_table));
    if (!resampler->sinc_table) {
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    }
    double cutoff = fmin(1, (double)AUDIO_OUTPUT_RATE / resampler->source.sample_rate);
    for (uint32_t phase = 0; phase < AUDIO_SINC_PHASES; ++phase) {
        initialize_sinc_phase(resampler->sinc_table->coefficients[phase], cutoff,
                              (double)phase / AUDIO_SINC_PHASES);
    }
    return RUNTIME_STATUS_OK;
}

void audio_resampler_destroy(AudioResampler *resampler)
{
    free(resampler->sinc_table);
}

void audio_resampler_reset(AudioResampler *resampler)
{
    resampler->has_history = 0;
    resampler->latest_sample = 0;
    resampler->next_output_offset = 0;
}

uint64_t audio_resampler_output_count(const AudioResampler *resampler, uint32_t source_frames)
{
    uint64_t limit = (uint64_t)source_frames * AUDIO_OUTPUT_RATE;
    uint64_t offset = resampler->next_output_offset;
    return limit <= offset ? 0 : 1 + (limit - offset - 1) / resampler->source.sample_rate;
}

static uint32_t read_little_endian(const uint8_t *sample, uint32_t bytes)
{
    uint32_t value = 0;
    for (uint32_t byte = 0; byte < bytes; ++byte) {
        value |= (uint32_t)sample[byte] << (byte * 8);
    }
    return value;
}

static float read_sample(const uint8_t *sample, AudioSampleFormat format, uint32_t bytes)
{
    if (format == AUDIO_SAMPLE_U8) {
        return ((int32_t)sample[0] - 128) / 128.0f;
    }
    uint32_t value = read_little_endian(sample, bytes);
    if (format == AUDIO_SAMPLE_F32) {
        float decoded;
        memcpy(&decoded, &value, sizeof(decoded));
        return isnan(decoded) ? 0 : fmaxf(-1, fminf(1, decoded));
    }
    uint64_t sign_bit = UINT64_C(1) << (bytes * 8 - 1);
    int64_t signed_value = (int64_t)(value ^ sign_bit) - (int64_t)sign_bit;
    return (float)signed_value / (float)sign_bit;
}

static AudioFloatFrame read_stereo_frame(const AudioResampler *resampler, const uint8_t *input,
                                        uint32_t sample_bytes)
{
    AudioFloatFrame frame = {0, 0};
    if (!input) {
        return frame;
    }
    for (uint32_t channel = 0; channel < resampler->source.channels; ++channel) {
        float sample = read_sample(input + channel * sample_bytes, resampler->source.sample_format, sample_bytes);
        frame.left += sample * resampler->channel_weights[channel].left;
        frame.right += sample * resampler->channel_weights[channel].right;
    }
    return frame;
}

static void remember_sample(AudioResampler *resampler, AudioFloatFrame frame)
{
    if (!resampler->has_history) {
        for (uint32_t tap = 0; tap < AUDIO_SINC_TAPS; ++tap) {
            resampler->history[tap] = frame;
        }
        resampler->has_history = 1;
        return;
    }
    resampler->latest_sample = (resampler->latest_sample + 1) % AUDIO_SINC_TAPS;
    resampler->history[resampler->latest_sample] = frame;
}

static AudioFloatFrame interpolate_sinc(const AudioResampler *resampler)
{
    uint32_t phase = resampler->next_output_offset * AUDIO_SINC_PHASES / AUDIO_OUTPUT_RATE;
    const float *coefficients = resampler->sinc_table->coefficients[phase];
    AudioFloatFrame result = {0, 0};
    for (uint32_t tap = 0; tap < AUDIO_SINC_TAPS; ++tap) {
        AudioFloatFrame sample = resampler->history[(resampler->latest_sample + AUDIO_SINC_TAPS - tap) % AUDIO_SINC_TAPS];
        result.left += sample.left * coefficients[tap];
        result.right += sample.right * coefficients[tap];
    }
    return result;
}

static AudioFloatFrame interpolate_linear(const AudioResampler *resampler, AudioFloatFrame current)
{
    AudioFloatFrame previous = resampler->history[(resampler->latest_sample + AUDIO_SINC_TAPS - 1) % AUDIO_SINC_TAPS];
    float fraction = (float)resampler->next_output_offset / AUDIO_OUTPUT_RATE;
    return (AudioFloatFrame){previous.left + (current.left - previous.left) * fraction,
                             previous.right + (current.right - previous.right) * fraction};
}

int16_t audio_clamp_output_sample(int32_t sample)
{
    if (sample < INT16_MIN) {
        return INT16_MIN;
    }
    if (sample > INT16_MAX) {
        return INT16_MAX;
    }
    return (int16_t)sample;
}

static AudioOutputFrame encode_frame(AudioFloatFrame frame)
{
    const float scale = -INT16_MIN;
    return (AudioOutputFrame){audio_clamp_output_sample((int32_t)(frame.left * scale)),
                              audio_clamp_output_sample((int32_t)(frame.right * scale))};
}

static AudioFloatFrame resample_frame(const AudioResampler *resampler, AudioFloatFrame frame)
{
    if (resampler->source.sample_rate == AUDIO_OUTPUT_RATE) {
        return frame;
    }
    return resampler->sinc_table ? interpolate_sinc(resampler) : interpolate_linear(resampler, frame);
}

uint32_t audio_resampler_write(AudioResampler *resampler, const uint8_t *input, uint32_t source_frames,
                               AudioOutputFrame *output, uint32_t output_capacity, uint32_t write_index)
{
    uint32_t written = 0;
    uint32_t sample_bytes = resampler->source_stride / resampler->source.channels;
    for (uint32_t frame_index = 0; frame_index < source_frames; ++frame_index) {
        AudioFloatFrame frame = read_stereo_frame(resampler, input, sample_bytes);
        if (resampler->source.sample_rate != AUDIO_OUTPUT_RATE) {
            remember_sample(resampler, frame);
        }
        while (resampler->next_output_offset < AUDIO_OUTPUT_RATE) {
            output[write_index] = encode_frame(resample_frame(resampler, frame));
            if (++write_index == output_capacity) {
                write_index = 0;
            }
            resampler->next_output_offset += resampler->source.sample_rate;
            ++written;
        }
        resampler->next_output_offset -= AUDIO_OUTPUT_RATE;
        if (input) {
            input += resampler->source_stride;
        }
    }
    return written;
}
