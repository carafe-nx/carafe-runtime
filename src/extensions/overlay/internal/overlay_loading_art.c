#include "overlay_loading_art.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef CARAFE_OVERLAY_HAS_PNG
#include <png.h>
#endif

enum {
    ART_FILE_LIMIT = 256 * 1024,
    ART_MAX_SIDE = 1024,
    MOVIE_MAX_FRAMES = 256,
    MOVIE_DECODED_LIMIT = 16 * 1024 * 1024,
    MOVIE_DEFAULT_DELAY_MS = 100,
    GIF_HEADER_SIZE = 6,
    GIF_SCREEN_DESCRIPTOR_SIZE = 7,
    GIF_GRAPHIC_CONTROL_SIZE = 4,
    GIF_EXTENSION = 0x21,
    GIF_IMAGE = 0x2c,
    GIF_TRAILER = 0x3b,
    GIF_GRAPHIC_CONTROL = 0xf9,
    GIF_COLOR_TABLE_FLAG = 0x80,
    GIF_INTERLACED_FLAG = 0x40,
    GIF_TRANSPARENCY_FLAG = 1,
    GIF_COLOR_TABLE_SIZE_MASK = 7,
    GIF_MILLISECONDS_PER_CENTISECOND = 10,
    LZW_MAX_CODE_BITS = 12,
    LZW_CODES = 4096,
    RGBA_BYTES = 4,
};

typedef struct Reader {
    const uint8_t *data;
    size_t size;
    size_t offset;
} Reader;

typedef struct BitReader {
    Reader *reader;
    int block;
    bool ended;
    uint32_t bits;
    int count;
} BitReader;

typedef struct MovieControl {
    unsigned delay_ms;
    int transparent;
} MovieControl;

static RuntimeStatus read_art(const char *path, uint8_t **data, size_t *size)
{
    FILE *file = fopen(path, "rb");
    if (!file)
        return errno == ENOENT ? RUNTIME_STATUS_NOT_FOUND : RUNTIME_STATUS_IO_ERROR;
    RuntimeStatus status = RUNTIME_STATUS_IO_ERROR;
    if (fseek(file, 0, SEEK_END) == 0) {
        long length = ftell(file);
        if (length > ART_FILE_LIMIT) {
            status = RUNTIME_STATUS_LIMIT_REACHED;
        } else if (length == 0) {
            status = RUNTIME_STATUS_INVALID_ARGUMENT;
        } else if (length > 0 && fseek(file, 0, SEEK_SET) == 0) {
            *data = malloc((size_t)length);
            if (!*data) {
                status = RUNTIME_STATUS_OUT_OF_MEMORY;
            } else if (fread(*data, 1, (size_t)length, file) == (size_t)length) {
                *size = (size_t)length;
                status = RUNTIME_STATUS_OK;
            }
        }
    }
    if (fclose(file) != 0 && status == RUNTIME_STATUS_OK)
        status = RUNTIME_STATUS_IO_ERROR;
    if (status != RUNTIME_STATUS_OK) {
        free(*data);
        *data = NULL;
    }
    return status;
}

static int read_byte(Reader *reader)
{
    return reader->offset < reader->size ? reader->data[reader->offset++] : -1;
}

static int read_word(Reader *reader)
{
    int low = read_byte(reader);
    int high = read_byte(reader);
    return low < 0 || high < 0 ? -1 : low | high << 8;
}

static bool read_palette(Reader *reader, uint32_t *palette, int count)
{
    for (int i = 0; i < count; i++) {
        int r = read_byte(reader);
        int g = read_byte(reader);
        int b = read_byte(reader);
        if (r < 0 || g < 0 || b < 0) {
            return false;
        }
        palette[i] = (uint32_t)r << 16 | (uint32_t)g << 8 | (uint32_t)b;
    }
    return true;
}

static bool skip_blocks(Reader *reader)
{
    for (;;) {
        int length = read_byte(reader);
        if (length < 0) {
            return false;
        }
        if (length == 0) {
            return true;
        }
        reader->offset += (size_t)length;
        if (reader->offset > reader->size) {
            return false;
        }
    }
}

static int read_code(BitReader *bits, int size)
{
    while (bits->count < size) {
        if (bits->block == 0) {
            int length = bits->ended ? -1 : read_byte(bits->reader);
            if (length <= 0) {
                bits->ended = true;
                return -1;
            }
            bits->block = length;
        }
        int value = read_byte(bits->reader);
        if (value < 0) {
            return -1;
        }
        bits->block--;
        bits->bits |= (uint32_t)value << bits->count;
        bits->count += 8;
    }
    int code = (int)(bits->bits & ((1u << size) - 1));
    bits->bits >>= size;
    bits->count -= size;
    return code;
}

static bool decode_lzw(Reader *reader, uint8_t *output, size_t pixel_count)
{
    uint16_t prefix[LZW_CODES];
    uint8_t suffix[LZW_CODES];
    uint8_t sequence[LZW_CODES + 1];

    int minimum_code_bits = read_byte(reader);
    if (minimum_code_bits < 2 || minimum_code_bits > 8) {
        return false;
    }
    int clear = 1 << minimum_code_bits;
    int end = clear + 1;
    int size = minimum_code_bits + 1;
    int next = end + 1;
    int previous = -1;
    uint8_t first = 0;
    size_t written = 0;
    BitReader bits = { reader, 0, false, 0, 0 };
    for (int i = 0; i < clear; i++) {
        suffix[i] = (uint8_t)i;
    }

    for (;;) {
        int code = read_code(&bits, size);
        if (code < 0 || code == end) {
            break;
        }
        if (code == clear) {
            size = minimum_code_bits + 1;
            next = end + 1;
            previous = -1;
            continue;
        }
        if (previous < 0) {
            if (code >= clear) {
                return false;
            }
            first = (uint8_t)code;
            if (written < pixel_count) {
                output[written++] = first;
            }
            previous = code;
            continue;
        }

        int current = code;
        int top = 0;
        if (code >= next) {
            if (code > next) {
                return false;
            }
            sequence[top++] = first;
            current = previous;
        }
        while (current > end) {
            if (top >= LZW_CODES) {
                return false;
            }
            sequence[top++] = suffix[current];
            current = prefix[current];
        }
        if (current >= clear) {
            return false;
        }
        first = (uint8_t)current;
        sequence[top++] = first;
        if (next < LZW_CODES) {
            prefix[next] = (uint16_t)previous;
            suffix[next] = first;
            next++;
            if (next == 1 << size && size < LZW_MAX_CODE_BITS) {
                size++;
            }
        }
        while (top > 0 && written < pixel_count) {
            output[written++] = sequence[--top];
        }
        previous = code;
    }

    if (!bits.ended) {
        reader->offset += (size_t)bits.block;
        if (reader->offset > reader->size || !skip_blocks(reader)) {
            return false;
        }
    }
    return written == pixel_count;
}

static void free_movie_frames(OverlayMovieFrame *frames, int count)
{
    for (int i = 0; i < count; i++) {
        free(frames[i].indices);
    }
    free(frames);
}

static int color_table_entries(int flags)
{
    return 2 << (flags & GIF_COLOR_TABLE_SIZE_MASK);
}

static bool read_extension(Reader *reader, MovieControl *control)
{
    int label = read_byte(reader);
    if (label < 0)
        return false;
    if (label == GIF_GRAPHIC_CONTROL) {
        int length = read_byte(reader);
        int packed = read_byte(reader);
        int delay = read_word(reader);
        int index = read_byte(reader);
        if (length != GIF_GRAPHIC_CONTROL_SIZE || packed < 0 || delay < 0 || index < 0)
            return false;
        control->delay_ms = delay > 0 ? (unsigned)delay * GIF_MILLISECONDS_PER_CENTISECOND : MOVIE_DEFAULT_DELAY_MS;
        control->transparent = packed & GIF_TRANSPARENCY_FLAG ? index : -1;
    }
    return skip_blocks(reader);
}

static RuntimeStatus read_frame(Reader *reader, OverlayMovie *movie, MovieControl control,
                                const uint32_t *palette, uint8_t *canvas, uint8_t *patch)
{
    int left = read_word(reader);
    int top = read_word(reader);
    int width = read_word(reader);
    int height = read_word(reader);
    int flags = read_byte(reader);
    if (flags < 0 || left < 0 || top < 0 || width <= 0 || height <= 0 ||
        left + width > movie->width || top + height > movie->height || (flags & GIF_INTERLACED_FLAG))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    OverlayMovieFrame *frame = &movie->frames[movie->count];
    memcpy(frame->palette, palette, sizeof(frame->palette));
    if ((flags & GIF_COLOR_TABLE_FLAG) && !read_palette(reader, frame->palette, color_table_entries(flags)))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    if (!decode_lzw(reader, patch, (size_t)width * height))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            uint8_t index = patch[(size_t)y * width + x];
            if (index != control.transparent)
                canvas[(size_t)(top + y) * movie->width + left + x] = index;
        }
    }
    size_t pixel_count = (size_t)movie->width * movie->height;
    frame->indices = malloc(pixel_count);
    if (!frame->indices)
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    memcpy(frame->indices, canvas, pixel_count);
    frame->delay_ms = control.delay_ms;
    movie->total_ms += control.delay_ms;
    ++movie->count;
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus read_frames(Reader *reader, OverlayMovie *movie, const uint32_t *palette,
                                 uint8_t *canvas, uint8_t *patch, int frame_limit)
{
    const MovieControl defaults = {MOVIE_DEFAULT_DELAY_MS, -1};
    MovieControl control = defaults;
    for (;;) {
        int kind = read_byte(reader);
        if (kind == GIF_TRAILER)
            return movie->count > 0 ? RUNTIME_STATUS_OK : RUNTIME_STATUS_INVALID_ARGUMENT;
        if (kind == GIF_EXTENSION) {
            if (!read_extension(reader, &control))
                return RUNTIME_STATUS_INVALID_ARGUMENT;
            continue;
        }
        if (kind != GIF_IMAGE)
            return RUNTIME_STATUS_INVALID_ARGUMENT;
        if (movie->count == frame_limit)
            return RUNTIME_STATUS_LIMIT_REACHED;
        RuntimeStatus status = read_frame(reader, movie, control, palette, canvas, patch);
        if (status != RUNTIME_STATUS_OK)
            return status;
        control = defaults;
    }
}

static RuntimeStatus decode_movie(const uint8_t *data, size_t size, OverlayMovie *movie)
{
    if (size < GIF_HEADER_SIZE + GIF_SCREEN_DESCRIPTOR_SIZE ||
        (memcmp(data, "GIF87a", GIF_HEADER_SIZE) != 0 && memcmp(data, "GIF89a", GIF_HEADER_SIZE) != 0))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    Reader reader = {data, size, GIF_HEADER_SIZE};
    OverlayMovie decoded = {0};
    decoded.width = read_word(&reader);
    decoded.height = read_word(&reader);
    int flags = read_byte(&reader);
    int background = read_byte(&reader);
    read_byte(&reader);
    if (decoded.width <= 0 || decoded.height <= 0 || background < 0)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    if (decoded.width > ART_MAX_SIDE || decoded.height > ART_MAX_SIDE)
        return RUNTIME_STATUS_LIMIT_REACHED;
    uint32_t palette[256] = {0};
    if ((flags & GIF_COLOR_TABLE_FLAG) && !read_palette(&reader, palette, color_table_entries(flags)))
        return RUNTIME_STATUS_INVALID_ARGUMENT;

    size_t pixels = (size_t)decoded.width * decoded.height;
    size_t limit = MOVIE_DECODED_LIMIT / pixels;
    int frame_limit = limit < MOVIE_MAX_FRAMES ? (int)limit : MOVIE_MAX_FRAMES;
    uint8_t *canvas = malloc(pixels);
    uint8_t *patch = malloc(pixels);
    decoded.frames = calloc((size_t)frame_limit, sizeof(*decoded.frames));
    RuntimeStatus status = RUNTIME_STATUS_OUT_OF_MEMORY;
    if (canvas && patch && decoded.frames) {
        memset(canvas, background, pixels);
        status = read_frames(&reader, &decoded, palette, canvas, patch, frame_limit);
    }
    free(patch);
    free(canvas);
    if (status == RUNTIME_STATUS_OK)
        *movie = decoded;
    else
        free_movie_frames(decoded.frames, decoded.count);
    return status;
}

RuntimeStatus overlay_load_movie(const char *path, OverlayMovie *movie)
{
    uint8_t *data = NULL;
    size_t size = 0;
    RuntimeStatus status = read_art(path, &data, &size);
    if (status != RUNTIME_STATUS_OK)
        return status;
    status = decode_movie(data, size, movie);
    free(data);
    return status;
}

void overlay_free_movie(OverlayMovie *movie)
{
    free_movie_frames(movie->frames, movie->count);
    *movie = (OverlayMovie){0};
}

unsigned overlay_movie_frame_index(const OverlayMovie *movie, uint64_t elapsed_ms)
{
    if (!movie || !movie->total_ms)
        return 0;
    unsigned position = (unsigned)(elapsed_ms % movie->total_ms);
    for (int index = 0; index < movie->count - 1; ++index) {
        if (position < movie->frames[index].delay_ms)
            return (unsigned)index;
        position -= movie->frames[index].delay_ms;
    }
    return (unsigned)(movie->count - 1);
}

#ifdef CARAFE_OVERLAY_HAS_PNG
static RuntimeStatus decode_splash(const uint8_t *data, size_t size, OverlaySurface *splash)
{
    png_image image = {.version = PNG_IMAGE_VERSION};
    RuntimeStatus status = RUNTIME_STATUS_INVALID_ARGUMENT;
    if (png_image_begin_read_from_memory(&image, data, size) && image.width > 0 && image.height > 0 &&
        image.width <= ART_MAX_SIDE && image.height <= ART_MAX_SIDE) {
        image.format = PNG_FORMAT_RGBA;
        size_t bytes = PNG_IMAGE_SIZE(image);
        uint8_t *pixels = malloc(bytes);
        if (!pixels) {
            status = RUNTIME_STATUS_OUT_OF_MEMORY;
        } else if (png_image_finish_read(&image, NULL, pixels, 0, NULL)) {
            *splash = (OverlaySurface){pixels, (int)image.width, (int)image.height,
                                       (size_t)image.width * RGBA_BYTES, bytes};
            status = RUNTIME_STATUS_OK;
        } else {
            free(pixels);
        }
    }
    png_image_free(&image);
    return status;
}
#endif

RuntimeStatus overlay_load_splash(const char *path, OverlaySurface *splash)
{
#ifdef CARAFE_OVERLAY_HAS_PNG
    uint8_t *data = NULL;
    size_t size = 0;
    RuntimeStatus status = read_art(path, &data, &size);
    if (status == RUNTIME_STATUS_OK)
        status = decode_splash(data, size, splash);
    free(data);
    return status;
#else
    (void)path;
    (void)splash;
    return RUNTIME_STATUS_NOT_SUPPORTED;
#endif
}
