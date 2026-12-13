carafe_add_module(
    NAME carafe_module_file_system
    SOURCES
        module.c
        internal/path_resolver.c
        internal/pak_mount.c
        internal/native_lookup.c
        internal/game_pak.c
        internal/romfs_index.c
        internal/directory_enum.c
        internal/file_locks.c
        internal/sd_cache.c
        internal/save_commit.c
        internal/title_save.c
        internal/device_router.c
        internal/file_operations.c
        internal/file_transfer.c
        internal/file_times.c
        internal/file_open.c
        internal/file_rename.c
        internal/section_backing.c
        internal/server_handlers.c
        internal/unicode.c
    DEPENDENCIES carafe_module_async_io carafe_module_logging carafe_module_memory
)

target_compile_definitions(carafe_module_file_system PRIVATE _POSIX_C_SOURCE=200809L _FILE_OFFSET_BITS=64)
if(CARAFE_SWITCH)
    target_sources(carafe_module_file_system PRIVATE internal/save_worker.c internal/horizon_entry.c
        internal/devoptab_chunk_pool.c internal/devoptab_read_cache.c
        internal/devoptab_handle_io.c internal/devoptab_stat_cache.c
        internal/devoptab_device.c internal/sd_write_window.c)
endif()
if(NOT CARAFE_SWITCH)
    find_package(Threads REQUIRED)
    target_link_libraries(carafe_module_file_system PRIVATE Threads::Threads)
endif()
