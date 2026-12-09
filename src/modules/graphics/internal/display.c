#include "graphics_internal.h"
#include "logging.h"

#include <stdlib.h>
#include <string.h>

enum {
    GRAPHICS_LAYER_BYTES_LIMIT = 64 * 1024 * 1024,
    GRAPHICS_RED_CHANNEL = 0xff0000,
    GRAPHICS_GREEN_CHANNEL = 0x00ff00,
    GRAPHICS_BLUE_CHANNEL = 0x0000ff,
    GRAPHICS_CHANNEL_SWAP_SHIFT = 16
};

#define GRAPHICS_OPAQUE_BLACK UINT32_C(0xff000000)

static void unlink_layer(GraphicsDisplay *display, GraphicsLayer *layer)
{
    if (layer->previous)
        layer->previous->next = layer->next;
    else
        display->bottom = layer->next;
    if (layer->next)
        layer->next->previous = layer->previous;
    else
        display->top = layer->previous;
}

static void append_layer(GraphicsDisplay *display, GraphicsLayer *layer)
{
    layer->previous = display->top;
    layer->next = NULL;
    if (display->top)
        display->top->next = layer;
    else
        display->bottom = layer;
    display->top = layer;
}

void graphics_display_detach(GraphicsEngine *engine)
{
    if (engine->display.frame_in_flight)
        abort();
    if (engine->display.presenter_started && !engine->display.presenter_stopping &&
        !pthread_equal(engine->display.presenter, pthread_self())) {
        graphics_detach_presenter_compositor(engine);
    } else {
#if defined(__SWITCH__)
        graphics_switch_compositor_detach(&engine->display);
#endif
    }
    if (engine->display.framebuffer_open) {
        engine->backend.close_framebuffer(engine->backend_context);
        engine->display.framebuffer_open = false;
        engine->display.dirty = true;
    }
}

static void release_retired_layers(GraphicsDisplay *display)
{
    while (display->retired) {
        GraphicsLayer *layer = display->retired;
        if (layer->native_texture)
            break;
        display->retired = layer->next;
        display->layer_bytes -= sizeof(*layer) + (size_t)layer->width * layer->height * sizeof(uint32_t);
        free(layer);
    }
}

void graphics_display_cleanup(GraphicsEngine *engine)
{
    graphics_display_detach(engine);
    release_retired_layers(&engine->display);
    GraphicsLayer *layer = engine->display.bottom;
    while (layer) {
        GraphicsLayer *next = layer->next;
        free(layer);
        layer = next;
    }
    free(engine->display.fallback.pixels);
}

static RuntimeStatus open_framebuffer(GraphicsEngine *engine)
{
    if (engine->screen_source != GRAPHICS_SURFACE_NONE)
        return RUNTIME_STATUS_BUSY;
    if (!engine->backend.open_framebuffer)
        return RUNTIME_STATUS_NOT_SUPPORTED;
    if (engine->display.framebuffer_open)
        return RUNTIME_STATUS_OK;
    RuntimeStatus status = engine->backend.open_framebuffer(engine->backend_context,
                                                           GRAPHICS_DISPLAY_WIDTH, GRAPHICS_DISPLAY_HEIGHT);
    engine->display.framebuffer_open = status == RUNTIME_STATUS_OK;
    return status;
}

RuntimeStatus graphics_compositor_enable(RuntimeContext *runtime)
{
    GraphicsEngine *engine;
    RuntimeStatus status = graphics_lock(runtime, &engine);
    if (status != RUNTIME_STATUS_OK)
        return status;
    if (!engine->display.compositor_enabled) {
        status = open_framebuffer(engine);
        if (status == RUNTIME_STATUS_OK) {
            engine->display.compositor_enabled = true;
            engine->display.dirty = true;
        }
    }
    graphics_unlock();
    return status;
}

RuntimeStatus graphics_compositor_start(RuntimeContext *runtime, const GraphicsDisplayOverlay *overlay)
{
    if (overlay && (!overlay->generation || !overlay->draw))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    GraphicsEngine *engine;
    RuntimeStatus status = graphics_lock(runtime, &engine);
    if (status != RUNTIME_STATUS_OK)
        return status;
    status = graphics_start_presenter(engine, overlay);
    graphics_unlock();
    return status;
}

RuntimeStatus graphics_framebuffer_lock(RuntimeContext *runtime, GraphicsFramebuffer *out_frame)
{
    if (!out_frame)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    GraphicsEngine *engine;
    RuntimeStatus status = graphics_lock(runtime, &engine);
    if (status != RUNTIME_STATUS_OK)
        return status;
    GraphicsDisplay *display = &engine->display;
    status = graphics_wait_for_framebuffer(engine);
    if (status == RUNTIME_STATUS_OK) {
        if (engine->screen_source != GRAPHICS_SURFACE_NONE)
            status = RUNTIME_STATUS_BUSY;
        else if (!display->presenter_started)
            status = open_framebuffer(engine);
    }
    if (status == RUNTIME_STATUS_OK && !display->fallback.pixels) {
        size_t count = (size_t)GRAPHICS_DISPLAY_WIDTH * GRAPHICS_DISPLAY_HEIGHT;
        uint32_t *pixels = malloc(count * sizeof(*pixels));
        if (!pixels) {
            status = RUNTIME_STATUS_OUT_OF_MEMORY;
        } else {
            for (size_t index = 0; index < count; ++index)
                pixels[index] = GRAPHICS_OPAQUE_BLACK;
            display->fallback = (GraphicsFramebuffer){
                pixels, GRAPHICS_DISPLAY_WIDTH, GRAPHICS_DISPLAY_HEIGHT, GRAPHICS_DISPLAY_WIDTH
            };
        }
    }
    if (status == RUNTIME_STATUS_OK) {
        *out_frame = display->fallback;
        display->editor = pthread_self();
        display->editing = true;
    }
    graphics_unlock();
    return status;
}

RuntimeStatus graphics_framebuffer_unlock(RuntimeContext *runtime)
{
    GraphicsEngine *engine;
    RuntimeStatus status = graphics_lock(runtime, &engine);
    if (status != RUNTIME_STATUS_OK)
        return status;
    GraphicsDisplay *display = &engine->display;
    if (display->editing && pthread_equal(display->editor, pthread_self())) {
        display->editing = false;
        display->dirty = true;
        display->fallback_dirty = true;
        graphics_request_frame(engine);
        graphics_wake_idle_waiters();
    } else {
        status = RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    graphics_unlock();
    return status;
}

static void draw_background(const GraphicsFramebuffer *fallback, const GraphicsFramebuffer *frame)
{
    for (uint32_t row = 0; row < frame->height; ++row) {
        uint32_t *destination = frame->pixels + (size_t)row * frame->stride_pixels;
        if (fallback->pixels) {
            memcpy(destination, fallback->pixels + (size_t)row * fallback->stride_pixels,
                   frame->width * sizeof(*destination));
        } else {
            for (uint32_t column = 0; column < frame->width; ++column)
                destination[column] = GRAPHICS_OPAQUE_BLACK;
        }
    }
}

static uint32_t rgba_pixel(uint32_t bgrx)
{
    return GRAPHICS_OPAQUE_BLACK | (bgrx & GRAPHICS_GREEN_CHANNEL) |
           ((bgrx & GRAPHICS_RED_CHANNEL) >> GRAPHICS_CHANNEL_SWAP_SHIFT) |
           ((bgrx & GRAPHICS_BLUE_CHANNEL) << GRAPHICS_CHANNEL_SWAP_SHIFT);
}

static void draw_layer(const GraphicsLayer *layer, const GraphicsFramebuffer *frame)
{
    int64_t right = (int64_t)layer->x + layer->visible_width;
    int64_t bottom = (int64_t)layer->y + layer->visible_height;
    int64_t left = layer->x > 0 ? layer->x : 0;
    int64_t top = layer->y > 0 ? layer->y : 0;
    if (right > frame->width)
        right = frame->width;
    if (bottom > frame->height)
        bottom = frame->height;
    if (left >= right || top >= bottom)
        return;
    for (int64_t row = top; row < bottom; ++row) {
        const uint32_t *source = layer->pixels + (size_t)(row - layer->y) * layer->width +
                                 (size_t)(left - layer->x);
        uint32_t *destination = frame->pixels + (size_t)row * frame->stride_pixels + (size_t)left;
        for (int64_t column = left; column < right; ++column)
            *destination++ = rgba_pixel(*source++);
    }
}

static void end_framebuffer(GraphicsEngine *engine)
{
    bool asynchronous = engine->display.frame_in_flight;
    if (asynchronous)
        graphics_unlock();
    engine->backend.end_framebuffer(engine->backend_context);
    if (asynchronous)
        graphics_relock();
}

static RuntimeStatus present_frame(GraphicsEngine *engine, const GraphicsDisplayOverlay *overlay,
                                   uint64_t generation)
{
#if defined(__SWITCH__)
    GraphicsDisplay *display = &engine->display;
    bool switch_compositor = display->presenter_started && !display->compositor_failed &&
                             engine->backend.open_framebuffer == graphics_platform_backend.open_framebuffer;
    if (switch_compositor && !display->framebuffer_open) {
        RuntimeStatus status = graphics_switch_composite(display, overlay, generation);
        if (status == RUNTIME_STATUS_OK || status == RUNTIME_STATUS_BUSY) {
            release_retired_layers(display);
            return status;
        }
        graphics_switch_compositor_detach(display);
        release_retired_layers(display);
        display->compositor_failed = true;
        (void)logging_write(engine->runtime, "graphics: EGL compositor failed, using the VI framebuffer");
    }
#else
    (void)generation;
#endif
    if (engine->display.editing)
        return RUNTIME_STATUS_BUSY;
    RuntimeStatus status = open_framebuffer(engine);
    if (status != RUNTIME_STATUS_OK)
        return status;
    GraphicsFramebuffer frame;
    status = engine->backend.begin_framebuffer(engine->backend_context, &frame);
    if (status != RUNTIME_STATUS_OK)
        return status;
    if (!frame.pixels || frame.width != GRAPHICS_DISPLAY_WIDTH || frame.height != GRAPHICS_DISPLAY_HEIGHT ||
        frame.stride_pixels < frame.width) {
        end_framebuffer(engine);
        return RUNTIME_STATUS_INTERNAL_ERROR;
    }
    draw_background(&engine->display.fallback, &frame);
    for (GraphicsLayer *layer = engine->display.bottom; layer; layer = layer->next)
        draw_layer(layer, &frame);
    if (overlay)
        overlay->draw(overlay->context, &frame, NULL);
    end_framebuffer(engine);
    return RUNTIME_STATUS_OK;
}

RuntimeStatus graphics_present_display(GraphicsEngine *engine, const GraphicsDisplayOverlay *overlay)
{
    GraphicsDisplay *display = &engine->display;
    if (display->editing || engine->screen_source != GRAPHICS_SURFACE_NONE ||
        (!display->compositor_enabled && !display->fallback.pixels))
        return RUNTIME_STATUS_OK;
    uint64_t generation = overlay ? overlay->generation(overlay->context) : 0;
    if (!display->dirty && generation == display->overlay_generation)
        return RUNTIME_STATUS_OK;
    display->dirty = false;
    RuntimeStatus status = present_frame(engine, overlay, generation);
    if (status != RUNTIME_STATUS_OK) {
        display->dirty = true;
        return status == RUNTIME_STATUS_BUSY ? RUNTIME_STATUS_OK : status;
    }
    if (overlay && overlay->presented)
        overlay->presented(overlay->context);
    display->overlay_generation = generation;
    return RUNTIME_STATUS_OK;
}

RuntimeStatus graphics_framebuffer_present(RuntimeContext *runtime, const GraphicsDisplayOverlay *overlay)
{
    if (overlay && (!overlay->generation || !overlay->draw))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    GraphicsEngine *engine;
    RuntimeStatus status = graphics_lock(runtime, &engine);
    if (status != RUNTIME_STATUS_OK)
        return status;
    if (engine->display.presenter_started)
        graphics_request_frame(engine);
    else
        status = graphics_present_display(engine, overlay);
    graphics_unlock();
    return status;
}

RuntimeStatus graphics_layer_create(RuntimeContext *runtime, uint32_t width, uint32_t height,
                                    GraphicsLayer **out_layer)
{
    if (!out_layer || !width || !height)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    size_t pixel_limit = GRAPHICS_LAYER_BYTES_LIMIT / sizeof(uint32_t);
    if (width > pixel_limit / height)
        return RUNTIME_STATUS_LIMIT_REACHED;
    size_t bytes = sizeof(GraphicsLayer) + (size_t)width * height * sizeof(uint32_t);
    GraphicsEngine *engine;
    RuntimeStatus status = graphics_lock(runtime, &engine);
    if (status != RUNTIME_STATUS_OK)
        return status;
    GraphicsDisplay *display = &engine->display;
    if (bytes > GRAPHICS_LAYER_BYTES_LIMIT - display->layer_bytes) {
        status = RUNTIME_STATUS_LIMIT_REACHED;
    } else {
        GraphicsLayer *layer = calloc(1, bytes);
        if (!layer) {
            status = RUNTIME_STATUS_OUT_OF_MEMORY;
        } else {
            layer->display = display;
            layer->width = width;
            layer->height = height;
            layer->damage = (GraphicsDisplayBounds){0, 0, width, height};
            append_layer(display, layer);
            display->layer_bytes += bytes;
            *out_layer = layer;
        }
    }
    graphics_unlock();
    return status;
}

RuntimeStatus graphics_layer_destroy(RuntimeContext *runtime, GraphicsLayer *layer)
{
    if (!layer)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    GraphicsEngine *engine;
    RuntimeStatus status = graphics_lock(runtime, &engine);
    if (status != RUNTIME_STATUS_OK)
        return status;
    GraphicsDisplay *display = &engine->display;
    if (layer->display != display) {
        status = RUNTIME_STATUS_INVALID_ARGUMENT;
    } else {
        unlink_layer(display, layer);
        bool repaint = (layer->visible_width && layer->visible_height) || layer->native_texture;
        layer->next = display->retired;
        display->retired = layer;
        release_retired_layers(display);
        if (repaint) {
            display->dirty = true;
            graphics_request_frame(engine);
        }
    }
    graphics_unlock();
    return status;
}

RuntimeStatus graphics_layer_place(RuntimeContext *runtime, GraphicsLayer *layer, int32_t x, int32_t y,
                                   uint32_t width, uint32_t height)
{
    if (!layer)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    GraphicsEngine *engine;
    RuntimeStatus status = graphics_lock(runtime, &engine);
    if (status != RUNTIME_STATUS_OK)
        return status;
    if (layer->display != &engine->display) {
        status = RUNTIME_STATUS_INVALID_ARGUMENT;
    } else {
        width = width < layer->width ? width : layer->width;
        height = height < layer->height ? height : layer->height;
        if (x != layer->x || y != layer->y || width != layer->visible_width || height != layer->visible_height) {
            engine->display.dirty = true;
            layer->x = x;
            layer->y = y;
            layer->visible_width = width;
            layer->visible_height = height;
            graphics_request_frame(engine);
        }
    }
    graphics_unlock();
    return status;
}

RuntimeStatus graphics_layer_update(RuntimeContext *runtime, GraphicsLayer *layer, const uint32_t *pixels,
                                    uint32_t stride, int32_t left, int32_t top, int32_t right, int32_t bottom)
{
    if (!layer || !pixels || !stride)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    GraphicsEngine *engine;
    RuntimeStatus status = graphics_lock(runtime, &engine);
    if (status != RUNTIME_STATUS_OK)
        return status;
    if (layer->display != &engine->display) {
        status = RUNTIME_STATUS_INVALID_ARGUMENT;
    } else {
        left = left > 0 ? left : 0;
        top = top > 0 ? top : 0;
        right = right > (int32_t)layer->width ? (int32_t)layer->width : right;
        bottom = bottom > (int32_t)layer->height ? (int32_t)layer->height : bottom;
        if (right > 0 && (uint32_t)right > stride) {
            status = RUNTIME_STATUS_INVALID_ARGUMENT;
        } else if (left < right && top < bottom) {
            size_t row_bytes = (size_t)(right - left) * sizeof(*pixels);
            for (int32_t row = top; row < bottom; ++row)
                memcpy(layer->pixels + (size_t)row * layer->width + left,
                       pixels + (size_t)row * stride + left, row_bytes);
            GraphicsDisplayBounds *damage = &layer->damage;
            if (damage->left == damage->right) {
                *damage = (GraphicsDisplayBounds){(uint32_t)left, (uint32_t)top, (uint32_t)right, (uint32_t)bottom};
            } else {
                if ((uint32_t)left < damage->left)
                    damage->left = (uint32_t)left;
                if ((uint32_t)top < damage->top)
                    damage->top = (uint32_t)top;
                if ((uint32_t)right > damage->right)
                    damage->right = (uint32_t)right;
                if ((uint32_t)bottom > damage->bottom)
                    damage->bottom = (uint32_t)bottom;
            }
            if (layer->visible_width && layer->visible_height) {
                engine->display.dirty = true;
                graphics_request_frame(engine);
            }
        }
    }
    graphics_unlock();
    return status;
}

RuntimeStatus graphics_compositor_restack(RuntimeContext *runtime, GraphicsLayer *const *layers, size_t count)
{
    if (count && !layers)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    GraphicsEngine *engine;
    RuntimeStatus status = graphics_lock(runtime, &engine);
    if (status != RUNTIME_STATUS_OK)
        return status;
    GraphicsDisplay *display = &engine->display;
    GraphicsLayer *current = display->top;
    bool order_changed = false;
    for (size_t index = 0; index < count; ++index) {
        GraphicsLayer *layer = layers[index];
        if (!layer)
            continue;
        if (layer->display != display) {
            graphics_unlock();
            return RUNTIME_STATUS_INVALID_ARGUMENT;
        }
        order_changed |= current != layer;
        if (current)
            current = current->previous;
    }
    for (size_t index = count; order_changed && index; --index) {
        GraphicsLayer *layer = layers[index - 1];
        if (layer && layer != display->top) {
            unlink_layer(display, layer);
            append_layer(display, layer);
            display->dirty = true;
            graphics_request_frame(engine);
        }
    }
    graphics_unlock();
    return status;
}
