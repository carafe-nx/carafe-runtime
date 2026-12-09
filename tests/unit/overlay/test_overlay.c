#if !defined(_WIN32)
#define _POSIX_C_SOURCE 200809L
#endif

#ifdef NDEBUG
#undef NDEBUG
#endif

#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <time.h>
#endif

#include "overlay.h"
#include "overlay_loading.h"

void test_loading_picture(void);
int render_loading_preview(int argc, char **argv);
#include "runtime.h"

#ifdef CARAFE_OVERLAY_HAS_CONFIG_MENU
#include "config.h"
#include "registry.h"
#endif

struct GuestProcess {
    int unused;
};

enum {
    TEST_FILE_CAPACITY = 64,
    TEST_READ_CHUNK = 3,
    TEST_LAYER_COUNT = 3,
    TEST_FILE_COUNT = 2,
    TEST_PIXEL_BYTES = 4,
    TEST_SURFACE_WIDTH = 96,
    TEST_SURFACE_HEIGHT = 64,
    TEST_PADDING = 7,
    TEST_STRIDE = TEST_SURFACE_WIDTH * TEST_PIXEL_BYTES + TEST_PADDING,
    TEST_GUARD = 0xa5,
};

static const char settings_path[] = "games/settings.ini";
static const char new_file_path[] = "games/new.ini";

static OverlaySurface make_test_surface(uint8_t *buffer);
static void assert_guards(const uint8_t *buffer);

typedef struct TestEntry {
    bool present;
    OverlayEntryKind kind;
    size_t size;
    uint8_t bytes[TEST_FILE_CAPACITY];
} TestEntry;

typedef struct TestStorage {
    TestEntry layers[TEST_LAYER_COUNT][TEST_FILE_COUNT];
    TestEntry durable_saves[TEST_FILE_COUNT];
    TestEntry candidate;
    TestEntry previous_save;
    size_t candidate_slot;
    bool candidate_open;
    bool fail_lookup;
    bool fail_copy;
    bool fail_write;
    bool fail_publish;
    bool fail_flush;
    unsigned publish_attempts;
    unsigned discards;
    unsigned flush_attempts;
} TestStorage;

static size_t test_file_slot(const char *path)
{
    if (strcmp(path, settings_path) == 0) {
        return 0;
    }
    if (strcmp(path, new_file_path) == 0) {
        return 1;
    }
    return TEST_FILE_COUNT;
}

static TestEntry *storage_entry(TestStorage *storage, OverlayLayer layer, const char *path)
{
    size_t slot = test_file_slot(path);
    return slot < TEST_FILE_COUNT ? &storage->layers[layer][slot] : NULL;
}

static void put_entry(TestStorage *storage, OverlayLayer layer, const char *path, const char *text)
{
    TestEntry *entry = storage_entry(storage, layer, path);
    assert(entry != NULL && strlen(text) <= TEST_FILE_CAPACITY);
    *entry = (TestEntry){.present = true, .kind = OVERLAY_ENTRY_FILE, .size = strlen(text)};
    memcpy(entry->bytes, text, entry->size);
}

static RuntimeStatus lookup_test_entry(void *state, OverlayLayer layer, const char *path, OverlayEntryKind *out_kind)
{
    TestStorage *storage = state;
    TestEntry *entry = storage_entry(storage, layer, path);
    if (layer == OVERLAY_LAYER_SAVES && storage->fail_lookup) {
        return RUNTIME_STATUS_IO_ERROR;
    }
    if (!entry || !entry->present) {
        return RUNTIME_STATUS_NOT_FOUND;
    }
    *out_kind = entry->kind;
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus read_test_entry(void *state, OverlayLayer layer, const char *path, uint64_t offset,
                                     void *buffer, size_t capacity, size_t *out_read)
{
    TestStorage *storage = state;
    TestEntry *entry = storage_entry(storage, layer, path);
    if (!entry || !entry->present || entry->kind != OVERLAY_ENTRY_FILE) {
        return RUNTIME_STATUS_NOT_FOUND;
    }
    if (storage->fail_copy && storage->candidate_open && offset > 0) {
        return RUNTIME_STATUS_IO_ERROR;
    }
    *out_read = 0;
    if (offset >= entry->size) {
        return RUNTIME_STATUS_OK;
    }
    size_t available = entry->size - (size_t)offset;
    size_t count = capacity < available ? capacity : available;
    if (storage->candidate_open && count > TEST_READ_CHUNK) {
        count = TEST_READ_CHUNK;
    }
    memcpy(buffer, entry->bytes + (size_t)offset, count);
    *out_read = count;
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus begin_test_save(void *state, const char *path, OverlayEntryKind kind, void **out_candidate)
{
    TestStorage *storage = state;
    size_t slot = test_file_slot(path);
    if (slot == TEST_FILE_COUNT) {
        return RUNTIME_STATUS_NOT_FOUND;
    }
    assert(!storage->candidate_open);
    storage->candidate = (TestEntry){.present = true, .kind = kind};
    storage->candidate_slot = slot;
    storage->previous_save = storage->layers[OVERLAY_LAYER_SAVES][slot];
    storage->candidate_open = true;
    *out_candidate = &storage->candidate;
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus write_test_save(void *state, void *candidate, uint64_t offset, const void *data, size_t size)
{
    TestStorage *storage = state;
    TestEntry *entry = candidate;
    assert(storage->candidate_open && entry == &storage->candidate && entry->kind == OVERLAY_ENTRY_FILE);
    if (storage->fail_write || offset > TEST_FILE_CAPACITY || size > TEST_FILE_CAPACITY - (size_t)offset) {
        return RUNTIME_STATUS_IO_ERROR;
    }
    assert(size > 0);
    memcpy(entry->bytes + (size_t)offset, data, size);
    size_t end = (size_t)offset + size;
    if (end > entry->size) {
        entry->size = end;
    }
    return RUNTIME_STATUS_OK;
}

static void assert_live_save_unchanged(const TestStorage *storage)
{
    const TestEntry *entry = &storage->layers[OVERLAY_LAYER_SAVES][storage->candidate_slot];
    const TestEntry *previous = &storage->previous_save;
    assert(entry->present == previous->present && entry->kind == previous->kind && entry->size == previous->size);
    assert(memcmp(entry->bytes, previous->bytes, entry->size) == 0);
}

static RuntimeStatus publish_test_save(void *state, void *candidate)
{
    TestStorage *storage = state;
    assert(storage->candidate_open && candidate == &storage->candidate);
    assert_live_save_unchanged(storage);
    ++storage->publish_attempts;
    if (storage->fail_publish) {
        return RUNTIME_STATUS_IO_ERROR;
    }
    storage->layers[OVERLAY_LAYER_SAVES][storage->candidate_slot] = storage->candidate;
    storage->candidate_open = false;
    return RUNTIME_STATUS_OK;
}

static void discard_test_save(void *state, void *candidate)
{
    TestStorage *storage = state;
    assert(storage->candidate_open && candidate == &storage->candidate);
    assert_live_save_unchanged(storage);
    storage->candidate_open = false;
    ++storage->discards;
}

static RuntimeStatus flush_test_saves(void *state)
{
    TestStorage *storage = state;
    ++storage->flush_attempts;
    if (storage->fail_flush) {
        return RUNTIME_STATUS_IO_ERROR;
    }
    memcpy(storage->durable_saves, storage->layers[OVERLAY_LAYER_SAVES], sizeof(storage->durable_saves));
    return RUNTIME_STATUS_OK;
}

static Overlay *create_overlay(RuntimeContext *runtime, TestStorage *storage)
{
    OverlayStorageOps operations = {
        .lookup = lookup_test_entry,
        .read = read_test_entry,
        .begin_save = begin_test_save,
        .write_save = write_test_save,
        .publish_save = publish_test_save,
        .discard_save = discard_test_save,
        .flush_saves = flush_test_saves,
    };
    Overlay *overlay;
    assert(overlay_create(runtime, &operations, storage, &overlay) == RUNTIME_STATUS_OK);
    return overlay;
}

static void assert_file_contents(Overlay *overlay, const char *path, const void *expected, size_t size)
{
    uint8_t buffer[TEST_FILE_CAPACITY];
    size_t read_size;
    assert(overlay_read(overlay, path, 0, buffer, sizeof(buffer), &read_size) == RUNTIME_STATUS_OK);
    assert(read_size == size && memcmp(buffer, expected, size) == 0);
}

static void test_normalization(void)
{
    char normalized[OVERLAY_PATH_CAPACITY];
    assert(overlay_normalize_path("\\games///.\\Temp/../settings.ini", normalized, sizeof(normalized)) ==
           RUNTIME_STATUS_OK);
    assert(strcmp(normalized, settings_path) == 0);
    assert(overlay_normalize_path("Folder/../Case", normalized, 5) == RUNTIME_STATUS_OK);
    assert(strcmp(normalized, "Case") == 0);
    assert(overlay_normalize_path("test", normalized, 4) == RUNTIME_STATUS_LIMIT_REACHED);
    assert(overlay_normalize_path("./games/../../escape", normalized, sizeof(normalized)) ==
           RUNTIME_STATUS_INVALID_ARGUMENT);
    assert(overlay_normalize_path("sdmc:/escape", normalized, sizeof(normalized)) == RUNTIME_STATUS_INVALID_ARGUMENT);
    assert(overlay_normalize_path("bad\tname", normalized, sizeof(normalized)) == RUNTIME_STATUS_INVALID_ARGUMENT);
    assert(overlay_normalize_path("games/..", normalized, sizeof(normalized)) == RUNTIME_STATUS_INVALID_ARGUMENT);
}

static void test_layer_precedence(void)
{
    TestStorage storage = {0};
    Overlay *overlay = create_overlay(NULL, &storage);
    OverlayLayer layer;
    assert(overlay_resolve(overlay, settings_path, &layer) == RUNTIME_STATUS_NOT_FOUND);
    put_entry(&storage, OVERLAY_LAYER_ROMFS, settings_path, "rom");
    assert(overlay_resolve(overlay, settings_path, &layer) == RUNTIME_STATUS_OK && layer == OVERLAY_LAYER_ROMFS);
    put_entry(&storage, OVERLAY_LAYER_SDMC, settings_path, "sd");
    assert(overlay_resolve(overlay, settings_path, &layer) == RUNTIME_STATUS_OK && layer == OVERLAY_LAYER_SDMC);
    put_entry(&storage, OVERLAY_LAYER_SAVES, settings_path, "save");
    assert(overlay_resolve(overlay, "/games/./settings.ini", &layer) == RUNTIME_STATUS_OK &&
           layer == OVERLAY_LAYER_SAVES);
    assert_file_contents(overlay, settings_path, "save", 4);
    storage.fail_lookup = true;
    assert(overlay_resolve(overlay, settings_path, &layer) == RUNTIME_STATUS_IO_ERROR);
    assert(overlay_destroy(overlay) == RUNTIME_STATUS_OK);
    assert(storage.flush_attempts == 0);
}

static void test_persistent_whiteout(void)
{
    TestStorage storage = {0};
    put_entry(&storage, OVERLAY_LAYER_ROMFS, settings_path, "rom");
    put_entry(&storage, OVERLAY_LAYER_ROMFS, new_file_path, "rom only");
    put_entry(&storage, OVERLAY_LAYER_SDMC, settings_path, "sd");
    put_entry(&storage, OVERLAY_LAYER_SAVES, settings_path, "save");
    Overlay *overlay = create_overlay(NULL, &storage);
    storage.fail_publish = true;
    assert(overlay_delete(overlay, settings_path) == RUNTIME_STATUS_IO_ERROR);
    assert_file_contents(overlay, settings_path, "save", 4);
    storage.fail_publish = false;
    assert(overlay_delete(overlay, settings_path) == RUNTIME_STATUS_OK);
    assert(overlay_delete(overlay, settings_path) == RUNTIME_STATUS_NOT_FOUND);
    assert(overlay_delete(overlay, new_file_path) == RUNTIME_STATUS_OK);
    assert(overlay_destroy(overlay) == RUNTIME_STATUS_OK);
    memcpy(storage.layers[OVERLAY_LAYER_SAVES], storage.durable_saves, sizeof(storage.durable_saves));
    overlay = create_overlay(NULL, &storage);
    OverlayLayer layer;
    assert(overlay_resolve(overlay, "games\\settings.ini", &layer) == RUNTIME_STATUS_NOT_FOUND);
    assert(overlay_resolve(overlay, new_file_path, &layer) == RUNTIME_STATUS_NOT_FOUND);
    const uint8_t expected[] = {0, 0, 'x'};
    assert(overlay_write(overlay, settings_path, 2, "x", 1) == RUNTIME_STATUS_OK);
    assert_file_contents(overlay, settings_path, expected, sizeof(expected));
    assert(overlay_destroy(overlay) == RUNTIME_STATUS_OK);
}

static void test_copy_on_write(void)
{
    TestStorage storage = {0};
    put_entry(&storage, OVERLAY_LAYER_ROMFS, settings_path, "from romfs");
    put_entry(&storage, OVERLAY_LAYER_SDMC, settings_path, "from sdmc");
    Overlay *overlay = create_overlay(NULL, &storage);
    assert(overlay_write(overlay, settings_path, 5, "SAVE", 4) == RUNTIME_STATUS_OK);
    assert_file_contents(overlay, settings_path, "from SAVE", 9);
    assert(overlay_write(overlay, settings_path, 1, "X", 1) == RUNTIME_STATUS_OK);
    assert_file_contents(overlay, settings_path, "fXom SAVE", 9);
    assert(memcmp(storage.layers[OVERLAY_LAYER_SDMC][0].bytes, "from sdmc", 9) == 0);
    assert(memcmp(storage.layers[OVERLAY_LAYER_ROMFS][0].bytes, "from romfs", 10) == 0);
    assert(overlay_write(overlay, new_file_path, 0, NULL, 0) == RUNTIME_STATUS_OK);
    assert_file_contents(overlay, new_file_path, "", 0);
    assert(overlay_replace(overlay, settings_path, "new", 3) == RUNTIME_STATUS_OK);
    assert_file_contents(overlay, settings_path, "new", 3);
    assert(overlay_destroy(overlay) == RUNTIME_STATUS_OK);
}

static void test_atomic_save_and_flush(void)
{
    TestStorage storage = {0};
    put_entry(&storage, OVERLAY_LAYER_SAVES, settings_path, "original");
    Overlay *overlay = create_overlay(NULL, &storage);
    storage.fail_copy = true;
    assert(overlay_write(overlay, settings_path, 0, "changed", 7) == RUNTIME_STATUS_IO_ERROR);
    storage.fail_copy = false;
    storage.fail_write = true;
    assert(overlay_replace(overlay, settings_path, "replacement", 11) == RUNTIME_STATUS_IO_ERROR);
    storage.fail_write = false;
    assert(storage.publish_attempts == 0 && storage.discards == 2);
    storage.fail_publish = true;
    assert(overlay_replace(overlay, settings_path, "replacement", 11) == RUNTIME_STATUS_IO_ERROR);
    storage.fail_publish = false;
    assert(storage.publish_attempts == 1 && storage.discards == 3 && !storage.candidate_open);
    assert_file_contents(overlay, settings_path, "original", 8);
    assert(overlay_flush(overlay) == RUNTIME_STATUS_OK && storage.flush_attempts == 0);
    assert(overlay_replace(overlay, settings_path, "replacement", 11) == RUNTIME_STATUS_OK);
    assert_file_contents(overlay, settings_path, "replacement", 11);
    assert(!storage.durable_saves[0].present);
    storage.fail_flush = true;
    assert(overlay_destroy(overlay) == RUNTIME_STATUS_IO_ERROR);
    assert(!storage.durable_saves[0].present && storage.flush_attempts == 1);
    storage.fail_flush = false;
    assert(overlay_flush(overlay) == RUNTIME_STATUS_OK && storage.flush_attempts == 2);
    assert(storage.durable_saves[0].size == 11);
    assert(memcmp(storage.durable_saves[0].bytes, "replacement", 11) == 0);
    assert(overlay_destroy(overlay) == RUNTIME_STATUS_OK && storage.flush_attempts == 2);
}

static void test_shutdown_flush(void)
{
    static const RuntimeModule file_system = {.name = "file_system"};
    static const RuntimeModule graphics = {.name = "graphics"};
    TestStorage attached = {0}, standalone = {0};
    RuntimeContext *runtime;
    assert(runtime_create(&runtime) == RUNTIME_STATUS_OK);
    assert(runtime_register_module(runtime, &file_system) == RUNTIME_STATUS_OK);
    assert(runtime_register_module(runtime, &graphics) == RUNTIME_STATUS_OK);
#ifdef CARAFE_OVERLAY_HAS_CONFIG_MENU
    static const RuntimeModule logging = {.name = "logging"};
    static const RuntimeModule synchronization = {.name = "synchronization"};
    static const RuntimeModule processes = {.name = "processes"};
    assert(runtime_register_module(runtime, &logging) == RUNTIME_STATUS_OK);
    assert(runtime_register_module(runtime, &synchronization) == RUNTIME_STATUS_OK);
    assert(runtime_register_module(runtime, &processes) == RUNTIME_STATUS_OK);
#if !defined(__ELF__)
    assert(runtime_register_module(runtime, &carafe_config_module) == RUNTIME_STATUS_OK);
    assert(runtime_register_module(runtime, &registry_module) == RUNTIME_STATUS_OK);
#endif
#endif
#if defined(__ELF__)
    assert(runtime_discover_modules(runtime) == RUNTIME_STATUS_OK);
    assert(runtime_register_module(runtime, &overlay_module) == RUNTIME_STATUS_ALREADY_EXISTS);
#else
    assert(runtime_register_module(runtime, &overlay_module) == RUNTIME_STATUS_OK);
#endif
    assert(runtime_initialize(runtime) == RUNTIME_STATUS_OK);
    assert(overlay_loading_active(runtime));
    assert(overlay_loading_step(runtime) == OVERLAY_LOADING_WINDOWS);
    uint64_t generation = overlay_loading_generation(runtime);
    assert(generation != 0);
    assert(overlay_loading_set_bytes_read(runtime, 5u * 1024u * 1024u) == RUNTIME_STATUS_OK);
    assert(overlay_loading_generation(runtime) > generation);
    generation = overlay_loading_generation(runtime);
    assert(overlay_loading_set_menu_available(runtime, true) == RUNTIME_STATUS_OK);
    assert(overlay_loading_generation(runtime) > generation);
    GuestProcess process = {0};
    assert(runtime_notify_process_created(runtime, &process) == RUNTIME_STATUS_OK);
    assert(overlay_loading_step(runtime) == OVERLAY_LOADING_GAME);
    assert(!overlay_advance_loading(runtime, OVERLAY_LOADING_GAME));
    assert(!overlay_advance_loading(runtime, OVERLAY_LOADING_WINDOWS));
    uint64_t game_generation = overlay_loading_generation(runtime);
    uint8_t picture_buffer[TEST_SURFACE_HEIGHT * TEST_STRIDE + TEST_PADDING];
    OverlaySurface loading_picture = make_test_surface(picture_buffer);
    uint64_t picture_generation = 0;
    assert(overlay_copy_loading_picture(runtime, &loading_picture, true, &picture_generation) == RUNTIME_STATUS_OK);
    assert(picture_generation >= game_generation);
    assert(loading_picture.pixels[3] == 255);
    assert_guards(picture_buffer);
    assert(overlay_loading_step(runtime) == OVERLAY_LOADING_GAME);

    assert(overlay_advance_loading(runtime, OVERLAY_LOADING_FIRST_PICTURE));
    game_generation = picture_generation;
    assert(overlay_copy_loading_picture(runtime, &loading_picture, false, &picture_generation) == RUNTIME_STATUS_OK);
    assert(picture_generation > game_generation);
    assert_guards(picture_buffer);

    assert(overlay_copy_loading_picture(runtime, &loading_picture, false, &picture_generation) == RUNTIME_STATUS_OK);
    assert(!overlay_finish_loading(NULL));
    for (unsigned frame = 1; frame < 5; ++frame) {
        assert(!overlay_loading_vulkan_frame_presented(runtime));
        assert(overlay_loading_active(runtime));
        assert(overlay_loading_step(runtime) == OVERLAY_LOADING_FIRST_PICTURE);
    }
    assert(overlay_loading_vulkan_frame_presented(runtime));
    assert(overlay_loading_step(runtime) == OVERLAY_LOADING_COMPLETE);
    assert(!overlay_loading_vulkan_frame_presented(runtime));
    assert(!overlay_loading_active(runtime) && !overlay_finish_loading(runtime));

    assert(overlay_open_loading(runtime) == RUNTIME_STATUS_OK);
    assert(!overlay_loading_vulkan_frame_presented(runtime));
    assert(overlay_loading_active(runtime));
    assert(overlay_loading_step(runtime) == OVERLAY_LOADING_FIRST_PICTURE);
#ifdef _WIN32
    Sleep(520);
#else
    struct timespec delay = {0, 520 * 1000000L};
    assert(nanosleep(&delay, NULL) == 0);
#endif
    assert(overlay_loading_vulkan_frame_presented(runtime));
    assert(overlay_loading_step(runtime) == OVERLAY_LOADING_COMPLETE);
    assert(overlay_copy_loading_picture(runtime, &loading_picture, false, &picture_generation) ==
           RUNTIME_STATUS_NOT_FOUND);
    assert(overlay_loading_generation(runtime) == 0);
    assert(overlay_loading_set_bytes_read(runtime, 1) == RUNTIME_STATUS_NOT_FOUND);
    assert(overlay_loading_set_menu_available(runtime, false) == RUNTIME_STATUS_NOT_FOUND);
    Overlay *attached_overlay = create_overlay(runtime, &attached);
    Overlay *standalone_overlay = create_overlay(NULL, &standalone);
    assert(overlay_replace(attached_overlay, settings_path, "save", 4) == RUNTIME_STATUS_OK);
    assert(overlay_replace(standalone_overlay, settings_path, "other", 5) == RUNTIME_STATUS_OK);
    assert(runtime_destroy(runtime) == RUNTIME_STATUS_OK);
    assert(attached.flush_attempts == 1 && attached.durable_saves[0].size == 4);
    assert(standalone.flush_attempts == 0);
    assert(overlay_destroy(attached_overlay) == RUNTIME_STATUS_OK && attached.flush_attempts == 1);
    assert(overlay_destroy(standalone_overlay) == RUNTIME_STATUS_OK && standalone.flush_attempts == 1);
}

static const uint8_t *pixel_at(const OverlaySurface *surface, int32_t x, int32_t y)
{
    return surface->pixels + (size_t)y * surface->stride + (size_t)x * TEST_PIXEL_BYTES;
}

static void assert_guards(const uint8_t *buffer)
{
    for (size_t index = 0; index < TEST_PADDING; ++index) {
        assert(buffer[index] == TEST_GUARD);
    }
    for (size_t row = 0; row < TEST_SURFACE_HEIGHT; ++row) {
        const uint8_t *padding = buffer + (row + 1) * TEST_STRIDE;
        for (size_t index = 0; index < TEST_PADDING; ++index) {
            assert(padding[index] == TEST_GUARD);
        }
    }
}

static OverlaySurface make_test_surface(uint8_t *buffer)
{
    memset(buffer, TEST_GUARD, TEST_SURFACE_HEIGHT * TEST_STRIDE + TEST_PADDING);
    return (OverlaySurface){buffer + TEST_PADDING, TEST_SURFACE_WIDTH, TEST_SURFACE_HEIGHT,
                            TEST_STRIDE, TEST_SURFACE_HEIGHT * TEST_STRIDE - TEST_PADDING};
}

static void test_surface_clipping(void)
{
    uint8_t buffer[TEST_SURFACE_HEIGHT * TEST_STRIDE + TEST_PADDING];
    OverlaySurface surface = make_test_surface(buffer);
    const OverlayColor color = {10, 20, 30, 255};
    const uint8_t painted[] = {10, 20, 30, 255};
    assert(overlay_surface_fill_rect(&surface, (OverlayRect){-3, -2, 5, 3}, color) == RUNTIME_STATUS_OK);
    assert(memcmp(pixel_at(&surface, 0, 0), painted, sizeof(painted)) == 0);
    assert(memcmp(pixel_at(&surface, 1, 0), painted, sizeof(painted)) == 0);
    assert(*pixel_at(&surface, 2, 0) == TEST_GUARD && *pixel_at(&surface, 0, 1) == TEST_GUARD);
    assert(overlay_surface_fill_rect(&surface, (OverlayRect){INT32_MAX, INT32_MAX, 10, 10}, color) ==
           RUNTIME_STATUS_OK);
    assert(overlay_surface_draw_text(&surface, (OverlayRect){95, 63, 20, 20}, "XYZ", 2, color) ==
           RUNTIME_STATUS_OK);
    assert(memcmp(pixel_at(&surface, 95, 63), painted, sizeof(painted)) == 0);
    assert(*pixel_at(&surface, 94, 63) == TEST_GUARD);
    assert_guards(buffer);
    --surface.capacity;
    assert(overlay_render_error(&surface, "ERROR", "Test") == RUNTIME_STATUS_INVALID_ARGUMENT);
}

static void test_loading_screen(void)
{
    uint8_t buffer[TEST_SURFACE_HEIGHT * TEST_STRIDE + TEST_PADDING];
    OverlaySurface surface = make_test_surface(buffer);
    assert(overlay_render_loading(&surface, "Loading", "Starting Wine", 500) == RUNTIME_STATUS_OK);
    assert(*pixel_at(&surface, 0, 0) == 0);
    assert(*pixel_at(&surface, 5, 58) == 0);
    assert(*pixel_at(&surface, 90, 58) == 0);
    assert_guards(buffer);
}

static void test_error_screen(void)
{
    uint8_t buffer[TEST_SURFACE_HEIGHT * TEST_STRIDE + TEST_PADDING];
    OverlaySurface surface = make_test_surface(buffer);
    assert(overlay_render_error(&surface, "Error", "Missing library") == RUNTIME_STATUS_OK);
    assert(pixel_at(&surface, 0, surface.height - 1)[0] == 20);
    assert(pixel_at(&surface, 0, 0)[3] == 255);
    assert_guards(buffer);
}

static void test_menu_screen(void)
{
    uint8_t buffer[TEST_SURFACE_HEIGHT * TEST_STRIDE + TEST_PADDING];
    OverlaySurface surface = make_test_surface(buffer);
    const char *items[] = {"Resume", "Settings", "Exit"};
    assert(overlay_render_menu(&surface, "Menu", items, 3, 1) == RUNTIME_STATUS_OK);
    assert(*pixel_at(&surface, 5, 5) == 240);
    assert(*pixel_at(&surface, 5, 23) == 142);
    assert(pixel_at(&surface, 0, 0)[3] > TEST_GUARD && pixel_at(&surface, 0, 0)[3] < 255);
    assert_guards(buffer);
}

static void test_cover_blit_and_loading_steps(void)
{
    uint8_t buffer[TEST_SURFACE_HEIGHT * TEST_STRIDE + TEST_PADDING];
    OverlaySurface surface = make_test_surface(buffer);
    uint8_t pixels[] = {200, 1, 2, 255, 3, 204, 5, 255, 6, 7, 208, 255, 205, 206, 207, 0};
    OverlaySurface cover = {pixels, 2, 2, 8, sizeof(pixels)};
    assert(overlay_surface_blit(&surface, (OverlayRect){-1, -1, 4, 4}, &cover) == RUNTIME_STATUS_OK);
    assert(*pixel_at(&surface, 0, 0) == 200);
    assert(pixel_at(&surface, 2, 0)[1] == 204);
    assert(pixel_at(&surface, 0, 2)[2] == 208);
    assert(*pixel_at(&surface, 2, 2) == TEST_GUARD);
    assert(*pixel_at(&surface, 3, 0) == TEST_GUARD);
    assert(overlay_surface_blit(&surface, (OverlayRect){0, 0, 2, 2}, &surface) == RUNTIME_STATUS_INVALID_ARGUMENT);

    assert(overlay_render_loading_step(&surface, OVERLAY_LOADING_WINDOWS, "Game", "en", &cover, NULL) ==
           RUNTIME_STATUS_OK);
    assert(*pixel_at(&surface, 5, 9) == 200);
    assert(*pixel_at(&surface, 5, 58) == 0);
    assert(overlay_render_loading_step(&surface, OVERLAY_LOADING_GAME, "Game", "en", &cover, NULL) ==
           RUNTIME_STATUS_OK);
    assert(*pixel_at(&surface, 5, 58) == 0 && *pixel_at(&surface, 60, 58) == 0);
    assert(overlay_render_loading_step(&surface, OVERLAY_LOADING_FIRST_PICTURE, "Game", "en", &cover, NULL) ==
           RUNTIME_STATUS_OK);
    assert(*pixel_at(&surface, 60, 58) == 0 && *pixel_at(&surface, 90, 58) == 0);
    assert(overlay_render_loading_step(&surface, OVERLAY_LOADING_COMPLETE, "Game", "en", &cover, NULL) ==
           RUNTIME_STATUS_OK);
    assert(*pixel_at(&surface, 90, 58) == 0);
    assert_guards(buffer);
}

static void test_jpeg_loader(void)
{
    OverlayCover *cover = NULL;
    assert(overlay_cover_load("", &cover) == RUNTIME_STATUS_INVALID_ARGUMENT);
    RuntimeStatus missing = overlay_cover_load("missing-cover.jpg", &cover);
    assert((missing == RUNTIME_STATUS_NOT_FOUND || missing == RUNTIME_STATUS_NOT_SUPPORTED) && cover == NULL);
    const char *path = getenv("CARAFE_TEST_JPEG");
    if (!path)
        return;
    assert(overlay_cover_load(path, &cover) == RUNTIME_STATUS_OK && cover != NULL);
    const OverlaySurface *decoded = overlay_cover_surface(cover);
    assert(decoded->width > 0 && decoded->height > 0 && decoded->pixels[3] == 255);
    uint8_t buffer[TEST_SURFACE_HEIGHT * TEST_STRIDE + TEST_PADDING];
    OverlaySurface surface = make_test_surface(buffer);
    assert(overlay_render_loading_step(&surface, OVERLAY_LOADING_GAME, NULL, NULL, decoded, NULL) ==
           RUNTIME_STATUS_OK);
    assert(pixel_at(&surface, 5, 5)[3] == 255);
    assert_guards(buffer);
    overlay_cover_destroy(cover);
}

static void test_font_rendering(void)
{
    uint8_t buffer[TEST_SURFACE_HEIGHT * TEST_STRIDE + TEST_PADDING];
    OverlaySurface surface = make_test_surface(buffer);
    const OverlayColor white = {255, 255, 255, 255};
    OverlayRect text = {0, 0, 64, 32};
    assert(overlay_font_draw(NULL, &surface, text, "X\xff", 14, white) == RUNTIME_STATUS_OK);
    assert(*pixel_at(&surface, 0, 0) == 255);
    assert(*pixel_at(&surface, 64, 0) == TEST_GUARD);
    const char *path = getenv("CARAFE_TEST_FONT");
    if (!path) {
        assert_guards(buffer);
        return;
    }
    OverlayFont *font;
    assert(overlay_font_load(path, &font) == RUNTIME_STATUS_OK);
    surface = make_test_surface(buffer);
    assert(overlay_surface_fill_rect(&surface, text, (OverlayColor){0, 0, 0, 255}) == RUNTIME_STATUS_OK);
    assert(overlay_font_draw(font, &surface, text, "\xd0\x98\xe3\x82\xb2", 22, white) == RUNTIME_STATUS_OK);
    size_t grayscale = 0;
    for (int32_t row = 0; row < text.height; ++row) {
        for (int32_t column = 0; column < text.width; ++column) {
            uint8_t value = *pixel_at(&surface, column, row);
            grayscale += value > 0 && value < 255;
        }
    }
    assert(grayscale > 0);
    assert(*pixel_at(&surface, 64, 0) == TEST_GUARD);
    assert(overlay_render_hud(&surface, font, "60 FPS") == RUNTIME_STATUS_OK);
    assert_guards(buffer);
    overlay_font_destroy(font);
}

#ifdef CARAFE_OVERLAY_HAS_CONFIG_MENU
static OverlayMenuAction menu_command(OverlaySettingsMenu *menu, OverlayMenuCommand command)
{
    OverlayMenuAction action;
    assert(overlay_settings_menu_input(menu, command, &action) == RUNTIME_STATUS_OK);
    return action;
}

static void test_runtime_settings_menu(void)
{
    CarafeConfig config;
    assert(config_defaults(&config) == RUNTIME_STATUS_OK);
    OverlaySettingsMenu *menu;
    assert(overlay_settings_menu_create(&config, &menu) == RUNTIME_STATUS_OK);
    assert(menu_command(menu, OVERLAY_MENU_CONFIRM) == OVERLAY_MENU_APPLY);
    assert(menu_command(menu, OVERLAY_MENU_DOWN) == OVERLAY_MENU_CONTINUE);
    assert(menu_command(menu, OVERLAY_MENU_CONFIRM) == OVERLAY_MENU_DISCARD);
    assert(menu_command(menu, OVERLAY_MENU_DOWN) == OVERLAY_MENU_CONTINUE);
    assert(menu_command(menu, OVERLAY_MENU_PREVIOUS_VALUE) == OVERLAY_MENU_CONTINUE);
    assert(overlay_settings_menu_config(menu)->graphics.frame_rate_limit == 120);
    assert(menu_command(menu, OVERLAY_MENU_NEXT_VALUE) == OVERLAY_MENU_CONTINUE);
    assert(overlay_settings_menu_config(menu)->graphics.frame_rate_limit == 0);
    assert(menu_command(menu, OVERLAY_MENU_NEXT_VALUE) == OVERLAY_MENU_CONTINUE);
    assert(overlay_settings_menu_config(menu)->graphics.frame_rate_limit == 30);
    assert(menu_command(menu, OVERLAY_MENU_DOWN) == OVERLAY_MENU_CONTINUE);
    assert(menu_command(menu, OVERLAY_MENU_CONFIRM) == OVERLAY_MENU_CONTINUE);
    assert(!overlay_settings_menu_config(menu)->graphics.vsync && config.graphics.vsync);

    uint8_t buffer[TEST_SURFACE_HEIGHT * TEST_STRIDE + TEST_PADDING];
    OverlaySurface surface = make_test_surface(buffer);
    const char *path = getenv("CARAFE_TEST_FONT");
    OverlayFont *font = NULL;
    if (path)
        assert(overlay_font_load(path, &font) == RUNTIME_STATUS_OK);
    assert(overlay_settings_menu_render(menu, font, &surface) == RUNTIME_STATUS_OK);
    assert_guards(buffer);
    overlay_font_destroy(font);

    for (size_t step = 0; step < 4; ++step)
        assert(menu_command(menu, OVERLAY_MENU_UP) == OVERLAY_MENU_CONTINUE);
    assert(menu_command(menu, OVERLAY_MENU_NEXT_VALUE) == OVERLAY_MENU_CONTINUE);
    assert(strcmp(config_option(overlay_settings_menu_config(menu), "large-pages"), "1") == 0);
    assert(menu_command(menu, OVERLAY_MENU_CANCEL) == OVERLAY_MENU_DISCARD);
    assert(config.option_count == 0 && config.graphics.frame_rate_limit == 0);
    overlay_settings_menu_destroy(menu);
}
#endif

void test_console_ui(void);
void test_overlay_rendering(void);
int render_console_previews(int argc, char **argv);

int main(int argc, char **argv)
{
    if (argc > 1 && strcmp(argv[1], "--ui-previews") == 0)
        return render_console_previews(argc, argv);
    if (argc > 1)
        return render_loading_preview(argc, argv);
    test_normalization();
    test_layer_precedence();
    test_persistent_whiteout();
    test_copy_on_write();
    test_atomic_save_and_flush();
    test_shutdown_flush();
    test_surface_clipping();
    test_loading_screen();
    test_error_screen();
    test_console_ui();
    test_overlay_rendering();
    test_menu_screen();
    test_cover_blit_and_loading_steps();
    test_loading_picture();
    test_jpeg_loader();
    test_font_rendering();
#ifdef CARAFE_OVERLAY_HAS_CONFIG_MENU
    test_runtime_settings_menu();
#endif
    puts("overlay tests passed");
    return 0;
}
