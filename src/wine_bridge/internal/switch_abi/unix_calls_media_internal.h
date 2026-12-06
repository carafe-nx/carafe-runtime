#ifndef CARAFE_WINE_MEDIA_ABI_INTERNAL_H
#define CARAFE_WINE_MEDIA_ABI_INTERNAL_H

#include <pthread.h>
#include <wchar.h>

#include "unix_call_abi_internal.h"

#include "audio.h"
#include "winerror.h"
#include "mferror.h"
#include "mfapi.h"
#include "../winegstreamer/unixlib.h"

enum {
    MEDIA_BITS_PER_BYTE = 8,
    MEDIA_MAX_OUTPUT_ALIGNMENT_MASK = 255,
    MEDIA_TIME_UNITS_PER_SECOND = 10000000,
    PARSER_MAX_CODEC_DATA = 64 * 1024,
    PARSER_INITIAL_BUFFER = 32 * 1024,
    PARSER_BUFFER_LIMIT = 64 * 1024 * 1024,
    PARSER_MAX_DIMENSION = 8192
};

#define MEDIA_FOURCC(a, b, c, d) \
    ((uint32_t)(a) | ((uint32_t)(b) << 8) | ((uint32_t)(c) << 16) | ((uint32_t)(d) << 24))

typedef struct WineParser WineParser;

typedef struct WineParserTrack {
    WineParser *parser;
    uint32_t index;
    MediaTrackInfo info;
    struct wg_format current, coded;
    MediaFormat output;
    MediaDecoder *decoder;
    BYTE *codec_data, *buffer;
    uint32_t codec_size, capacity;
    struct wg_parser_buffer sample;
    bool enabled, ready, returned, draining, ended, discontinuity;
} WineParserTrack;

struct WineParser {
    pthread_mutex_t lock, io_lock;
    pthread_cond_t io_changed;
    MediaDemuxer *demuxer;
    MediaDemuxerInfo info;
    WineParserTrack *tracks;
    BYTE *packet;
    uint32_t packet_capacity;
    uint64_t io_offset, stop_time, discard_before;
    uint32_t io_capacity, io_size, io_waiters;
    void *io_destination;
    bool compressed, rebased, stopped, io_requested, io_done, io_error, fresh;
};

GUID media_subtype(uint32_t tag);
bool media_subtype_matches(const GUID *subtype, uint32_t tag);
NTSTATUS media_status(RuntimeStatus status);
HRESULT media_result(RuntimeStatus status);
bool decode_wave_type(const WAVEFORMATEX *wave, uint32_t size, MediaFormat *format,
                             const void **codec_data, uint32_t *codec_size);
bool media_is_wma(uint32_t codec);
uint32_t wave_tag_for_codec(const MediaFormat *format);
void reset_parser_track(WineParserTrack *track);
NTSTATUS transform_open(void *arguments);
NTSTATUS transform_close(void *arguments);
NTSTATUS transform_get_type(void *arguments);
NTSTATUS transform_set_type(void *arguments);
NTSTATUS transform_push(void *arguments);
NTSTATUS transform_read(void *arguments);
NTSTATUS transform_status(void *arguments);
NTSTATUS transform_drain(void *arguments);
NTSTATUS transform_flush(void *arguments);
NTSTATUS transform_open32(void *arguments);
NTSTATUS transform_get_type32(void *arguments);
NTSTATUS transform_set_type32(void *arguments);
NTSTATUS transform_push32(void *arguments);
NTSTATUS transform_read32(void *arguments);
NTSTATUS parser_get_buffer(void *arguments);
NTSTATUS parser_copy_buffer(void *arguments);
NTSTATUS parser_release_buffer(void *arguments);
NTSTATUS parser_duration(void *arguments);
NTSTATUS parser_tag(void *arguments);
NTSTATUS parser_seek(void *arguments);
extern const GUID audio_major;
extern const GUID video_major;

#endif
