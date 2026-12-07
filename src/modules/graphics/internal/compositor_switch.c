#include "graphics_internal.h"

#if defined(__SWITCH__)

#include <EGL/egl.h>
#include <EGL/eglext.h>
#define GL_GLEXT_PROTOTYPES 1
#include <GL/glcorearb.h>
#include <stdlib.h>
#include <string.h>
#include <switch.h>

enum { COMPOSITOR_SWAP_IMMEDIATE = 0, COMPOSITOR_SWAP_SYNCHRONIZED = 1, COMPOSITOR_QUAD_VERTICES = 4 };

typedef struct SwitchCompositor {
    EGLDisplay display;
    EGLContext context;
    EGLSurface surface;
    GLuint program, vertex_array, background_texture, overlay_texture;
    GLint screen_rectangle, texture_rectangle, opaque;
    uint32_t *overlay_pixels;
    GraphicsDisplayBounds overlay_bounds;
    uint64_t overlay_generation;
    bool overlay_valid, vsync_disabled;
} SwitchCompositor;

static SwitchCompositor compositor;

static const char vertex_shader_source[] =
    "#version 150\n"
    "uniform vec4 screen_rectangle;\n"
    "uniform vec4 texture_rectangle;\n"
    "out vec2 texture_coordinate;\n"
    "void main() {\n"
    "    vec2 corner = vec2(gl_VertexID & 1, gl_VertexID >> 1);\n"
    "    vec2 position = screen_rectangle.xy + corner * screen_rectangle.zw;\n"
    "    gl_Position = vec4(position, 0.0, 1.0);\n"
    "    texture_coordinate = texture_rectangle.xy + corner * texture_rectangle.zw;\n"
    "}\n";

static const char fragment_shader_source[] =
    "#version 150\n"
    "uniform sampler2D pixels;\n"
    "uniform bool opaque;\n"
    "in vec2 texture_coordinate;\n"
    "out vec4 color;\n"
    "void main() {\n"
    "    color = texture(pixels, texture_coordinate);\n"
    "    if (opaque) color.a = 1.0;\n"
    "}\n";

static GLuint compile_shader(GLenum stage, const char *source)
{
    GLuint shader = glCreateShader(stage);
    if (!shader)
        return 0;
    glShaderSource(shader, 1, &source, NULL);
    glCompileShader(shader);
    GLint compiled;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &compiled);
    if (compiled)
        return shader;
    glDeleteShader(shader);
    return 0;
}

static GLuint link_program(void)
{
    GLuint vertex = compile_shader(GL_VERTEX_SHADER, vertex_shader_source);
    GLuint fragment = compile_shader(GL_FRAGMENT_SHADER, fragment_shader_source);
    GLuint program = vertex && fragment ? glCreateProgram() : 0;
    if (program) {
        glAttachShader(program, vertex);
        glAttachShader(program, fragment);
        glLinkProgram(program);
        GLint linked;
        glGetProgramiv(program, GL_LINK_STATUS, &linked);
        if (!linked) {
            glDeleteProgram(program);
            program = 0;
        }
    }
    if (vertex)
        glDeleteShader(vertex);
    if (fragment)
        glDeleteShader(fragment);
    return program;
}

static bool initialize_renderer(void)
{
    compositor.program = link_program();
    if (!compositor.program)
        return false;
    glGenVertexArrays(1, &compositor.vertex_array);
    glBindVertexArray(compositor.vertex_array);
    glUseProgram(compositor.program);
    glUniform1i(glGetUniformLocation(compositor.program, "pixels"), 0);
    compositor.screen_rectangle = glGetUniformLocation(compositor.program, "screen_rectangle");
    compositor.texture_rectangle = glGetUniformLocation(compositor.program, "texture_rectangle");
    compositor.opaque = glGetUniformLocation(compositor.program, "opaque");
    glViewport(0, 0, GRAPHICS_DISPLAY_WIDTH, GRAPHICS_DISPLAY_HEIGHT);
    glClearColor(0, 0, 0, 1);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    return glGetError() == GL_NO_ERROR;
}

static void quit_display(void)
{
    eglTerminate(compositor.display);
    compositor.display = EGL_NO_DISPLAY;
    eglReleaseThread();
}

static bool initialize_display(void)
{
    if (compositor.display != EGL_NO_DISPLAY)
        return true;
    EGLDisplay display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (display == EGL_NO_DISPLAY || !eglInitialize(display, NULL, NULL))
        return false;
    if (atexit(quit_display) != 0) {
        eglTerminate(display);
        return false;
    }
    compositor.display = display;
    return true;
}

static bool open_compositor(void)
{
    static const EGLint config_attributes[] = {
        EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT, EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE
    };
    static const EGLint context_attributes[] = {
        EGL_CONTEXT_MAJOR_VERSION_KHR, 3, EGL_CONTEXT_MINOR_VERSION_KHR, 2,
        EGL_CONTEXT_OPENGL_PROFILE_MASK_KHR, EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT_KHR, EGL_NONE
    };
    if (!initialize_display())
        return false;
    EGLConfig config;
    EGLint config_count;
    if (!eglBindAPI(EGL_OPENGL_API) ||
        !eglChooseConfig(compositor.display, config_attributes, &config, 1, &config_count) || !config_count)
        return false;
    compositor.context = eglCreateContext(compositor.display, config, EGL_NO_CONTEXT, context_attributes);
    if (compositor.context == EGL_NO_CONTEXT)
        return false;
    NWindow *window = nwindowGetDefault();
    if (!window || R_FAILED(nwindowSetDimensions(window, GRAPHICS_DISPLAY_WIDTH, GRAPHICS_DISPLAY_HEIGHT)))
        return false;
    compositor.surface = eglCreateWindowSurface(compositor.display, config, (EGLNativeWindowType)window, NULL);
    return compositor.surface != EGL_NO_SURFACE;
}

static void reset_layer_texture(GraphicsLayer *layer)
{
    layer->native_texture = 0;
    layer->damage = (GraphicsDisplayBounds){0, 0, layer->width, layer->height};
}

void graphics_switch_compositor_detach(GraphicsDisplay *display)
{
    if (compositor.context != EGL_NO_CONTEXT && eglGetCurrentContext() == compositor.context &&
        !eglMakeCurrent(compositor.display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT))
        eglReleaseThread();
    if (compositor.surface != EGL_NO_SURFACE)
        eglDestroySurface(compositor.display, compositor.surface);
    if (compositor.context != EGL_NO_CONTEXT)
        eglDestroyContext(compositor.display, compositor.context);
    free(compositor.overlay_pixels);
    compositor = (SwitchCompositor){.display = compositor.display};
    for (GraphicsLayer *layer = display->bottom; layer; layer = layer->next)
        reset_layer_texture(layer);
    for (GraphicsLayer *layer = display->retired; layer; layer = layer->next)
        reset_layer_texture(layer);
}

static void allocate_texture(GLuint *texture)
{
    glGenTextures(1, texture);
    glBindTexture(GL_TEXTURE_2D, *texture);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
}

static void draw_texture(GLuint texture, int32_t x, int32_t y, uint32_t width, uint32_t height,
                         uint32_t texture_width, uint32_t texture_height, bool opaque)
{
    const GLfloat screen_x = 2.0f / GRAPHICS_DISPLAY_WIDTH;
    const GLfloat screen_y = -2.0f / GRAPHICS_DISPLAY_HEIGHT;
    glBindTexture(GL_TEXTURE_2D, texture);
    glUniform4f(compositor.screen_rectangle, x * screen_x - 1, y * screen_y + 1,
                width * screen_x, height * screen_y);
    glUniform4f(compositor.texture_rectangle, 0, 0,
                (GLfloat)width / texture_width, (GLfloat)height / texture_height);
    glUniform1i(compositor.opaque, opaque);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, COMPOSITOR_QUAD_VERTICES);
}

static void draw_background(GraphicsDisplay *display)
{
    const GraphicsFramebuffer *frame = &display->fallback;
    if (!frame->pixels)
        return;
    if (!compositor.background_texture) {
        allocate_texture(&compositor.background_texture);
        glPixelStorei(GL_UNPACK_ROW_LENGTH, frame->stride_pixels);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, frame->width, frame->height, 0,
                     GL_RGBA, GL_UNSIGNED_BYTE, frame->pixels);
    } else if (display->fallback_dirty) {
        glBindTexture(GL_TEXTURE_2D, compositor.background_texture);
        glPixelStorei(GL_UNPACK_ROW_LENGTH, frame->stride_pixels);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, frame->width, frame->height, GL_RGBA, GL_UNSIGNED_BYTE, frame->pixels);
    }
    display->fallback_dirty = false;
    draw_texture(compositor.background_texture, 0, 0, frame->width, frame->height, frame->width, frame->height, true);
}

static void draw_layer(GraphicsLayer *layer)
{
    if (!layer->visible_width || !layer->visible_height)
        return;
    glPixelStorei(GL_UNPACK_ROW_LENGTH, layer->width);
    if (!layer->native_texture) {
        allocate_texture(&layer->native_texture);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, layer->width, layer->height, 0,
                     GL_BGRA, GL_UNSIGNED_BYTE, layer->pixels);
    } else if (layer->damage.left < layer->damage.right) {
        const GraphicsDisplayBounds *damage = &layer->damage;
        glBindTexture(GL_TEXTURE_2D, layer->native_texture);
        glTexSubImage2D(GL_TEXTURE_2D, 0, damage->left, damage->top, damage->right - damage->left,
                        damage->bottom - damage->top, GL_BGRA, GL_UNSIGNED_BYTE,
                        layer->pixels + (size_t)damage->top * layer->width + damage->left);
    }
    layer->damage = (GraphicsDisplayBounds){0};
    draw_texture(layer->native_texture, layer->x, layer->y, layer->visible_width, layer->visible_height,
                 layer->width, layer->height, true);
}

static void clear_overlay_pixels(void)
{
    const GraphicsDisplayBounds *bounds = &compositor.overlay_bounds;
    for (uint32_t row = bounds->top; row < bounds->bottom; ++row)
        memset(compositor.overlay_pixels + (size_t)row * GRAPHICS_DISPLAY_WIDTH + bounds->left, 0,
               (bounds->right - bounds->left) * sizeof(*compositor.overlay_pixels));
}

static RuntimeStatus render_overlay_pixels(const GraphicsDisplayOverlay *overlay)
{
    if (!compositor.overlay_pixels) {
        compositor.overlay_pixels = calloc((size_t)GRAPHICS_DISPLAY_WIDTH * GRAPHICS_DISPLAY_HEIGHT,
                                           sizeof(*compositor.overlay_pixels));
        if (!compositor.overlay_pixels)
            return RUNTIME_STATUS_OUT_OF_MEMORY;
    }
    clear_overlay_pixels();
    GraphicsFramebuffer frame = {compositor.overlay_pixels, GRAPHICS_DISPLAY_WIDTH, GRAPHICS_DISPLAY_HEIGHT,
                                 GRAPHICS_DISPLAY_WIDTH};
    GraphicsDisplayBounds bounds = {0};
    overlay->draw(overlay->context, &frame, &bounds);
    if (bounds.left > bounds.right || bounds.right > frame.width ||
        bounds.top > bounds.bottom || bounds.bottom > frame.height)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    compositor.overlay_bounds = bounds;
    return RUNTIME_STATUS_OK;
}

static void upload_overlay(GraphicsDisplayBounds previous)
{
    GraphicsDisplayBounds bounds = compositor.overlay_bounds;
    if (bounds.left == bounds.right || bounds.top == bounds.bottom)
        return;
    if (!compositor.overlay_texture)
        allocate_texture(&compositor.overlay_texture);
    glBindTexture(GL_TEXTURE_2D, compositor.overlay_texture);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, GRAPHICS_DISPLAY_WIDTH);
    uint32_t width = bounds.right - bounds.left, height = bounds.bottom - bounds.top;
    const uint32_t *pixels = compositor.overlay_pixels + (size_t)bounds.top * GRAPHICS_DISPLAY_WIDTH + bounds.left;
    if (width == previous.right - previous.left && height == previous.bottom - previous.top)
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
    else
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
}

static void draw_overlay(void)
{
    const GraphicsDisplayBounds *bounds = &compositor.overlay_bounds;
    uint32_t width = bounds->right - bounds->left;
    uint32_t height = bounds->bottom - bounds->top;
    if (width && height) {
        glEnable(GL_BLEND);
        draw_texture(compositor.overlay_texture, (int32_t)bounds->left, (int32_t)bounds->top,
                     width, height, width, height, false);
        glDisable(GL_BLEND);
    }
}

static bool bind_compositor(void)
{
    if (compositor.surface == EGL_NO_SURFACE && !open_compositor())
        return false;
    return eglMakeCurrent(compositor.display, compositor.surface, compositor.surface, compositor.context);
}

static bool prepare_renderer(bool vsync_disabled)
{
    EGLint interval = vsync_disabled ? COMPOSITOR_SWAP_IMMEDIATE : COMPOSITOR_SWAP_SYNCHRONIZED;
    if ((!compositor.program || compositor.vsync_disabled != vsync_disabled) &&
        !eglSwapInterval(compositor.display, interval))
        return false;
    compositor.vsync_disabled = vsync_disabled;
    return compositor.program || initialize_renderer();
}

static RuntimeStatus draw_frame(GraphicsDisplay *display, const GraphicsDisplayOverlay *overlay)
{
    if (display->editing)
        return RUNTIME_STATUS_BUSY;
    for (GraphicsLayer *layer = display->retired; layer; layer = layer->next) {
        if (layer->native_texture)
            glDeleteTextures(1, &layer->native_texture);
        layer->native_texture = 0;
    }
    glClear(GL_COLOR_BUFFER_BIT);
    draw_background(display);
    for (GraphicsLayer *layer = display->bottom; layer; layer = layer->next)
        draw_layer(layer);
    if (overlay)
        draw_overlay();
    return glGetError() == GL_NO_ERROR ? RUNTIME_STATUS_OK : RUNTIME_STATUS_IO_ERROR;
}

static RuntimeStatus composite_frame(GraphicsDisplay *display, const GraphicsDisplayOverlay *overlay, uint64_t generation)
{
    bool update = overlay && (!compositor.overlay_valid || generation != compositor.overlay_generation);
    GraphicsDisplayBounds previous = compositor.overlay_bounds;
    if (update) {
        RuntimeStatus status = render_overlay_pixels(overlay);
        if (status != RUNTIME_STATUS_OK)
            return status;
    }
    graphics_relock();
    if (update) {
        upload_overlay(previous);
        compositor.overlay_valid = true;
        compositor.overlay_generation = generation;
    }
    RuntimeStatus status = draw_frame(display, overlay);
    graphics_unlock();
    return status;
}

RuntimeStatus graphics_switch_composite(GraphicsDisplay *display, const GraphicsDisplayOverlay *overlay,
                                        uint64_t generation)
{
    bool vsync_disabled = display->vsync_disabled;
    graphics_unlock();
    RuntimeStatus status = RUNTIME_STATUS_IO_ERROR;
    if (bind_compositor()) {
        if (prepare_renderer(vsync_disabled)) {
            status = composite_frame(display, overlay, generation);
            if (status == RUNTIME_STATUS_OK && !eglSwapBuffers(compositor.display, compositor.surface))
                status = RUNTIME_STATUS_IO_ERROR;
        }
        if (!eglMakeCurrent(compositor.display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT)) {
            eglReleaseThread();
            status = RUNTIME_STATUS_IO_ERROR;
        }
    }
    graphics_relock();
    return status;
}

#endif
