#ifndef CARAFE_EXTENSION_OVERLAY_H
#define CARAFE_EXTENSION_OVERLAY_H

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

#include "module.h"

#ifdef __cplusplus
extern "C" {
#endif

enum { OVERLAY_PATH_CAPACITY = 1024, OVERLAY_PROGRESS_COMPLETE = 1000 };

#define OVERLAY_PACKAGED_COVER "romfs:/carafe/icon.jpg"
#define OVERLAY_PACKAGED_TITLE "romfs:/carafe/title"
#define OVERLAY_PACKAGED_FONT "romfs:/carafe/fonts/MPLUS1p-Regular.ttf"

typedef enum OverlayLayer {
    OVERLAY_LAYER_SAVES,
    OVERLAY_LAYER_SDMC,
    OVERLAY_LAYER_ROMFS
} OverlayLayer;

typedef enum OverlayEntryKind {
    OVERLAY_ENTRY_FILE,
    OVERLAY_ENTRY_WHITEOUT
} OverlayEntryKind;

typedef struct OverlayStorageOps {
    /* Paths are canonical and relative to their layer. Keep lookups and reads within that root.
     * Return NOT_FOUND only for absent entries. Whiteouts are valid only in saves.
     */
    RuntimeStatus (*lookup)(void *storage, OverlayLayer layer, const char *path,
                            OverlayEntryKind *out_kind);
    /* Reads up to capacity bytes from a file. Zero bytes with OK means end of file. */
    RuntimeStatus (*read)(void *storage, OverlayLayer layer, const char *path, uint64_t offset,
                          void *buffer, size_t capacity, size_t *out_read);
    /* Starts an empty, private candidate in saves. The backend owns its opaque handle. */
    RuntimeStatus (*begin_save)(void *storage, const char *path, OverlayEntryKind kind,
                                void **out_candidate);
    /* Writes all bytes to the private file candidate, zero-filling gaps. */
    RuntimeStatus (*write_save)(void *storage, void *candidate, uint64_t offset,
                                const void *data, size_t size);
    /* Atomically replaces the live save entry with the candidate, including its kind.
     * Consumes the candidate only on success. Failure leaves the previous entry unchanged.
     */
    RuntimeStatus (*publish_save)(void *storage, void *candidate);
    /* Consumes an unpublished candidate and leaves the live entry unchanged. */
    void (*discard_save)(void *storage, void *candidate);
    /* Makes published save files and whiteouts durable. */
    RuntimeStatus (*flush_saves)(void *storage);
} OverlayStorageOps;

typedef struct Overlay Overlay;

/* Creates a caller-owned overlay, copies operations and borrows storage until destruction.
 * A non-NULL runtime must have an active overlay module and flushes this overlay at shutdown.
 * Serialize calls on each overlay, and serialize runtime attachment and lifecycle calls.
 * Storage callbacks must not reenter the overlay or change runtime attachments.
 */
RuntimeStatus overlay_create(RuntimeContext *runtime, const OverlayStorageOps *operations,
                             void *storage, Overlay **out_overlay);

/* Flushes before freeing. On failure the overlay remains owned and can be retried. Accepts NULL. */
RuntimeStatus overlay_destroy(Overlay *overlay);

/* Writes a nonempty relative file path to a separate buffer. Collapses slash variants and dot
 * segments, preserves case, and rejects device paths, control bytes and traversal above the root.
 * Returns LIMIT_REACHED when the output would exceed capacity or OVERLAY_PATH_CAPACITY.
 */
RuntimeStatus overlay_normalize_path(const char *path, char *out_path, size_t capacity);

/* Resolves saves, then sdmc, then romfs. A save whiteout stops lookup with NOT_FOUND. */
RuntimeStatus overlay_resolve(const Overlay *overlay, const char *path, OverlayLayer *out_layer);

/* Reads from the visible file at offset. Zero bytes with OK means end of file. */
RuntimeStatus overlay_read(const Overlay *overlay, const char *path, uint64_t offset,
                           void *buffer, size_t capacity, size_t *out_read);

/* Copies the visible file into saves and applies the range while preserving other bytes.
 * Creates a file if absent. For a zero-length write pass offset zero, creating an empty file
 * if absent and leaving any existing file intact.
 */
RuntimeStatus overlay_write(Overlay *overlay, const char *path, uint64_t offset,
                            const void *data, size_t size);

/* Atomically replaces or creates the entire file in saves. NULL data is valid for size zero. */
RuntimeStatus overlay_replace(Overlay *overlay, const char *path, const void *data, size_t size);

/* Deletes a visible file by publishing a persistent whiteout. Absent files return NOT_FOUND. */
RuntimeStatus overlay_delete(Overlay *overlay, const char *path);

/* Flushes pending changes to durable storage. Failure leaves them pending for retry. */
RuntimeStatus overlay_flush(Overlay *overlay);

/* Borrowed straight-alpha RGBA8 pixels. Row stride and buffer capacity are in bytes. */
typedef struct OverlaySurface {
    uint8_t *pixels;
    int32_t width;
    int32_t height;
    size_t stride;
    size_t capacity;
} OverlaySurface;

typedef struct OverlayColor {
    uint8_t red;
    uint8_t green;
    uint8_t blue;
    uint8_t alpha;
} OverlayColor;

typedef struct OverlayRect {
    int32_t x;
    int32_t y;
    int32_t width;
    int32_t height;
} OverlayRect;

typedef struct OverlayCover OverlayCover;
typedef struct OverlayFont OverlayFont;

typedef enum OverlayLoadingStep {
    OVERLAY_LOADING_WINDOWS,
    OVERLAY_LOADING_GAME,
    OVERLAY_LOADING_FIRST_PICTURE,
    OVERLAY_LOADING_COMPLETE
} OverlayLoadingStep;

/* Loads the packaged JPEG when path is NULL. The caller owns the returned cover. */
RuntimeStatus overlay_cover_load(const char *path, OverlayCover **out_cover);

/* Borrows the decoded pixels until the cover is destroyed. */
const OverlaySurface *overlay_cover_surface(const OverlayCover *cover);

/* Releases an owned cover. NULL is valid. */
void overlay_cover_destroy(OverlayCover *cover);

/* Blends an optionally scaled image into the rectangle, with clipping. Buffers must not overlap. */
RuntimeStatus overlay_surface_blit(OverlaySurface *surface, OverlayRect rectangle, const OverlaySurface *image);

/* Loads a caller-owned FreeType face. NULL path selects the packaged font. */
RuntimeStatus overlay_font_load(const char *path, OverlayFont **out_font);

/* Releases a font. NULL is valid. */
void overlay_font_destroy(OverlayFont *font);

/* Renders UTF-8 with a borrowed font, or bitmap glyphs when NULL. Serialize access to each face. */
RuntimeStatus overlay_font_draw(OverlayFont *font, OverlaySurface *surface, OverlayRect rectangle,
                                 const char *text, int32_t pixel_height, OverlayColor color);

/* Blends color over the clipped rectangle. Invalid buffers or negative extents return INVALID_ARGUMENT. */
RuntimeStatus overlay_surface_fill_rect(OverlaySurface *surface, OverlayRect rectangle, OverlayColor color);

/* Draws wrapped text with a bitmap fallback. Text is UTF-8 with unsupported glyphs shown as '?'. */
RuntimeStatus overlay_surface_draw_text(OverlaySurface *surface, OverlayRect rectangle,
                                        const char *text, int32_t scale, OverlayColor color);

/* Paints the active runtime stage, or the supplied title, status and progress in thousandths outside a runtime. */
RuntimeStatus overlay_render_loading(OverlaySurface *surface, const char *title, const char *status,
                                     uint32_t progress);

/* Renders the active runtime loading step using the packaged title, font and cover when present. */
RuntimeStatus overlay_render_runtime_loading(RuntimeContext *runtime, OverlaySurface *surface);

/* Renders the provided step, title and optional cover and font. Resources are borrowed for the call. */
RuntimeStatus overlay_render_loading_step(OverlaySurface *surface, OverlayLoadingStep step,
                                          const char *title, const char *language,
                                          const OverlaySurface *cover, OverlayFont *font);

/* Returns the loading step or COMPLETE when no matching runtime is loading. */
OverlayLoadingStep overlay_loading_step(RuntimeContext *runtime);

/* Advances a runtime's loading state to a later step. Returns true if it changed. */
bool overlay_advance_loading(RuntimeContext *runtime, OverlayLoadingStep step);

/* Publishes cumulative bytes read. An increase restarts the stall timer. Returns NOT_FOUND when inactive. */
RuntimeStatus overlay_loading_set_bytes_read(RuntimeContext *runtime, uint64_t bytes_read);

/* Overrides the settings chord from packaged menu.txt. Returns NOT_FOUND when inactive. */
RuntimeStatus overlay_loading_set_menu_available(RuntimeContext *runtime, bool available);

/* Returns a visual revision for presentation callbacks, or zero when not loading. */
uint64_t overlay_loading_generation(RuntimeContext *runtime);

/* Loading starts with the runtime. Only a published guest picture or a visible dialog ends it. */
bool overlay_loading_active(RuntimeContext *runtime);
bool overlay_finish_loading(RuntimeContext *runtime);

/* Paints an error screen. Title and detail are borrowed for this call. */
RuntimeStatus overlay_render_error(OverlaySurface *surface, const char *title, const char *detail);

/* Blends an in-game menu over existing pixels. Select a row by index or pass SIZE_MAX for none. */
RuntimeStatus overlay_render_menu(OverlaySurface *surface, const char *title, const char *const *items,
                                  size_t item_count, size_t selected_index);

#ifdef CARAFE_OVERLAY_HAS_CONFIG_MENU
typedef struct CarafeConfig CarafeConfig;
typedef struct OverlaySettingsMenu OverlaySettingsMenu;

typedef enum OverlayMenuCommand {
    OVERLAY_MENU_UP,
    OVERLAY_MENU_DOWN,
    OVERLAY_MENU_PREVIOUS_VALUE,
    OVERLAY_MENU_NEXT_VALUE,
    OVERLAY_MENU_CONFIRM,
    OVERLAY_MENU_CANCEL
} OverlayMenuCommand;

typedef enum OverlayMenuAction {
    OVERLAY_MENU_CONTINUE,
    OVERLAY_MENU_APPLY,
    OVERLAY_MENU_DISCARD
} OverlayMenuAction;

/* Copies config into a caller-owned menu. Serialize access to menu functions. */
RuntimeStatus overlay_settings_menu_create(const CarafeConfig *config, OverlaySettingsMenu **out_menu);

/* Releases an owned menu. NULL is valid. */
void overlay_settings_menu_destroy(OverlaySettingsMenu *menu);

/* Updates selection or the staged settings. Apply and discard require a caller action. */
RuntimeStatus overlay_settings_menu_input(OverlaySettingsMenu *menu, OverlayMenuCommand command,
                                            OverlayMenuAction *out_action);

/* Borrows the staged settings until the menu is changed or destroyed. */
const CarafeConfig *overlay_settings_menu_config(const OverlaySettingsMenu *menu);

/* Blends the current menu and selected row over the game using the borrowed font. */
RuntimeStatus overlay_settings_menu_render(const OverlaySettingsMenu *menu, OverlayFont *font,
                                             OverlaySurface *surface);
#endif

/* Draws a translucent HUD panel containing caller-measured text with the supplied font. */
RuntimeStatus overlay_render_hud(OverlaySurface *surface, OverlayFont *font, const char *metrics);

/* Built-in overlay descriptor for explicit registration on hosts without ELF discovery. */
extern const RuntimeModule overlay_module;

#ifdef __cplusplus
}
#endif

#endif
