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
static pthread_mutex_t loading_lock = PTHREAD_MUTEX_INITIALIZER;
#endif

enum { LOADING_TITLE_CAPACITY = 1024, LOADING_LANGUAGE_CAPACITY = 64 };

typedef struct OverlayLoadingAssets {
    bool loaded;
    OverlayCover *cover;
    OverlayFont *font;
    char title[LOADING_TITLE_CAPACITY];
    char language[LOADING_LANGUAGE_CAPACITY];
} OverlayLoadingAssets;

static _Atomic(RuntimeContext *) loading_runtime;
static atomic_uint loading_step = ATOMIC_VAR_INIT(OVERLAY_LOADING_COMPLETE);
static OverlayLoadingAssets assets;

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

static void load_title(char *title, size_t capacity)
{
    FILE *file = fopen(OVERLAY_PACKAGED_TITLE, "rb");
    if (!file)
        return;
    size_t length = fread(title, 1, capacity - 1, file);
    bool failed = ferror(file);
    if (fclose(file) != 0 || failed)
        length = 0;
    title[length] = '\0';
    title[strcspn(title, "\r\n")] = '\0';
}

static void load_assets(void)
{
    if (assets.loaded)
        return;
    assets.loaded = true;
    load_title(assets.title, sizeof(assets.title));
    snprintf(assets.language, sizeof(assets.language), "%s", overlay_system_language());
#if defined(__SWITCH__) && defined(CARAFE_OVERLAY_HAS_CONFIG_MENU)
    CarafeConfig *config = malloc(sizeof(*config));
    if (config) {
        if (config_load(NULL, config) == RUNTIME_STATUS_OK) {
            if (config->title[0])
                snprintf(assets.title, sizeof(assets.title), "%s", config->title);
            if (config->language[0] && strcmp(config->language, "auto") != 0)
                snprintf(assets.language, sizeof(assets.language), "%s", config->language);
        }
        free(config);
    }
#endif
    RuntimeStatus cover = overlay_cover_load(NULL, &assets.cover);
    RuntimeStatus font = overlay_font_load(NULL, &assets.font);
    if (cover != RUNTIME_STATUS_OK && cover != RUNTIME_STATUS_NOT_FOUND && cover != RUNTIME_STATUS_NOT_SUPPORTED)
        fprintf(stderr, "carafe overlay: could not decode cover (%d)\n", cover);
    if (font != RUNTIME_STATUS_OK && font != RUNTIME_STATUS_NOT_FOUND && font != RUNTIME_STATUS_NOT_SUPPORTED)
        fprintf(stderr, "carafe overlay: could not load font (%d)\n", font);
}

static void unload_assets(void)
{
    overlay_cover_destroy(assets.cover);
    overlay_font_destroy(assets.font);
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

bool overlay_advance_loading(RuntimeContext *runtime, OverlayLoadingStep step)
{
    if (!runtime || step <= OVERLAY_LOADING_WINDOWS || step > OVERLAY_LOADING_COMPLETE || !lock_loading())
        return false;
    bool advanced = overlay_loading_step(runtime) < step;
    if (advanced) {
        atomic_store_explicit(&loading_step, (unsigned)step, memory_order_release);
        if (step == OVERLAY_LOADING_COMPLETE) {
            unload_assets();
            atomic_store_explicit(&loading_runtime, NULL, memory_order_release);
        }
    }
    unlock_loading();
    return advanced;
}

bool overlay_finish_loading(RuntimeContext *runtime)
{
    return overlay_advance_loading(runtime, OVERLAY_LOADING_COMPLETE);
}

RuntimeStatus overlay_render_runtime_loading(RuntimeContext *runtime, OverlaySurface *surface)
{
    if (!runtime || !surface)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    if (!lock_loading())
        return RUNTIME_STATUS_INTERNAL_ERROR;
    OverlayLoadingStep step = overlay_loading_step(runtime);
    RuntimeStatus status = RUNTIME_STATUS_NOT_FOUND;
    if (step != OVERLAY_LOADING_COMPLETE) {
        load_assets();
        status = overlay_render_loading_step(surface, step, assets.title, assets.language,
                                             overlay_cover_surface(assets.cover), assets.font);
    }
    unlock_loading();
    return status;
}
