#if !defined(_WIN32) && !defined(__SWITCH__)
#define _POSIX_C_SOURCE 200809L
#endif

#include "overlay_loading.h"
#include "overlay_surface.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef CARAFE_OVERLAY_HAS_CONFIG_MENU
#include "config.h"
#endif

#ifdef _WIN32
#include <windows.h>
static SRWLOCK loading_lock = SRWLOCK_INIT;
#else
#include <pthread.h>
#ifdef __SWITCH__
#include <switch/arm/counter.h>
#else
#include <time.h>
#endif
static pthread_mutex_t loading_lock = PTHREAD_MUTEX_INITIALIZER;
#endif

enum {
    LOADING_TITLE_CAPACITY = 128,
    LOADING_LANGUAGE_CAPACITY = 64,
    MENU_TEXT_CAPACITY = 16,
    NANOSECONDS_PER_MILLISECOND = 1000000,
    BYTES_PER_MEBIBYTE = 1024 * 1024,
    LOADING_PIXEL_BYTES = 4,
    VULKAN_FRAMES_SHOWN = 5,
    VULKAN_DISMISS_MS = 500
};

#define PACKAGED_SPLASH "romfs:/carafe/loading/NintendoLogo.png"
#define PACKAGED_MOVIE "romfs:/carafe/loading/StartupMovie.gif"
#define PACKAGED_MENU "romfs:/carafe/menu.txt"

typedef struct OverlayLoadingAssets {
    bool loaded;
    OverlayCover *cover;
    OverlayFont *font;
    OverlaySurface splash;
    OverlayMovie movie;
    char title[LOADING_TITLE_CAPACITY];
    char language[LOADING_LANGUAGE_CAPACITY];
    bool menu_available;
} OverlayLoadingAssets;

typedef struct OverlayLoadingRevision {
    uint64_t elapsed_seconds;
    uint64_t stall_seconds;
    uint64_t read_mebibytes;
    unsigned movie_frame;
    OverlayLoadingStep step;
    bool menu_available;
} OverlayLoadingRevision;

typedef struct OverlayLoadingProgress {
    uint64_t started_at;
    uint64_t last_progress_at;
    uint64_t bytes_read;
    uint64_t first_vulkan_at;
    uint32_t vulkan_frames;
    bool override_menu;
    bool menu_available;
    OverlayLoadingRevision visible;
} OverlayLoadingProgress;

static _Atomic(RuntimeContext *) loading_runtime;
static atomic_uint loading_step = ATOMIC_VAR_INIT(OVERLAY_LOADING_COMPLETE);
static OverlayLoadingAssets assets;
static OverlayLoadingProgress progress;
RuntimeStatus overlay_paint_loading_layers(OverlaySurface *surface, OverlaySurface *base,
                                           const OverlayLoadingPicture *picture, OverlayRect *status,
                                           bool rebuild_base, bool redraw_status);

static OverlaySurface cached_picture;
static OverlaySurface cached_base;
static OverlayRect cached_status;
static OverlayLoadingRevision cached_revision;
static uint64_t cached_generation;
static uint64_t generation;

static bool lock_loading(void)
{
#ifdef _WIN32
    AcquireSRWLockExclusive(&loading_lock);
    return true;
#else
    return pthread_mutex_lock(&loading_lock) == 0;
#endif
}

static void unlock_loading(void)
{
#ifdef _WIN32
    ReleaseSRWLockExclusive(&loading_lock);
#else
    if (pthread_mutex_unlock(&loading_lock) != 0)
        fprintf(stderr, "carafe overlay: could not release loading lock\n");
#endif
}

static uint64_t monotonic_ms(void)
{
#ifdef __SWITCH__
    return armTicksToNs(armGetSystemTick()) / NANOSECONDS_PER_MILLISECOND;
#elif defined(_WIN32)
    return GetTickCount64();
#else
    struct timespec time;
    if (clock_gettime(CLOCK_MONOTONIC, &time) != 0)
        return 0;
    return (uint64_t)time.tv_sec * OVERLAY_LOADING_SECOND_MS + (uint64_t)time.tv_nsec / NANOSECONDS_PER_MILLISECOND;
#endif
}

static bool read_romfs_text(const char *path, char *text, size_t capacity)
{
    FILE *file = fopen(path, "rb");
    if (!file)
        return false;
    size_t length = fread(text, 1, capacity - 1, file);
    bool failed = ferror(file);
    if (fclose(file) != 0 || failed)
        length = 0;
    text[length] = '\0';
    return length > 0;
}

static void report_asset_status(const char *name, RuntimeStatus status)
{
    if (status != RUNTIME_STATUS_OK && status != RUNTIME_STATUS_NOT_FOUND && status != RUNTIME_STATUS_NOT_SUPPORTED)
        fprintf(stderr, "carafe overlay: could not load %s (%d)\n", name, status);
}

static void load_assets(void)
{
    if (assets.loaded)
        return;
    assets.loaded = true;
    char menu[MENU_TEXT_CAPACITY];
    assets.menu_available = read_romfs_text(PACKAGED_MENU, menu, sizeof(menu));
    snprintf(assets.language, sizeof(assets.language), "%s", overlay_system_language());
#if defined(__SWITCH__) && defined(CARAFE_OVERLAY_HAS_CONFIG_MENU)
    CarafeConfig *config = malloc(sizeof(*config));
    if (config) {
        if (config_load(NULL, config) == RUNTIME_STATUS_OK) {
            if (config->title[0])
                snprintf(assets.title, sizeof(assets.title), "%.*s", (int)sizeof(assets.title) - 1, config->title);
            if (config->language[0] && strcmp(config->language, "auto") != 0)
                snprintf(assets.language, sizeof(assets.language), "%s", config->language);
        }
        free(config);
    }
#endif
    char title[LOADING_TITLE_CAPACITY];
    if (read_romfs_text(OVERLAY_PACKAGED_TITLE, title, sizeof(title))) {
        title[strcspn(title, "\r\n")] = '\0';
        if (*title)
            snprintf(assets.title, sizeof(assets.title), "%s", title);
    }
    report_asset_status("cover", overlay_cover_load(NULL, &assets.cover));
    report_asset_status("font", overlay_font_load(NULL, &assets.font));
    report_asset_status("splash", overlay_load_splash(PACKAGED_SPLASH, &assets.splash));
    report_asset_status("startup movie", overlay_load_movie(PACKAGED_MOVIE, &assets.movie));
}

static void unload_assets(void)
{
    cached_base = (OverlaySurface){0};
    free(cached_picture.pixels);
    cached_picture = (OverlaySurface){0};
    cached_generation = 0;
    overlay_cover_destroy(assets.cover);
    overlay_font_destroy(assets.font);
    free(assets.splash.pixels);
    overlay_free_movie(&assets.movie);
    assets = (OverlayLoadingAssets){0};
}

RuntimeStatus overlay_open_loading(RuntimeContext *runtime)
{
    if (!runtime)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    if (!lock_loading())
        return RUNTIME_STATUS_INTERNAL_ERROR;
    RuntimeStatus status = RUNTIME_STATUS_BUSY;
    if (!atomic_load_explicit(&loading_runtime, memory_order_relaxed)) {
        uint64_t now = monotonic_ms();
        progress = (OverlayLoadingProgress){.started_at = now, .last_progress_at = now};
        ++generation;
        atomic_store_explicit(&loading_step, OVERLAY_LOADING_WINDOWS, memory_order_relaxed);
        atomic_store_explicit(&loading_runtime, runtime, memory_order_release);
        status = RUNTIME_STATUS_OK;
    }
    unlock_loading();
    return status;
}

void overlay_close_loading(RuntimeContext *runtime)
{
    if (!lock_loading())
        return;
    if (atomic_load_explicit(&loading_runtime, memory_order_relaxed) == runtime) {
        atomic_store_explicit(&loading_step, OVERLAY_LOADING_COMPLETE, memory_order_release);
        atomic_store_explicit(&loading_runtime, NULL, memory_order_release);
        unload_assets();
    }
    unlock_loading();
}

OverlayLoadingStep overlay_loading_step(RuntimeContext *runtime)
{
    if (!runtime || atomic_load_explicit(&loading_runtime, memory_order_acquire) != runtime)
        return OVERLAY_LOADING_COMPLETE;
    return (OverlayLoadingStep)atomic_load_explicit(&loading_step, memory_order_acquire);
}

bool overlay_loading_active(RuntimeContext *runtime)
{
    return overlay_loading_step(runtime) != OVERLAY_LOADING_COMPLETE;
}

RuntimeContext *overlay_active_loading_runtime(void)
{
    RuntimeContext *runtime = atomic_load_explicit(&loading_runtime, memory_order_acquire);
    return overlay_loading_active(runtime) ? runtime : NULL;
}

static bool advance_loading_locked(RuntimeContext *runtime, OverlayLoadingStep step)
{
    if (overlay_loading_step(runtime) >= step)
        return false;
    atomic_store_explicit(&loading_step, (unsigned)step, memory_order_release);
    if (step == OVERLAY_LOADING_FIRST_PICTURE)
        progress.last_progress_at = monotonic_ms();
    if (step == OVERLAY_LOADING_COMPLETE) {
        unload_assets();
        atomic_store_explicit(&loading_runtime, NULL, memory_order_release);
    }
    return true;
}

bool overlay_advance_loading(RuntimeContext *runtime, OverlayLoadingStep step)
{
    if (!runtime || step <= OVERLAY_LOADING_WINDOWS || step > OVERLAY_LOADING_COMPLETE || !lock_loading())
        return false;
    bool advanced = advance_loading_locked(runtime, step);
    unlock_loading();
    return advanced;
}

bool overlay_finish_loading(RuntimeContext *runtime)
{
    return overlay_advance_loading(runtime, OVERLAY_LOADING_COMPLETE);
}

static RuntimeStatus lock_active_loading(RuntimeContext *runtime)
{
    if (!runtime)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    if (!lock_loading())
        return RUNTIME_STATUS_INTERNAL_ERROR;
    if (!overlay_loading_active(runtime)) {
        unlock_loading();
        return RUNTIME_STATUS_NOT_FOUND;
    }
    return RUNTIME_STATUS_OK;
}

bool overlay_loading_vulkan_frame_presented(RuntimeContext *runtime)
{
    if (lock_active_loading(runtime) != RUNTIME_STATUS_OK)
        return false;
    uint64_t now = monotonic_ms();
    if (!progress.vulkan_frames)
        progress.first_vulkan_at = now;
    ++progress.vulkan_frames;
    progress.last_progress_at = now;
    bool finished = false;
    if (progress.vulkan_frames >= VULKAN_FRAMES_SHOWN ||
        (now >= progress.first_vulkan_at && now - progress.first_vulkan_at >= VULKAN_DISMISS_MS))
        finished = advance_loading_locked(runtime, OVERLAY_LOADING_COMPLETE);
    else
        (void)advance_loading_locked(runtime, OVERLAY_LOADING_FIRST_PICTURE);
    unlock_loading();
    return finished;
}

RuntimeStatus overlay_loading_set_bytes_read(RuntimeContext *runtime, uint64_t bytes_read)
{
    RuntimeStatus status = lock_active_loading(runtime);
    if (status != RUNTIME_STATUS_OK)
        return status;
    if (bytes_read > progress.bytes_read) {
        progress.bytes_read = bytes_read;
        progress.last_progress_at = monotonic_ms();
    }
    unlock_loading();
    return RUNTIME_STATUS_OK;
}

RuntimeStatus overlay_loading_set_menu_available(RuntimeContext *runtime, bool available)
{
    RuntimeStatus status = lock_active_loading(runtime);
    if (status != RUNTIME_STATUS_OK)
        return status;
    progress.override_menu = true;
    progress.menu_available = available;
    unlock_loading();
    return RUNTIME_STATUS_OK;
}

static uint64_t time_since(uint64_t start, uint64_t now)
{
    return now >= start ? now - start : 0;
}

static OverlayLoadingPicture current_picture(RuntimeContext *runtime)
{
    uint64_t now = monotonic_ms();
    return (OverlayLoadingPicture){
        .step = overlay_loading_step(runtime),
        .title = assets.title,
        .language = assets.language,
        .cover = overlay_cover_surface(assets.cover),
        .splash = &assets.splash,
        .movie = &assets.movie,
        .font = assets.font,
        .elapsed_ms = time_since(progress.started_at, now),
        .idle_ms = time_since(progress.last_progress_at, now),
        .bytes_read = progress.bytes_read,
        .menu_available = progress.override_menu ? progress.menu_available : assets.menu_available
    };
}

static bool status_changed(const OverlayLoadingRevision *previous, const OverlayLoadingRevision *next)
{
    return previous->elapsed_seconds != next->elapsed_seconds || previous->stall_seconds != next->stall_seconds ||
           previous->read_mebibytes != next->read_mebibytes || previous->step != next->step;
}

static uint64_t picture_generation(const OverlayLoadingPicture *picture)
{
    uint64_t stall_seconds = picture->idle_ms / OVERLAY_LOADING_SECOND_MS;
    uint64_t movie_ms = picture->elapsed_ms - picture->elapsed_ms % OVERLAY_LOADING_MOVIE_STEP_MS;
    OverlayLoadingRevision revision = {
        .elapsed_seconds = picture->elapsed_ms / OVERLAY_LOADING_SECOND_MS,
        .stall_seconds = stall_seconds >= OVERLAY_LOADING_STALL_SECONDS ? stall_seconds : 0,
        .read_mebibytes = picture->bytes_read / BYTES_PER_MEBIBYTE,
        .movie_frame = overlay_movie_frame_index(picture->movie, movie_ms),
        .step = picture->step,
        .menu_available = picture->menu_available
    };
    OverlayLoadingRevision previous = progress.visible;
    if (status_changed(&previous, &revision) || revision.movie_frame != previous.movie_frame ||
        revision.menu_available != previous.menu_available) {
        progress.visible = revision;
        ++generation;
    }
    return generation;
}

uint64_t overlay_loading_generation(RuntimeContext *runtime)
{
    if (lock_active_loading(runtime) != RUNTIME_STATUS_OK)
        return 0;
    OverlayLoadingPicture picture = current_picture(runtime);
    uint64_t result = picture_generation(&picture);
    unlock_loading();
    return result;
}

static RuntimeStatus update_cached_picture(RuntimeContext *runtime, const OverlaySurface *destination)
{
    if (cached_picture.width != destination->width || cached_picture.height != destination->height) {
        size_t stride = (size_t)destination->width * LOADING_PIXEL_BYTES;
        size_t size = stride * (size_t)destination->height;
        if (size > SIZE_MAX / 2)
            return RUNTIME_STATUS_OUT_OF_MEMORY;
        uint8_t *pixels = realloc(cached_picture.pixels, size * 2);
        if (!pixels)
            return RUNTIME_STATUS_OUT_OF_MEMORY;
        cached_picture = (OverlaySurface){pixels, destination->width, destination->height, stride, size};
        cached_base = (OverlaySurface){pixels + size, destination->width, destination->height, stride, size};
        cached_generation = 0;
    }
    load_assets();
    OverlayLoadingPicture picture = current_picture(runtime);
    uint64_t revision = picture_generation(&picture);
    if (cached_generation == revision)
        return RUNTIME_STATUS_OK;
    OverlayLoadingRevision next = progress.visible;
    bool rebuild = !cached_generation || cached_revision.menu_available != next.menu_available;
    RuntimeStatus status = overlay_paint_loading_layers(&cached_picture, &cached_base, &picture, &cached_status,
                                                       rebuild, status_changed(&cached_revision, &next));
    if (status == RUNTIME_STATUS_OK) {
        cached_revision = next;
        cached_generation = revision;
    }
    return status;
}

static void copy_cached_picture(OverlaySurface *destination, bool rgba)
{
    for (int32_t row = 0; row < destination->height; ++row) {
        const uint8_t *source = cached_picture.pixels + (size_t)row * cached_picture.stride;
        uint8_t *pixels = destination->pixels + (size_t)row * destination->stride;
        if (rgba) {
            memcpy(pixels, source, cached_picture.stride);
        } else {
            for (size_t column = 0; column < cached_picture.stride; column += LOADING_PIXEL_BYTES) {
                pixels[column] = source[column + 2];
                pixels[column + 1] = source[column + 1];
                pixels[column + 2] = source[column];
                pixels[column + 3] = source[column + 3];
            }
        }
    }
}

RuntimeStatus overlay_copy_loading_picture(RuntimeContext *runtime, OverlaySurface *surface, bool rgba,
                                           uint64_t *out_generation)
{
    if (!out_generation || !overlay_surface_valid(surface))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    RuntimeStatus status = lock_active_loading(runtime);
    if (status != RUNTIME_STATUS_OK)
        return status;
    status = update_cached_picture(runtime, surface);
    if (status == RUNTIME_STATUS_OK) {
        copy_cached_picture(surface, rgba);
        *out_generation = cached_generation;
    }
    unlock_loading();
    return status;
}

RuntimeStatus overlay_render_runtime_loading(RuntimeContext *runtime, OverlaySurface *surface)
{
    uint64_t revision;
    return overlay_copy_loading_picture(runtime, surface, true, &revision);
}
