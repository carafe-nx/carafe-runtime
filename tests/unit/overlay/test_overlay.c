#ifdef NDEBUG
#undef NDEBUG
#endif

#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "overlay.h"
#include "runtime.h"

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
#if defined(__ELF__)
    assert(runtime_discover_modules(runtime) == RUNTIME_STATUS_OK);
    assert(runtime_register_module(runtime, &overlay_module) == RUNTIME_STATUS_ALREADY_EXISTS);
#else
    assert(runtime_register_module(runtime, &overlay_module) == RUNTIME_STATUS_OK);
#endif
    assert(runtime_initialize(runtime) == RUNTIME_STATUS_OK);
    assert(overlay_loading_active(runtime));
    assert(!overlay_finish_loading(NULL));
    assert(overlay_finish_loading(runtime));
    assert(!overlay_loading_active(runtime) && !overlay_finish_loading(runtime));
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
    assert(*pixel_at(&surface, 0, 0) == 42);
    assert(*pixel_at(&surface, 5, 5) == 255);
    assert(*pixel_at(&surface, 5, 58) == 240);
    assert(*pixel_at(&surface, 90, 58) == 90);
    assert_guards(buffer);
}

static void test_error_screen(void)
{
    uint8_t buffer[TEST_SURFACE_HEIGHT * TEST_STRIDE + TEST_PADDING];
    OverlaySurface surface = make_test_surface(buffer);
    assert(overlay_render_error(&surface, "Error", "Missing library") == RUNTIME_STATUS_OK);
    assert(*pixel_at(&surface, 5, 5) == 219);
    assert(*pixel_at(&surface, 5, 23) == 255);
    assert(*pixel_at(&surface, 0, 0) == 42);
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

int main(void)
{
    test_normalization();
    test_layer_precedence();
    test_persistent_whiteout();
    test_copy_on_write();
    test_atomic_save_and_flush();
    test_shutdown_flush();
    test_surface_clipping();
    test_loading_screen();
    test_error_screen();
    test_menu_screen();
    puts("overlay tests passed");
    return 0;
}
