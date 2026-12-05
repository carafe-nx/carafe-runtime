#include "overlay.h"

#include <stdlib.h>

struct OverlayCover {
    OverlaySurface surface;
};

#ifdef CARAFE_OVERLAY_HAS_JPEG
#include <errno.h>
#include <setjmp.h>
#include <stdio.h>
#include <jpeglib.h>

enum {
    COVER_FILE_LIMIT = 512 * 1024,
    COVER_DIMENSION_LIMIT = 1024,
    RGB_CHANNELS = 3,
    RGBA_CHANNELS = 4,
    OPAQUE = 255
};

typedef struct CoverDecoder {
    struct jpeg_decompress_struct jpeg;
    struct jpeg_error_mgr errors;
    jmp_buf handler;
    OverlayCover *cover;
} CoverDecoder;

static void cover_jpeg_error(j_common_ptr jpeg)
{
    CoverDecoder *decoder = jpeg->client_data;
    longjmp(decoder->handler, 1);
}

static void cover_jpeg_message(j_common_ptr jpeg, int severity)
{
    if (severity < 0)
        cover_jpeg_error(jpeg);
}

static RuntimeStatus read_pixels(CoverDecoder *decoder)
{
    struct jpeg_decompress_struct *jpeg = &decoder->jpeg;
    size_t stride = (size_t)jpeg->output_width * RGBA_CHANNELS;
    size_t bytes = stride * jpeg->output_height;
    uint8_t *pixels = malloc(bytes);
    if (!pixels)
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    decoder->cover->surface = (OverlaySurface){pixels, (int32_t)jpeg->output_width,
                                               (int32_t)jpeg->output_height, stride, bytes};
    uint8_t rgb[COVER_DIMENSION_LIMIT * RGB_CHANNELS];
    JSAMPROW scanline = rgb;
    for (size_t y = 0; y < jpeg->output_height; ++y) {
        if (jpeg_read_scanlines(jpeg, &scanline, 1) != 1)
            return RUNTIME_STATUS_IO_ERROR;
        uint8_t *row = pixels + y * stride;
        for (size_t x = 0; x < jpeg->output_width; ++x) {
            for (size_t channel = 0; channel < RGB_CHANNELS; ++channel)
                row[x * RGBA_CHANNELS + channel] = rgb[x * RGB_CHANNELS + channel];
            row[x * RGBA_CHANNELS + RGB_CHANNELS] = OPAQUE;
        }
    }
    return jpeg_finish_decompress(jpeg) ? RUNTIME_STATUS_OK : RUNTIME_STATUS_IO_ERROR;
}

static RuntimeStatus decode_cover(CoverDecoder *decoder, FILE *file)
{
    struct jpeg_decompress_struct *jpeg = &decoder->jpeg;
    jpeg->client_data = decoder;
    jpeg->err = jpeg_std_error(&decoder->errors);
    jpeg->err->error_exit = cover_jpeg_error;
    jpeg->err->emit_message = cover_jpeg_message;
    if (setjmp(decoder->handler))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    jpeg_create_decompress(jpeg);
    jpeg_stdio_src(jpeg, file);
    if (jpeg_read_header(jpeg, TRUE) != JPEG_HEADER_OK)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    if (jpeg->image_width > COVER_DIMENSION_LIMIT || jpeg->image_height > COVER_DIMENSION_LIMIT)
        return RUNTIME_STATUS_LIMIT_REACHED;
    jpeg->out_color_space = JCS_RGB;
    if (!jpeg_start_decompress(jpeg))
        return RUNTIME_STATUS_IO_ERROR;
    return read_pixels(decoder);
}

static RuntimeStatus load_cover(FILE *file, OverlayCover **out_cover)
{
    if (fseek(file, 0, SEEK_END) != 0)
        return RUNTIME_STATUS_IO_ERROR;
    long length = ftell(file);
    if (length > COVER_FILE_LIMIT)
        return RUNTIME_STATUS_LIMIT_REACHED;
    if (length < 0 || fseek(file, 0, SEEK_SET) != 0)
        return RUNTIME_STATUS_IO_ERROR;
    CoverDecoder *decoder = calloc(1, sizeof(*decoder));
    OverlayCover *cover = calloc(1, sizeof(*cover));
    if (!decoder || !cover) {
        free(decoder);
        free(cover);
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    }
    decoder->cover = cover;
    RuntimeStatus status = decode_cover(decoder, file);
    jpeg_destroy_decompress(&decoder->jpeg);
    free(decoder);
    if (status != RUNTIME_STATUS_OK) {
        overlay_cover_destroy(cover);
        return status;
    }
    *out_cover = cover;
    return RUNTIME_STATUS_OK;
}
#endif

RuntimeStatus overlay_cover_load(const char *path, OverlayCover **out_cover)
{
    if (!out_cover || (path && !*path))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    *out_cover = NULL;
#ifdef CARAFE_OVERLAY_HAS_JPEG
    FILE *file = fopen(path ? path : OVERLAY_PACKAGED_COVER, "rb");
    if (!file)
        return errno == ENOENT ? RUNTIME_STATUS_NOT_FOUND : RUNTIME_STATUS_IO_ERROR;
    RuntimeStatus status = load_cover(file, out_cover);
    if (fclose(file) != 0 && status == RUNTIME_STATUS_OK) {
        overlay_cover_destroy(*out_cover);
        *out_cover = NULL;
        return RUNTIME_STATUS_IO_ERROR;
    }
    return status;
#else
    return RUNTIME_STATUS_NOT_SUPPORTED;
#endif
}

const OverlaySurface *overlay_cover_surface(const OverlayCover *cover)
{
    return cover ? &cover->surface : NULL;
}

void overlay_cover_destroy(OverlayCover *cover)
{
    if (cover) {
        free(cover->surface.pixels);
        free(cover);
    }
}
