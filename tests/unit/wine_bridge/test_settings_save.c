#ifdef NDEBUG
#undef NDEBUG
#endif

#include "switch_abi/display_settings_abi.h"
#include "config.h"
#include "file_system_internal.h"
#include "overlay.h"
#include "settings_chord.h"
#include "windowing.h"

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <switch.h>
#include <switch/arm/counter.h>
#include <switch/services/hid.h>
#include <unistd.h>

struct FsFileSystem {
    bool mounted;
};

static FsFileSystem save_device = {.mounted = true};
static unsigned base_loads, commits, renders, presents;
static int configured_rate;
static uint64_t now;
static HidTouchScreenState touch;
static _Thread_local void *staging_destination;
static _Thread_local bool pause_render;
static pthread_barrier_t in_copy, in_save;
static atomic_bool pause_save;

Result svcGetInfo(uint64_t *id, int type, int handle, uint64_t argument)
{
    (void)id;
    (void)type;
    (void)handle;
    (void)argument;
    abort();
}

Result fsCreateSaveDataFileSystem(const FsSaveDataAttribute *attribute, const FsSaveDataCreationInfo *creation,
                                 const FsSaveDataMetaInfo *metadata)
{
    (void)attribute;
    (void)creation;
    (void)metadata;
    abort();
}

FsFileSystem *fsdevGetDeviceFileSystem(const char *name)
{
    assert(strcmp(name, "save") == 0 && save_device.mounted);
    return &save_device;
}

Result fsdevMountDeviceSaveData(const char *name, uint64_t program_id)
{
    (void)name;
    (void)program_id;
    abort();
}

int fsdevUnmountDevice(const char *name)
{
    (void)name;
    abort();
}

Result fsdevCommitDevice(const char *name)
{
    assert(strcmp(name, "save") == 0);
    ++commits;
    return 0;
}

RuntimeStatus file_system_run_title_save_action(FileSystemSaveCommit action, void *context)
{
    return action(context);
}

RuntimeStatus config_load_title_base(const char *path, CarafeConfig *base)
{
    assert(!path);
    ++base_loads;
    return config_defaults(base);
}

bool config_volatile_title_root(char *root, size_t capacity)
{
    (void)root;
    (void)capacity;
    return false;
}

uint64_t armGetSystemTick(void)
{
    return now;
}

uint64_t armTicksToNs(uint64_t tick)
{
    return tick;
}

size_t hidGetTouchScreenStates(HidTouchScreenState *states, size_t count)
{
    assert(count == 1);
    *states = touch;
    return 1;
}

uint32_t wine_bridge_display_elapsed_seconds(void)
{
    return 0;
}

void wine_nx_graphics_configure(int frame_limit, int vsync)
{
    (void)vsync;
    configured_rate = frame_limit;
}

void wine_nx_upscaling_configure(int mode, float sharpness)
{
    (void)mode;
    (void)sharpness;
}

void wine_nx_fb_present(void)
{
    ++presents;
}

RuntimeStatus wine_bridge_display_restart(RuntimeContext *runtime)
{
    (void)runtime;
    abort();
}

RuntimeStatus wine_bridge_display_trial_restart(RuntimeContext *runtime)
{
    (void)runtime;
    abort();
}

uint32_t wine_bridge_display_settings_copy(const GraphicsFramebuffer *frame, bool rgba);

int __real_rename(const char *from, const char *to);
static void synchronize(pthread_barrier_t *barrier)
{
    int result = pthread_barrier_wait(barrier);
    assert(!result || result == PTHREAD_BARRIER_SERIAL_THREAD);
}

int __wrap_rename(const char *from, const char *to)
{
    if (!strcmp(to, CARAFE_CONFIG_SAVE_OVERRIDE_PATH) && atomic_exchange(&pause_save, false)) {
        synchronize(&in_save);
        synchronize(&in_save);
    }
    return __real_rename(from, to);
}

void *test_settings_memcpy(void *destination, const void *source, size_t size)
{
    if (staging_destination && destination == staging_destination) {
        staging_destination = NULL;
        synchronize(&in_copy);
        synchronize(&in_copy);
    }
    return memcpy(destination, source, size);
}

RuntimeStatus __real_overlay_settings_menu_render(const OverlaySettingsMenu *, OverlayFont *, OverlaySurface *);
RuntimeStatus __wrap_overlay_settings_menu_render(const OverlaySettingsMenu *menu, OverlayFont *font,
                                                 OverlaySurface *surface)
{
    if (pause_render) {
        pause_render = false;
        synchronize(&in_copy);
        synchronize(&in_copy);
    }
    ++renders;
    return __real_overlay_settings_menu_render(menu, font, surface);
}

#define LABELS(text) "\t" text "\t" text "\t" text "\t" text "\t" text "\t" text "\t" text "\t" text \
    "\t" text "\t" text "\t" text "\t" text "\t" text "\t" text "\t" text
static const char catalog[] =
    "carafe-menu\t2\nlanguages\tru\ten\tzh-Hans\tja\tko\tzh-Hant\tfr\tfr-CA\tde\tit\tes\tes-419\tnl\tpt\tpt-BR\n"
    "section\tgraphics" LABELS("Graphics") "\n"
    "setting\tframe-limit\tprogram\tframe-limit\tnow\t0\t-\t-" LABELS("Frame limit") LABELS("Frame limit.") "\n"
    "value\t-" LABELS("Off") "\n"
    "value\t30" LABELS("30") "\n";

static void sample_pad(RuntimeContext *runtime, uint64_t buttons, int16_t stick_x)
{
    now += 10000000;
    const WindowingDisplaySample sample = {
        .pad = {.buttons = buttons, .connected = true, .left_x = stick_x},
        .now_ns = now,
    };
    assert(windowing_submit_display_sample(runtime, &sample) == RUNTIME_STATUS_OK);
}

static void *capture_during_render_and_copy(void *context)
{
    for (unsigned phase = 0; phase < 2; ++phase) {
        synchronize(&in_copy);
        sample_pad(context, 0, 0);
        wine_bridge_display_settings_record_frame();
        synchronize(&in_copy);
    }
    return NULL;
}

void test_settings_save(RuntimeContext *runtime)
{
    const int cwd = open(".", O_RDONLY);
    char directory[] = "/tmp/carafe-settings-XXXXXX";
    assert(cwd >= 0 && mkdtemp(directory) && chdir(directory) == 0);
    assert(mkdir("romfs:", 0700) == 0 && mkdir("romfs:/carafe", 0700) == 0 && mkdir("save:", 0700) == 0);
    FILE *file = fopen("romfs:/carafe/menu.txt", "wb");
    assert(file && fwrite(catalog, 1, sizeof(catalog) - 1, file) == sizeof(catalog) - 1 && fclose(file) == 0);
    CarafeConfig *settings = malloc(sizeof(*settings));
    assert(settings && config_defaults(settings) == RUNTIME_STATUS_OK);
    settings->graphics.hud = CARAFE_CONFIG_HUD_FPS;
    assert(overlay_finish_loading(runtime));
    assert(wine_bridge_display_settings_start(runtime, settings) == RUNTIME_STATUS_OK && base_loads == 1);
    sample_pad(runtime, SETTINGS_MENU_CHORD, 0);
    wine_bridge_display_settings_poll(runtime);
    sample_pad(runtime, 0, 0);
    uint32_t generation = wine_bridge_display_settings_generation();
    assert(wine_bridge_display_settings_menu_visible() && generation != 0);
    enum { WIDTH = 319, HEIGHT = 180, STRIDE = WIDTH + 2 };
    uint32_t *pixels = calloc(STRIDE * HEIGHT, sizeof(*pixels));
    uint32_t *bgra_pixels = calloc(STRIDE * HEIGHT, sizeof(*bgra_pixels));
    assert(pixels && bgra_pixels);
    GraphicsFramebuffer frame = {pixels, WIDTH, HEIGHT, STRIDE};
    GraphicsFramebuffer bgra = {bgra_pixels, WIDTH, HEIGHT, STRIDE};
    pthread_t capture;
    assert(pthread_barrier_init(&in_copy, NULL, 2) == 0);
    assert(pthread_create(&capture, NULL, capture_during_render_and_copy, runtime) == 0);
    staging_destination = pixels;
    pause_render = true;
    assert(wine_bridge_display_settings_copy(&frame, true) == generation && renders == 1);
    assert(!staging_destination && pthread_join(capture, NULL) == 0 && pthread_barrier_destroy(&in_copy) == 0);
    assert(wine_bridge_display_settings_copy(&bgra, false) == generation && renders == 1);
    for (size_t y = 0; y < HEIGHT; ++y) {
        for (size_t x = 0; x < WIDTH; ++x) {
            size_t offset = y * STRIDE + x;
            uint32_t rgba = pixels[offset];
            assert(bgra_pixels[offset] == ((rgba & 0xff00ff00u) | ((rgba & 255u) << 16) | ((rgba >> 16) & 255u)));
        }
        for (size_t x = WIDTH; x < STRIDE; ++x)
            assert(!pixels[y * STRIDE + x] && !bgra_pixels[y * STRIDE + x]);
    }
    unsigned open_presents = presents;
    sample_pad(runtime, WINDOWING_SWITCH_PLUS, 1);
    wine_bridge_display_settings_poll(runtime);
    sample_pad(runtime, WINDOWING_SWITCH_PLUS, -1);
    wine_bridge_display_settings_poll(runtime);
    touch = (HidTouchScreenState){.count = 1, .touches = {{0, 0}}};
    sample_pad(runtime, 0, 1);
    wine_bridge_display_settings_poll(runtime);
    touch.count = 0;
    assert(wine_bridge_display_settings_generation() == generation && presents == open_presents);
    sample_pad(runtime, WINDOWING_SWITCH_RIGHT, 0);
    assert(renders == 1 && presents == open_presents);
    FileSystemState *state = file_system_lock_state(runtime);
    struct stat saved_info;
    assert(state && file_system_cached_stat(state, CARAFE_CONFIG_SAVE_OVERRIDE_PATH, &saved_info) == -1 &&
           errno == ENOENT);
    file_system_unlock_state();
    assert(pthread_barrier_init(&in_save, NULL, 2) == 0);
    atomic_store(&pause_save, true);
    wine_bridge_display_settings_poll(runtime);
    synchronize(&in_save);
    assert(wine_bridge_display_settings_generation() != generation);
    generation = wine_bridge_display_settings_generation();
    assert(wine_bridge_display_settings_copy(&frame, true) == generation && renders == 2);
    assert(base_loads == 1 && commits == 0 && configured_rate == 30);
    synchronize(&in_save);
    wine_bridge_display_settings_stop(runtime);
    assert(pthread_barrier_destroy(&in_save) == 0);
    file = fopen(CARAFE_CONFIG_SAVE_OVERRIDE_PATH, "rb");
    assert(file);
    char json[512];
    size_t size = fread(json, 1, sizeof(json), file);
    assert(size > 0 && size < sizeof(json) && ferror(file) == 0 && fclose(file) == 0);
    assert(config_apply_override(settings, json, size) == RUNTIME_STATUS_OK && settings->graphics.frame_rate_limit == 30);
    state = file_system_lock_state(runtime);
    assert(state && state->save_dirty && state->save_dirty_bytes == size);
    assert(file_system_cached_stat(state, CARAFE_CONFIG_SAVE_OVERRIDE_PATH, &saved_info) == 0 &&
           saved_info.st_size >= 0 && (uint64_t)saved_info.st_size == size);
    file_system_unlock_state();
    assert(file_system_commit_save_quiesced(runtime) == FILE_SYSTEM_SUCCESS);
    free(pixels);
    free(bgra_pixels);
    free(settings);
    assert(unlink(CARAFE_CONFIG_SAVE_OVERRIDE_PATH) == 0 && unlink("romfs:/carafe/menu.txt") == 0);
    assert(rmdir("romfs:/carafe") == 0 && rmdir("romfs:") == 0 && rmdir("save:") == 0);
    assert(fchdir(cwd) == 0 && close(cwd) == 0 && rmdir(directory) == 0);
}
